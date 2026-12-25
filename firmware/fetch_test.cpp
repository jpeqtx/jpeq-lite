// fetch_test.cpp -- host tests for the pure parts of src/fetch/
// (WebSocket frame codec / assembler / handshake helpers, HTTP URL /
// redirect / response-head parsing, chunked decoder).  The Arduino
// socket code in the same headers is not compiled here; it is verified
// on the spare device (see JPEQLITE/src/fetch/README.md).
//
// Run: ./run_fetch_test.sh   (g++ -std=c++17, ASan + UBSan)
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "JPEQLITE/src/fetch/http_get.hpp"
#include "JPEQLITE/src/fetch/heap_guard.hpp"
#include "JPEQLITE/src/fetch/ws_client.hpp"

using namespace jpeq_fetch;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    ++g_checks;                                                         \
    if (!(cond)) {                                                      \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

static void testWsEncodeDecodeRoundTrip() {
  const uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};
  const size_t sizes[] = {0, 1, 125, 126, 1000, 65535, 65536, 70000};
  for (size_t n : sizes) {
    std::string payload(n, '\0');
    for (size_t i = 0; i < n; ++i) payload[i] = static_cast<char>(i * 31);
    std::string frame;
    CHECK(encodeWsFrame(kWsText,
                        reinterpret_cast<const uint8_t*>(payload.data()), n,
                        mask, frame));
    WsFrameHeader hdr;
    CHECK(parseWsFrameHeader(
              reinterpret_cast<const uint8_t*>(frame.data()), frame.size(),
              1u << 20, hdr) == WsParseResult::kOk);
    CHECK(hdr.fin && hdr.opcode == kWsText && hdr.masked);
    CHECK(hdr.payload_len == n);
    CHECK(frame.size() == hdr.header_len + n);
    // Unmask a copy and compare.
    std::string body = frame.substr(hdr.header_len);
    wsApplyMask(reinterpret_cast<uint8_t*>(&body[0]), body.size(),
                hdr.mask_key);
    CHECK(body == payload);
  }
  // Header sizes at the length boundaries (masked client frames).
  uint8_t buf[kWsMaxHeaderBytes];
  CHECK(encodeWsFrameHeader(kWsPing, true, 0, mask, buf, sizeof(buf)) == 6);
  CHECK(encodeWsFrameHeader(kWsText, true, 125, mask, buf, sizeof(buf)) == 6);
  CHECK(encodeWsFrameHeader(kWsText, true, 126, mask, buf, sizeof(buf)) == 8);
  CHECK(encodeWsFrameHeader(kWsText, true, 65536, mask, buf, sizeof(buf)) ==
        14);
  // Invalid encodes.
  CHECK(encodeWsFrameHeader(kWsPing, true, 126, mask, buf, sizeof(buf)) == 0);
  CHECK(encodeWsFrameHeader(kWsPing, false, 0, mask, buf, sizeof(buf)) == 0);
  CHECK(encodeWsFrameHeader(0x3, true, 0, mask, buf, sizeof(buf)) == 0);
  CHECK(encodeWsFrameHeader(kWsText, true, 10, mask, buf, 4) == 0);
}

static void testWsServerFrameParsing() {
  WsFrameHeader hdr;
  // Unmasked server text frame "Hi" (RFC 6455 sec. 5.7 example shape).
  const uint8_t hi[] = {0x81, 0x02, 'H', 'i'};
  CHECK(parseWsFrameHeader(hi, sizeof(hi), 65536, hdr) == WsParseResult::kOk);
  CHECK(!hdr.masked && hdr.payload_len == 2 && hdr.header_len == 2);
  // Need-more cases.
  CHECK(parseWsFrameHeader(hi, 1, 65536, hdr) == WsParseResult::kNeedMore);
  const uint8_t ext[] = {0x81, 0x7E, 0x01};  // 126 length, 1 of 2 bytes
  CHECK(parseWsFrameHeader(ext, sizeof(ext), 65536, hdr) ==
        WsParseResult::kNeedMore);
  const uint8_t masked_short[] = {0x81, 0x82, 0x01, 0x02};  // mask truncated
  CHECK(parseWsFrameHeader(masked_short, sizeof(masked_short), 65536, hdr) ==
        WsParseResult::kNeedMore);
  // RSV bit set.
  const uint8_t rsv[] = {0xC1, 0x00};
  CHECK(parseWsFrameHeader(rsv, sizeof(rsv), 65536, hdr) ==
        WsParseResult::kError);
  // Unknown opcode.
  const uint8_t bad_op[] = {0x83, 0x00};
  CHECK(parseWsFrameHeader(bad_op, sizeof(bad_op), 65536, hdr) ==
        WsParseResult::kError);
  // Fragmented control frame.
  const uint8_t frag_ping[] = {0x09, 0x00};
  CHECK(parseWsFrameHeader(frag_ping, sizeof(frag_ping), 65536, hdr) ==
        WsParseResult::kError);
  // Oversize control payload (126 via extended length).
  const uint8_t big_ping[] = {0x89, 0x7E, 0x00, 0x7E};
  CHECK(parseWsFrameHeader(big_ping, sizeof(big_ping), 65536, hdr) ==
        WsParseResult::kError);
  // Non-minimal length encodings.
  const uint8_t nonmin16[] = {0x81, 0x7E, 0x00, 0x7D};  // 125 in 16 bits
  CHECK(parseWsFrameHeader(nonmin16, sizeof(nonmin16), 65536, hdr) ==
        WsParseResult::kError);
  const uint8_t nonmin64[] = {0x81, 0x7F, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
  CHECK(parseWsFrameHeader(nonmin64, sizeof(nonmin64), 1u << 20, hdr) ==
        WsParseResult::kError);
  // 64-bit length with top bit set.
  const uint8_t top_bit[] = {0x81, 0x7F, 0x80, 0, 0, 0, 0, 0, 0, 0};
  CHECK(parseWsFrameHeader(top_bit, sizeof(top_bit), ~uint64_t{0}, hdr) ==
        WsParseResult::kError);
  // Payload above the caller's cap (the 64 KiB EEW message cap).
  const uint8_t over_cap[] = {0x81, 0x7E, 0x01, 0x00};  // 256 bytes
  CHECK(parseWsFrameHeader(over_cap, sizeof(over_cap), 255, hdr) ==
        WsParseResult::kError);
  CHECK(parseWsFrameHeader(over_cap, sizeof(over_cap), 256, hdr) ==
        WsParseResult::kOk);
  // Masked server frame parses at codec level; WsClient rejects it.
  const uint8_t masked[] = {0x81, 0x82, 0x37, 0xFA, 0x21, 0x3D, 0x7F, 0x93};
  CHECK(parseWsFrameHeader(masked, sizeof(masked), 65536, hdr) ==
        WsParseResult::kOk);
  CHECK(hdr.masked && hdr.header_len == 6);
}

static void testWsMaskOffset() {
  const uint8_t key[4] = {1, 2, 3, 4};
  uint8_t data[8] = {0};
  wsApplyMask(data, 8, key);
  CHECK(data[0] == 1 && data[1] == 2 && data[4] == 1 && data[7] == 4);
  // Streaming unmask with offset must match one-shot.
  uint8_t whole[10] = {0};
  uint8_t split[10] = {0};
  wsApplyMask(whole, 10, key);
  wsApplyMask(split, 3, key, 0);
  wsApplyMask(split + 3, 7, key, 3);
  CHECK(std::memcmp(whole, split, 10) == 0);
}

static void testWsAssembler() {
  using R = WsMessageAssembler::Result;
  WsMessageAssembler a(16);
  const uint8_t* hello = reinterpret_cast<const uint8_t*>("hello ");
  const uint8_t* world = reinterpret_cast<const uint8_t*>("world");
  CHECK(a.feed(false, kWsText, hello, 6) == R::kIncomplete);
  CHECK(a.inProgress());
  CHECK(a.feed(true, kWsContinuation, world, 5) == R::kComplete);
  CHECK(a.isText() && a.data() == "hello world");
  a.reset();
  // Single-frame binary.
  CHECK(a.feed(true, kWsBinary, world, 5) == R::kComplete);
  CHECK(!a.isText());
  a.reset();
  // Continuation without a start.
  CHECK(a.feed(true, kWsContinuation, world, 5) == R::kError);
  // New data frame while a fragmented message is open.
  CHECK(a.feed(false, kWsText, hello, 6) == R::kIncomplete);
  CHECK(a.feed(true, kWsText, world, 5) == R::kError);
  CHECK(!a.inProgress());
  // Control frames do not belong in the assembler.
  CHECK(a.feed(true, kWsPing, world, 5) == R::kError);
  // Cap: 16 bytes max; 10 + 7 overflows and drops the whole message.
  uint8_t ten[10] = {0};
  uint8_t seven[7] = {0};
  CHECK(a.feed(false, kWsText, ten, 10) == R::kIncomplete);
  CHECK(a.feed(true, kWsContinuation, seven, 7) == R::kError);
  CHECK(a.data().empty());
  // Exactly at cap is accepted.
  uint8_t sixteen[16] = {0};
  CHECK(a.feed(true, kWsText, sixteen, 16) == R::kComplete);
  CHECK(a.data().size() == 16);
}

static void testWsHandshakeHelpers() {
  // RFC 6455 sec. 1.3 example.
  CHECK(wsAcceptKey("dGhlIHNhbXBsZSBub25jZQ==") ==
        "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  const uint8_t nonce[16] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                             0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10};
  CHECK(wsBase64Encode(nonce, 16) == "AQIDBAUGBwgJCgsMDQ4PEA==");
  CHECK(wsBase64Encode(nonce, 0).empty());
  CHECK(wsBase64Encode(nonce, 1) == "AQ==");
  CHECK(wsBase64Encode(nonce, 2) == "AQI=");
}

static void testWsUrl() {
  WsUrlParts p;
  CHECK(parseWsUrl("wss://api.p2pquake.net/v2/ws", p));
  CHECK(p.tls && p.host == "api.p2pquake.net" && p.port == 443 &&
        p.path == "/v2/ws");
  CHECK(parseWsUrl("wss://ws-api.wolfx.jp/jma_eew", p));
  CHECK(p.host == "ws-api.wolfx.jp" && p.path == "/jma_eew");
  CHECK(parseWsUrl("ws://example.com:8080/x?y=1#frag", p));
  CHECK(!p.tls && p.port == 8080 && p.path == "/x?y=1");
  CHECK(parseWsUrl("wss://example.com", p) && p.path == "/");
  CHECK(!parseWsUrl("https://example.com/", p));
  CHECK(!parseWsUrl("wss:///path", p));
  CHECK(!parseWsUrl("wss://user@example.com/", p));
  CHECK(!parseWsUrl("wss://example.com:99999/", p));
  CHECK(!parseWsUrl(nullptr, p));
}

static void testHttpUrlAndRedirect() {
  HttpUrlParts p;
  CHECK(parseHttpUrl("https://www.jma.go.jp/bosai/warning/data/r8/130000.json",
                     p));
  CHECK(p.tls && p.host == "www.jma.go.jp" && p.port == 443);
  CHECK(p.path == "/bosai/warning/data/r8/130000.json");
  CHECK(parseHttpUrl("https://www.data.jma.go.jp/developer/xml/feed/extra.xml",
                     p));
  CHECK(p.host == "www.data.jma.go.jp");
  CHECK(parseHttpUrl("http://example.com", p) && !p.tls && p.port == 80 &&
        p.path == "/");
  CHECK(!parseHttpUrl("ftp://example.com/", p));
  CHECK(httpUrlToString(p) == "http://example.com/");

  HttpUrlParts base, out;
  CHECK(parseHttpUrl("https://www.data.jma.go.jp/developer/xml/feed/extra.xml",
                     base));
  CHECK(resolveHttpRedirect(base, "https://www.jma.go.jp/other", out));
  CHECK(out.host == "www.jma.go.jp" && out.path == "/other");
  CHECK(resolveHttpRedirect(base, "//cdn.example.jp/x", out));
  CHECK(out.tls && out.host == "cdn.example.jp" && out.path == "/x");
  CHECK(resolveHttpRedirect(base, "/developer/xml/feed/extra_l.xml", out));
  CHECK(out.host == base.host &&
        out.path == "/developer/xml/feed/extra_l.xml");
  CHECK(resolveHttpRedirect(base, "extra_l.xml", out));
  CHECK(out.path == "/developer/xml/feed/extra_l.xml");
  CHECK(resolveHttpRedirect(base, "?page=2", out));
  CHECK(out.path == "/developer/xml/feed/extra.xml?page=2");
  CHECK(!resolveHttpRedirect(base, "", out));
}

static void testHttpHeadParse() {
  HttpResponseHead head;
  size_t head_len = 0;
  const std::string resp =
      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
      "Transfer-Encoding: chunked\r\n\r\nBODY";
  CHECK(parseHttpResponseHead(resp.data(), resp.size(), head, head_len) ==
        HttpParseResult::kOk);
  CHECK(head.status == 200 && head.chunked && head.content_length == -1);
  CHECK(resp.substr(head_len) == "BODY");
  // Incomplete head.
  CHECK(parseHttpResponseHead(resp.data(), 20, head, head_len) ==
        HttpParseResult::kNeedMore);
  // Content-Length + Location, mixed case names.
  const std::string redir =
      "HTTP/1.1 301 Moved Permanently\r\nlocation: https://example.jp/a\r\n"
      "Content-LENGTH: 123\r\n\r\n";
  CHECK(parseHttpResponseHead(redir.data(), redir.size(), head, head_len) ==
        HttpParseResult::kOk);
  CHECK(head.status == 301 && head.location == "https://example.jp/a" &&
        head.content_length == 123 && !head.chunked);
  // Connection: close forbids keep-alive reuse; keep-alive allows it.
  const std::string close_resp =
      "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
      "Connection: close\r\n\r\nhi";
  CHECK(parseHttpResponseHead(close_resp.data(), close_resp.size(),
                              head, head_len) == HttpParseResult::kOk);
  CHECK(head.connection_close && head.content_length == 2);
  const std::string ka_resp =
      "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
      "Connection: keep-alive\r\n\r\nhi";
  CHECK(parseHttpResponseHead(ka_resp.data(), ka_resp.size(), head,
                              head_len) == HttpParseResult::kOk);
  CHECK(!head.connection_close);
  // Garbage.
  const std::string junk = "HELLO\r\n\r\n";
  CHECK(parseHttpResponseHead(junk.data(), junk.size(), head, head_len) ==
        HttpParseResult::kError);
  // Oversize head with no terminator.
  const std::string big(kHttpMaxHeadBytes + 1, 'x');
  CHECK(parseHttpResponseHead(big.data(), big.size(), head, head_len) ==
        HttpParseResult::kError);
}

static void testChunkedDecoder() {
  using R = ChunkedDecoder::Result;
  const std::string wire = "4\r\nWiki\r\n5;ext=1\r\npedia\r\n0\r\n"
                           "X-Trailer: 1\r\n\r\n";
  // One shot.
  {
    ChunkedDecoder d(1024);
    std::string out;
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(wire.data()), wire.size(),
                 out) == R::kDone);
    CHECK(out == "Wikipedia");
    CHECK(!d.truncated() && d.decodedBytes() == 9);
  }
  // Byte by byte (split everywhere, including inside CRLF).
  {
    ChunkedDecoder d(1024);
    std::string out;
    R r = R::kNeedMore;
    for (char c : wire) {
      r = d.feed(reinterpret_cast<const uint8_t*>(&c), 1, out);
      if (r != R::kNeedMore) break;
    }
    CHECK(r == R::kDone);
    CHECK(out == "Wikipedia");
  }
  // Cap: total appended across feeds is bounded, excess discarded.
  {
    ChunkedDecoder d(5);
    std::string out;
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(wire.data()), wire.size(),
                 out) == R::kDone);
    CHECK(out == "Wikip");
    CHECK(d.truncated() && d.decodedBytes() == 9);
  }
  // Streaming drain: cap still applies to the total.
  {
    ChunkedDecoder d(5);
    std::string out, collected;
    const std::string part1 = "4\r\nWiki\r\n";
    const std::string part2 = "5\r\npedia\r\n0\r\n\r\n";
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(part1.data()), part1.size(),
                 out) == R::kNeedMore);
    collected += out;
    out.clear();
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(part2.data()), part2.size(),
                 out) == R::kDone);
    collected += out;
    CHECK(collected == "Wikip");
    CHECK(d.truncated());
  }
  // Malformed size line.
  {
    ChunkedDecoder d(1024);
    std::string out;
    const std::string bad = "zz\r\nWiki\r\n";
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(bad.data()), bad.size(),
                 out) == R::kError);
  }
  // Uppercase hex and a larger chunk.
  {
    ChunkedDecoder d(1024);
    std::string out;
    std::string big = "A\r\n0123456789\r\n0\r\n\r\n";
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(big.data()), big.size(),
                 out) == R::kDone);
    CHECK(out == "0123456789");
  }
}


static void testHttpRetryPolicy() {
  using E = HttpGetError;
  // Backoff: 1 s after attempt 0, 2 s after attempt 1.
  CHECK(httpRetryBackoffMs(0) == 1000);
  CHECK(httpRetryBackoffMs(1) == 2000);
  // Transport errors retry; HTTP status never does.
  CHECK(httpShouldRetry(E::kConnect, 0, false, 0, 2));
  CHECK(httpShouldRetry(E::kTimeout, 0, false, 0, 3));
  CHECK(httpShouldRetry(E::kProtocol, 0, false, 1, 3));
  CHECK(!httpShouldRetry(E::kNone, 500, false, 0, 3));
  CHECK(!httpShouldRetry(E::kNone, 404, false, 0, 2));
  CHECK(!httpShouldRetry(E::kNone, 200, false, 0, 2));
  // Local/config failures never retry.
  CHECK(!httpShouldRetry(E::kBadUrl, 0, false, 0, 2));
  CHECK(!httpShouldRetry(E::kTlsConfig, 0, false, 0, 2));
  CHECK(!httpShouldRetry(E::kTooManyRedirects, 302, false, 0, 2));
  CHECK(!httpShouldRetry(E::kDowngradeRefused, 302, false, 0, 2));
  CHECK(!httpShouldRetry(E::kAbortedByCallback, 0, false, 0, 2));
  // Truncation (local cap) never retries, even mid-transport error.
  CHECK(!httpShouldRetry(E::kTimeout, 200, true, 0, 3));
  // Attempt caps: 2-attempt callers stop after one retry,
  // 3-attempt (R8 office) after two.
  CHECK(!httpShouldRetry(E::kConnect, 0, false, 1, 2));
  CHECK(httpShouldRetry(E::kConnect, 0, false, 1, 3));
  CHECK(!httpShouldRetry(E::kConnect, 0, false, 2, 3));

  // Simulated caller loop (same shape as http_get_string/psram):
  // count attempts and total backoff for scripted outcomes.
  auto simulate = [](const std::vector<E>& outcomes, int status,
                     int max_attempts, int& attempts,
                     uint32_t& slept_ms) {
    attempts = 0;
    slept_ms = 0;
    for (int attempt = 0;; ++attempt) {
      ++attempts;
      E e = outcomes[attempt < (int)outcomes.size()
                           ? attempt
                           : (int)outcomes.size() - 1];
      if (e == E::kNone) return true;
      if (!httpShouldRetry(e, status, false, attempt, max_attempts))
        return false;
      slept_ms += httpRetryBackoffMs(attempt);
    }
  };
  int attempts;
  uint32_t slept;
  // R8 office: three transport failures, backoff 1 s + 2 s.
  CHECK(!simulate({E::kConnect, E::kTimeout, E::kConnect}, 0, 3,
                  attempts, slept));
  CHECK(attempts == 3 && slept == 3000);
  // Two-attempt caller (feed/detail/history): one retry, 1 s.
  CHECK(!simulate({E::kConnect, E::kConnect}, 0, 2, attempts, slept));
  CHECK(attempts == 2 && slept == 1000);
  // Recovery on the retry.
  CHECK(simulate({E::kTimeout, E::kNone}, 200, 2, attempts, slept));
  CHECK(attempts == 2 && slept == 1000);
  // HTTP 500: single attempt, no sleep, even with attempts left.
  CHECK(!simulate({E::kNone}, 500, 3, attempts, slept) || attempts == 1);
  CHECK(attempts == 1 && slept == 0);
  // Immediate success: single attempt.
  CHECK(simulate({E::kNone}, 200, 2, attempts, slept));
  CHECK(attempts == 1 && slept == 0);
}

static void testFetchSessionBudget() {
  // One fetch TLS session open at a time (PSA -141 starvation
  // when a handshake ran next to another host's held session,
  // 2026-12-15/16): a TLS fetch closes every other host's open
  // session, never its own host's, and never a closed slot.
  CHECK(fetchSessionShouldClose("www.data.jma.go.jp", true,
                                "www.jma.go.jp", true));
  CHECK(fetchSessionShouldClose("www.jma.go.jp", true,
                                "www.data.jma.go.jp", true));
  CHECK(fetchSessionShouldClose("api.wolfx.jp", true,
                                "www.jma.go.jp", true));
  CHECK(!fetchSessionShouldClose("www.jma.go.jp", true,
                                 "www.jma.go.jp", true));
  CHECK(!fetchSessionShouldClose("www.data.jma.go.jp", false,
                                 "www.jma.go.jp", true));
  // A plain-http target adds no TLS context: closes nothing.
  CHECK(!fetchSessionShouldClose("www.data.jma.go.jp", true,
                                 "example.com", false));
  // Unknown slot host with an open session: close it rather
  // than handshake next to an unaccounted context.
  CHECK(fetchSessionShouldClose(nullptr, true, "www.jma.go.jp",
                                true));
  CHECK(fetchSessionShouldClose("", true, "www.jma.go.jp", true));
  // TLS heap-starvation recognition and the sweep guard.
  CHECK(isTlsOomError(-141));
  CHECK(!isTlsOomError(0));
  CHECK(!isTlsOomError(-32512));  // MBEDTLS_ERR_SSL_ALLOC_FAILED
  CHECK(!fetchSweepShouldAbort(0));
  CHECK(!fetchSweepShouldAbort(1));
  CHECK(!fetchSweepShouldAbort(2));
  CHECK(fetchSweepShouldAbort(3));
  CHECK(fetchSweepShouldAbort(58));
  // Sweep simulation: consecutive -141 offices abort at the
  // third; a success or a non-OOM failure resets the count, so
  // partial-failure sweeps run to completion.
  auto simulate_sweep = [](const std::vector<int>& tls_errors) {
    int consecutive = 0;
    int attempted = 0;
    for (int e : tls_errors) {
      ++attempted;
      consecutive = isTlsOomError(e) ? consecutive + 1 : 0;
      if (fetchSweepShouldAbort(consecutive)) break;
    }
    return attempted;
  };
  CHECK(simulate_sweep(std::vector<int>(58, -141)) == 3);
  CHECK(simulate_sweep({-141, -141, 0, -141, -141, 0}) == 6);
  CHECK(simulate_sweep({-141, -141, -9984, -141, -141}) == 5);
  CHECK(simulate_sweep({0, 0, 0}) == 3);
  // TLS heap OOM disposition (0.2.18): -141 defers the job that
  // hit it; no EEW socket is disconnected for a non-EEW
  // handshake.  The decision takes no socket-state argument, so
  // every EEW-route state combination has the same outcome.
  CHECK(tlsOomDisposition(-141) == TlsOomDisposition::kJobDefers);
  CHECK(tlsOomDisposition(0) == TlsOomDisposition::kNotTlsOom);
  CHECK(tlsOomDisposition(-32512) ==
        TlsOomDisposition::kNotTlsOom);
  // A -141 fetch fails at once into host backoff: no 1 s retry
  // into the same heap state.  Other transport failures keep
  // the retry shape, and a non-OOM TLS code does not block it.
  CHECK(!httpShouldRetry(HttpGetError::kConnect, 0, false, 0, 3,
                         -141));
  CHECK(httpShouldRetry(HttpGetError::kConnect, 0, false, 0, 3,
                        0));
  CHECK(httpShouldRetry(HttpGetError::kConnect, 0, false, 0, 3,
                        -32512));
  // Wolfx/P2PQuake silence: strictly over 60 s, never-connected
  // is not silence, and a just-connected socket is not silent.
  CHECK(!wsSilentTooLong(1000000, 1000000));
  CHECK(!wsSilentTooLong(1000000, 1000000 + kWsSilenceTimeoutUs));
  CHECK(wsSilentTooLong(1000000,
                        1000000 + kWsSilenceTimeoutUs + 1));
  CHECK(!wsSilentTooLong(0, 100000000000LL));
  CHECK(kWsSilenceTimeoutUs == 60LL * 1000000LL);
}

static void testFetchBackoffAndLogGate() {
  using namespace jpeq_fetch;
  FetchBackoff b;
  CHECK(b.allows(0));
  b.note_failure(0);
  CHECK(b.failures() == 1);
  CHECK(!b.allows(59999));
  CHECK(b.allows(60000));
  b.note_failure(60000);
  CHECK(!b.allows(60000 + 119999));
  CHECK(b.allows(60000 + 120000));
  b.note_failure(180000);
  CHECK(b.remaining_ms(180000) == 240000);
  b.note_failure(420000);
  CHECK(b.remaining_ms(420000) == 300000);  // cap
  b.note_failure(720000);
  CHECK(b.remaining_ms(720000) == 300000);  // stays capped
  b.note_success();
  CHECK(b.failures() == 0 && b.allows(720000));
  // Log gate: first, then one summary per period, recovery once.
  FetchLogGate g(600000);
  CHECK(g.should_log_failure(0));
  CHECK(!g.should_log_failure(1000));
  CHECK(!g.should_log_failure(2000));
  CHECK(g.should_log_failure(600000));
  CHECK(g.suppressed() == 2);
  CHECK(g.should_log_recovery());
  CHECK(!g.should_log_recovery());
  CHECK(g.should_log_failure(601000));  // new outage logs at once
}

static void testHeapGuardAndStagger() {
  using namespace jpeq_fetch;
  // Device state 2026-12-23 13:27: heap=25388 max=7668
  // reserve=16384, both EEW sockets up -> non-urgent defers.
  CHECK(heapGuardShouldDefer(false, true, 25388, 7668, 16384,
                             0, 20000));
  // Urgent never defers, whatever the heap.
  CHECK(!heapGuardShouldDefer(true, true, 25388, 7668, 16384,
                              0, 20000));
  // One EEW socket down: second context fits, no deferral.
  CHECK(!heapGuardShouldDefer(false, false, 25388, 7668, 16384,
                              0, 20000));
  // Cap reached: proceeds, nothing held forever.
  CHECK(!heapGuardShouldDefer(false, true, 25388, 7668, 16384,
                              20000, 20000));
  // Roomy heap: no deferral.
  CHECK(!heapGuardShouldDefer(false, true, 60000, 30000, 16384,
                              0, 20000));
  // Free heap roomy but no contiguous block (reserve lost):
  // defers on the block condition alone.
  CHECK(heapGuardShouldDefer(false, true, 60000, 7668, 0,
                             0, 20000));
  // Reserve counts as the handshake block: same max_block with
  // a 16 KiB reserve and roomy free heap does not defer.
  CHECK(!heapGuardShouldDefer(false, true, 60000, 7668, 16384,
                              0, 20000));
  // Threshold boundaries are strict (<).
  CHECK(!heapGuardShouldDefer(false, true, kHeapGuardFreeThreshold,
                              kHeapGuardBlockThreshold, 0, 0, 20000));
  CHECK(heapGuardShouldDefer(false, true,
                             kHeapGuardFreeThreshold - 1,
                             kHeapGuardBlockThreshold, 0, 0, 20000));
  // Reconnect stagger: bounded spread, zero spread is identity.
  CHECK(reconnectStaggerMs(3000, 0, 2000) == 3000);
  CHECK(reconnectStaggerMs(3000, 1999, 2000) == 4999);
  CHECK(reconnectStaggerMs(3000, 2000, 2000) == 3000);
  CHECK(reconnectStaggerMs(3000, 0xFFFFFFFFu, 0) == 3000);
}

int main() {
  testWsEncodeDecodeRoundTrip();
  testWsServerFrameParsing();
  testWsMaskOffset();
  testWsAssembler();
  testWsHandshakeHelpers();
  testWsUrl();
  testHttpUrlAndRedirect();
  testHttpHeadParse();
  testChunkedDecoder();
  testHttpRetryPolicy();
  testFetchSessionBudget();
  testFetchBackoffAndLogGate();
  testHeapGuardAndStagger();
  std::printf("fetch_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
