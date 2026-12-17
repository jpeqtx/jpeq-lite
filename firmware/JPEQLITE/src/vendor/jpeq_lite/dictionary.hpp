#pragma once
// JPD1 compact dictionary reader (see tools/compile_dict.py for the format).
//
// Portable C++17, no Arduino/ESP-IDF dependencies.  The caller owns the
// backing bytes: on ESP32-S3 that is either a memory-mapped flash
// partition (zero copy) or a PSRAM copy made at boot.  Lookup is a
// binary search over the sorted fixed-size index records and returns
// string_views into the pool: no allocation, no flash writes, so it is
// safe on the EEW path.  load() validates the whole structure once at
// boot (bounds + sort order + optional CRC) so a corrupt dictionary
// is rejected up front instead of crashing mid-alert.

#include <cstddef>
#include <cstdlib>
#include <new>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef ARDUINO
#include <esp_heap_caps.h>
#endif

namespace jpeq_lite {

// Index vectors built in load() live in PSRAM on ESP32: internal
// heap is reserved for mbedTLS buffers, which need 16 KiB
// contiguous blocks (on-device max_alloc was 15,348 bytes with
// these vectors in internal RAM and JMA HTTPS failed).
template <typename T>
struct IndexAllocator {
  using value_type = T;
  IndexAllocator() = default;
  template <typename U>
  IndexAllocator(const IndexAllocator<U>&) {}
  T* allocate(std::size_t n) {
#ifdef ARDUINO
    void* mem = heap_caps_malloc(
        n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) mem = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_8BIT);
#else
    void* mem = std::malloc(n * sizeof(T));
#endif
    if (!mem) throw std::bad_alloc();
    return static_cast<T*>(mem);
  }
  void deallocate(T* ptr, std::size_t) {
#ifdef ARDUINO
    heap_caps_free(ptr);
#else
    std::free(ptr);
#endif
  }
  template <typename U>
  bool operator==(const IndexAllocator<U>&) const { return true; }
  template <typename U>
  bool operator!=(const IndexAllocator<U>&) const { return false; }
};

enum Status : uint8_t {
  kStatusNormal = 0,
  kStatusReserved = 1,
  kStatusProposed = 2,
  kStatusProposalPending = 3,
  kStatusFixedFormException = 4,
  kStatusResolvedByReference = 5,
  kStatusExistingForm = 6,
  kStatusOther = 8,
};

enum EntryFlags : uint8_t {
  kFlagEnJapanese = 1,
  kFlagRangeKey = 2,
  kFlagEnNull = 4,  // untranslated entry, kept representable
};

struct EntryView {
  std::string_view key;
  std::string_view en;     // empty when en_null
  std::string_view aux;    // "k=v" pairs joined by 0x1F
  std::string_view source; // provenance, may be empty
  uint8_t status = kStatusNormal;
  uint8_t flags = 0;
  bool en_null = false;

  // Value of aux field `name`, or nullopt.  Linear scan of a short
  // string; aux is only consulted for header/tag/level fields.
  std::optional<std::string_view> aux_get(std::string_view name) const;
};

class Dictionary {
 public:
  // Validate and bind to `data` (not copied).  Returns false and sets
  // *error (if given) on any structural problem.  check_crc costs one
  // pass over the file; do it at boot, never per message.
  bool load(const uint8_t* data, size_t size, bool check_crc,
            std::string* error = nullptr);

  bool loaded() const { return data_ != nullptr; }
  uint32_t entry_count() const { return entry_count_; }
  uint32_t pool_size() const { return pool_size_; }
  uint32_t index_bytes() const { return entry_count_ * kEntrySize; }
  uint32_t total_bytes() const { return total_size_; }
  std::string_view namespace_name() const { return namespace_; }

  // Exact key lookup, e.g. "epicenter/906", "pref/<Japanese name>".
  std::optional<EntryView> find_key(std::string_view key) const;

  // Section + code lookup with reserved-range fallback, mirroring the
  // Python reference: exact "section/code" first, then any range
  // entry "section/lo-hi" covering the numeric code.
  std::optional<EntryView> find(std::string_view section,
                                std::string_view code) const;
  std::optional<EntryView> find(std::string_view section, int64_t code) const;

  // MT44 EX1/EX9: municipality by standard_area_code (aux field).
  // The reverse table is built once in load(); lookup is binary search.
  std::optional<EntryView> municipality_by_standard_code(int64_t code) const;

  static constexpr uint32_t kEntrySize = 28;
  static constexpr uint32_t kHeaderSize = 64;

 private:
  struct RangeEntry {
    std::string_view section;
    int64_t lo, hi;
    uint32_t index;
  };

  EntryView entry_at(uint32_t i) const;
  std::string_view key_at(uint32_t i) const;

  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  uint32_t entry_count_ = 0;
  uint32_t pool_size_ = 0;
  uint32_t entries_offset_ = 0;
  uint32_t pool_offset_ = 0;
  uint32_t total_size_ = 0;
  std::string_view namespace_;
  std::vector<RangeEntry, IndexAllocator<RangeEntry>> ranges_;
  std::vector<std::pair<int64_t, uint32_t>,
              IndexAllocator<std::pair<int64_t, uint32_t>>>
      muni_by_standard_;  // sorted
};

uint32_t crc32(const uint8_t* data, size_t size);

}  // namespace jpeq_lite
