#pragma once
// discord_payload.hpp -- Discord webhook payload + HTTP request shape
// (portable).  Mirrors Python JPEQ (_discord_worker in
// jpeq_tx_yakitama_40.py):
//   POST <webhook url>  json={"content": <chunk>}
//   split at 1950 characters (preferring a newline break), urgent
//   messages get 2 attempts, 1 s between chunks/attempts, success is
//   HTTP 200 or 204, request timeout 10 s.
// requests.post(json=...) sends Content-Type: application/json with a
// compact JSON body; the body built here is byte-identical for the
// texts JPEQ sends (ASCII after the final guard, plus any UTF-8 the
// guard let through, which json.dumps would \u-escape by default --
// see json_escape note).
//
// The webhook URL is configuration filled in by YNGMT on the
// device/PC side only.  Nothing here contains a real webhook.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace jpeq_send {

// JSON string escaping.  Python json.dumps (ensure_ascii=True, the
// requests default) escapes non-ASCII as \uXXXX.  Discord accepts
// both raw UTF-8 and \u escapes and renders them identically, so
// this keeps UTF-8 bytes as-is (shorter, and the final guard means
// JPEQ texts are ASCII in practice).  Control characters, quote and
// backslash are escaped exactly as JSON requires.
inline std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

inline std::string discord_body(const std::string& chunk) {
  return "{\"content\": \"" + json_escape(chunk) + "\"}";
}

// Count UTF-8 code points (Python len() on str).  Invalid bytes count
// as one each so the split never stalls.
inline size_t utf8_length(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

// Byte offset just past the first `count` code points.
inline size_t utf8_offset(const std::string& s, size_t count) {
  size_t seen = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
      if (seen == count) return i;
      ++seen;
    }
  }
  return s.size();
}

// Python _discord_worker split: while longer than 1950 chars, cut at
// the last newline within the first 1950 (or hard at 1950), then
// lstrip the remainder.  JPEQ chunks are <=200 bytes, so in practice
// this returns the input unchanged; it exists so the behaviour is
// identical if a longer text ever reaches the Discord queue.
inline std::vector<std::string> discord_split(const std::string& text,
                                              size_t max_chars = 1950) {
  std::vector<std::string> chunks;
  std::string rest = text;
  while (utf8_length(rest) > max_chars) {
    size_t byte_limit = utf8_offset(rest, max_chars);
    size_t nl = rest.rfind('\n', byte_limit - 1);
    size_t cut = (nl == std::string::npos) ? byte_limit : nl;
    chunks.push_back(rest.substr(0, cut));
    rest = rest.substr(cut);
    size_t first = rest.find_first_not_of(" \t\r\n");
    rest = (first == std::string::npos) ? "" : rest.substr(first);
  }
  if (!rest.empty()) chunks.push_back(rest);
  return chunks;
}

struct WebhookUrl {
  bool ok = false;
  bool tls = true;
  std::string host;
  uint16_t port = 443;
  std::string path = "/";
};

// Parse https://host[:port]/path (http allowed for local tests; the
// real Discord webhook is https).
inline WebhookUrl parse_webhook_url(const std::string& url) {
  WebhookUrl u;
  std::string rest;
  if (url.rfind("https://", 0) == 0) {
    u.tls = true;
    u.port = 443;
    rest = url.substr(8);
  } else if (url.rfind("http://", 0) == 0) {
    u.tls = false;
    u.port = 80;
    rest = url.substr(7);
  } else {
    return u;
  }
  size_t slash = rest.find('/');
  std::string authority =
      slash == std::string::npos ? rest : rest.substr(0, slash);
  u.path = slash == std::string::npos ? "/" : rest.substr(slash);
  size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    u.host = authority.substr(0, colon);
    int p = std::atoi(authority.substr(colon + 1).c_str());
    if (p <= 0 || p > 65535) return WebhookUrl();
    u.port = static_cast<uint16_t>(p);
  } else {
    u.host = authority;
  }
  u.ok = !u.host.empty();
  return u;
}

// HTTP/1.1 request head.  Connection: keep-alive lets one job's
// chunks share a single TLS handshake (2026-12-23 heap work:
// a fresh handshake per chunk, each also closing the held fetch
// sessions, churned the internal heap); the caller drains the
// response framing before reusing and closes at job end, so no
// Discord TLS context is held idle between jobs.  Discord
// answers 204 with no body.
inline std::string discord_http_head(const WebhookUrl& u, size_t body_len) {
  std::string h = "POST " + u.path + " HTTP/1.1\r\n";
  h += "Host: " + u.host + "\r\n";
  h += "Content-Type: application/json\r\n";
  h += "Content-Length: " + std::to_string(body_len) + "\r\n";
  h += "User-Agent: JPEQLITE/0.1\r\n";
  h += "Connection: keep-alive\r\n\r\n";
  return h;
}

// Parse the status code from an HTTP response head; -1 if absent.
inline int http_status_code(const std::string& head) {
  if (head.rfind("HTTP/", 0) != 0) return -1;
  size_t sp = head.find(' ');
  if (sp == std::string::npos) return -1;
  return std::atoi(head.c_str() + sp + 1);
}

}  // namespace jpeq_send
