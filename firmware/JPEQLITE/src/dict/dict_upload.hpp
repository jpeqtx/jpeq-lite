// dict_upload.hpp -- targeted dictionary replacement over serial.
//
// Why this exists (2026-12-14): the dcr dictionary was regenerated
// (shortened "Record-breaking heavy rain") but could not be put on
// the spare unit, because rewriting the whole LittleFS image would
// wipe /config.json, the persisted state, the node DB and the log.
// Dictionary OTA through the manifest machinery is blocked on the
// signing/distribution decisions (the manifest validator currently
// refuses dictionary entries), so this is the operator route: push
// ONE dictionary file over the USB serial console that is already
// used for deployment.  No network, no manifest, no signing
// decision needed; the same two-generation layout the OTA design
// specified (/dict/a, /dict/b, /dict/active.txt) is reused, so a
// later dictionary OTA can share the commit logic below.
//
// Safety shape:
//   * Uploaded bytes accumulate in RAM only (PSRAM on device via
//     heap_caps_malloc_extmem_enable).  Nothing on flash is touched
//     until `dict end`, so a partial/aborted/corrupt upload leaves
//     the running dictionary and every other file byte-identical.
//   * Commit writes the new file into the INACTIVE generation
//     (tmp file + rename), copies the other dictionary from the
//     active generation so the new generation is a complete pair,
//     reads both files back from flash and re-verifies them
//     (SHA-256 of the uploaded file, full JPD1 self-check via
//     Dictionary::load with CRC, namespace match), and only then
//     flips /dict/active.txt (tmp + rename).  The old generation
//     stays intact as the rollback target (`dict rollback`).
//   * The only paths this module ever mutates are under /dict/.
//     /config.json, /state/*, /log/*, /ota_state.json and the node
//     DB are never opened for writing (host tests audit every
//     mutated path to prove it).
//   * The running dictionaries are PSRAM copies loaded at boot, so
//     a reboot is required after a flip; the glue refuses to reboot
//     while EEW handling is active or the send queue is non-empty
//     (unless forced), and flushes state/log first.
//
// Portable C++17: filesystem access goes through the Fs interface
// (LittleFS adapter in JPEQLITE.ino, in-memory fake in host tests).
// Protocol (line based, fits the 320-byte serial line buffer):
//   dict begin dcr|jpeq <size> <sha256hex>  -> DICTREADY ...
//   dict data <seq> <crc32hex8> <base64>    -> DICTACK <next_seq>
//   dict end                                -> DICTQUEUED, then
//                                              DICTOK ... / DICTERR ...
//   dict abort                              -> DICTABORTED
//   dict stat / dict rollback / dict reboot [force]
// Chunk payload is at most kMaxChunkBytes raw bytes (host tool
// sends 160, so a data line fits the 256-byte
// USB CDC receive queue).  Stop-and-wait: the host resends a chunk whose ACK
// was lost; a duplicate of the last accepted chunk is re-ACKed
// without appending twice.

#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "../vendor/jpeq_lite/dictionary.hpp"
#include "../vendor/jpeqlite/sha256.hpp"

namespace jpeq_lite {
namespace dict_upload {

inline constexpr uint32_t kGenCapBytes = 1450000;  // per generation pair
inline constexpr uint32_t kMaxFileBytes = kGenCapBytes - 64;
inline constexpr size_t kMaxChunkBytes = 216;  // 288 b64 chars + prefix
inline constexpr uint32_t kUploadTimeoutMs = 180000;

enum class Kind : uint8_t { kDcr = 0, kJpeq = 1 };

inline const char* kind_name(Kind k) { return k == Kind::kDcr ? "dcr" : "jpeq"; }
inline const char* kind_file(Kind k) {
  return k == Kind::kDcr ? "dcr_dict.dict" : "jpeq_dict.dict";
}
inline Kind other_kind(Kind k) { return k == Kind::kDcr ? Kind::kJpeq : Kind::kDcr; }
inline bool parse_kind(const std::string& s, Kind& out) {
  if (s == "dcr") { out = Kind::kDcr; return true; }
  if (s == "jpeq") { out = Kind::kJpeq; return true; }
  return false;
}

inline std::string gen_dir(char gen) { return std::string("/dict/") + gen; }
inline std::string gen_path(char gen, Kind k) {
  return gen_dir(gen) + "/" + kind_file(k);
}
inline char other_gen(char gen) { return gen == 'a' ? 'b' : 'a'; }

// Filesystem seam.  rename() should replace the destination when
// the platform allows it (LittleFS lfs_rename does); commit falls
// back to remove+rename, which is safe here because every rename
// target is either in the inactive generation or the active.txt
// pointer (a missing pointer boots generation 'a', which is always
// a complete verified pair at flip time -- see commit()).
struct Fs {
  virtual ~Fs() = default;
  virtual bool exists(const std::string& path) = 0;
  virtual bool file_size(const std::string& path, uint32_t& size_out) = 0;
  virtual bool read(const std::string& path, std::vector<uint8_t>& out) = 0;
  virtual bool write(const std::string& path, const uint8_t* data,
                     size_t size) = 0;  // create/truncate, flush, close
  virtual bool rename(const std::string& from, const std::string& to) = 0;
  virtual bool remove(const std::string& path) = 0;
  virtual bool mkdir(const std::string& path) = 0;  // ok if it exists
  virtual bool copy(const std::string& from, const std::string& to) = 0;
};

// Mirrors load_dictionary() in the sketch: first byte of
// /dict/active.txt, 'a' when absent/unreadable.
inline char active_gen(Fs& fs) {
  std::vector<uint8_t> data;
  if (fs.read("/dict/active.txt", data) && !data.empty() &&
      (data[0] == 'a' || data[0] == 'b'))
    return static_cast<char>(data[0]);
  return 'a';
}

// Strict base64: length multiple of 4, alphabet only, padding only
// as the final one or two characters, no whitespace.
inline bool base64_decode(const std::string& in, std::vector<uint8_t>& out) {
  out.clear();
  if (in.empty() || in.size() % 4 != 0) return false;
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  size_t pad = 0;
  if (in[in.size() - 1] == '=') ++pad;
  if (in.size() >= 2 && in[in.size() - 2] == '=') ++pad;
  out.reserve(in.size() / 4 * 3);
  for (size_t i = 0; i < in.size(); i += 4) {
    int v[4];
    for (int j = 0; j < 4; ++j) {
      char c = in[i + j];
      if (c == '=') {
        if (i + 4 != in.size() || j < 2) return false;
        v[j] = 0;
      } else {
        v[j] = val(c);
        if (v[j] < 0) return false;
      }
    }
    uint32_t triple = (static_cast<uint32_t>(v[0]) << 18) |
                      (static_cast<uint32_t>(v[1]) << 12) |
                      (static_cast<uint32_t>(v[2]) << 6) |
                      static_cast<uint32_t>(v[3]);
    out.push_back(static_cast<uint8_t>(triple >> 16));
    out.push_back(static_cast<uint8_t>(triple >> 8));
    out.push_back(static_cast<uint8_t>(triple));
  }
  out.resize(out.size() - pad);
  return true;
}

inline bool parse_hex_u32(const std::string& s, uint32_t& out) {
  if (s.size() != 8) return false;
  uint32_t v = 0;
  for (char c : s) {
    v <<= 4;
    if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
    else return false;
  }
  out = v;
  return true;
}

// Full JPD1 self-check of an in-memory image for the given kind:
// structure + internal CRC via Dictionary::load, namespace match.
inline bool validate_image(Kind kind, const uint8_t* data, size_t size,
                           std::string& error) {
  Dictionary dict;
  std::string load_error;
  bool ok = false;
  try {
    ok = dict.load(data, size, true, &load_error);
  } catch (...) {
    error = "dictionary self-check allocation failed";
    return false;
  }
  if (!ok) {
    error = "dictionary self-check failed: " + load_error;
    return false;
  }
  if (dict.namespace_name() != kind_name(kind)) {
    error = std::string("namespace mismatch: file is '") +
            std::string(dict.namespace_name()) + "', expected '" +
            kind_name(kind) + "'";
    return false;
  }
  return true;
}

class Uploader {
 public:
  enum class State : uint8_t { kIdle, kReceiving, kReady };

  State state() const { return state_; }
  Kind kind() const { return kind_; }
  uint32_t declared_size() const { return declared_size_; }
  uint32_t received() const { return static_cast<uint32_t>(buf_.size()); }
  uint32_t next_seq() const { return next_seq_; }

  // Start (or restart) an upload.  RAM only; touches no files.
  bool begin(Kind kind, uint32_t size, const std::string& sha256_hex,
             uint32_t now_ms, std::string& reply) {
    if (size < Dictionary::kHeaderSize || size > kMaxFileBytes) {
      reply = "DICTERR begin_size size out of range";
      return false;
    }
    if (!jpeqlite::is_lower_hex(sha256_hex, 64)) {
      reply = "DICTERR begin_sha sha256 must be 64 lower-case hex";
      return false;
    }
    kind_ = kind;
    declared_size_ = size;
    declared_sha_ = sha256_hex;
    next_seq_ = 0;
    last_chunk_crc_ = 0;
    last_activity_ms_ = now_ms;
    try {
      buf_.clear();
      buf_.reserve(size);  // PSRAM on device (extmem threshold 32 B)
    } catch (...) {
      state_ = State::kIdle;
      buf_.clear();
      buf_.shrink_to_fit();
      reply = "DICTERR begin_nomem cannot reserve upload buffer";
      return false;
    }
    state_ = State::kReceiving;
    reply = std::string("DICTREADY kind=") + kind_name(kind) +
            " size=" + std::to_string(size) + " chunk_max=" +
            std::to_string(kMaxChunkBytes);
    return true;
  }

  bool data(uint32_t seq, const std::string& crc_hex,
            const std::string& b64, uint32_t now_ms, std::string& reply) {
    if (state_ != State::kReceiving) {
      reply = "DICTERR data_state no upload in progress";
      return false;
    }
    std::vector<uint8_t> chunk;
    if (!base64_decode(b64, chunk) || chunk.empty() ||
        chunk.size() > kMaxChunkBytes) {
      reply = "DICTERR data_b64 invalid base64 chunk expect=" +
              std::to_string(next_seq_);
      return false;
    }
    uint32_t want_crc = 0;
    if (!parse_hex_u32(crc_hex, want_crc) ||
        crc32(chunk.data(), chunk.size()) != want_crc) {
      reply = "DICTERR data_crc chunk crc mismatch expect=" +
              std::to_string(next_seq_);
      return false;
    }
    if (seq == next_seq_) {
      if (buf_.size() + chunk.size() > declared_size_) {
        reply = "DICTERR data_overflow chunk exceeds declared size expect=" +
                std::to_string(next_seq_);
        return false;
      }
      buf_.insert(buf_.end(), chunk.begin(), chunk.end());
      last_chunk_crc_ = want_crc;
      ++next_seq_;
      last_activity_ms_ = now_ms;
      if (buf_.size() == declared_size_) state_ = State::kReady;
      reply = "DICTACK " + std::to_string(next_seq_);
      return true;
    }
    // Lost-ACK retry of the last accepted chunk: re-ACK, do not
    // append twice.  Same seq with different content is an error.
    if (next_seq_ > 0 && seq == next_seq_ - 1 &&
        want_crc == last_chunk_crc_) {
      last_activity_ms_ = now_ms;
      reply = "DICTACK " + std::to_string(next_seq_);
      return true;
    }
    reply = "DICTERR data_seq out of order expect=" +
            std::to_string(next_seq_);
    return false;
  }

  // Dictionary OTA entry (2026-12-17): load a complete image
  // downloaded by the OTA task into RAM, ready for the same
  // commit() the serial upload uses.  RAM only; no flash touch,
  // so a refused/aborted OTA leaves every file byte-identical.
  bool load_bytes(Kind kind, const std::vector<uint8_t>& bytes,
                  const std::string& sha256_hex, uint32_t now_ms,
                  std::string& reply) {
    std::string begin_reply;
    if (!begin(kind, static_cast<uint32_t>(bytes.size()),
               sha256_hex, now_ms, begin_reply)) {
      reply = begin_reply;
      return false;
    }
    buf_ = bytes;
    state_ = State::kReady;
    last_activity_ms_ = now_ms;
    reply = std::string("DICTREADY kind=") + kind_name(kind) +
            " size=" + std::to_string(bytes.size()) + " ota=1";
    return true;
  }

  void abort() {
    state_ = State::kIdle;
    buf_.clear();
    buf_.shrink_to_fit();
    next_seq_ = 0;
    declared_size_ = 0;
    declared_sha_.clear();
  }

  // Abandon a stale upload.  Returns true when it fired.
  bool tick(uint32_t now_ms) {
    if (state_ != State::kIdle &&
        static_cast<uint32_t>(now_ms - last_activity_ms_) >
            kUploadTimeoutMs) {
      abort();
      return true;
    }
    return false;
  }

  bool ready() const { return state_ == State::kReady; }

  // Verify and swap generations.  On validation failure the upload
  // is discarded; on filesystem failure it stays ready so the
  // operator can retry `dict end` without re-uploading.  Either
  // way the active generation is untouched until the final pointer
  // flip, which happens only after read-back verification.
  bool commit(Fs& fs, std::string& reply) {
    if (state_ != State::kReady) {
      reply = "DICTERR commit_state upload incomplete received=" +
              std::to_string(received()) + "/" +
              std::to_string(declared_size_);
      return false;
    }
    // 1. Verify the uploaded image in RAM before touching flash.
    std::string sha = jpeqlite::sha256_hex(buf_.data(), buf_.size());
    if (!jpeqlite::hex_equal_ct(sha, declared_sha_)) {
      reply = "DICTERR commit_sha sha256 mismatch, upload discarded";
      abort();
      return false;
    }
    std::string error;
    if (!validate_image(kind_, buf_.data(), buf_.size(), error)) {
      reply = "DICTERR commit_invalid " + error + ", upload discarded";
      abort();
      return false;
    }

    const char active = active_gen(fs);
    const char target = other_gen(active);
    const Kind other = other_kind(kind_);
    const std::string target_file = gen_path(target, kind_);
    const std::string target_tmp = target_file + ".tmp";
    const std::string other_active = gen_path(active, other);
    const std::string other_target = gen_path(target, other);
    const std::string other_tmp = other_target + ".tmp";

    auto fs_fail = [&](const char* what) {
      fs.remove(target_tmp);
      fs.remove(other_tmp);
      fs.remove("/dict/active.txt.tmp");
      reply = std::string("DICTERR commit_fs ") + what +
              " failed; active generation untouched, retry dict end";
      return false;  // stays kReady for retry
    };

    // 2. Write the new file into the inactive generation.
    if (!fs.mkdir("/dict") || !fs.mkdir(gen_dir(target)))
      return fs_fail("mkdir");
    if (!fs.write(target_tmp, buf_.data(), buf_.size()))
      return fs_fail("write");
    if (!rename_replace(fs, target_tmp, target_file))
      return fs_fail("rename");

    // 3. Complete the pair: copy the other dictionary from the
    //    active generation, or remove a stale one from the target
    //    generation so it cannot resurrect after the flip.
    std::string other_status;
    if (fs.exists(other_active)) {
      if (!fs.copy(other_active, other_tmp)) return fs_fail("copy");
      if (!rename_replace(fs, other_tmp, other_target))
        return fs_fail("rename_other");
      other_status = "copied";
    } else {
      if (fs.exists(other_target) && !fs.remove(other_target))
        return fs_fail("remove_stale_other");
      other_status = "absent";
    }

    // 4. Pair must contain a dcr dictionary and fit the cap.
    uint32_t dcr_size = 0, jpeq_size = 0;
    bool have_dcr = fs.file_size(gen_path(target, Kind::kDcr), dcr_size);
    bool have_jpeq = fs.file_size(gen_path(target, Kind::kJpeq), jpeq_size);
    if (!have_dcr) {
      // Uploading jpeq with no dcr anywhere would boot degraded;
      // refuse the flip (the uploaded file stays in the inactive
      // generation, harmless).
      reply = "DICTERR commit_nodcr no dcr dictionary in target "
              "generation; upload dcr first, active untouched";
      abort();
      return false;
    }
    if (static_cast<uint64_t>(dcr_size) + jpeq_size > kGenCapBytes) {
      reply = "DICTERR commit_cap generation pair exceeds cap, "
              "active untouched";
      abort();
      return false;
    }
    (void)have_jpeq;

    // 5. Read back from flash and re-verify the exact bytes that
    //    will be loaded at next boot.
    std::vector<uint8_t> back;
    if (!fs.read(target_file, back)) return fs_fail("readback");
    if (back.size() != buf_.size() ||
        !jpeqlite::hex_equal_ct(
            jpeqlite::sha256_hex(back.data(), back.size()), declared_sha_) ||
        !validate_image(kind_, back.data(), back.size(), error)) {
      reply = "DICTERR commit_readback written file does not verify; "
              "active generation untouched, retry dict end";
      return false;  // stays kReady
    }
    back.clear();
    back.shrink_to_fit();
    if (other_status == "copied") {
      std::vector<uint8_t> other_back;
      if (!fs.read(other_target, other_back)) return fs_fail("readback_other");
      if (!validate_image(other, other_back.data(), other_back.size(),
                          error)) {
        if (other == Kind::kDcr) {
          reply = "DICTERR commit_other_invalid active dcr dictionary "
                  "does not verify (" + error +
                  "); upload dcr first, active untouched";
          abort();
          return false;
        }
        // jpeq is optional at boot; drop the invalid copy rather
        // than blocking a dcr update on it.
        if (!fs.remove(other_target)) return fs_fail("remove_invalid_other");
        other_status = "dropped_invalid";
      }
    }

    // 6. Flip the pointer.  tmp+rename; if rename cannot replace,
    //    remove+rename leaves a window with no pointer, which
    //    boots generation 'a' -- at this point both generations
    //    are complete verified pairs, so either outcome is safe.
    const std::string pointer = std::string(1, target) + "\n";
    if (!fs.write("/dict/active.txt.tmp",
                  reinterpret_cast<const uint8_t*>(pointer.data()),
                  pointer.size()))
      return fs_fail("write_pointer");
    if (!rename_replace(fs, "/dict/active.txt.tmp", "/dict/active.txt"))
      return fs_fail("rename_pointer");

    reply = std::string("DICTOK kind=") + kind_name(kind_) +
            " gen=" + std::string(1, target) +
            " prev_gen=" + std::string(1, active) +
            " size=" + std::to_string(declared_size_) +
            " sha256=" + declared_sha_ + " other=" + kind_name(other) +
            ":" + other_status + " reboot_required=1";
    abort();  // clears buffer; state idle
    return true;
  }

 private:
  static bool rename_replace(Fs& fs, const std::string& from,
                             const std::string& to) {
    if (fs.rename(from, to)) return true;
    if (fs.exists(to) && fs.remove(to)) return fs.rename(from, to);
    return false;
  }

  State state_ = State::kIdle;
  Kind kind_ = Kind::kDcr;
  uint32_t declared_size_ = 0;
  std::string declared_sha_;
  std::vector<uint8_t> buf_;
  uint32_t next_seq_ = 0;
  uint32_t last_chunk_crc_ = 0;
  uint32_t last_activity_ms_ = 0;
};

// Flip back to the other generation after verifying its dcr
// dictionary from flash.  The generation being left stays intact,
// so rollback is itself reversible by another rollback.
inline bool rollback(Fs& fs, std::string& reply) {
  const char active = active_gen(fs);
  const char target = other_gen(active);
  std::vector<uint8_t> dcr;
  std::string error;
  if (!fs.read(gen_path(target, Kind::kDcr), dcr) ||
      !validate_image(Kind::kDcr, dcr.data(), dcr.size(), error)) {
    reply = "DICTERR rollback_invalid generation " +
            std::string(1, target) +
            " has no valid dcr dictionary; active untouched";
    return false;
  }
  const std::string pointer = std::string(1, target) + "\n";
  if (!fs.write("/dict/active.txt.tmp",
                reinterpret_cast<const uint8_t*>(pointer.data()),
                pointer.size()) ||
      !(fs.rename("/dict/active.txt.tmp", "/dict/active.txt") ||
        (fs.exists("/dict/active.txt") && fs.remove("/dict/active.txt") &&
         fs.rename("/dict/active.txt.tmp", "/dict/active.txt")))) {
    fs.remove("/dict/active.txt.tmp");
    reply = "DICTERR rollback_fs pointer flip failed; active untouched";
    return false;
  }
  reply = std::string("DICTOK rollback gen=") + std::string(1, target) +
          " prev_gen=" + std::string(1, active) + " reboot_required=1";
  return true;
}

}  // namespace dict_upload
}  // namespace jpeq_lite
