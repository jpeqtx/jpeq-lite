// smtp_mail.hpp -- anomaly notification e-mail for JPEQ Lite.
//
// Python parity (v3.3, _send_alert_mail_sync): outage mail after 3
// consecutive complete R8 failures, one recovery mail; SMTP over
// implicit TLS on port 465, otherwise plain connect + EHLO +
// STARTTLS + EHLO (never fall back to plaintext when credentials
// are configured), AUTH LOGIN when a user is set, 20 s timeout.
// Settings come from send_config.h (ALERT_SMTP_* / ALERT_MAIL_TO,
// same names as Python config); nothing is hardcoded and
// credentials are never logged.
//
// Message building and the SMTP dialogue state machine are pure
// C++17 and host-tested (firmware/smtp_test.cpp).  The socket part
// is compiled only under ARDUINO and verifies TLS against the
// core's built-in Mozilla CA bundle (the SMTP host is operator
// configuration, so no root can be pinned in advance).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace jpeq_smtp {

struct SmtpConfig {
  const char* host = "";
  uint16_t port = 587;
  const char* user = "";
  const char* password = "";
  const char* from = "";  // empty: use user (Python form)
  const char* to = "";
  const char* helo_name = "jpeqlite.local";
};

inline bool configured(const SmtpConfig& cfg) {
  return cfg.host != nullptr && cfg.host[0] != '\0' &&
         cfg.to != nullptr && cfg.to[0] != '\0';
}

inline std::string base64Encode(const uint8_t* data, size_t len) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const size_t remain = len - i;
    uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    if (remain > 1) v |= static_cast<uint32_t>(data[i + 1]) << 8;
    if (remain > 2) v |= data[i + 2];
    out.push_back(kAlphabet[(v >> 18) & 63]);
    out.push_back(kAlphabet[(v >> 12) & 63]);
    out.push_back(remain > 1 ? kAlphabet[(v >> 6) & 63] : '=');
    out.push_back(remain > 2 ? kAlphabet[v & 63] : '=');
  }
  return out;
}

inline std::string base64Encode(const std::string& s) {
  return base64Encode(reinterpret_cast<const uint8_t*>(s.data()),
                      s.size());
}

// RFC 2047 encoded-word for a UTF-8 subject (Python MIMEText form).
inline std::string encodeSubject(const std::string& subject) {
  bool ascii = true;
  for (unsigned char c : subject)
    if (c < 0x20 || c > 0x7e) ascii = false;
  if (ascii) return subject;
  return "=?utf-8?b?" + base64Encode(subject) + "?=";
}

inline std::string messageHeaders(const SmtpConfig& cfg,
                                  const std::string& subject,
                                  const std::string& date_rfc5322) {
  const char* from =
      (cfg.from != nullptr && cfg.from[0] != '\0') ? cfg.from : cfg.user;
  std::string msg;
  msg += "From: ";
  msg += from != nullptr ? from : "";
  msg += "\r\nTo: ";
  msg += cfg.to != nullptr ? cfg.to : "";
  msg += "\r\nSubject: ";
  msg += encodeSubject(subject);
  msg += "\r\n";
  if (!date_rfc5322.empty()) {
    msg += "Date: ";
    msg += date_rfc5322;
    msg += "\r\n";
  }
  msg += "MIME-Version: 1.0\r\n";
  return msg;
}

inline void appendBase64Wrapped(std::string& msg,
                                const std::string& data) {
  const std::string encoded = base64Encode(data);
  for (size_t i = 0; i < encoded.size(); i += 76) {
    msg += encoded.substr(i, 76);
    msg += "\r\n";
  }
}

// Full message with CRLF line endings, base64 body (76-char lines),
// dot-stuffing left to the dialogue (DATA phase).  date_rfc5322 may
// be empty (header omitted; servers stamp receipt time).
inline std::string buildMessage(const SmtpConfig& cfg,
                                const std::string& subject,
                                const std::string& body,
                                const std::string& date_rfc5322) {
  std::string msg = messageHeaders(cfg, subject, date_rfc5322);
  msg += "Content-Type: text/plain; charset=\"utf-8\"\r\n"
         "Content-Transfer-Encoding: base64\r\n\r\n";
  appendBase64Wrapped(msg, body);
  return msg;
}

// Attachment filename safe for a quoted MIME parameter: only
// [A-Za-z0-9._-] survive, everything else (quotes, CR/LF, path
// separators, non-ASCII) becomes '_'.  Empty result falls back to
// a plain name so the disposition header is never malformed.
inline std::string sanitizeAttachmentFilename(
    const std::string& filename) {
  std::string out;
  for (unsigned char c : filename) {
    const bool ok = (c >= 'A' && c <= 'Z') ||
                    (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' ||
                    c == '_' || c == '-';
    out.push_back(ok ? static_cast<char>(c) : '_');
  }
  // No leading dots (hidden-file / ".." forms).
  std::size_t first = out.find_first_not_of('.');
  if (first == std::string::npos) return "attachment.log";
  if (first > 0) out.erase(0, first);
  return out;
}

// Multipart/mixed message: short text body plus one text
// attachment (base64).  Used for log rotation mail so the log
// arrives as a file, not as mail body text (2026-12-17).
// The boundary contains '_' and '=', which never occur in the
// base64 payloads, so it cannot collide with part content.
inline std::string buildMessageWithAttachment(
    const SmtpConfig& cfg, const std::string& subject,
    const std::string& body, const std::string& date_rfc5322,
    const std::string& filename, const std::string& attachment) {
  static const char* kBoundary = "=_JPEQ_Lite_boundary_20261217";
  const std::string name = sanitizeAttachmentFilename(filename);
  std::string msg = messageHeaders(cfg, subject, date_rfc5322);
  msg += "Content-Type: multipart/mixed; boundary=\"";
  msg += kBoundary;
  msg += "\"\r\n\r\n";
  msg += "--";
  msg += kBoundary;
  msg += "\r\n"
         "Content-Type: text/plain; charset=\"utf-8\"\r\n"
         "Content-Transfer-Encoding: base64\r\n\r\n";
  appendBase64Wrapped(msg, body);
  msg += "--";
  msg += kBoundary;
  msg += "\r\n"
         "Content-Type: text/plain; charset=\"utf-8\"; name=\"";
  msg += name;
  msg += "\"\r\n"
         "Content-Transfer-Encoding: base64\r\n"
         "Content-Disposition: attachment; filename=\"";
  msg += name;
  msg += "\"\r\n\r\n";
  appendBase64Wrapped(msg, attachment);
  msg += "--";
  msg += kBoundary;
  msg += "--\r\n";
  return msg;
}

// Dot-stuff a DATA payload and append the terminator.
inline std::string dotStuff(const std::string& message) {
  std::string out;
  out.reserve(message.size() + 8);
  bool line_start = true;
  for (char c : message) {
    if (line_start && c == '.') out.push_back('.');
    out.push_back(c);
    line_start = (c == '\n');
  }
  if (out.size() < 2 || out.compare(out.size() - 2, 2, "\r\n") != 0)
    out += "\r\n";
  out += ".\r\n";
  return out;
}

// SMTP dialogue: feed one server reply line at a time (without
// CRLF); multi-line replies (250-...) are consumed until the final
// line.  nextCommand() returns the line to send (with CRLF), or ""
// when waiting for a reply / finished.  The caller performs the
// STARTTLS upgrade when wantsStartTls() becomes true, then calls
// startTlsDone(ok).
class SmtpDialogue {
 public:
  enum class State {
    kGreeting,
    kEhlo,
    kStartTls,
    kEhloAfterTls,
    kAuthUser,
    kAuthPass,
    kMailFrom,
    kRcptTo,
    kData,
    kDataBody,
    kQuit,
    kDone,
    kFailed,
  };

  SmtpDialogue(const SmtpConfig& cfg, std::string message)
      : cfg_(cfg), message_(std::move(message)) {
    implicit_tls_ = cfg.port == 465;
    state_ = State::kGreeting;
  }

  bool implicitTls() const { return implicit_tls_; }
  bool wantsStartTls() const { return state_ == State::kStartTls; }
  bool done() const { return state_ == State::kDone; }
  bool failed() const { return state_ == State::kFailed; }
  int lastCode() const { return last_code_; }

  void startTlsDone(bool ok) {
    if (state_ != State::kStartTls) return;
    if (!ok) {
      // Python: with credentials, never fall back to plaintext.
      if (hasUser()) {
        state_ = State::kFailed;
        return;
      }
      tls_active_ = false;
    } else {
      tls_active_ = true;
    }
    state_ = State::kEhloAfterTls;
    pending_ = ehloCommand();
  }

  // Returns command to send now ("" = wait for reply / finished).
  std::string nextCommand() {
    std::string cmd = pending_;
    pending_.clear();
    return cmd;
  }

  // Feed one reply line.  Returns false on protocol failure.
  bool feedReply(const std::string& line) {
    if (line.size() < 3) return fail();
    int code = 0;
    for (int i = 0; i < 3; ++i) {
      if (line[i] < '0' || line[i] > '9') return fail();
      code = code * 10 + (line[i] - '0');
    }
    last_code_ = code;
    const bool multiline = line.size() > 3 && line[3] == '-';
    if (multiline) return true;  // wait for final line
    switch (state_) {
      case State::kGreeting:
        if (code != 220) return fail();
        state_ = State::kEhlo;
        pending_ = ehloCommand();
        return true;
      case State::kEhlo:
        if (code != 250) return fail();
        if (!implicit_tls_ && !tls_active_) {
          state_ = State::kStartTls;
          pending_ = "STARTTLS\r\n";
          return true;
        }
        return afterEhlo();
      case State::kStartTls:
        // 220 = ready to upgrade; anything else is a refusal.
        if (code == 220) return true;  // caller upgrades, then
                                       // startTlsDone()
        if (hasUser()) return fail();  // no plaintext fallback
        state_ = State::kEhloAfterTls;
        pending_ = ehloCommand();
        return true;
      case State::kEhloAfterTls:
        if (code != 250) return fail();
        return afterEhlo();
      case State::kAuthUser:
        if (code != 334) return fail();
        state_ = State::kAuthPass;
        pending_ = base64Encode(cfg_.user != nullptr ? cfg_.user : "") +
                   "\r\n";
        return true;
      case State::kAuthPass:
        if (code != 334) return fail();
        state_ = State::kMailFrom;
        pending_ = base64Encode(
                       cfg_.password != nullptr ? cfg_.password : "") +
                   "\r\n";
        return true;
      case State::kMailFrom:
        // Reply to AUTH PASS (235) or, without auth, we enter this
        // state only after sending MAIL FROM.  Distinguish by flag.
        if (awaiting_auth_result_) {
          if (code != 235) return fail();
          awaiting_auth_result_ = false;
          pending_ = mailFromCommand();
          return true;
        }
        if (code != 250) return fail();
        state_ = State::kRcptTo;
        pending_ = std::string("RCPT TO:<") +
                   (cfg_.to != nullptr ? cfg_.to : "") + ">\r\n";
        return true;
      case State::kRcptTo:
        if (code != 250 && code != 251) return fail();
        state_ = State::kData;
        pending_ = "DATA\r\n";
        return true;
      case State::kData:
        if (code != 354) return fail();
        state_ = State::kDataBody;
        pending_ = dotStuff(message_);
        return true;
      case State::kDataBody:
        if (code != 250) return fail();
        state_ = State::kQuit;
        pending_ = "QUIT\r\n";
        return true;
      case State::kQuit:
        state_ = State::kDone;
        return true;
      case State::kDone:
      case State::kFailed:
        return state_ == State::kDone;
    }
    return fail();
  }

 private:
  bool hasUser() const {
    return cfg_.user != nullptr && cfg_.user[0] != '\0';
  }
  bool fail() {
    state_ = State::kFailed;
    pending_.clear();
    return false;
  }
  std::string ehloCommand() const {
    return std::string("EHLO ") +
           (cfg_.helo_name != nullptr ? cfg_.helo_name : "JPEQLITE") +
           "\r\n";
  }
  std::string mailFromCommand() const {
    const char* from =
        (cfg_.from != nullptr && cfg_.from[0] != '\0') ? cfg_.from
                                                       : cfg_.user;
    return std::string("MAIL FROM:<") + (from != nullptr ? from : "") +
           ">\r\n";
  }
  bool afterEhlo() {
    if (hasUser()) {
      state_ = State::kAuthUser;
      awaiting_auth_result_ = true;
      pending_ = "AUTH LOGIN\r\n";
    } else {
      state_ = State::kMailFrom;
      pending_ = mailFromCommand();
    }
    return true;
  }

  SmtpConfig cfg_;
  std::string message_;
  std::string pending_;
  State state_ = State::kGreeting;
  bool implicit_tls_ = false;
  bool tls_active_ = false;
  bool awaiting_auth_result_ = false;
  int last_code_ = 0;
};

#if defined(ARDUINO)
}  // namespace jpeq_smtp

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_timer.h>

namespace jpeq_smtp {

// Blocking send, 20 s overall (Python timeout=20).  Run in a
// low-priority task, never in the EEW/fetch path.  Returns true on
// server acceptance (250 after DATA).  Logs carry no credentials.
// Failure stage for the last send (connect/timeout/write/
// dialogue/starttls), with the SMTP reply code.  Failures on
// device left only "[mail] FAILED" in the persistent log
// (2026-12-14), so the stage is reported to the caller for
// persistent logging; no credentials are included.
inline const char*& lastMailStage() {
  static const char* stage = "none";
  return stage;
}
inline int& lastMailCode() {
  static int code = 0;
  return code;
}

inline bool sendBuiltMessage(const SmtpConfig& cfg,
                             const std::string& subject,
                             std::string message) {
  lastMailStage() = "connect";
  lastMailCode() = 0;
  if (!configured(cfg)) return false;
  SmtpDialogue dialogue(cfg, std::move(message));
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  client.setHandshakeTimeout(20);
  if (!dialogue.implicitTls()) client.setPlainStart();
  const int64_t deadline_us = esp_timer_get_time() + 20LL * 1000 * 1000;
  {
    IPAddress ip;
    const int dns = WiFi.hostByName(cfg.host, ip);
    Serial.printf("[mail] dns=%d ip=%s type=%d\n", dns,
                  ip.toString().c_str(), (int)ip.type());
  }
  if (!client.connect(cfg.host, cfg.port, 20000)) {
    Serial.printf("[mail] connect failed host=%s port=%u heap=%u "
                  "max=%u\n",
                  cfg.host, cfg.port, (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());
    return false;
  }
  lastMailStage() = "dialogue";
  std::string line;
  bool upgraded = dialogue.implicitTls();
  while (!dialogue.done() && !dialogue.failed()) {
    if (esp_timer_get_time() >= deadline_us) {
      lastMailStage() = "timeout";
      lastMailCode() = dialogue.lastCode();
      Serial.println("[mail] timeout");
      client.stop();
      return false;
    }
    std::string cmd = dialogue.nextCommand();
    if (!cmd.empty()) {
      if (client.write(reinterpret_cast<const uint8_t*>(cmd.data()),
                       cmd.size()) != cmd.size()) {
        lastMailStage() = "write";
        lastMailCode() = dialogue.lastCode();
        Serial.println("[mail] write failed");
        client.stop();
        return false;
      }
      continue;
    }
    if (dialogue.wantsStartTls() && !upgraded) {
      // STARTTLS command was sent; wait for its 220 reply first
      // (handled below), upgrade only once the dialogue is still
      // in kStartTls after consuming the reply.  The flag flips
      // when the reply arrives: see line handling.
    }
    const int avail = client.available();
    if (avail > 0) {
      // Buffered read: byte-at-a-time plain-mode reads failed
      // mid-greeting on device (read -1 after "220 ", core
      // 4.0.0 plain start), and a transient -1 must not abort
      // the dialogue before the deadline.
      uint8_t rbuf[256];
      int want = avail < (int)sizeof(rbuf) ? avail : (int)sizeof(rbuf);
      const int got = client.read(rbuf, want);
      if (got <= 0) {
        delay(5);
        continue;
      }
      bool stop = false;
      for (int i = 0; i < got && !stop; ++i) {
        const int c = rbuf[i];
      if (c == '\n') {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const bool was_starttls = dialogue.wantsStartTls();
        // Reply codes only (never the line: AUTH challenges and
        // addresses stay out of the log).
        Serial.printf("[mail] reply code=%.3s\n", line.c_str());
        if (!dialogue.feedReply(line)) {
          lastMailStage() = "dialogue-reject";
          stop = true;
        }
        line.clear();
        if (was_starttls && dialogue.wantsStartTls() && !upgraded) {
          // Server said 220: upgrade now.
          const bool ok = client.startTLS() == 1;
          if (!ok) lastMailStage() = "starttls";
          upgraded = true;
          dialogue.startTlsDone(ok);
          if (!ok && dialogue.failed()) break;
        }
      } else if (c != '\r') {
        line.push_back(static_cast<char>(c));
        if (line.size() > 1024) {
          lastMailStage() = "line-too-long";
          stop = true;
        }
      }
      }
      if (stop) break;
    } else if (!client.connected()) {
      if (lastMailStage()[0] == 'd') lastMailStage() = "closed";
      Serial.printf("[mail] socket closed avail=%d heap=%u max=%u\n",
                    avail, (unsigned)ESP.getFreeHeap(),
                    (unsigned)ESP.getMaxAllocHeap());
      break;
    } else {
      delay(5);
    }
  }
  const bool ok = dialogue.done();
  if (ok) lastMailStage() = "sent";
  lastMailCode() = dialogue.lastCode();
  Serial.printf("[mail] %s code=%d subject_bytes=%lu\n",
                ok ? "sent" : "failed", dialogue.lastCode(),
                (unsigned long)subject.size());
  client.stop();
  return ok;
}

inline bool sendAlertMail(const SmtpConfig& cfg,
                          const std::string& subject,
                          const std::string& body,
                          const std::string& date_rfc5322) {
  return sendBuiltMessage(
      cfg, subject, buildMessage(cfg, subject, body, date_rfc5322));
}

// Same dialogue, log (or other text) as a MIME attachment file.
inline bool sendAlertMailWithAttachment(
    const SmtpConfig& cfg, const std::string& subject,
    const std::string& body, const std::string& date_rfc5322,
    const std::string& filename, const std::string& attachment) {
  return sendBuiltMessage(cfg, subject,
                          buildMessageWithAttachment(
                              cfg, subject, body, date_rfc5322,
                              filename, attachment));
}

}  // namespace jpeq_smtp
#else
}  // namespace jpeq_smtp
#endif  // ARDUINO
