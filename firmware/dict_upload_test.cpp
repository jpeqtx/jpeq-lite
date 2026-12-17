// dict_upload_test.cpp -- host tests for the serial dictionary
// replacement core (JPEQLITE/src/dict/dict_upload.hpp): framing,
// chunk CRC / sequence handling, SHA-256 and JPD1 validation,
// partial upload leaving the active generation intact, atomic
// generation swap, rollback, and an audit that no path outside
// /dict/ is ever mutated (config/state/log/node DB survival).
// Build/run: run_dict_upload_test.sh <dcr_dict.bin> <jpeq_dict.bin>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "JPEQLITE/src/dict/dict_upload.hpp"

namespace du = jpeq_lite::dict_upload;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                              \
  do {                                                           \
    ++g_checks;                                                  \
    if (!(cond)) {                                               \
      ++g_failures;                                              \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                          \
  } while (0)

static std::vector<uint8_t> read_file(const char* path) {
  std::vector<uint8_t> data;
  FILE* f = std::fopen(path, "rb");
  if (!f) return data;
  uint8_t buf[8192];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
    data.insert(data.end(), buf, buf + n);
  std::fclose(f);
  return data;
}

static std::string b64_encode(const uint8_t* data, size_t size) {
  static const char* kAlpha =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < size; i += 3) {
    size_t rem = size - i;
    uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    if (rem > 1) v |= static_cast<uint32_t>(data[i + 1]) << 8;
    if (rem > 2) v |= data[i + 2];
    out += kAlpha[(v >> 18) & 63];
    out += kAlpha[(v >> 12) & 63];
    out += rem > 1 ? kAlpha[(v >> 6) & 63] : '=';
    out += rem > 2 ? kAlpha[v & 63] : '=';
  }
  return out;
}

static std::string hex8(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%08x", v);
  return buf;
}

static std::string sha_of(const std::vector<uint8_t>& data) {
  return jpeqlite::sha256_hex(data.data(), data.size());
}

// In-memory filesystem with mutation audit + failure injection.
struct FakeFs : du::Fs {
  std::map<std::string, std::vector<uint8_t>> files;
  std::set<std::string> dirs;
  std::vector<std::string> mutated;  // every path written/renamed/removed
  // Failure injection: when set, the named operation fails once
  // for paths containing the needle.
  std::string fail_op, fail_needle;
  bool corrupt_write = false;  // flip a byte in the next write

  bool should_fail(const char* op, const std::string& path) {
    if (fail_op == op && path.find(fail_needle) != std::string::npos) {
      fail_op.clear();
      return true;
    }
    return false;
  }
  bool exists(const std::string& p) override {
    return files.count(p) || dirs.count(p);
  }
  bool file_size(const std::string& p, uint32_t& out) override {
    auto it = files.find(p);
    if (it == files.end()) return false;
    out = static_cast<uint32_t>(it->second.size());
    return true;
  }
  bool read(const std::string& p, std::vector<uint8_t>& out) override {
    auto it = files.find(p);
    if (it == files.end()) return false;
    out = it->second;
    return true;
  }
  bool write(const std::string& p, const uint8_t* data, size_t size) override {
    mutated.push_back(p);
    if (should_fail("write", p)) return false;
    files[p].assign(data, data + size);
    if (corrupt_write && size > 100) {
      files[p][100] ^= 0xFF;
      corrupt_write = false;
    }
    return true;
  }
  bool rename(const std::string& from, const std::string& to) override {
    mutated.push_back(from);
    mutated.push_back(to);
    if (should_fail("rename", to)) return false;
    auto it = files.find(from);
    if (it == files.end()) return false;
    files[to] = it->second;  // replaces destination, like LittleFS
    files.erase(it);
    return true;
  }
  bool remove(const std::string& p) override {
    mutated.push_back(p);
    if (should_fail("remove", p)) return false;
    return files.erase(p) > 0;
  }
  bool mkdir(const std::string& p) override {
    dirs.insert(p);
    return true;
  }
  bool copy(const std::string& from, const std::string& to) override {
    mutated.push_back(to);
    if (should_fail("copy", to)) return false;
    auto it = files.find(from);
    if (it == files.end()) return false;
    files[to] = it->second;
    return true;
  }
  // The survival audit: nothing outside /dict/ was ever mutated.
  bool audit_clean() const {
    for (const auto& p : mutated)
      if (p.rfind("/dict/", 0) != 0) return false;
    return true;
  }
};

static const char* kSentinels[] = {
    "/config.json", "/state/state_store.txt", "/state/dm_history.txt",
    "/state/nodes.txt", "/log/jpeqlite.log", "/ota_state.json",
};

// Seed a unit: generation a active with both dictionaries (the dcr
// one slightly stale = same bytes, content difference is irrelevant
// to the mechanism), sentinel config/state/log/node files.
static FakeFs seed_unit(const std::vector<uint8_t>& dcr,
                        const std::vector<uint8_t>& jpeq) {
  FakeFs fs;
  fs.dirs = {"/dict", "/dict/a", "/state", "/log"};
  fs.files["/dict/active.txt"] = {'a', '\n'};
  fs.files["/dict/a/dcr_dict.dict"] = dcr;
  fs.files["/dict/a/jpeq_dict.dict"] = jpeq;
  for (const char* p : kSentinels) {
    std::string s = std::string("sentinel:") + p;
    fs.files[p].assign(s.begin(), s.end());
  }
  return fs;
}

static bool sentinels_intact(const FakeFs& fs) {
  for (const char* p : kSentinels) {
    auto it = fs.files.find(p);
    std::string s = std::string("sentinel:") + p;
    if (it == fs.files.end() ||
        it->second != std::vector<uint8_t>(s.begin(), s.end()))
      return false;
  }
  return true;
}

// Drive a whole upload through the protocol at 192-byte chunks.
static bool upload(du::Uploader& up, du::Kind kind,
                   const std::vector<uint8_t>& data, uint32_t now) {
  std::string reply;
  if (!up.begin(kind, static_cast<uint32_t>(data.size()), sha_of(data),
                now, reply))
    return false;
  uint32_t seq = 0;
  for (size_t off = 0; off < data.size(); off += 192, ++seq) {
    size_t n = std::min<size_t>(192, data.size() - off);
    if (!up.data(seq, hex8(jpeq_lite::crc32(data.data() + off, n)),
                 b64_encode(data.data() + off, n), now, reply))
      return false;
  }
  return up.ready();
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: %s <dcr_dict.bin> <jpeq_dict.bin>\n", argv[0]);
    return 2;
  }
  std::vector<uint8_t> dcr = read_file(argv[1]);
  std::vector<uint8_t> jpeq = read_file(argv[2]);
  CHECK(dcr.size() > 100000 && jpeq.size() > 100000);
  // The regenerated dcr dictionary carries the shortened wording.
  const char* needle = "Record-breaking heavy rain";
  CHECK(std::search(dcr.begin(), dcr.end(), needle,
                    needle + std::strlen(needle)) != dcr.end());

  // ---- happy path: dcr update a -> b, pair completed, flip ----
  {
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    CHECK(upload(up, du::Kind::kDcr, dcr, 1000));
    std::string reply;
    CHECK(up.commit(fs, reply));
    CHECK(reply.rfind("DICTOK", 0) == 0);
    CHECK(du::active_gen(fs) == 'b');
    CHECK(fs.files["/dict/b/dcr_dict.dict"] == dcr);
    CHECK(fs.files["/dict/b/jpeq_dict.dict"] == jpeq);  // copied pair
    CHECK(fs.files["/dict/a/dcr_dict.dict"] == dcr);    // old gen intact
    CHECK(sentinels_intact(fs));
    CHECK(fs.audit_clean());
    CHECK(up.state() == du::Uploader::State::kIdle);

    // Second update alternates back b -> a (jpeq this time).
    CHECK(upload(up, du::Kind::kJpeq, jpeq, 2000));
    CHECK(up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'a');
    CHECK(fs.files["/dict/a/jpeq_dict.dict"] == jpeq);
    CHECK(fs.files["/dict/a/dcr_dict.dict"] == dcr);
    CHECK(sentinels_intact(fs) && fs.audit_clean());

    // Rollback flips to b (still a complete verified pair), and
    // rolling back again returns to a.
    CHECK(du::rollback(fs, reply));
    CHECK(du::active_gen(fs) == 'b');
    CHECK(du::rollback(fs, reply));
    CHECK(du::active_gen(fs) == 'a');
    CHECK(sentinels_intact(fs) && fs.audit_clean());
  }

  // ---- framing: crc, sequence, duplicate, base64, overflow ----
  {
    du::Uploader up;
    std::string reply;
    CHECK(!up.data(0, "00000000", "AAAA", 0, reply));  // no begin
    CHECK(up.begin(du::Kind::kDcr, 300, sha_of(dcr), 0, reply));
    std::vector<uint8_t> chunk(192, 0x41);
    std::string good_b64 = b64_encode(chunk.data(), chunk.size());
    std::string good_crc = hex8(jpeq_lite::crc32(chunk.data(), chunk.size()));
    CHECK(!up.data(0, "deadbeef", good_b64, 0, reply));       // crc
    CHECK(up.next_seq() == 0 && up.received() == 0);
    CHECK(!up.data(1, good_crc, good_b64, 0, reply));         // seq gap
    CHECK(!up.data(0, good_crc, "not!base64", 0, reply));     // b64
    CHECK(!up.data(0, good_crc, "AAA", 0, reply));            // b64 len
    CHECK(!up.data(0, good_crc, "AA=A", 0, reply));           // b64 pad
    CHECK(up.data(0, good_crc, good_b64, 0, reply));
    CHECK(up.received() == 192);
    // Lost-ACK duplicate: re-ACKed, not appended twice.
    CHECK(up.data(0, good_crc, good_b64, 0, reply));
    CHECK(up.received() == 192 && up.next_seq() == 1);
    // Same seq, different content: rejected.
    std::vector<uint8_t> other(192, 0x42);
    CHECK(!up.data(0, hex8(jpeq_lite::crc32(other.data(), other.size())),
                   b64_encode(other.data(), other.size()), 0, reply));
    // Chunk that would exceed the declared size: rejected.
    CHECK(!up.data(1, good_crc, good_b64, 0, reply));
    CHECK(up.received() == 192);
    // Begin validation.
    du::Uploader up2;
    CHECK(!up2.begin(du::Kind::kDcr, 10, sha_of(dcr), 0, reply));
    CHECK(!up2.begin(du::Kind::kDcr, du::kMaxFileBytes + 1, sha_of(dcr),
                     0, reply));
    CHECK(!up2.begin(du::Kind::kDcr, 1000, "XYZ", 0, reply));
    CHECK(!up2.begin(du::Kind::kDcr, 1000,
                     std::string(64, 'A'), 0, reply));  // not lower hex
  }

  // ---- partial upload / abort / timeout: flash untouched ----
  {
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    std::string reply;
    CHECK(up.begin(du::Kind::kDcr, static_cast<uint32_t>(dcr.size()),
                   sha_of(dcr), 1000, reply));
    for (uint32_t seq = 0; seq < 10; ++seq) {
      size_t off = seq * 192;
      CHECK(up.data(seq, hex8(jpeq_lite::crc32(dcr.data() + off, 192)),
                    b64_encode(dcr.data() + off, 192), 1000, reply));
    }
    CHECK(!up.commit(fs, reply));  // incomplete: refused
    up.abort();
    CHECK(fs.mutated.empty());     // nothing was ever written
    CHECK(du::active_gen(fs) == 'a');
    CHECK(sentinels_intact(fs));
    // Timeout abandons a stale upload the same way.
    CHECK(up.begin(du::Kind::kDcr, static_cast<uint32_t>(dcr.size()),
                   sha_of(dcr), 1000, reply));
    CHECK(!up.tick(1000 + du::kUploadTimeoutMs));
    CHECK(up.tick(1000 + du::kUploadTimeoutMs + 1));
    CHECK(up.state() == du::Uploader::State::kIdle);
    CHECK(fs.mutated.empty());
    // Restart after abort works end to end.
    CHECK(upload(up, du::Kind::kDcr, dcr, 5000));
    CHECK(up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'b');
  }

  // ---- corrupt content: sha mismatch and wrong namespace ----
  {
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    std::string reply;
    // Flip one payload byte but keep chunk CRCs consistent with the
    // corrupted bytes: the whole-file SHA-256 must catch it.
    std::vector<uint8_t> bad = dcr;
    bad[5000] ^= 0xFF;
    CHECK(up.begin(du::Kind::kDcr, static_cast<uint32_t>(dcr.size()),
                   sha_of(dcr), 0, reply));
    uint32_t seq = 0;
    for (size_t off = 0; off < bad.size(); off += 192, ++seq) {
      size_t n = std::min<size_t>(192, bad.size() - off);
      CHECK(up.data(seq, hex8(jpeq_lite::crc32(bad.data() + off, n)),
                    b64_encode(bad.data() + off, n), 0, reply));
    }
    CHECK(!up.commit(fs, reply));
    CHECK(reply.find("commit_sha") != std::string::npos);
    CHECK(fs.mutated.empty() && du::active_gen(fs) == 'a');
    // A jpeq file uploaded as dcr: namespace check refuses it.
    CHECK(upload(up, du::Kind::kDcr, jpeq, 0));
    CHECK(!up.commit(fs, reply));
    CHECK(reply.find("namespace") != std::string::npos);
    CHECK(fs.mutated.empty() && du::active_gen(fs) == 'a');
    CHECK(sentinels_intact(fs));
  }

  // ---- filesystem failures mid-commit: active gen survives ----
  for (const char* op : {"write", "rename", "copy"}) {
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    std::string reply;
    CHECK(upload(up, du::Kind::kDcr, dcr, 0));
    fs.fail_op = op;
    fs.fail_needle = "/dict/b/";
    CHECK(!up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'a');               // pointer unflipped
    CHECK(fs.files["/dict/a/dcr_dict.dict"] == dcr);
    CHECK(fs.files["/dict/a/jpeq_dict.dict"] == jpeq);
    CHECK(sentinels_intact(fs) && fs.audit_clean());
    CHECK(up.ready());  // retryable without re-upload
    CHECK(up.commit(fs, reply));  // retry succeeds
    CHECK(du::active_gen(fs) == 'b');
    CHECK(fs.files["/dict/b/dcr_dict.dict"] == dcr);
    CHECK(fs.files["/dict/b/jpeq_dict.dict"] == jpeq);
  }
  // Pointer flip failure: still on the old generation, retryable.
  {
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    std::string reply;
    CHECK(upload(up, du::Kind::kDcr, dcr, 0));
    fs.fail_op = "rename";
    fs.fail_needle = "active.txt";
    // rename_replace falls back to remove+rename; make remove fail
    // too by failing the first rename only is not enough, so check
    // the outcome either way: pointer is a or b, both complete.
    bool ok = up.commit(fs, reply);
    char gen = du::active_gen(fs);
    CHECK(fs.files[du::gen_path(gen, du::Kind::kDcr)] == dcr);
    CHECK(fs.files[du::gen_path(gen, du::Kind::kJpeq)] == jpeq);
    CHECK(sentinels_intact(fs) && fs.audit_clean());
    if (!ok) {
      CHECK(gen == 'a');
      CHECK(up.commit(fs, reply));
      CHECK(du::active_gen(fs) == 'b');
    }
  }
  // Corrupted flash write: read-back verification refuses the flip.
  {
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    std::string reply;
    CHECK(upload(up, du::Kind::kDcr, dcr, 0));
    fs.corrupt_write = true;
    CHECK(!up.commit(fs, reply));
    CHECK(reply.find("readback") != std::string::npos);
    CHECK(du::active_gen(fs) == 'a');
    CHECK(fs.files["/dict/a/dcr_dict.dict"] == dcr);
    CHECK(sentinels_intact(fs) && fs.audit_clean());
    CHECK(up.commit(fs, reply));  // retry rewrites cleanly
    CHECK(du::active_gen(fs) == 'b');
  }

  // ---- missing pieces: no jpeq, stale other, no dcr at all ----
  {
    // Active gen has dcr only; target gen holds a stale jpeq from
    // two generations ago.  Updating dcr must not resurrect it.
    FakeFs fs = seed_unit(dcr, jpeq);
    fs.files.erase("/dict/a/jpeq_dict.dict");
    fs.dirs.insert("/dict/b");
    fs.files["/dict/b/jpeq_dict.dict"] = jpeq;
    du::Uploader up;
    std::string reply;
    CHECK(upload(up, du::Kind::kDcr, dcr, 0));
    CHECK(up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'b');
    CHECK(fs.files.count("/dict/b/jpeq_dict.dict") == 0);
    CHECK(reply.find("other=jpeq:absent") != std::string::npos);
  }
  {
    // No dcr anywhere: a jpeq upload must not flip into a
    // dictionary-less generation.
    FakeFs fs = seed_unit(dcr, jpeq);
    fs.files.erase("/dict/a/dcr_dict.dict");
    du::Uploader up;
    std::string reply;
    CHECK(upload(up, du::Kind::kJpeq, jpeq, 0));
    CHECK(!up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'a');
    CHECK(sentinels_intact(fs) && fs.audit_clean());
    // Uploading dcr instead repairs the unit.
    CHECK(upload(up, du::Kind::kDcr, dcr, 0));
    CHECK(up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'b');
    CHECK(fs.files["/dict/b/dcr_dict.dict"] == dcr);
    CHECK(fs.files["/dict/b/jpeq_dict.dict"] == jpeq);
  }
  {
    // Invalid other dictionary: corrupt jpeq is dropped so a dcr
    // update still lands; corrupt dcr blocks a jpeq update.
    FakeFs fs = seed_unit(dcr, jpeq);
    fs.files["/dict/a/jpeq_dict.dict"][100] ^= 0xFF;
    du::Uploader up;
    std::string reply;
    CHECK(upload(up, du::Kind::kDcr, dcr, 0));
    CHECK(up.commit(fs, reply));
    CHECK(reply.find("dropped_invalid") != std::string::npos);
    CHECK(fs.files.count("/dict/b/jpeq_dict.dict") == 0);

    FakeFs fs2 = seed_unit(dcr, jpeq);
    fs2.files["/dict/a/dcr_dict.dict"][100] ^= 0xFF;
    CHECK(upload(up, du::Kind::kJpeq, jpeq, 0));
    CHECK(!up.commit(fs2, reply));
    CHECK(du::active_gen(fs2) == 'a');
    CHECK(sentinels_intact(fs2) && fs2.audit_clean());
  }
  {
    // Rollback with no valid other generation is refused.
    FakeFs fs = seed_unit(dcr, jpeq);
    std::string reply;
    CHECK(!du::rollback(fs, reply));
    CHECK(du::active_gen(fs) == 'a');
    CHECK(sentinels_intact(fs) && fs.audit_clean());
  }

  {
    // Dictionary OTA entry: load_bytes + same commit; bad sha
    // refused with active generation untouched.
    FakeFs fs = seed_unit(dcr, jpeq);
    du::Uploader up;
    std::string reply;
    CHECK(up.load_bytes(du::Kind::kJpeq, jpeq, sha_of(jpeq), 0,
                        reply));
    CHECK(up.ready());
    CHECK(up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'b');
    CHECK(sentinels_intact(fs) && fs.audit_clean());
    CHECK(up.load_bytes(du::Kind::kDcr, dcr, std::string(64, '0'),
                        0, reply));
    CHECK(!up.commit(fs, reply));
    CHECK(du::active_gen(fs) == 'b');
    CHECK(sentinels_intact(fs) && fs.audit_clean());
  }

  std::printf("dict_upload: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
