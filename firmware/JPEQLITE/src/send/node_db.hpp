#pragma once
// node_db.hpp -- peer public-key store + key-exchange throttles,
// mirroring Python JPEQ v3.5/v3.6 behaviour in Lite form.
//
// Python v3.5: a stale registered key silently drops PKI DMs, so a
// key mismatch (NodeInfo / DM-carried key != registered) removes
// the stale entry (limits: 1/node/hour, 10/hour global, never own
// node).  In Lite we own the store, so "removal" is replacement by
// the newly seen key under the same limits; a mismatch beyond the
// limits keeps the old key and is reported, never silently merged.
// Python v3.6 case 1: DM from an unregistered sender triggers one
// NodeInfo request per node per hour (reply is never delayed).
// Case 2: own NodeInfo (with public key) broadcast 300 s after
// boot, then every 6 h -- timing lives in the sketch TX task.

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace jpeq_send {

struct NodeEntry {
  uint32_t node = 0;
  std::array<uint8_t, 32> public_key{};
  bool has_key = false;
  std::string long_name;
  std::string short_name;
  double last_seen_sec = 0;
  double last_keyfix_sec = -1e18;
  double last_keyreq_sec = -1e18;
};

class NodeDb {
 public:
  explicit NodeDb(uint32_t our_node = 0, size_t cap = 128)
      : our_node_(our_node), cap_(cap) {}
  void set_our_node(uint32_t n) { our_node_ = n; }

  const NodeEntry* find(uint32_t node) const {
    for (const auto& e : entries_)
      if (e.node == node) return &e;
    return nullptr;
  }
  std::optional<std::array<uint8_t, 32>> key_of(uint32_t node) const {
    const NodeEntry* e = find(node);
    if (e && e->has_key) return e->public_key;
    return std::nullopt;
  }
  size_t size() const { return entries_.size(); }
  uint32_t keyfix_count() const { return keyfix_count_; }

  enum class KeyResult {
    kNew,          // first key for this node
    kSame,         // matches registered key
    kReplaced,     // mismatch: stale key replaced (v3.5 fail-safe)
    kKeptStale,    // mismatch but rate limit hit: old key kept
    kIgnoredOwn,   // never touch our own node
    kIgnoredBad,   // not 32 bytes
  };
  // Record a key seen in NodeInfo or carried by a PKI DM.
  KeyResult note_key(uint32_t node, const uint8_t* key, size_t key_len,
                     double now_sec) {
    if (node == our_node_) return KeyResult::kIgnoredOwn;
    if (!key || key_len != 32) return KeyResult::kIgnoredBad;
    NodeEntry& e = entry_for(node, now_sec);
    e.last_seen_sec = now_sec;
    if (!e.has_key) {
      std::memcpy(e.public_key.data(), key, 32);
      e.has_key = true;
      return KeyResult::kNew;
    }
    if (std::memcmp(e.public_key.data(), key, 32) == 0)
      return KeyResult::kSame;
    // Mismatch: v3.5 limits (1/node/hour, 10/hour global).
    prune_keyfix(now_sec);
    if (now_sec - e.last_keyfix_sec < 3600.0 ||
        keyfix_times_.size() >= 10)
      return KeyResult::kKeptStale;
    std::memcpy(e.public_key.data(), key, 32);
    e.last_keyfix_sec = now_sec;
    keyfix_times_.push_back(now_sec);
    ++keyfix_count_;
    return KeyResult::kReplaced;
  }

  void note_nodeinfo(uint32_t node, const std::string& long_name,
                     const std::string& short_name, double now_sec) {
    if (node == our_node_) return;
    NodeEntry& e = entry_for(node, now_sec);
    e.last_seen_sec = now_sec;
    if (!long_name.empty()) e.long_name = long_name;
    if (!short_name.empty()) e.short_name = short_name;
  }

  // v3.6 case 1 throttle: true (and stamps) at most once per
  // node per hour, only when we hold no key for the sender.
  bool should_request_nodeinfo(uint32_t node, double now_sec) {
    if (node == our_node_) return false;
    NodeEntry& e = entry_for(node, now_sec);
    if (e.has_key) return false;
    if (now_sec - e.last_keyreq_sec < 3600.0) return false;
    e.last_keyreq_sec = now_sec;
    return true;
  }

  // Persistence: "node_hex key_hex long short" lines (names escaped
  // by replacing space/tab/newline with '_'; display only).
  std::string serialize() const {
    std::string out;
    char buf[96];
    for (const auto& e : entries_) {
      if (!e.has_key) continue;
      std::snprintf(buf, sizeof(buf), "%08x ", e.node);
      out += buf;
      for (uint8_t b : e.public_key) {
        std::snprintf(buf, sizeof(buf), "%02x", b);
        out += buf;
      }
      out += " " + clean(e.long_name) + " " + clean(e.short_name) + "\n";
    }
    return out;
  }
  void deserialize(const std::string& text, double now_sec) {
    size_t i = 0;
    while (i < text.size()) {
      size_t j = text.find('\n', i);
      std::string line =
          text.substr(i, j == std::string::npos ? std::string::npos
                                                : j - i);
      i = j == std::string::npos ? text.size() : j + 1;
      if (line.size() < 9 + 64) continue;
      uint32_t node = static_cast<uint32_t>(
          std::strtoul(line.substr(0, 8).c_str(), nullptr, 16));
      std::array<uint8_t, 32> key{};
      bool ok = node != 0;
      for (int k = 0; k < 32 && ok; ++k) {
        std::string h = line.substr(9 + 2 * k, 2);
        char* end = nullptr;
        long v = std::strtol(h.c_str(), &end, 16);
        if (!end || *end) ok = false;
        key[k] = static_cast<uint8_t>(v);
      }
      if (!ok) continue;
      NodeEntry& e = entry_for(node, now_sec);
      e.public_key = key;
      e.has_key = true;
      e.last_seen_sec = now_sec;
    }
  }

 private:
  static std::string clean(const std::string& s) {
    std::string out = s.empty() ? "-" : s;
    for (char& c : out)
      if (c == ' ' || c == '\t' || c == '\n') c = '_';
    return out;
  }
  NodeEntry& entry_for(uint32_t node, double now_sec) {
    for (auto& e : entries_)
      if (e.node == node) return e;
    if (entries_.size() >= cap_) {
      // Evict least recently seen.
      size_t worst = 0;
      for (size_t i = 1; i < entries_.size(); ++i)
        if (entries_[i].last_seen_sec < entries_[worst].last_seen_sec)
          worst = i;
      entries_.erase(entries_.begin() + worst);
    }
    NodeEntry e;
    e.node = node;
    e.last_seen_sec = now_sec;
    entries_.push_back(e);
    return entries_.back();
  }
  void prune_keyfix(double now_sec) {
    std::vector<double> kept;
    for (double t : keyfix_times_)
      if (now_sec - t < 3600.0) kept.push_back(t);
    keyfix_times_ = kept;
  }

  uint32_t our_node_;
  size_t cap_;
  std::vector<NodeEntry> entries_;
  std::vector<double> keyfix_times_;
  uint32_t keyfix_count_ = 0;
};

}  // namespace jpeq_send
