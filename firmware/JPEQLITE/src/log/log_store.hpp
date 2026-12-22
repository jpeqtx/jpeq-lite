// log_store.hpp -- persistent log for JPEQ Lite.
//
// Python parity: Python writes 11 category/level files under logs/
// (10 MiB rotation each, format "%Y-%m-%d %H:%M:%S [LEVEL] name:
// message").  Lite has a 3.625 MiB LittleFS shared with two
// dictionary generations and state, so it keeps ONE file with the
// category in each line instead of 11 files:
//   2026-12-13 22:30:01 [INFO] fetch: [wx] R8 sweep 58 offices...
// Two generations (/log/jpeqlite.log + /log/jpeqlite.1.log), each
// capped by LOG_MAX_FILE_SIZE (default 64 KiB, max 128 KiB, so at
// most 256 KiB of LittleFS).  On rotation the generation that
// would be discarded is moved to /log/mail_pending.log instead
// of being deleted.  Housekeep snapshots it to
// /log/export_pending.log and exports it chunk by chunk: HTTP
// POST to the old JPEQ PC's JPEQLITE folder first, mail
// attachment as the long-outage fallback (src/log/log_http.hpp,
// 2026-12-17).  The snapshot is trimmed only by the bytes a
// successful send covered, so the unit stays light without
// losing older logs, and a generation discarded while an export
// is in flight lands in mail_pending.log for the next round
// instead of being deleted with the in-flight snapshot.  Category names follow the Python
// file split where one exists (eew/eq/tsunami/weather/typhoon/
// jalert/volcano) plus Lite's own (fetch/send/dm/system/...).
//
// EEW-path rule: producers only format a line and push it onto a
// bounded RAM queue (short, no flash, no network).  The housekeep
// task (lowest priority, internal stack) drains the queue to
// LittleFS and skips flushing while EEW handling is active, so
// flash latency can never sit in the EEW path.  A full queue drops
// new lines and counts them; the count is written as a visible
// marker line on the next successful flush, never silently lost.
//
// Portable C++17, header-only; the queue/format/rotation decisions
// are host-tested, LittleFS glue is compiled only under ARDUINO.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace jpeq_lite {
namespace log_store {

enum class Level : uint8_t { kDebug, kInfo, kWarn, kError };
inline const char* levelName(Level l) {
  switch (l) {
    case Level::kDebug: return "DEBUG";
    case Level::kWarn: return "WARNING";  // Python levelname
    case Level::kError: return "ERROR";
    default: return "INFO";
  }
}

inline constexpr std::size_t kMaxLineBytes = 256;
inline constexpr std::size_t kQueueCapLines = 256;

// Timestamp for one line.  With NTP time: JST civil time in the
// Python format.  Before NTP: honest uptime form, never a fake
// date.  epoch_sec <= 2020-01-01 means unsynced (sketch rule).
inline std::string formatTimestamp(int64_t epoch_sec,
                                   uint64_t uptime_ms) {
  if (epoch_sec <= 1577836800) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "U+%llus",
                  static_cast<unsigned long long>(uptime_ms / 1000));
    return buf;
  }
  int64_t t = epoch_sec + 9 * 3600;  // JST
  int64_t days = t / 86400;
  int64_t secs = t % 86400;
  // Civil-from-days (Howard Hinnant's algorithm), proleptic
  // Gregorian; avoids localtime/TZ dependence in host tests.
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  uint64_t doe = static_cast<uint64_t>(z - era * 146097);
  uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = static_cast<int64_t>(yoe) + era * 400;
  uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  uint64_t mp = (5 * doy + 2) / 153;
  uint64_t d = doy - (153 * mp + 2) / 5 + 1;
  uint64_t m = mp < 10 ? mp + 3 : mp - 9;
  if (m <= 2) ++y;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                static_cast<int>(y), static_cast<int>(m),
                static_cast<int>(d), static_cast<int>(secs / 3600),
                static_cast<int>((secs % 3600) / 60),
                static_cast<int>(secs % 60));
  return buf;
}

// Category from the sketch's existing "[tag] ..." message prefixes,
// so call sites keep their serial wording and the file still
// carries the Python-style category.  Unknown tags stay visible as
// the tag itself; no tag means "system".
inline std::string categoryOf(const std::string& msg) {
  if (msg.size() < 3 || msg[0] != '[') return "system";
  std::size_t close = msg.find(']');
  if (close == std::string::npos || close > 32) return "system";
  std::string tag = msg.substr(1, close - 1);
  // "[tx 12:34:56 prio=..]" style: first word is the tag.
  std::size_t space = tag.find(' ');
  if (space != std::string::npos) tag = tag.substr(0, space);
  if (tag == "eew" || tag == "eewtest") return "eew";
  if (tag == "eq") return "eq";
  if (tag == "tsu") return "tsunami";
  if (tag == "wx") return "weather";
  if (tag == "ty") return "typhoon";
  if (tag == "vol") return "volcano";
  if (tag == "mega") return "megaquake";
  if (tag == "mw" || tag == "marine") return "marine";
  if (tag == "relay") return "relay";
  if (tag == "sat") return "satellite";
  if (tag == "dm" || tag == "dmtest") return "dm";
  if (tag == "tx" || tag == "testtx") return "send";
  if (tag == "mqtt" || tag == "discord" || tag == "mail")
    return tag;
  if (tag == "ws" || tag == "net" || tag == "history" ||
      tag == "heap" || tag == "netdiag")
    return "fetch";
  if (tag == "lora" || tag == "rx" || tag == "radio") return "lora";
  if (tag == "sch" || tag == "memorial") return "schedule";
  if (tag == "state" || tag == "cfg" || tag == "log" ||
      tag == "display" || tag == "shot" || tag == "nodes")
    return "system";
  return tag.empty() ? "system" : tag;
}

// One log line (no trailing newline).  CR/LF inside the message
// become spaces so one event is always one line; over-long lines
// are truncated with a visible '>' marker (log_ring convention).
inline std::string formatLine(int64_t epoch_sec, uint64_t uptime_ms,
                              Level level, const std::string& msg) {
  std::string clean;
  clean.reserve(msg.size());
  for (char c : msg)
    clean += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
  std::string line = formatTimestamp(epoch_sec, uptime_ms) + " [" +
                     levelName(level) + "] " + categoryOf(clean) +
                     ": " + clean;
  if (line.size() > kMaxLineBytes) {
    line.resize(kMaxLineBytes - 1);
    line += '>';
  }
  return line;
}

// Bounded producer queue.  Not internally locked: the sketch holds
// its log mutex around push/drain (drain only moves the vector, so
// producers never wait on flash).
class LogQueue {
 public:
  explicit LogQueue(std::size_t cap_lines = kQueueCapLines)
      : cap_(cap_lines) {}
  // False when full: the line is dropped and counted.
  bool push(std::string line) {
    if (lines_.size() >= cap_) {
      ++dropped_;
      return false;
    }
    lines_.push_back(std::move(line));
    return true;
  }
  std::vector<std::string> drain(std::size_t max_lines) {
    std::vector<std::string> out;
    std::size_t n = lines_.size() < max_lines ? lines_.size()
                                              : max_lines;
    out.insert(out.end(), lines_.begin(), lines_.begin() + n);
    lines_.erase(lines_.begin(), lines_.begin() + n);
    return out;
  }
  std::size_t size() const { return lines_.size(); }
  uint32_t dropped() const { return dropped_; }
  uint32_t takeDropped() {
    uint32_t d = dropped_;
    dropped_ = 0;
    return d;
  }

 private:
  std::size_t cap_;
  std::vector<std::string> lines_;
  uint32_t dropped_ = 0;
};

// Rotation decision for appending `incoming` bytes (line + '\n') to
// a current generation of `current_size` bytes with cap `cap`:
// rotate first when the line would cross the cap and the current
// generation is non-empty.  A single line larger than the cap is
// still written (lines are capped at kMaxLineBytes, far below the
// minimum LOG_MAX_FILE_SIZE of 4096, so this cannot happen via
// formatLine; the rule keeps the function total).
inline bool shouldRotate(std::size_t current_size,
                         std::size_t incoming, std::size_t cap) {
  return current_size > 0 && current_size + incoming > cap;
}

// Timely export (2026-12-22): export used to happen only when
// a 64 KiB generation rotated out, so the current log was
// invisible on the PC for an unbounded time (a quiet period
// looked exactly like a stopped transfer).  Every interval,
// housekeep parks both generations for export instead, so
// the PC record lags by at most one interval.  Parking is
// skipped while an earlier export is still pending or queued
// (the PC is unreachable then; the on-device generations are
// the safer copy) and when there is nothing to send.
inline constexpr uint64_t kLogExportIntervalMs =
    15ull * 60 * 1000;
inline bool shouldParkForExport(uint64_t elapsed_ms,
                                std::size_t current_size,
                                std::size_t prev_size,
                                std::size_t pending_bytes,
                                bool export_queued) {
  if (elapsed_ms < kLogExportIntervalMs) return false;
  if (export_queued || pending_bytes > 0) return false;
  return current_size + prev_size > 0;
}

// Last `max_lines` lines of a text blob (for `log tail` over the
// two generations concatenated oldest-first).  A final line
// without '\n' (torn write) is included as-is.
inline std::vector<std::string> tailLines(const std::string& text,
                                          std::size_t max_lines) {
  std::vector<std::string> lines;
  std::size_t pos = 0;
  while (pos < text.size()) {
    std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      lines.push_back(text.substr(pos));
      break;
    }
    if (nl > pos) lines.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  if (lines.size() > max_lines)
    lines.erase(lines.begin(), lines.end() - max_lines);
  return lines;
}

// Category-filtered tail: last `max_lines` lines whose category
// field equals `category` (empty = all, same as tailLines).
// Category is the field after "[LEVEL] " in formatLine output.
inline std::vector<std::string> tailLinesCategory(
    const std::string& text, std::size_t max_lines,
    const std::string& category) {
  if (category.empty()) return tailLines(text, max_lines);
  std::vector<std::string> out;
  for (const auto& line : tailLines(text, text.size())) {
    std::size_t close = line.find("] ");
    if (close == std::string::npos) continue;
    std::size_t colon = line.find(": ", close + 2);
    if (colon == std::string::npos) continue;
    if (line.compare(close + 2, colon - (close + 2), category) == 0)
      out.push_back(line);
  }
  if (out.size() > max_lines)
    out.erase(out.begin(), out.end() - max_lines);
  return out;
}

// Category field of a formatted line ("... [LEVEL] cat: msg");
// "system" when the shape does not match.
inline std::string categoryOfLine(const std::string& line) {
  std::size_t close = line.find("] ");
  if (close == std::string::npos) return "system";
  std::size_t colon = line.find(": ", close + 2);
  if (colon == std::string::npos || colon == close + 2)
    return "system";
  return line.substr(close + 2, colon - (close + 2));
}

// One attachment cap: large enough that a discarded generation
// is normally a single mail with a single .log attachment
// (2026-12-17, many-mails complaint; attachment form same day).
inline constexpr std::size_t kLogMailMaxAttachment = 50000;

// Attachment contents for a discarded generation: lines grouped
// by category (first-appearance order, chronological within a
// category), "=== category ===" headers, chunked to at most
// max_bytes on line boundaries (one attachment per mail when
// chunked).  Empty text -> no attachments.
inline std::vector<std::string> categorizedLogAttachments(
    const std::string& text, std::size_t max_bytes) {
  std::size_t max_body = max_bytes;
  if (max_body < 64) max_body = 64;
  std::vector<std::string> cats;
  std::vector<std::vector<std::string>> by_cat;
  for (const auto& line : tailLines(text, text.size())) {
    std::string cat = categoryOfLine(line);
    std::size_t i = 0;
    while (i < cats.size() && cats[i] != cat) ++i;
    if (i == cats.size()) {
      cats.push_back(cat);
      by_cat.push_back({});
    }
    by_cat[i].push_back(line);
  }
  std::vector<std::string> attachments;
  std::string cur;
  auto flush = [&]() {
    if (!cur.empty()) { attachments.push_back(cur); cur.clear(); }
  };
  for (std::size_t i = 0; i < cats.size(); ++i) {
    std::string header = "=== " + cats[i] + " ===\n";
    if (cur.size() + header.size() > max_body) flush();
    cur += header;
    for (const auto& line : by_cat[i]) {
      std::string item = line + "\n";
      if (item.size() > max_body) item.resize(max_body);
      if (cur.size() + item.size() > max_body) {
        flush();
        cur = header;
      }
      cur += item;
    }
  }
  flush();
  return attachments;
}

// Attachment filename for a rotation mail, from the send time:
// "jpeqlite-log-20261217-180453.log"; chunked sends get
// "-part2of3" before the extension.  Before NTP sync the honest
// uptime form is used ("jpeqlite-log-uptime123s.log"), never a
// fake date.  part/total <= 1 means a single attachment.
inline std::string logAttachmentFilename(int64_t epoch_sec,
                                         uint64_t uptime_ms,
                                         std::size_t part,
                                         std::size_t total) {
  std::string name = "jpeqlite-log-";
  if (epoch_sec <= 1577836800) {
    name += "uptime" + std::to_string(uptime_ms / 1000) + "s";
  } else {
    std::string ts = formatTimestamp(epoch_sec, uptime_ms);
    // "2026-12-17 18:04:53" -> "20261217-180453"
    for (char c : ts) {
      if (c >= '0' && c <= '9') name += c;
      else if (c == ' ') name += '-';
    }
  }
  if (total > 1)
    name += "-part" + std::to_string(part) + "of" +
            std::to_string(total);
  name += ".log";
  return name;
}

}  // namespace log_store
}  // namespace jpeq_lite

// ---- LittleFS glue (Arduino only) ---------------------------------------
#ifdef ARDUINO
#include <LittleFS.h>

namespace jpeq_lite {
namespace log_store {

inline constexpr const char* kLogDir = "/log";
inline constexpr const char* kLogPath = "/log/jpeqlite.log";
inline constexpr const char* kLogPrevPath = "/log/jpeqlite.1.log";
inline constexpr const char* kLogMailPendingPath =
    "/log/mail_pending.log";
// Snapshot being exported (HTTP or mail).  Housekeep renames
// mail_pending.log to this before reading a chunk; rotations
// during the export append to a fresh mail_pending.log, so the
// success trim below can never delete unsent newer lines.
inline constexpr const char* kLogExportPendingPath =
    "/log/export_pending.log";

inline std::size_t fileSize(const char* path) {
  File f = LittleFS.open(path, "r");
  if (!f) return 0;
  std::size_t n = f.size();
  f.close();
  return n;
}

// Append lines, rotating generations as needed.  Called only from
// the housekeep task.  Returns lines written; on a write failure
// the remaining lines are dropped by the caller (counted there),
// because retrying flash writes in a loop helps nobody.
inline std::size_t appendLines(const std::vector<std::string>& lines,
                               std::size_t cap) {
  if (lines.empty()) return 0;
  LittleFS.mkdir(kLogDir);
  std::size_t written = 0;
  std::size_t current = fileSize(kLogPath);
  File f;
  auto open_append = [&]() {
    f = LittleFS.open(kLogPath, "a");
    return static_cast<bool>(f);
  };
  if (!open_append()) return 0;
  for (const auto& line : lines) {
    std::size_t incoming = line.size() + 1;
    if (shouldRotate(current, incoming, cap)) {
      f.close();
      // Discarded generation -> mail pending (append if a
      // previous pending mail has not gone out yet, so nothing
      // is lost while mail is down).
      if (LittleFS.exists(kLogPrevPath)) {
        if (!LittleFS.exists(kLogMailPendingPath)) {
          LittleFS.rename(kLogPrevPath, kLogMailPendingPath);
        } else {
          File src = LittleFS.open(kLogPrevPath, "r");
          File dst = LittleFS.open(kLogMailPendingPath, "a");
          if (src && dst) {
            uint8_t buf[512];
            while (src.available()) {
              std::size_t n = src.read(buf, sizeof(buf));
              if (n == 0) break;
              dst.write(buf, n);
            }
          }
          if (src) src.close();
          if (dst) dst.close();
          LittleFS.remove(kLogPrevPath);
        }
      }
      LittleFS.rename(kLogPath, kLogPrevPath);
      current = 0;
      if (!open_append()) return written;
    }
    std::size_t n = f.write(
        reinterpret_cast<const uint8_t*>(line.data()), line.size());
    n += f.write(reinterpret_cast<const uint8_t*>("\n"), 1);
    if (n != incoming) {
      f.close();
      return written;
    }
    current += incoming;
    ++written;
  }
  f.close();
  return written;
}

// Both generations, oldest first, bounded read (caps are at most
// 128 KiB each; read at most that much per file).
inline std::string readAll(std::size_t cap) {
  std::string out;
  for (const char* path : {kLogPrevPath, kLogPath}) {
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    std::size_t budget = cap + kMaxLineBytes;
    // If the cap was lowered below the file size, keep the newest
    // bytes (tail), not the oldest.
    if (f.size() > budget) f.seek(f.size() - budget);
    while (f.available() && budget > 0) {
      int c = f.read();
      if (c < 0) break;
      out += static_cast<char>(c);
      --budget;
    }
    f.close();
  }
  return out;
}

inline std::string readMailPending(std::size_t max_bytes) {
  std::string out;
  File f = LittleFS.open(kLogMailPendingPath, "r");
  if (!f) return out;
  while (f.available() && out.size() < max_bytes) {
    int c = f.read();
    if (c < 0) break;
    out += static_cast<char>(c);
  }
  f.close();
  return out;
}

// Make sure an export snapshot exists: rename the parked
// discarded generation(s) into place when there is no snapshot
// yet.  Returns true when a snapshot file exists afterwards
// (it may be empty; the caller deletes empty snapshots).
// Housekeep only, like every flash write here.
inline constexpr const char* kLogExportTmpPath =
    "/log/export_pending.tmp";

inline bool beginExportSnapshot() {
  if (LittleFS.exists(kLogExportPendingPath)) return true;
  // A leftover temp file is the unsent remainder of an earlier
  // snapshot whose trim rename failed; it is older than
  // anything in mail_pending.log, so it goes first.
  if (LittleFS.exists(kLogExportTmpPath))
    return LittleFS.rename(kLogExportTmpPath,
                           kLogExportPendingPath);
  if (!LittleFS.exists(kLogMailPendingPath)) return false;
  return LittleFS.rename(kLogMailPendingPath,
                         kLogExportPendingPath);
}

// First max_bytes of the export snapshot (the caller line-aligns
// with log_http::chunkBytes and trims exactly the bytes sent).
inline std::string readExportPending(std::size_t max_bytes) {
  std::string out;
  File f = LittleFS.open(kLogExportPendingPath, "r");
  if (!f) return out;
  out.reserve(max_bytes);
  uint8_t buf[512];
  while (out.size() < max_bytes) {
    std::size_t want = max_bytes - out.size();
    if (want > sizeof(buf)) want = sizeof(buf);
    std::size_t n = f.read(buf, want);
    if (n == 0) break;
    out.append(reinterpret_cast<const char*>(buf), n);
  }
  f.close();
  return out;
}

// Drop the first `bytes` of the export snapshot after a
// successful send of exactly those bytes; the remainder (a
// backlog larger than one chunk) stays for the next round.
// Streaming copy through a temp file, so a large backlog never
// needs a large RAM buffer.  Returns false when the snapshot
// could not be updated; the caller then keeps it whole and the
// chunk is exported again (the PC receiver deduplicates by
// content, mail would duplicate -- never lose).
inline bool trimExportPending(std::size_t bytes) {
  std::size_t size = fileSize(kLogExportPendingPath);
  if (bytes >= size) {
    return LittleFS.remove(kLogExportPendingPath) ||
           !LittleFS.exists(kLogExportPendingPath);
  }
  File src = LittleFS.open(kLogExportPendingPath, "r");
  if (!src) return false;
  if (!src.seek(bytes)) {
    src.close();
    return false;
  }
  const char* tmp_path = kLogExportTmpPath;
  File dst = LittleFS.open(tmp_path, "w");
  if (!dst) {
    src.close();
    return false;
  }
  uint8_t buf[512];
  bool ok = true;
  while (src.available()) {
    std::size_t n = src.read(buf, sizeof(buf));
    if (n == 0) break;
    if (dst.write(buf, n) != n) {
      ok = false;
      break;
    }
  }
  src.close();
  dst.close();
  if (!ok) {
    LittleFS.remove(tmp_path);
    return false;
  }
  LittleFS.remove(kLogExportPendingPath);
  if (!LittleFS.rename(tmp_path, kLogExportPendingPath)) {
    // Rename failed after the original was removed: keep the
    // remainder under the temp name rather than lose it; the
    // next beginExportSnapshot call promotes it back.  (The
    // caller logs the failure either way.)
    return false;
  }
  return true;
}

// Park both generations (oldest first) into mail_pending.log
// for the timely export above, then remove them so the next
// lines start a fresh current generation.  A generation is
// removed only after its bytes are copied whole; on any
// failure it stays in place and the parked prefix is left
// pending (the receiver deduplicates by content, so a later
// re-park of the same lines does not double-store them).
// Returns bytes parked, 0 when nothing was parked.
// Housekeep only, like every flash write here.
inline std::size_t parkGenerationsForExport() {
  std::size_t parked = 0;
  for (const char* path : {kLogPrevPath, kLogPath}) {
    std::size_t size = fileSize(path);
    if (size == 0) {
      LittleFS.remove(path);
      continue;
    }
    File src = LittleFS.open(path, "r");
    File dst = LittleFS.open(kLogMailPendingPath, "a");
    if (!src || !dst) {
      if (src) src.close();
      if (dst) dst.close();
      return parked;
    }
    std::size_t copied = 0;
    uint8_t buf[512];
    while (src.available()) {
      std::size_t n = src.read(buf, sizeof(buf));
      if (n == 0) break;
      if (dst.write(buf, n) != n) break;
      copied += n;
    }
    src.close();
    dst.close();
    if (copied != size) return parked;  // keep the source
    LittleFS.remove(path);
    parked += copied;
  }
  return parked;
}

inline bool clearLogs() {
  bool a = LittleFS.remove(kLogPath);
  bool b = LittleFS.remove(kLogPrevPath);
  return a || b;
}

}  // namespace log_store
}  // namespace jpeq_lite
#endif  // ARDUINO
