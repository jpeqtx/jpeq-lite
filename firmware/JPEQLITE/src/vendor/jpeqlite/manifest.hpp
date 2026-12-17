// OTA manifest parsing and validation. Portable C++17, no platform deps.
//
// The manifest format is aligned with the Python-side OTA design
// (ota-design-v0.1.md): schema / version / released_at / min_firmware /
// notes / files[] {path,url,sha256,size,kind}. "kind" is new for Lite:
// "firmware" (app image for the inactive OTA slot) or "dictionary"
// (data asset for LittleFS). Config and state files can never appear.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jpeqlite {

struct Version {
  uint32_t major = 0, minor = 0, patch = 0;
};
// Accepts "1.2.3" and "v1.2.3". Returns false on anything else.
bool parse_version(std::string_view s, Version& out);
// -1, 0, +1
int compare_version(const Version& a, const Version& b);

enum class EntryKind { kFirmware, kDictionary };

struct ManifestEntry {
  std::string path;
  std::string url;
  std::string sha256;  // 64 lower-case hex chars
  uint64_t size = 0;
  EntryKind kind = EntryKind::kDictionary;
};

struct Manifest {
  uint32_t schema = 0;
  Version version{};
  std::string version_text;
  std::string released_at;
  Version min_firmware{};       // oldest running firmware that may apply this
  bool has_min_firmware = false;
  std::string notes;
  std::vector<ManifestEntry> files;
  std::string signature_hex;    // optional HMAC-SHA256 signature, 64 hex chars
};

struct ValidateOptions {
  Version current_firmware{};
  Version current_dictionary{};
  bool allow_downgrade = false;      // only via explicit operator instruction
  bool require_signature = false;    // decision point for YNGMT
  // Unsigned/local form: http entry URLs are accepted only when
  // this is set AND the authority (host[:port]) is in
  // allowed_hosts.  The sketch sets it only for the operator-
  // configured OTA_MANIFEST_URL host (LAN manifest server);
  // default remains https-only.
  bool allow_http = false;
  uint64_t max_firmware_size = 0x1E0000;   // one OTA slot (see partitions)
  uint64_t max_dictionary_total = 1600000; // one dictionary generation cap
  // Authorities (host or host:port) the device will fetch from.
  // Empty = any https host (not advised).
  std::vector<std::string> allowed_hosts = {"raw.githubusercontent.com",
                                            "github.com"};
};

// Parses JSON (subset: objects, arrays, strings with escapes, numbers,
// true/false/null). Unknown fields are ignored so the format can grow;
// duplicate keys inside one object are rejected.
bool parse_manifest(std::string_view json, Manifest& out, std::string& error);

// Returns the list of rejection reasons; empty means acceptable.
// A manifest is firmware-only, dictionary-only, or mixed; a mixed manifest
// is applied dictionary-first only if the design doc's ordering rule holds,
// which the caller enforces. Here we only check intrinsic validity.
std::vector<std::string> validate_manifest(const Manifest& m,
                                           const ValidateOptions& opt);

}  // namespace jpeqlite
