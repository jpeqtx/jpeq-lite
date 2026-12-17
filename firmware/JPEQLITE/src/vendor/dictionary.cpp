#include "jpeq_lite/dictionary.hpp"

#include <algorithm>
#include <cstring>

namespace jpeq_lite {
namespace {

uint16_t rd16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t rd32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

bool parse_i64(std::string_view s, int64_t* out) {
  if (s.empty()) return false;
  bool neg = false;
  size_t i = 0;
  if (s[0] == '-') { neg = true; i = 1; }
  if (i >= s.size()) return false;
  int64_t v = 0;
  for (; i < s.size(); ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
    v = v * 10 + (s[i] - '0');
  }
  *out = neg ? -v : v;
  return true;
}

}  // namespace

namespace {
uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t size) {
  static uint32_t table[256];
  static bool ready = false;
  if (!ready) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k)
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    ready = true;
  }
  for (size_t i = 0; i < size; ++i)
    crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
  return crc;
}
}  // namespace

uint32_t crc32(const uint8_t* data, size_t size) {
  return crc32_update(0xFFFFFFFFu, data, size) ^ 0xFFFFFFFFu;
}

std::optional<std::string_view> EntryView::aux_get(std::string_view name) const {
  size_t pos = 0;
  while (pos <= aux.size()) {
    size_t end = aux.find('\x1f', pos);
    if (end == std::string_view::npos) end = aux.size();
    std::string_view pair = aux.substr(pos, end - pos);
    size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == name)
      return pair.substr(eq + 1);
    if (end == aux.size()) break;
    pos = end + 1;
  }
  return std::nullopt;
}

bool Dictionary::load(const uint8_t* data, size_t size, bool check_crc,
                      std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    data_ = nullptr;
    return false;
  };
  if (data == nullptr || size < kHeaderSize) return fail("too small");
  if (std::memcmp(data, "JPD1", 4) != 0) return fail("bad magic");
  if (rd16(data + 4) != 1) return fail("unsupported version");
  if (rd16(data + 6) != kHeaderSize) return fail("bad header size");
  entry_count_ = rd32(data + 8);
  pool_size_ = rd32(data + 12);
  entries_offset_ = rd32(data + 16);
  pool_offset_ = rd32(data + 20);
  total_size_ = rd32(data + 24);
  uint32_t stored_crc = rd32(data + 28);
  if (total_size_ != size) return fail("size mismatch");
  if (entries_offset_ != kHeaderSize) return fail("bad entries offset");
  uint64_t index_end =
      static_cast<uint64_t>(entries_offset_) +
      static_cast<uint64_t>(entry_count_) * kEntrySize;
  if (index_end > pool_offset_ || pool_offset_ > total_size_ ||
      static_cast<uint64_t>(pool_offset_) + pool_size_ != total_size_)
    return fail("section bounds invalid");
  if (check_crc) {
    // CRC covers the file with the CRC field zeroed; compute in three
    // spans to avoid copying ~0.9 MB at boot.
    static const uint8_t zero[4] = {0, 0, 0, 0};
    uint32_t crc = crc32_update(0xFFFFFFFFu, data, 28);
    crc = crc32_update(crc, zero, 4);
    crc = crc32_update(crc, data + 32, size - 32) ^ 0xFFFFFFFFu;
    if (crc != stored_crc) return fail("crc mismatch");
  }
  data_ = data;
  size_ = size;
  const char* ns = reinterpret_cast<const char*>(data + 48);
  size_t ns_len = 0;
  while (ns_len < 16 && ns[ns_len] != '\0') ++ns_len;
  namespace_ = std::string_view(ns, ns_len);

  // Validate every record once: pool bounds + strict sort order.
  // Also collect range entries and the municipality reverse table so
  // per-message lookup never scans.
  ranges_.clear();
  muni_by_standard_.clear();
  std::string_view prev;
  for (uint32_t i = 0; i < entry_count_; ++i) {
    const uint8_t* r = data_ + entries_offset_ + i * kEntrySize;
    const uint32_t offs[4] = {rd32(r), rd32(r + 4), rd32(r + 8), rd32(r + 12)};
    const uint16_t lens[4] = {rd16(r + 16), rd16(r + 18), rd16(r + 20),
                              rd16(r + 22)};
    for (int f = 0; f < 4; ++f) {
      if (f == 1 && lens[f] == 0xFFFF) continue;  // untranslated
      if (static_cast<uint64_t>(offs[f]) + lens[f] > pool_size_)
        return fail("string out of pool bounds");
    }
    EntryView e = entry_at(i);
    if (i > 0 && !(prev < e.key)) return fail("entries not sorted");
    prev = e.key;
    if (e.flags & kFlagRangeKey) {
      size_t slash = e.key.rfind('/');
      size_t dash = e.key.find('-', slash == std::string_view::npos ? 0 : slash);
      int64_t lo = 0, hi = 0;
      if (slash != std::string_view::npos && dash != std::string_view::npos &&
          parse_i64(e.key.substr(slash + 1, dash - slash - 1), &lo) &&
          parse_i64(e.key.substr(dash + 1), &hi)) {
        ranges_.push_back({e.key.substr(0, slash), lo, hi, i});
      }
    }
    if (e.key.rfind("municipality/", 0) == 0) {
      if (auto sac = e.aux_get("standard_area_code")) {
        int64_t code = 0;
        if (parse_i64(*sac, &code)) muni_by_standard_.push_back({code, i});
      }
    }
  }
  std::sort(muni_by_standard_.begin(), muni_by_standard_.end());
  return true;
}

std::string_view Dictionary::key_at(uint32_t i) const {
  const uint8_t* r = data_ + entries_offset_ + i * kEntrySize;
  return std::string_view(
      reinterpret_cast<const char*>(data_ + pool_offset_ + rd32(r)),
      rd16(r + 16));
}

EntryView Dictionary::entry_at(uint32_t i) const {
  const uint8_t* r = data_ + entries_offset_ + i * kEntrySize;
  const char* pool = reinterpret_cast<const char*>(data_ + pool_offset_);
  EntryView e;
  e.key = std::string_view(pool + rd32(r), rd16(r + 16));
  uint16_t en_len = rd16(r + 18);
  e.en_null = (en_len == 0xFFFF);
  e.en = e.en_null ? std::string_view()
                   : std::string_view(pool + rd32(r + 4), en_len);
  e.aux = std::string_view(pool + rd32(r + 8), rd16(r + 20));
  e.source = std::string_view(pool + rd32(r + 12), rd16(r + 22));
  e.status = r[24];
  e.flags = r[25];
  return e;
}

std::optional<EntryView> Dictionary::find_key(std::string_view key) const {
  if (!loaded()) return std::nullopt;
  uint32_t lo = 0, hi = entry_count_;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    std::string_view k = key_at(mid);
    if (k < key) lo = mid + 1;
    else if (key < k) hi = mid;
    else return entry_at(mid);
  }
  return std::nullopt;
}

std::optional<EntryView> Dictionary::find(std::string_view section,
                                          std::string_view code) const {
  // Stack buffer covers every coded section; long Japanese keys go
  // through find_key() with a caller-built string instead.
  char buf[160];
  std::string heap;
  std::string_view key;
  size_t need = section.size() + 1 + code.size();
  if (need <= sizeof(buf)) {
    std::memcpy(buf, section.data(), section.size());
    buf[section.size()] = '/';
    std::memcpy(buf + section.size() + 1, code.data(), code.size());
    key = std::string_view(buf, need);
  } else {
    heap.reserve(need);
    heap.append(section).push_back('/');
    heap.append(code);
    key = heap;
  }
  if (auto e = find_key(key)) return e;
  int64_t numeric = 0;
  if (parse_i64(code, &numeric)) {
    for (const RangeEntry& r : ranges_) {
      if (r.section == section && numeric >= r.lo && numeric <= r.hi)
        return entry_at(r.index);
    }
  }
  return std::nullopt;
}

std::optional<EntryView> Dictionary::find(std::string_view section,
                                          int64_t code) const {
  char num[24];
  int n = 0;
  uint64_t v = code < 0 ? static_cast<uint64_t>(-code)
                        : static_cast<uint64_t>(code);
  char rev[24];
  int rn = 0;
  do { rev[rn++] = static_cast<char>('0' + v % 10); v /= 10; } while (v);
  if (code < 0) num[n++] = '-';
  while (rn) num[n++] = rev[--rn];
  return find(section, std::string_view(num, n));
}

std::optional<EntryView> Dictionary::municipality_by_standard_code(
    int64_t code) const {
  auto it = std::lower_bound(
      muni_by_standard_.begin(), muni_by_standard_.end(), code,
      [](const std::pair<int64_t, uint32_t>& p, int64_t v) {
        return p.first < v;
      });
  if (it != muni_by_standard_.end() && it->first == code)
    return entry_at(it->second);
  return std::nullopt;
}

}  // namespace jpeq_lite
