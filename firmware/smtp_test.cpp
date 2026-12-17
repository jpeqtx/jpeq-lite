// smtp_test.cpp -- host tests for src/fetch/smtp_mail.hpp pure parts.
// Run: ./run_smtp_test.sh
#include <cstdio>
#include <string>
#include <vector>

#include "JPEQLITE/src/fetch/smtp_mail.hpp"

static int g_checks = 0, g_failures = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    ++g_checks;                                                         \
    if (!(cond)) {                                                      \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

using namespace jpeq_smtp;

static SmtpConfig testCfg(uint16_t port, bool auth) {
  SmtpConfig cfg;
  cfg.host = "smtp.example.jp";
  cfg.port = port;
  cfg.user = auth ? "user@example.jp" : "";
  cfg.password = auth ? "secret" : "";
  cfg.from = "";
  cfg.to = "alert@example.jp";
  return cfg;
}

// Drive a dialogue with scripted replies; returns sent commands.
static std::vector<std::string> drive(SmtpDialogue& d,
                                      const std::vector<std::string>& replies,
                                      bool tls_ok = true) {
  std::vector<std::string> sent;
  size_t i = 0;
  for (int guard = 0; guard < 100 && !d.done() && !d.failed(); ++guard) {
    std::string cmd = d.nextCommand();
    if (!cmd.empty()) {
      sent.push_back(cmd);
      continue;
    }
    if (i >= replies.size()) break;
    const bool was_starttls = d.wantsStartTls();
    if (!d.feedReply(replies[i++])) break;
    if (was_starttls && d.wantsStartTls()) d.startTlsDone(tls_ok);
  }
  return sent;
}

int main() {
  // base64 vectors (RFC 4648).
  CHECK(base64Encode("") == "");
  CHECK(base64Encode("f") == "Zg==");
  CHECK(base64Encode("fo") == "Zm8=");
  CHECK(base64Encode("foo") == "Zm9v");
  CHECK(base64Encode("foobar") == "Zm9vYmFy");

  // Message building: Japanese subject encoded-word, base64 body,
  // From falls back to user.
  {
    auto cfg = testCfg(587, true);
    std::string msg = buildMessage(cfg, "[JPEQ] R8取得障害の発生",
                                   "本文です。\n2行目", "");
    CHECK(msg.find("From: user@example.jp\r\n") == 0);
    CHECK(msg.find("To: alert@example.jp\r\n") != std::string::npos);
    CHECK(msg.find("Subject: =?utf-8?b?") != std::string::npos);
    CHECK(msg.find("Content-Transfer-Encoding: base64") !=
          std::string::npos);
    // Body is base64 of the UTF-8 text, not raw Japanese.
    CHECK(msg.find("本文") == std::string::npos);
    std::string ascii = buildMessage(cfg, "hello", "body", "");
    CHECK(ascii.find("Subject: hello\r\n") != std::string::npos);
  }

  // Attachment message: multipart/mixed, short body part, log
  // file part with disposition; log text only base64-encoded.
  {
    auto cfg = testCfg(587, true);
    std::string log = "2026-12-17 10:00:01 [INFO] weather: [wx] a\n"
                      ".dot-start line\n";
    std::string msg = buildMessageWithAttachment(
        cfg, "[JPEQ Lite] ログ (1/1)", "添付いたします。\n", "",
        "jpeqlite-log-20261217-180453.log", log);
    CHECK(msg.find("Content-Type: multipart/mixed; boundary=\"") !=
          std::string::npos);
    CHECK(msg.find("Content-Disposition: attachment; "
                   "filename=\"jpeqlite-log-20261217-180453.log\"") !=
          std::string::npos);
    CHECK(msg.find("name=\"jpeqlite-log-20261217-180453.log\"") !=
          std::string::npos);
    // Raw log / body Japanese never appear unencoded.
    CHECK(msg.find("[wx] a") == std::string::npos);
    CHECK(msg.find("添付") == std::string::npos);
    // Attachment payload is the base64 of the log text.
    CHECK(msg.find(base64Encode(log).substr(0, 40)) !=
          std::string::npos);
    // Closing boundary present, dot-stuffing still applies.
    CHECK(msg.find("--=_JPEQ_Lite_boundary_20261217--\r\n") !=
          std::string::npos);
    std::string stuffed = dotStuff(msg);
    CHECK(stuffed.compare(stuffed.size() - 5, 5, "\r\n.\r\n") == 0);
    // Two parts: body disposition absent, exactly one attachment.
    CHECK(msg.find("Content-Disposition") ==
          msg.rfind("Content-Disposition"));
    // Filename sanitization: quotes/CRLF/path/non-ASCII removed.
    CHECK(sanitizeAttachmentFilename("../evil\"\r\n.log") ==
          "_evil___.log");
    CHECK(sanitizeAttachmentFilename("...") == "attachment.log");
    CHECK(sanitizeAttachmentFilename("") == "attachment.log");
    CHECK(sanitizeAttachmentFilename("a b.log") == "a_b.log");
  }

  // Dot-stuffing.
  CHECK(dotStuff("a\r\n.b\r\n") == "a\r\n..b\r\n.\r\n");
  CHECK(dotStuff("a") == "a\r\n.\r\n");

  // Full STARTTLS + AUTH dialogue (Python port != 465 form).
  {
    auto cfg = testCfg(587, true);
    SmtpDialogue d(cfg, buildMessage(cfg, "s", "b", ""));
    CHECK(!d.implicitTls());
    auto sent = drive(d, {"220 smtp.example.jp ESMTP",
                          "250-smtp.example.jp",
                          "250 STARTTLS",
                          "220 Ready to start TLS",
                          "250 smtp.example.jp",
                          "334 VXNlcm5hbWU6",
                          "334 UGFzc3dvcmQ6",
                          "235 Authentication successful",
                          "250 OK",
                          "250 OK",
                          "354 End data with <CR><LF>.<CR><LF>",
                          "250 Queued",
                          "221 Bye"});
    CHECK(d.done());
    CHECK(sent.size() == 11);
    CHECK(sent[0] == "EHLO jpeqlite.local\r\n");
    CHECK(sent[1] == "STARTTLS\r\n");
    CHECK(sent[2] == "EHLO jpeqlite.local\r\n");
    CHECK(sent[3] == "AUTH LOGIN\r\n");
    CHECK(sent[4] == base64Encode("user@example.jp") + "\r\n");
    CHECK(sent[5] == base64Encode("secret") + "\r\n");
    CHECK(sent[6] == "MAIL FROM:<user@example.jp>\r\n");
    CHECK(sent[7] == "RCPT TO:<alert@example.jp>\r\n");
    CHECK(sent[8] == "DATA\r\n");
    CHECK(sent[9].find("Subject: s\r\n") != std::string::npos);
    CHECK(sent[9].compare(sent[9].size() - 5, 5, "\r\n.\r\n") == 0);
    CHECK(sent[10] == "QUIT\r\n");
  }

  // Implicit TLS (465), no auth: no STARTTLS, straight to MAIL FROM.
  {
    auto cfg = testCfg(465, false);
    cfg.from = "jpeq@example.jp";
    SmtpDialogue d(cfg, buildMessage(cfg, "s", "b", ""));
    CHECK(d.implicitTls());
    auto sent = drive(d, {"220 hi", "250 hi", "250 OK", "250 OK",
                          "354 go", "250 queued", "221 bye"});
    CHECK(d.done());
    CHECK(sent[1] == "MAIL FROM:<jpeq@example.jp>\r\n");
  }

  // STARTTLS refused with credentials: fail, never plaintext auth.
  {
    auto cfg = testCfg(587, true);
    SmtpDialogue d(cfg, buildMessage(cfg, "s", "b", ""));
    auto sent = drive(d, {"220 hi", "250 hi", "454 TLS not available"});
    CHECK(d.failed());
    for (auto& c : sent) CHECK(c.find("AUTH") == std::string::npos);
  }

  // STARTTLS upgrade failure with credentials: fail.
  {
    auto cfg = testCfg(587, true);
    SmtpDialogue d(cfg, buildMessage(cfg, "s", "b", ""));
    drive(d, {"220 hi", "250 hi", "220 go"}, /*tls_ok=*/false);
    CHECK(d.failed());
  }

  // Auth rejection fails.
  {
    auto cfg = testCfg(465, true);
    SmtpDialogue d(cfg, buildMessage(cfg, "s", "b", ""));
    drive(d, {"220 hi", "250 hi", "334 u", "334 p", "535 bad"});
    CHECK(d.failed());
    CHECK(d.lastCode() == 535);
  }

  // Unconfigured detection (host or to empty).
  {
    SmtpConfig cfg;
    CHECK(!configured(cfg));
    cfg.host = "smtp.example.jp";
    CHECK(!configured(cfg));
    cfg.to = "a@example.jp";
    CHECK(configured(cfg));
  }

  std::printf("smtp_test: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures ? 1 : 0;
}
