# src/fetch -- TLS WebSocket / HTTPS GET primitives

Stage A of the network inputs (inputs-spec-v0.1.md in `net/`). These
headers are wired into `JPEQLITE.ino` (2026-12-13, device-verified).
Behaviour targets match Python JPEQ: ping 30 s,
reconnect backoff 3 s doubling to 30 s (caller's job), HTTP connect
5 s / read 15 s, no retry of HTTP error statuses.

| File | Contents |
|---|---|
| `ws_client.hpp` | Minimal wss client over `WiFiClientSecure`: upgrade handshake (with `Sec-WebSocket-Accept` verification), masked ping/pong/close/text sends, fragmented-message reassembly, non-blocking `poll()` with a receive-complete timestamp |
| `http_get.hpp` | Bounded HTTPS GET: streaming body callback or capped string, up to 3 redirects, chunked decoding, idle + overall timeouts |
| `../../fetch_test.cpp`, `../../run_fetch_test.sh` | Host tests for the pure codec/parser parts (g++ -std=c++17, ASan+UBSan) |

Both headers are header-only. The codec/parser parts compile on the
host (no Arduino dependency); the socket parts compile only under
`ARDUINO`. Verified 2026-12-13: host test 150 checks pass; a
compile-only sketch including both headers builds and links against
ESP32 Arduino core 4.0.0 for `esp32:esp32:XIAO_ESP32S3:PSRAM=opi`
(671,121 bytes flash in that minimal sketch, CA bundle included).
On-device behaviour is **not** yet verified.

## Certificate verification (decision)

Default for both clients is the ESP32 core's built-in Mozilla CA
bundle: `WiFiClientSecure::useBuiltinCACertBundle()`. Checked against
the installed core 4.0.0 sources
(`libraries/NetworkClientSecure/`): the API exists in 4.0.0, links
roughly 70 KB of flash only when called, and the sketch's existing
build already has `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y` with
`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y` in its sdkconfig.
That makes per-host root bundling unnecessary: `api.p2pquake.net`,
`ws-api.wolfx.jp`, `www.jma.go.jp` and `www.data.jma.go.jp` are public
endpoints and the Mozilla bundle is the standard trust store for
them. (The issuing CA of each host was not individually confirmed
from this VM -- outbound TLS to those hosts did not complete here --
so per-host verification is an on-device check, below.)

Options (`WsTlsOptions` / `HttpTlsOptions`, same shape in both
headers):

- `kBuiltinBundle` (default): verified against the Mozilla bundle.
- `kCustomBundle`: caller-supplied bundle in `esp_crt_bundle` format
  (`setCACertBundle`). Note this sets a process-global bundle in the
  core; do not give different clients different custom bundles.
- `kCustomPem`: one root CA PEM (`setCACert`), for pinning if ever
  wanted. The PEM must outlive the client.
- `kInsecureExplicit`: `setInsecure()`, no verification at all.
  Reachable only by naming it; there is no fallback path to it.
  Misconfigured options (custom bundle/PEM without data) fail closed.
  Per inputs-spec sec. 10, unverified always-on connections are not
  adopted, so this mode is not for the EEW inputs.

Known limitation, stated plainly: the core 4.0.0 prebuilt mbedTLS has
`CONFIG_MBEDTLS_HAVE_TIME_DATE` unset in this build's sdkconfig, so
certificate validity-period (expiry) checking is not performed by
mbedTLS even though chain and hostname are verified. Fixing that
needs a core/sdkconfig rebuild, which is outside these headers.
NTP time sync is still required for the rest of the firmware.

Do not switch the verify mode on a single `WsClient` instance between
reconnects: in core 4.0.0 `setCACert()` does not clear a previously
attached bundle flag. Fix the mode per instance at construction.
(`httpGet` creates a fresh client per hop, so it is unaffected.)

## ws_client.hpp API

```cpp
jpeq_fetch::WsClient ws;                 // or WsClient(Options{...})
ws.connectUrl("wss://api.p2pquake.net/v2/ws");
ws.connect("ws-api.wolfx.jp", "/jma_eew");        // host, path[, port]
int n = ws.poll([](const std::string& payload, bool is_text,
                   int64_t recv_complete_us) { /* ... */ });
ws.sendPing();                            // caller: every 30 s
ws.disconnect();                          // sends close, drops socket
ws.connected();  ws.stats();              // counters, last_rx/pong, close code
```

- `poll()` never waits for bytes. It reads at most
  `max_bytes_per_poll` (default 16 KiB), answers ping with pong,
  echoes close, reassembles fragments, and dispatches each complete
  message. Returns messages dispatched, 0 for none, -1 when the
  connection is closed/broken (messages already dispatched through
  the callback still count as delivered). Call it in a loop until it
  returns 0 before delaying, so a large frame is not held back by the
  per-poll budget.
- `recv_complete_us` is `esp_timer_get_time()` taken when the final
  frame of the message was complete in the receive buffer. This is
  the t0 stamp `offer_network_eew_timed()` expects.
- Binary messages are delivered with `is_text=false`; the EEW inputs
  are text, so the caller drops them (`stats().binary_messages`
  counts them).
- Server frames that are masked, have RSV bits set, use unknown
  opcodes, fragment control frames, or exceed the message cap are
  protocol errors: the connection is dropped and `poll()` returns -1.
- Reconnect and ping cadence belong to the caller, mirroring Python:
  ping every 30 s, watch `stats().last_pong_us` / `last_rx_us` for
  liveness, backoff 3 s doubling to 30 s on -1 (see
  `net/include/jpeq_lite/health.h`).

Caps: reassembled message 64 KiB by default
(`Options::max_message_bytes`, matching the net/ parser input cap);
receive buffer bounded by one message plus header/control slack;
handshake response head 4 KiB; control payload 125 bytes. No
unbounded allocation.

## http_get.hpp API

```cpp
jpeq_fetch::HttpGetOptions opt;   // defaults: connect 5 s, read 15 s
opt.max_body_bytes = 128 * 1024;
std::string body;
auto r = jpeq_fetch::httpGetString(
    "https://www.jma.go.jp/bosai/warning/data/r8/130000.json", body, opt);
if (r.ok()) { /* r.status, r.body_bytes, r.final_url, r.elapsed_us */ }

// Streaming form (body never held whole):
auto r2 = jpeq_fetch::httpGet(url,
    [](const uint8_t* data, size_t len) { /* feed parser */ return true; },
    opt);
```

- Blocking: run it in its own task, never in the EEW receive task.
  Every wait is bounded: connect timeout, read *idle* timeout
  (default 15 s with no bytes at all), and an overall deadline
  across redirect hops (`total_timeout_ms`; 0 derives
  (connect+read) x (max_redirects+1)). For the R8 sweep (58 offices
  per 60 s cycle) set `total_timeout_ms` explicitly per office.
- Redirects: 301/302/303/307/308 with `Location`, max 3 by default.
  Relative, absolute-path, query-only and scheme-relative locations
  resolve against the current URL. https -> http downgrade is
  refused unless `allow_http_downgrade` is set. Redirect bodies are
  discarded; the callback sees only the final body.
- Body framing: chunked, `Content-Length`, or close-delimited.
  `Accept-Encoding: identity` is sent (no gzip). User-Agent defaults
  to `JPEQLITE/0.1`; `extra_headers` adds caller lines.
- Cap: at most `max_body_bytes` (default 256 KiB) are delivered;
  exceeding it sets `result.truncated`, stops the transfer early,
  and `ok()` is false. Per inputs-spec sec. 10 an oversize R8/feed
  response is a fetch failure for that office/feed (state retained),
  not a partial parse.
- Error statuses are returned, not retried; retry policy (Python
  `request_with_retry`: transport failures only, backoff 1 s x 2^n)
  stays with the caller. `result.error` distinguishes bad URL, TLS
  misconfiguration, connect failure, timeout, protocol error,
  too many redirects, refused downgrade, callback abort.

## Integration notes

- Two `WsClient` instances (P2PQuake, Wolfx) in the EEW receive
  task; `httpGet` in a separate polling task. Budget heap for
  2 TLS WebSockets + 1 HTTPS fetch held at once (inputs-spec
  sec. 10/11 -- to be measured on the spare unit, PSRAM included).
- EEW path: `poll()` callback payload -> net/ EEW parse/gate ->
  `offer_network_eew_timed(ev, opt, recv_complete_us, t1)`.
- Suggested body caps to start from (measure real sizes, sec. 11):
  R8 JSON per office 128 KiB, Atom feeds 512 KiB streaming,
  individual XML telegrams 256 KiB streaming.
- The existing MQTT/Discord code in `JPEQLITE.ino` still uses
  `setInsecure()`; switching it to the built-in bundle is a separate
  decision, not done here.

## On-device checks still required (spare unit)

1. Connect both wss endpoints with the default bundle; confirm
   handshake, ping/pong over 30 s cadence, and EEW/heartbeat frames.
2. GET one R8 JSON, one Atom feed, one individual telegram, the
   tsunami JSON and P2PQuake history; record real sizes vs caps.
3. Negative TLS test: a host with a wrong/self-signed certificate
   must fail to connect in default mode (proves verification is on).
4. Free heap with 2 wss + 1 https held simultaneously; EEW latency
   t0 -> queued under that load.
5. Reconnect behaviour on Wi-Fi drop (caller backoff), and that a
   mid-frame disconnect surfaces as `poll() == -1`.
