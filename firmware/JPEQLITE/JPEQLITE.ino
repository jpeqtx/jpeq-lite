// JPEQLITE.ino -- JPEQ Lite integrated firmware (ESP32-S3).
//
// Wiring of the portable stage modules (see ../../INTEGRATION-REPORT-v0.1.md):
//   core/            dictionary (JPD1) + MT43/MT44 English rendering
//   net/             EEW parse/gate, weather state, priority queue, health
//   spresense-link/  $DCR1/$QZQSM raw-250-bit parser, dedup, arbiter
//   ota/             manifest validation, health gate, quiet condition
//   src/pipeline.hpp + src/spec_from_dcr.hpp   integration glue
//   src/send/        LoRa/MQTT/Discord send paths + EEW latency
//                    instrumentation (2026-12-13, YNGMT order)
//   src/display/     MSP2807 TFT for spare-unit verification
//                    (JPEQLITE_TFT_DISPLAY, default on)
//
// Before building: run ../sync_modules.sh (copies the portable modules
// into src/vendor/, which the Arduino builder compiles), and place
// wifi_config.h next to this sketch (see wifi_config.example.h).
// Send-path settings live in send_config.h (see
// send_config.example.h); without it the defaults below apply:
// channel JPEQLITE with its public key AQ== (the default key;
// widely public, hardcoding approved), MQTT/Discord disabled until
// their endpoints/credentials are filled in on the device/PC side.
//
// Send behaviour mirrors current Python JPEQ: LoRa first, then the
// MQTT ServiceEnvelope copy with the same packet_id, Discord on its
// own task; DM gets no Discord; DM MQTT copy is addressed
// to the destination.  The final Japanese guard is applied upstream
// in Pipeline::guard_split_queue for every path (verified; the send
// task does not re-guard).  Pacing never holds an EEW/J-ALERT chunk:
// it preempts pacing and waits at most for the chunk already on air.
//
// Network inputs wired 2026-12-13: P2PQuake/Wolfx TLS WebSockets
// (EEW/EQ/tsunami), JMA R8 JSON + VPWW XML dual-path weather,
// VFVO50/VXKO/VPTW/VXSE61-62 feeds, startup hold + 120 s
// suppression, state persistence, memorial + [[SCH_TX]].
// Runtime behaviour settings (categories, thresholds, EEW mode,
// intervals) live in /config.json on LittleFS, defaults equal to
// the previous compile-time behaviour; secrets stay in
// wifi_config.h / send_config.h (src/config/runtime_config.hpp).
// A persistent log (/log/jpeqlite.log, 2 generations) is fed via a
// RAM queue and flushed by housekeep, never on the EEW path
// (src/log/log_store.hpp).  The generation rotation discards is
// exported, not deleted: HTTP POST to the receiver script on the
// old JPEQ PC (its JPEQLITE folder) when JPEQLITE_LOG_HTTP_HOST
// is set in send_config.h, mail attachment as the long-outage
// fallback, pending on flash until a send succeeds
// (src/log/log_http.hpp).  Serial: cfg / cfg set KEY value /
// log tail [n] / log clear / log stat.
// Relay: received mesh packets are rebroadcast like the Python
// side's ordinary Meshtastic node (hop-limit decrement, dedup,
// contention delay; src/send/relay.hpp), ENABLE_RELAY default on,
// EEW chunks always go before a queued relay.
// OTA (2026-12-13, signing/dictionary 2026-12-17): manifest
// fetch+validate, SHA-256-verified streaming into the inactive
// slot, quiet-condition apply, pending-verify health gate with
// rollback.  Disabled until OTA_MANIFEST_URL is set in
// /config.json (distribution: old JPEQ PC, tools/ota-
// distribution/).  With OTA_SIGN_KEY_HEX set in send_config.h
// the manifest must carry a valid HMAC-SHA256 signature;
// without it the unsigned LAN form applies.  Apply is manual
// (OTA_AUTO_APPLY default off).  Dictionary entries
// (dcr_dict.dict / jpeq_dict.dict: place, warning and fixed-text
// dictionaries) commit via the two-generation dictionary flip
// and load at the next reboot.  Config/state on LittleFS are
// never touched by OTA.
// J-ALERT comes from the satellite (MT44) only.  The Yahoo scraping
// path from the Python version is retired in Lite and is not polled.

#include <Arduino.h>
#include <LittleFS.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <esp_core_dump.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <sys/time.h>
#include <time.h>
#include <cstdarg>
#include <cmath>  // llround (integer fixed-point formatting)
#include <new>  // std::bad_alloc containment (marine audit)

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"  // xTaskCreatePinnedToCoreWithCaps

// wifi_config.h / send_config.h first: send_config.h may bake
// in the OTA manifest URL / auto-apply defaults
// (JPEQLITE_OTA_*_DEFAULT, management-PC form), and pipeline.hpp
// pulls in runtime_config.hpp, which reads those macros.
#if __has_include("wifi_config.h")
#include "wifi_config.h"
#else
#define WIFI_SSID "YOUR_SSID_HERE"
#define WIFI_PASS "YOUR_PASSWORD_HERE"
#endif

#if __has_include("send_config.h")
#include "send_config.h"
#endif

#include "src/pipeline.hpp"
#include "src/sat_frame_route.hpp"
#include "src/sat_link_watch.hpp"
#include "src/sat_entry_stats.hpp"
#include "src/alive_watch.hpp"
#include "src/ops_health.hpp"
#include "src/test_all.hpp"
#include "src/send/discord_payload.hpp"
#include "src/send/latency.hpp"
#include "src/send/mesh_packet.hpp"
#include "src/send/mesh_rx.hpp"
#include "src/send/node_db.hpp"
#include "src/send/pki.hpp"
#include "src/send/mqtt_wire.hpp"
#include "src/send/dm_rx_policy.hpp"
#include "src/send/pace_test.hpp"
#include "src/send/relay.hpp"
#include "src/send/routing.hpp"
#include "src/send/sx1262_cmds.hpp"
#include "src/vendor/jpeq_lite/eew.h"
#include "src/vendor/jpeq_lite/health.h"
#include "src/vendor/jpeq_lite/dm_query.h"
#include "src/vendor/jpeq_lite/net_config.h"
#include "src/vendor/jpeq_lite/net_parse.h"
#include "src/vendor/jpeq_lite/weather_state.h"
#include "src/vendor/jpeqlite/health.hpp"
#include "src/vendor/jpeqlite/latency_stats.hpp"
#include "src/vendor/jpeqlite/log_ring.hpp"
#include "src/vendor/jpeqlite/manifest.hpp"
#include "src/vendor/jpeqlite/ota_state.hpp"
#include "src/vendor/jpeqlite/manifest_sign.hpp"
#include "src/vendor/jpeqlite/sha256.hpp"
#include "src/fetch/ws_client.hpp"
#include "src/fetch/http_get.hpp"
#include "src/fetch/heap_guard.hpp"
#include "src/fetch/ca_roots.hpp"
#include "src/fetch/smtp_mail.hpp"
#include "src/state/state_store.hpp"
#include "src/config/runtime_config.hpp"
#include "src/log/log_store.hpp"
#include "src/log/log_http.hpp"
#include "src/schedule/memorial_data.hpp"
// Forward declarations for types defined later in this sketch:
// the Arduino prototype generator emits prototypes for functions
// taking these types before their definitions.
struct PsramBody;
struct MailJob;
static void fmt_tenths(char* buf, size_t n, double v);
static void fmt_snr_x4(char* buf, size_t n, int snr_x4);
// Channel name/key: public, hardcode approved by YNGMT 2026-12-13.
// Key changed EQ== -> AQ== 2026-12-14: JPEQLITE+EQ== hashes to
// 0x08, the same as LongFast+AQ==, so receivers could not tell the
// channels apart by hash (and Routing ACKs on the primary channel
// were decrypted with the wrong key here).  JPEQLITE+AQ== hashes
// to 0x18.  AQ== is the 1-byte PSK index 1: expand_psk yields the
// default key unchanged (last byte 0x01; EQ== gave 0x11).
#ifndef JPEQ_MESH_CHANNEL_NAME
#define JPEQ_MESH_CHANNEL_NAME "JPEQLITE"
#endif
#ifndef JPEQ_MESH_CHANNEL_KEY
#define JPEQ_MESH_CHANNEL_KEY "AQ=="
#endif
#ifndef JPEQ_MESH_PRIMARY_NAME
#define JPEQ_MESH_PRIMARY_NAME ""
#endif
#ifndef JPEQ_NODE_ID
#define JPEQ_NODE_ID 0
#endif
#ifndef JPEQ_NODE_LONG_NAME
#define JPEQ_NODE_LONG_NAME "JPEQLITE"
#endif
#ifndef JPEQ_NODE_SHORT_NAME
#define JPEQ_NODE_SHORT_NAME "JPLT"
#endif
// MQTT/Discord endpoints and credentials: placeholders only in the
// repository; real values go in send_config.h on YNGMT's machine.
#ifndef JPEQ_MQTT_HOST
#define JPEQ_MQTT_HOST ""
#endif
#ifndef JPEQ_MQTT_PORT
#define JPEQ_MQTT_PORT 1883
#endif
#ifndef JPEQ_MQTT_TLS
// Keep 0 unless the TLS budget is re-measured: a held MQTT TLS
// context would sit next to both EEW WebSockets and the fetch
// session, past the measured budget (PSA -141; the job side
// defers, EEW sockets are never dropped -- tlsOomDisposition
// in src/fetch/http_get.hpp).
#define JPEQ_MQTT_TLS 0
#endif
#ifndef JPEQ_MQTT_USER
#define JPEQ_MQTT_USER ""
#endif
#ifndef JPEQ_MQTT_PASS
#define JPEQ_MQTT_PASS ""
#endif
#ifndef JPEQ_MQTT_TOPIC_PREFIX
#define JPEQ_MQTT_TOPIC_PREFIX "msh/JP/"
#endif
#ifndef JPEQ_DISCORD_WEBHOOK
#define JPEQ_DISCORD_WEBHOOK ""
#endif
// Anomaly notification e-mail (Python ALERT_* names).  Empty host
// or recipient = unconfigured: outage/recovery are log-only.
#ifndef ALERT_SMTP_HOST
#define ALERT_SMTP_HOST ""
#endif
#ifndef ALERT_SMTP_PORT
#define ALERT_SMTP_PORT 465  // implicit TLS; 587 STARTTLS is the trap
#endif
#ifndef ALERT_SMTP_USER
#define ALERT_SMTP_USER ""
#endif
#ifndef ALERT_SMTP_PASSWORD
#define ALERT_SMTP_PASSWORD ""
#endif
#ifndef ALERT_SMTP_FROM
#define ALERT_SMTP_FROM ""
#endif
// Alias: ALERT_MAIL_FROM is accepted when ALERT_SMTP_FROM is empty
// (both names circulate in the Python-side configuration).
#ifndef ALERT_MAIL_FROM
#define ALERT_MAIL_FROM ""
#endif
#ifndef ALERT_MAIL_TO
#define ALERT_MAIL_TO ""
#endif
// Rotated-log HTTP export to the old JPEQ PC (receiver script in
// log-receiver/).  Empty host = disabled, and the discarded
// generation goes by mail attachment as before.  With a host
// set, HTTP is primary and mail is only the long-outage /
// backlog-pressure fallback (src/log/log_http.hpp).  The token
// is optional; when set it must match the receiver's token and
// belongs in send_config.h only, never in this file.
#ifndef JPEQLITE_LOG_HTTP_HOST
#define JPEQLITE_LOG_HTTP_HOST ""
#endif
#ifndef JPEQLITE_LOG_HTTP_PORT
#define JPEQLITE_LOG_HTTP_PORT 8765
#endif
#ifndef JPEQLITE_LOG_HTTP_PATH
#define JPEQLITE_LOG_HTTP_PATH "/jpeqlite/log"
#endif
#ifndef JPEQLITE_LOG_HTTP_TOKEN
#define JPEQLITE_LOG_HTTP_TOKEN ""
#endif
// OTA manifest signing key (HMAC-SHA256, 64 lower hex; see
// ota/include/jpeqlite/manifest_sign.hpp).  Set in send_config.h
// only; empty = unsigned LAN form (previous behaviour).  When
// set, an unsigned or badly signed manifest is refused.
#ifndef OTA_SIGN_KEY_HEX
#define OTA_SIGN_KEY_HEX ""
#endif
#ifndef JPEQLITE_TFT_DISPLAY
#define JPEQLITE_TFT_DISPLAY 1
#endif
#ifndef TFT_INVERT
#define TFT_INVERT 0
#endif
// Firmware version: the OTA manifest version is compared against
// this.  Test builds override the patch component (and only that)
// via --build-property compiler.cpp.extra_flags.
#ifndef JPEQLITE_FW_MAJOR
#define JPEQLITE_FW_MAJOR 0
#endif
#ifndef JPEQLITE_FW_MINOR
#define JPEQLITE_FW_MINOR 2
#endif
#ifndef JPEQLITE_FW_PATCH
// 20: [[SCH_TX]] Discord/MQTT judged by recorded copy outcomes;
//     panic material in the health record (heap/max block/task
//     stack high-water/TLS count/last processing kind);
//     bad_alloc containment at the fetch-render, weather-diff,
//     Discord/MQTT enqueue, mail/OTA/housekeep entrances;
//     restart survival for held startup messages, tornado
//     stages and queued Discord/MQTT copies (marine aggregation
//     already recovers by re-reception); watchdog stale task
//     recorded for after the reboot; non-emergency TLS
//     serialisation (Discord holds the slot, fetch waits, mail
//     defers to the next cycle under heap pressure, OTA check
//     defers while Discord copies wait); tornado/weather cycle
//     decision lines; marine delayed title suffix (30 min /
//     notation decision pending, see ops_health.hpp); satellite
//     receiver state transition lines (2026-12-27).
// 19: satellite entry counters split by class, receiver
//     state separation (not detected vs alive/no satellite),
//     non-emergency-only pacing horizon, allocation-churn
//     removal on the LoRa/Discord/MQTT/satellite queue paths
//     (2026-12-25).
// 18: EEW routes never yield to non-EEW TLS failures; Discord
//     emergency rank, tsunami interrupt, startup send-side
//     seeding, Wolfx silence check, wider satellite urgent
//     queue, decision logging (2026-12-25).
// 17: marine sent-state keyed by region+kind; title record
// persisted across reboot (2026-12-24).
// 16: marine warnings aggregate 120 s by kind (2026-12-24).
// 15, not 14: 0.2.14 was already used by a dictionary-only OTA
// manifest (2026-12-22), and the manifest version space is
// shared, so the firmware patch skips it to avoid any
// already-applied comparison swallowing this build.
// 21: panic-loop repair (2026-12-27): boot-loop safe mode
//     (RTC young-boot streak; non-emergency work stops, the
//     emergency routes and an early OTA check stay up);
//     held/tornado and copy-mirror race fixes; larger PSRAM
//     task stacks (tx/discord/net/sat high-water marks were
//     708/1264/1984/2124); integer fixed-point formatting in
//     place of float printf on the router/EEW/EQ/RX paths;
//     coredump backtrace widened to 16 frames.
#define JPEQLITE_FW_PATCH 21
#endif
#define JPEQLITE_STR2(x) #x
#define JPEQLITE_STR(x) JPEQLITE_STR2(x)
static constexpr const char* kFwVersionText =
    JPEQLITE_STR(JPEQLITE_FW_MAJOR) "." JPEQLITE_STR(JPEQLITE_FW_MINOR)
    "." JPEQLITE_STR(JPEQLITE_FW_PATCH);
// Test-only bad-health build (OTA rollback verification): the
// health gate never observes WiFi/time/radio and its deadline is
// short, so a pending-verify image rolls back on its own.  Never
// set in a normal build.
#ifndef JPEQLITE_OTA_TEST_BAD_HEALTH
#define JPEQLITE_OTA_TEST_BAD_HEALTH 0
#endif

#if JPEQLITE_TFT_DISPLAY
#include "src/display/tft_display.hpp"
#include "src/display/settings_ui.hpp"
#endif

// ---- integrated constants (INTEGRATION-REPORT-v0.1.md section 2) ----
static constexpr uint32_t kAppSlotBytes = 0x220000;       // 2.125 MiB
static constexpr uint32_t kDictGenerationCap = 1450000;   // bytes, per gen
static constexpr uint16_t kDcrUdpPort = 49343;
static const IPAddress kDcrMulticast(239, 0, 0, 43);
// UART tap of legacy $QZQSM (alternative to UDP $DCR1; RX=D7/GPIO44,
// TX=D6/GPIO43, 115200 bps, same wiring as the receiver's Serial1).
// Enabled: unconnected RX garbage is rejected by parseLine checksum.
#define DCR_UART_ENABLE 1

// ---- pin map (spare XIAO ESP32S3 + Wio-SX1262 + MSP2807) -------------
// SX1262 (B2B, proven): SCK=GPIO7(D8) MISO=GPIO8(D9) MOSI=GPIO9(D10)
//   NSS=GPIO41 DIO1=GPIO39 RESET=GPIO42 BUSY=GPIO40 ANT_SW=GPIO38
// TFT MSP2807 (proven): CS=GPIO5(D4) DC=GPIO6(D5) RESET=3V3
//   SDI=D10 SCK=D8 SDO=D9 (shared SPI, own CS) LED=3V3
//   touch T_CS=GPIO2(D1) XPT2046, T_CLK=D8 T_DIN=D10 T_DO=D9
//   (shared SPI), T_IRQ unconnected (polled by display task)
// Reserved, not driven here: D0(GPIO1)/D2(GPIO3)/D3(GPIO4) are the
// receiver's green/red/blue LEDs; D6(GPIO43)/D7(GPIO44) UART tap.
static constexpr int kPinSck = 7, kPinMiso = 8, kPinMosi = 9;
static constexpr int kPinNss = 41, kPinDio1 = 39, kPinRst = 42;
static constexpr int kPinBusy = 40, kPinAntSw = 38;

// ---- task priorities (relative order is the design; values to tune) --
// EEW/J-ALERT rendering preempts everything else; satellite RX next;
// router/tx below; network polling (TLS) well below the EEW path;
// MQTT/Discord below TX so they can never delay LoRa; display and
// housekeeping last.  Arduino loopTask runs at priority 1 on core 1.
static constexpr UBaseType_t kPrioEew = 20;
static constexpr UBaseType_t kPrioSatRx = 19;
static constexpr UBaseType_t kPrioWs = 18;  // EEW inputs, below sat RX
static constexpr UBaseType_t kPrioRouter = 14;
static constexpr UBaseType_t kPrioTx = 12;
// Below housekeep: a full R8 sweep (58 sequential HTTPS fetches)
// runs for tens of seconds once TLS succeeds; at priority 8 it
// starved housekeep on core 1 and the task watchdog rebooted the
// unit mid-sweep (measured 2026-12-13).  Polling is background
// work; EEW inputs stay on core 0 at priority 18.
static constexpr UBaseType_t kPrioNet = 3;
static constexpr UBaseType_t kPrioMqtt = 6;
static constexpr UBaseType_t kPrioDiscord = 5;
static constexpr UBaseType_t kPrioDm = 10;  // below TX: never blocks EEW
static constexpr UBaseType_t kPrioHousekeep = 4;
static constexpr UBaseType_t kPrioDisplay = 2;

// ---- shared state ----------------------------------------------------
static jpeq_lite::Dictionary g_dcr_dict;
static jpeq_lite::Dictionary g_jpeq_dict;
static uint8_t* g_dcr_dict_bytes = nullptr;   // PSRAM copy, kept for life
static uint8_t* g_jpeq_dict_bytes = nullptr;  // PSRAM copy, kept for life
static bool g_jpeq_dict_ok = false;
static jpeq_lite_integration::Pipeline* g_pipeline = nullptr;
static SemaphoreHandle_t g_pipeline_mutex = nullptr;
static SemaphoreHandle_t g_spi_mutex = nullptr;  // SX1262 + TFT + touch

static jpeq_lite::EewGate g_eew_gate;
static jpeq_lite::WeatherStateTable g_weather;
static jpeq_lite::SourceHealth g_health_p2pquake({3, 1});
static jpeq_lite::SourceHealth g_health_wolfx({3, 1});
static jpeq_lite::SourceHealth g_health_jma({3, 1});
static jpeq_lite::FailoverSelector g_weather_failover;
// Network fetch state (2026-12-13 wiring).
static jpeq_lite::SourceHealth g_health_r8({3, 1}),
    g_health_r8xml({3, 1}), g_health_river({3, 1}),
    g_health_volcano({3, 1}), g_health_megaquake({3, 1}),
    g_health_typhoon({3, 1});
static jpeq_lite::XmlWarningState g_xml_warnings;
static jpeq_lite::state_store::ProcessedHashRing g_processed_ids;
static jpeq_lite::state_store::PersistedState g_persist;
static jpeq_lite::state_store::StartupSuppression g_startup_suppress;
static SemaphoreHandle_t g_state_mutex = nullptr;  // persist/trackers
static volatile bool g_net_started = false;
static volatile uint32_t g_net_rx_frames = 0, g_net_fetch_ok = 0,
                         g_net_fetch_ng = 0;
static int64_t g_last_warning_send_epoch = 0;
static uint64_t g_p2p_last_rx_ms = 0;
// Both EEW WebSockets are held simultaneously (2026-12-17,
// Python parity), each in its own task so one route's blocking
// reconnect never delays the other's EEW frames.  First arrival
// wins; the shared EewGate dedup drops the second copy.
// No Wolfx yield (removed 0.2.18): a third-context TLS failure
// (fetch/Discord/OTA, PSA -141) defers that job only.  Both EEW
// sockets stay connected; see tlsOomDisposition in
// src/fetch/http_get.hpp.
static volatile bool g_ws_p2p_up = false, g_ws_wolfx_up = false;
// Serialises EEW gate/dispatch state (g_eew_gate, prev-summary
// and sent-event lists) between the two WebSocket tasks and
// the serial test path.
static SemaphoreHandle_t g_eew_mutex = nullptr;
// Persistence writes are deferred to housekeep so LittleFS latency
// never sits in the WebSocket/EEW receive task.
static SemaphoreHandle_t g_tls_mutex = nullptr;  // one TLS handshake at a time
// TLS handshake reserve: a contiguous internal-RAM block held
// from boot and released only while a TLS handshake runs, so
// mbedTLS buffer allocation is not defeated by heap
// fragmentation (measured 2026-12-13: 75 KiB free but 30 KiB
// max block, second handshake PSA_ERROR_INSUFFICIENT_MEMORY).
// Callers hold g_tls_mutex across release..acquire.
struct SatLine;  // Arduino prototype insertion point is here
struct DiscordSession;  // defined with the Discord task below
static bool discord_post_once(DiscordSession& session,
                              const jpeq_send::WebhookUrl& url,
                              const std::string& chunk,
                              const char** fail_reason = nullptr,
                              int* fail_detail = nullptr);
struct FetchHostState;  // fetch backoff state, defined below
struct RxRaw;  // relay_on_rx prototype is generated up here
struct TxHeld;  // testall_abort prototype is generated up here
struct PipelineQueueStats;  // defined below
// (Defined here, after the Arduino prototype insertion
// point above.)  Pipeline state (queue, dedup/arbiter, marine aggregation) is
// only touched under g_pipeline_mutex (2026-12-24 panic audit:
// buffer_marine/flush_marine/marine_dm_entries/serialize and
// every offer/pop already were; the queue-size reads below in
// health/log/serial paths were not).  Callers must not already
// hold the mutex (it is not recursive).
static size_t pipeline_queue_size() {
  if (!g_pipeline) return 0;
  if (!g_pipeline_mutex) return g_pipeline->queue_size();
  size_t n = 0;
  if (xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(100)) ==
      pdTRUE) {
    n = g_pipeline->queue_size();
    xSemaphoreGive(g_pipeline_mutex);
  }
  return n;
}
struct PipelineQueueStats {
  size_t size = 0, capacity = 0, dropped = 0, urgent_overflow = 0;
  size_t high_water = 0, text_bytes = 0;
};
static PipelineQueueStats pipeline_queue_stats() {
  PipelineQueueStats st;
  if (!g_pipeline) return st;
  if (g_pipeline_mutex &&
      xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(100)) !=
          pdTRUE)
    return st;
  st.size = g_pipeline->queue_size();
  st.capacity = g_pipeline->queue_capacity();
  st.dropped = g_pipeline->queue_dropped();
  st.urgent_overflow = g_pipeline->queue_urgent_overflow();
  st.high_water = g_pipeline->queue_high_water();
  // Iterates queued items: only safe under the mutex.
  st.text_bytes = g_pipeline->queue_text_bytes();
  if (g_pipeline_mutex) xSemaphoreGive(g_pipeline_mutex);
  return st;
}
static void* g_tls_reserve = nullptr;
static size_t g_tls_reserve_size = 0;
static void tls_reserve_acquire() {
  if (g_tls_reserve) return;
  for (size_t want : {49152u, 40960u, 32768u, 24576u, 16384u}) {
    g_tls_reserve = heap_caps_malloc(
        want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (g_tls_reserve) {
      g_tls_reserve_size = want;
      return;
    }
  }
  g_tls_reserve_size = 0;
}
static void tls_reserve_release() {
  if (!g_tls_reserve) return;
  heap_caps_free(g_tls_reserve);
  g_tls_reserve = nullptr;
  g_tls_reserve_size = 0;
}
// Re-acquire a full-size reserve when the heap is at its emptiest
// (fetch sessions just closed).  tls_reserve_acquire() after a
// handshake runs while the new session's buffers are held, so it
// often fails or grabs only the 16 KiB rung; nothing ever upgraded
// that small reserve afterwards, and a later handshake released
// too little contiguous heap and failed PSA -141 (2026-12-15/16).
// Releasing and re-acquiring cannot shrink the reserve below its
// old rung: the just-freed block itself satisfies that rung.
// Caller holds g_tls_mutex (or is in setup, before tasks start).
static void tls_reserve_top_up() {
  if (g_tls_reserve && g_tls_reserve_size >= 32768) return;
  tls_reserve_release();
  tls_reserve_acquire();
}
// Fetch-session closes (defined with the session slots below);
// every TLS handshake site closes the held fetch sessions first
// so it does not handshake next to a second held TLS context.
// The _locked form is for callers already holding g_tls_mutex
// (the mutex is not recursive) and tops the reserve back up
// while the heap is emptiest.
static void close_all_fetch_sessions();
static void close_all_fetch_sessions_locked();
// Fetch self-recovery (2026-12-22 audit): per-host exponential
// backoff after transport failures, aggregated failure logs,
// and a degraded flag the scheduled [[SCH_TX]] status reads.
// The 41-hour outage ran at full cadence with ~500 failure
// log lines/hour and no spacing; see FetchBackoff/FetchLogGate
// in src/fetch/http_get.hpp.
struct FetchHostState {
  char host[64] = "";
  jpeq_fetch::FetchBackoff backoff;
  uint32_t suppressed = 0;
};
static FetchHostState g_fetch_hosts[8];
static uint32_t g_fetch_consecutive_failures = 0;
static uint32_t g_fetch_last_success_ms = 0;
static bool g_fetch_ever_success = false;
static jpeq_fetch::FetchLogGate g_fetch_log_gate;
static FetchHostState* fetch_host_state(const char* url) {
  jpeq_fetch::HttpUrlParts parts;
  if (!jpeq_fetch::parseHttpUrl(url, parts)) return nullptr;
  FetchHostState* free_slot = nullptr;
  for (auto& h : g_fetch_hosts) {
    if (parts.host == h.host) return &h;
    if (!h.host[0] && !free_slot) free_slot = &h;
  }
  if (!free_slot) free_slot = &g_fetch_hosts[0];
  std::snprintf(free_slot->host, sizeof(free_slot->host), "%s",
                parts.host.c_str());
  free_slot->backoff = jpeq_fetch::FetchBackoff();
  free_slot->suppressed = 0;
  return free_slot;
}
static bool fetch_gate_allows(const char* url) {
  FetchHostState* h = fetch_host_state(url);
  if (!h) return true;
  if (h->backoff.allows(millis())) return true;
  ++h->suppressed;
  return false;
}
static void fetch_note_success(const char* url) {
  if (FetchHostState* h = fetch_host_state(url))
    h->backoff.note_success();
  g_fetch_consecutive_failures = 0;
  g_fetch_last_success_ms = millis();
  g_fetch_ever_success = true;
}
static void fetch_note_failure(const char* url, bool transport) {
  if (transport) {
    if (FetchHostState* h = fetch_host_state(url))
      h->backoff.note_failure(millis());
  }
  ++g_fetch_consecutive_failures;
}
static bool fetch_degraded() {
  if (g_fetch_consecutive_failures >= 3) return true;
  for (const auto& h : g_fetch_hosts)
    if (h.host[0] && h.backoff.failures() >= 3) return true;
  return g_net_started && g_fetch_ever_success &&
         millis() - g_fetch_last_success_ms > 600000;
}
static TaskHandle_t g_ws_task_handle = nullptr;  // P2PQuake WS
static TaskHandle_t g_ws_wolfx_task_handle = nullptr;
static TaskHandle_t g_net_task_handle = nullptr;
// Task handles for the health record's stack high-water marks
// (0.2.20 panic material).  Filled at creation in setup().
static TaskHandle_t g_eew_task_handle = nullptr;
static TaskHandle_t g_sat_task_handle = nullptr;
static TaskHandle_t g_router_task_handle = nullptr;
static TaskHandle_t g_tx_task_handle = nullptr;
static TaskHandle_t g_dm_task_handle = nullptr;
static TaskHandle_t g_mqtt_task_handle = nullptr;
static TaskHandle_t g_discord_task_handle = nullptr;
static TaskHandle_t g_mail_task_handle = nullptr;
static TaskHandle_t g_housekeep_task_handle = nullptr;
static TaskHandle_t g_ota_task_handle = nullptr;
static TaskHandle_t g_display_task_handle = nullptr;
static volatile bool g_dm_save_dirty = false;
static volatile bool g_persist_dirty = false;
static volatile bool g_nodeinfo_request = false;  // serial "nodeinfo"
// DM query state (Python parity): trackers feed current-state
// replies; history store feeds #EQ/#TSU and persists on LittleFS.
static jpeq_lite::TsunamiTracker g_tsunami_tracker;
static jpeq_lite::VolcanoTracker g_volcano_tracker;
static jpeq_lite::RiverTracker g_river_tracker;
static jpeq_lite::TyphoonTracker g_typhoon_tracker;
static jpeq_lite::DmHistoryStore g_dm_history;
static jpeq_lite::DmGate g_dm_gate;
static jpeq_send::NodeDb g_node_db;
static SemaphoreHandle_t g_dm_mutex = nullptr;  // history/trackers/db
static volatile uint32_t g_dm_rx = 0, g_dm_accepted = 0,
                         g_dm_replies = 0, g_lora_rx = 0,
                         g_lora_rx_bad = 0;
// DM/relay/pace readiness (2026-12-14): undecryptable-to-us
// handling policy + counters (dm_rx_policy.hpp).
static jpeq_send::DmRxPolicy g_dm_rx_policy;
static volatile uint32_t g_dm_undecryptable = 0, g_dm_nak_sent = 0;
struct RxRaw {
  uint16_t len;
  int16_t rssi;
  int8_t snr_x4;
  uint8_t data[255];
};
static QueueHandle_t g_rx_queue = nullptr;      // radio -> DM task
struct TxDirect {
  uint32_t to_node;
  uint16_t len;
  uint8_t want_ack;
  // 0 = own JPEQLITE channel, 1 = primary LiteFast channel
  // (dm_rx_policy.hpp DirectChannel; kBoth enqueues two jobs).
  uint8_t channel;
  char what[16];
  uint8_t data[240];
};
static QueueHandle_t g_direct_queue = nullptr;  // ACK / NodeInfo req
static QueueHandle_t g_relay_inject_queue = nullptr;  // relaytest
// pacetest request (serial -> TX task, which owns the scheduler).
struct PaceRequest {
  int total;
  uint32_t interval_ms;
  uint8_t stop;
};
static QueueHandle_t g_pace_queue = nullptr;
// testall run state (builder task -> TX task).  Chunks queue
// through the pipeline below all real traffic (priority 95, kind
// normal: normal pacing, LoRa-only);
// the TX task owns abort/stop/completion logging because it owns
// the held set.  Names/totals are filled by the builder task
// under g_testall_mutex before queued_all is set; sent/ok are
// updated by the TX task after each chunk.
struct TestAllState {
  uint32_t run = 0;
  bool queued_all = false;
  std::vector<std::string> names;
  std::vector<int> total;   // chunks per pattern
  std::vector<int> sent;    // chunks attempted per pattern
  std::vector<int> ok;      // chunks with LoRa OK per pattern
  std::vector<int> logged;  // pattern-done line printed
  int total_chunks = 0;
  int sent_chunks = 0;
  int ok_chunks = 0;
};
static TestAllState g_testall;
static SemaphoreHandle_t g_testall_mutex = nullptr;
static volatile bool g_testall_active = false;
static volatile bool g_testall_stop_requested = false;
// True while the one-shot builder task (testall_build_task) is
// rendering/queueing.  A new run may not start until it exits,
// even after an EEW/stop abort has cleared g_testall_active, so
// a finishing builder can never queue into a newer run's state.
static volatile bool g_testall_building = false;
static uint32_t g_testall_run_counter = 0;
// DM ACK tracking (Python v3.9): wantAck DM replies, routing
// response decides; error/timeout 240 s -> one resend, then drop.
struct PendingAck {
  uint32_t packet_id;
  std::string target;
  std::string text;
  std::optional<std::array<uint8_t, 32>> dm_key;
  int resends = 0;
  double sent_at_sec = 0;
};
static std::vector<PendingAck> g_pending_ack;
static SemaphoreHandle_t g_ack_mutex = nullptr;

// Log ring (512 entries, ~39 KiB) lives in PSRAM, not internal
// RAM: it was the largest single .data consumer (nm audit
// 2026-12-14). Allocated in setup() before any log_line call.
static jpeqlite::LogRing<512>* g_log = nullptr;
// Runtime config + persistent log (2026-12-13).  g_cfg is POD;
// readers snapshot it under g_cfg_mutex (no allocation, EEW-safe).
static jpeq_lite::runtime_config::RuntimeConfig g_cfg =
    jpeq_lite::runtime_config::defaults();
static SemaphoreHandle_t g_cfg_mutex = nullptr;
static volatile bool g_cfg_save_dirty = false;
static volatile bool g_cfg_load_requested = false;
static jpeq_lite::log_store::LogQueue g_log_queue;
static SemaphoreHandle_t g_log_mutex = nullptr;
static volatile int g_log_dump_lines = 0;   // housekeep request
static char g_log_dump_category[32] = "";  // log tail filter
static volatile bool g_log_clear_requested = false;
static volatile bool g_log_stat_requested = false;
static volatile uint32_t g_log_write_dropped = 0;
static bool g_fs_ready = false;
static jpeqlite::HealthGate* g_health_gate = nullptr;
// OTA state (unsigned/local form).  g_ota_state is persisted to
// /ota_state.json; requests arrive from serial commands; the OTA
// task (internal stack, flash writes) does the work.
static jpeqlite::OtaState g_ota_state;
static SemaphoreHandle_t g_ota_mutex = nullptr;
static volatile int g_ota_request = 0;  // 1 check, 2 check force, 3 apply, 4 cancel
static volatile bool g_ota_busy = false;
static volatile bool g_ota_pending_verify = false;
static char g_ota_status[192] = "idle";
static char g_ota_running_slot[24] = "?";
static uint32_t g_ota_checks = 0, g_ota_downloads = 0,
                g_ota_download_fail = 0;
// Relay engine: owned by the TX task (radio owner).  Serial reads
// a snapshot taken under g_relay_mutex after every event.
static jpeq_send::RelayEngine g_relay;
static SemaphoreHandle_t g_relay_mutex = nullptr;
static jpeq_send::RelayCounters g_relay_snapshot;
static volatile uint32_t g_relay_queue_depth = 0;
static volatile bool g_relay_enabled_snapshot = true;
static volatile uint32_t g_alive_tx = 0, g_alive_mqtt = 0,
                         g_alive_discord = 0, g_alive_sat = 0;
// ---- 0.2.20 operational health -------------------------------------
// Copy-path outcome records for the [[SCH_TX]] judgement
// (src/ops_health.hpp): success/failure/drop with emergency
// copies counted first, fixed-size ring, no allocation.  Writers
// are the TX task (enqueue drops), the Discord/MQTT tasks
// (post/publish outcomes); the reader is housekeep
// (build_test_message / health record).  A spinlock guards the
// short updates; judgement works on a snapshot copy.
static jpeqlite_ops::CopyHealth g_discord_health, g_mqtt_health;
// Mutex, not a portMUX critical section (0.2.21): the snapshot
// copy is ~1 KiB and must not run with interrupts off.  Created
// in setup before any task or restore path uses it; a null
// mutex means setup has not created it yet and only setup is
// running.
static SemaphoreHandle_t g_copy_health_mutex = nullptr;
struct CopyHealthLock {
  bool held = false;
  CopyHealthLock() {
    if (g_copy_health_mutex &&
        xSemaphoreTake(g_copy_health_mutex, portMAX_DELAY) == pdTRUE)
      held = true;
  }
  ~CopyHealthLock() {
    if (held) xSemaphoreGive(g_copy_health_mutex);
  }
};
static void copy_health_queued(jpeqlite_ops::CopyHealth& h,
                               bool emergency) {
  CopyHealthLock lock;
  h.note_queued(millis(), emergency);
}
static void copy_health_dequeued(jpeqlite_ops::CopyHealth& h) {
  CopyHealthLock lock;
  h.note_dequeued();
}
static void copy_health_outcome(jpeqlite_ops::CopyHealth& h,
                                jpeqlite_ops::CopyOutcome outcome,
                                bool emergency) {
  CopyHealthLock lock;
  h.note_outcome(outcome, emergency, millis());
}
static jpeqlite_ops::CopyHealth copy_health_snapshot(
    const jpeqlite_ops::CopyHealth& h) {
  CopyHealthLock lock;
  return h;
}
// Queued-copy mirrors, persisted in state_store so a reboot does
// not lose Discord/MQTT copies whose LoRa chunk already went
// out.  Updated on enqueue/evict/dequeue; housekeep snapshots
// them into the persisted state.  Guarded by their own mutex
// (created in setup; before that only setup touches them).
static std::vector<jpeq_lite::state_store::DiscordCopyPersist>
    g_discord_mirror;
static std::vector<jpeq_lite::state_store::MqttCopyPersist>
    g_mqtt_mirror;
static SemaphoreHandle_t g_copy_mirror_mutex = nullptr;
static void mark_persist_dirty();  // defined with persist_save()
// Non-emergency TLS slot holders (health record TLS count and
// the fetch-vs-Discord serialisation).  The EEW WebSockets are
// never counted as deferrable; they stay up regardless.
static volatile bool g_discord_tls_active = false;
static volatile bool g_mail_tls_active = false;
static volatile bool g_ota_tls_active = false;
// Last processing kind, for the panic-material health record:
// a fixed code + stamp, written by whichever task starts a unit
// of work, read by housekeep.  No allocation, no string race.
enum ProcessingKind : uint8_t {
  kProcNone = 0, kProcSatEew, kProcSatRouter, kProcWsP2p,
  kProcWsWolfx, kProcFetchWeather, kProcFetchTornado,
  kProcFetchOther, kProcDiscord, kProcMqtt, kProcMail, kProcOta,
  kProcHousekeep, kProcTx, kProcDm, kProcSchedule,
};
static volatile uint8_t g_last_processing = kProcNone;
static volatile uint32_t g_last_processing_ms = 0;
static void note_processing(uint8_t kind) {
  g_last_processing = kind;
  g_last_processing_ms = millis();
}
static const char* processing_name(uint8_t kind) {
  switch (kind) {
    case kProcSatEew: return "sat-eew";
    case kProcSatRouter: return "sat-router";
    case kProcWsP2p: return "ws-p2p";
    case kProcWsWolfx: return "ws-wolfx";
    case kProcFetchWeather: return "fetch-weather";
    case kProcFetchTornado: return "fetch-tornado";
    case kProcFetchOther: return "fetch-other";
    case kProcDiscord: return "discord";
    case kProcMqtt: return "mqtt";
    case kProcMail: return "mail";
    case kProcOta: return "ota";
    case kProcHousekeep: return "housekeep";
    case kProcTx: return "tx";
    case kProcDm: return "dm";
    case kProcSchedule: return "schedule";
    default: return "none";
  }
}
// Messages held during the startup suppression window (weather/
// volcano/river), the tornado stage record, and the weather
// cycle decision accounting.  Defined here (not with the weather
// cycle) because persist_save/restore below serialise them.
static std::vector<jpeq_lite::NetMessage> g_suppressed_pending;
static jpeqlite_ops::TornadoStages g_tornado_stages;
// Guards g_suppressed_pending and g_tornado_stages (0.2.21):
// net_task mutates them while housekeep serialises them in
// persist_save_locked; unguarded, a vector reallocation during
// the housekeep walk reads freed memory.  Created in setup
// before tasks start; null means setup-only access.
static SemaphoreHandle_t g_held_mutex = nullptr;
struct HeldLock {
  bool held = false;
  HeldLock() {
    if (g_held_mutex &&
        xSemaphoreTake(g_held_mutex, portMAX_DELAY) == pdTRUE)
      held = true;
  }
  ~HeldLock() {
    if (held) xSemaphoreGive(g_held_mutex);
  }
};
// ---- boot-loop safe mode (0.2.21) -----------------------------------
// A confirmed image that starts panicking young every boot
// (2026-12-27: ~4 s interval, hundreds of boots) never reaches
// the boot+3 min OTA check, so OTA cannot repair it and the
// emergency routes flap with it.  RTC memory keeps a streak of
// consecutive young boots across panic/watchdog/software
// restarts; housekeep clears it after 180 s of continuous
// uptime, and a power-on/external reset clears it too (a human
// power cycle returns to normal operation).  At streak >= 4
// (safe mode) non-emergency work stops -- net fetch cycles,
// Discord/MQTT copies, mail except log export, state saves,
// held/copy re-presentation -- while satellite RX, router,
// both EEW WebSockets, LoRa TX, DM radio and an early OTA
// check stay up.  At streak >= 12 (deep safe mode) state
// restore and log file work stop as well; dedup records are
// lost and a re-send may follow, which is the sending side of
// the choice against a unit that cannot stay up.
static RTC_DATA_ATTR uint32_t g_rtc_boot_magic = 0;
static RTC_DATA_ATTR uint32_t g_rtc_boot_streak = 0;
static constexpr uint32_t kRtcBootMagic = 0x4A514C42u;  // "JQLB"
static uint32_t g_boot_streak = 0;
static bool g_safe_mode = false;
static bool g_deep_safe_mode = false;
static bool g_boot_streak_cleared = false;
static jpeqlite_ops::CycleStats g_weather_cycle_stats;
// Watchdog stale record in RTC memory: survives the watchdog
// panic reboot (not a power loss; the state_store copy covers
// that), written by housekeep when a task first goes stale.
static RTC_DATA_ATTR uint32_t g_rtc_wdt_magic = 0;
static RTC_DATA_ATTR char g_rtc_wdt_task[16] = "";
static RTC_DATA_ATTR uint32_t g_rtc_wdt_age_sec = 0;
static constexpr uint32_t kRtcWdtMagic = 0x4A514C54u;  // "JQLT"
static volatile uint32_t g_held_chunks = 0;
static uint64_t g_last_tx_ms = 0;
// EEW-active deadline (millis): set for kEewActiveWindowMs from
// EEW reception/handling on every route (network, satellite,
// deferred), so R8 continuation, fetch retries, OTA and
// housekeep defer for a real window, not a render instant.
static volatile uint32_t g_eew_active_until_ms = 0;
static bool eew_active_now() {
  return jpeq_send::deadline_active(millis(),
                                    g_eew_active_until_ms);
}
static void mark_eew_active() {
  g_eew_active_until_ms = jpeq_send::deadline_from(
      millis(), jpeq_send::kEewActiveWindowMs);
}

struct SatLine {
  char text[160];
  uint64_t t0_us;   // UDP receive-complete (latency T0)
  uint8_t urgent;   // 0 normal, 1 EEW, 2 J-ALERT / L-ALERT
};
static_assert(sizeof(SatLine) == jpeqlite_sat::kSatLineBytes,
              "SatLine size changed: re-check queue RAM budget");
static QueueHandle_t g_eew_queue = nullptr;     // EEW / J/L-ALERT frames
static QueueHandle_t g_router_queue = nullptr;  // other satellite frames

// Defer OTA image confirmation to the health gate (ota design section 4.1).
// The forward declaration keeps the Arduino prototype generator
// from emitting a C++-linkage prototype that conflicts with the
// extern "C" definition (local arduino-cli build failure).
extern "C" bool verifyRollbackLater();
extern "C" bool verifyRollbackLater() { return true; }

static uint64_t now_us() {
  return static_cast<uint64_t>(esp_timer_get_time());
}

static int64_t now_epoch_sec() {
  time_t t = time(nullptr);
  if (t > 1577836800) return static_cast<int64_t>(t);  // after 2020-01-01
  return static_cast<int64_t>(millis() / 1000);        // unsynced fallback
}

// "HH:MM:SS" JST when NTP has landed, else uptime "U+MM:SS".
static void clock_string(char* buf, size_t n) {
  time_t t = time(nullptr);
  if (t > 1577836800) {
    struct tm tmv;
    localtime_r(&t, &tmv);
    std::snprintf(buf, n, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min,
                  tmv.tm_sec);
  } else {
    uint32_t s = millis() / 1000;
    std::snprintf(buf, n, "U+%02lu:%02lu",
                  static_cast<unsigned long>(s / 60),
                  static_cast<unsigned long>(s % 60));
  }
}

static jpeq_lite::runtime_config::RuntimeConfig cfg_snapshot() {
  if (g_cfg_mutex &&
      xSemaphoreTake(g_cfg_mutex, portMAX_DELAY) == pdTRUE) {
    auto copy = g_cfg;
    xSemaphoreGive(g_cfg_mutex);
    return copy;
  }
  return g_cfg;
}

// Persistent-log producer: format + bounded RAM queue only.  No
// flash, no network; the housekeep task flushes.  The mutex wait
// is capped so a producer on the EEW path can never block long
// (housekeep holds it only to move the vector).
static void persist_log(jpeq_lite::log_store::Level level,
                        const std::string& msg) {
  std::string line = jpeq_lite::log_store::formatLine(
      now_epoch_sec(), millis(), level, msg);
  if (!g_log_mutex) {
    g_log_queue.push(std::move(line));
    return;
  }
  if (xSemaphoreTake(g_log_mutex, pdMS_TO_TICKS(2)) == pdTRUE) {
    g_log_queue.push(std::move(line));
    xSemaphoreGive(g_log_mutex);
  }
  // Mutex timeout: line dropped (queue-full drops are counted in
  // the queue and reported on flush; this path is the rare one).
}
static void persist_logf(jpeq_lite::log_store::Level level,
                         const char* fmt, ...) {
  char buf[240];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  persist_log(level, buf);
}
using LogLvl = jpeq_lite::log_store::Level;

// A TLS handshake that ran out of internal heap (PSA -141):
// record it and let the job side defer (fetch host backoff,
// Discord retry/drop, OTA next check).  The EEW WebSockets are
// never disconnected for this (0.2.18; the old 30-minute Wolfx
// yield missed real forecast-form EEWs, which only Wolfx
// carries).  Called from the fetch/Discord/OTA failure paths
// with their lastError code; a no-op for any other error.
static void log_tls_oom_job_defers(int tls_error_code,
                                   const char* where) {
  if (jpeq_fetch::tlsOomDisposition(tls_error_code) !=
      jpeq_fetch::TlsOomDisposition::kJobDefers)
    return;
  Serial.printf(
      "[tls] OOM (-141) at %s; job defers, EEW sockets stay "
      "up (p2p=%d wolfx=%d heap=%lu max=%lu)\n",
      where, g_ws_p2p_up ? 1 : 0, g_ws_wolfx_up ? 1 : 0,
      (unsigned long)ESP.getFreeHeap(),
      (unsigned long)ESP.getMaxAllocHeap());
  persist_logf(LogLvl::kWarn,
               "[tls] OOM (-141) at %s; job defers, EEW "
               "sockets stay up (p2p=%d wolfx=%d heap=%lu "
               "max=%lu)",
               where, g_ws_p2p_up ? 1 : 0, g_ws_wolfx_up ? 1 : 0,
               (unsigned long)ESP.getFreeHeap(),
               (unsigned long)ESP.getMaxAllocHeap());
}

// Bounded wait before a non-urgent TLS handshake while the
// internal heap is tight (src/fetch/heap_guard.hpp).  Only the
// Discord and mail tasks call this; EEW, weather fetch and LoRa
// never wait here.  Returns after at most cap_ms; the caller
// then proceeds whatever the heap state, so a held job cannot
// stall its queue indefinitely.
static void heap_guard_wait(bool urgent, uint32_t cap_ms,
                            const char* where) {
  const uint32_t start = millis();
  bool logged = false;
  while (jpeq_fetch::heapGuardShouldDefer(
      urgent, g_ws_p2p_up && g_ws_wolfx_up, ESP.getFreeHeap(),
      ESP.getMaxAllocHeap(), g_tls_reserve_size,
      millis() - start, cap_ms)) {
    if (!logged) {
      logged = true;
      Serial.printf(
          "[heap] deferring %s TLS (heap=%lu max=%lu reserve=%u)\n",
          where, (unsigned long)ESP.getFreeHeap(),
          (unsigned long)ESP.getMaxAllocHeap(),
          (unsigned)g_tls_reserve_size);
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  if (logged)
    Serial.printf("[heap] %s TLS proceeding after %lu ms wait "
                  "(heap=%lu max=%lu)\n",
                  where, (unsigned long)(millis() - start),
                  (unsigned long)ESP.getFreeHeap(),
                  (unsigned long)ESP.getMaxAllocHeap());
}

// Heap-tight test shared by the non-emergency TLS decisions
// (mail next-cycle deferral, OTA check deferral, detail retry):
// the same thresholds as heap_guard_wait, without the wait.
static bool heap_tight_now() {
  return jpeq_fetch::heapGuardShouldDefer(
      false, g_ws_p2p_up && g_ws_wolfx_up, ESP.getFreeHeap(),
      ESP.getMaxAllocHeap(), g_tls_reserve_size, 0, 1);
}

// std::bad_alloc containment (0.2.20 audit).  Entrances that
// allocate outside the satellite offer path -- fetch rendering,
// weather diff, Discord/MQTT enqueue, mail/OTA/housekeep file
// work, WS dispatch, TX/DM handling -- run through here so an
// allocation failure counts and logs the kind of work dropped
// instead of aborting the task.  Callers must not hold a mutex
// across the wrapped call unless the wrapped code releases it
// on every path (the EEW/pipeline/dm wrappers below do); a
// dropped unit is logged with its kind so a missing telegram
// is explainable, and re-reception/next-cycle recovery is noted
// at each call site.
static volatile uint32_t g_alloc_contained = 0;
template <typename Fn>
static bool run_contained(const char* kind, Fn&& fn);
template <typename Fn>
static bool run_contained(const char* kind, Fn&& fn) {
  try {
    fn();
    return true;
  } catch (const std::bad_alloc&) {
    ++g_alloc_contained;
    Serial.printf("[alloc] contained kind=%s heap=%lu max=%lu "
                  "count=%lu\n",
                  kind, (unsigned long)ESP.getFreeHeap(),
                  (unsigned long)ESP.getMaxAllocHeap(),
                  (unsigned long)g_alloc_contained);
    persist_logf(LogLvl::kWarn,
                 "[alloc] contained kind=%s heap=%lu max=%lu "
                 "count=%lu; unit dropped, task continues",
                 kind, (unsigned long)ESP.getFreeHeap(),
                 (unsigned long)ESP.getMaxAllocHeap(),
                 (unsigned long)g_alloc_contained);
    return false;
  }
}

// Per-telegram trace (2026-12-14): fetch -> queue -> send times
// for every report, lined up against the Python JPEQ log.
//   [tg] stage=fetch src=.. kind=.. key=.. fetch_ms=<epoch ms>
//   [tg] stage=queue id=<tg> dc=.. lines=.. result=.. queue_ms=..
//        first=<first line, truncated>
//   [tx] tg=<tg> chunk=i/n wait_s=<queue->send> send_ms=.. ...
// The persistent log line prefix already carries JST to the
// second; the *_ms fields give the sub-second part.  Logging is
// queue-only (persist_log) plus one Serial line, never flash or
// network, so the EEW path keeps its budget.
static int64_t now_epoch_ms() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec > 1577836800)
    return static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
  return static_cast<int64_t>(millis());
}
static void tg_fetch_log(const char* src, const char* kind,
                         const char* key) {
  int64_t ms = now_epoch_ms();
  Serial.printf("[tg] stage=fetch src=%s kind=%s key=%s fetch_ms=%lld\n",
                src, kind, key, (long long)ms);
  persist_logf(LogLvl::kInfo,
               "[tg] stage=fetch src=%s kind=%s key=%s fetch_ms=%lld",
               src, kind, key, (long long)ms);
}
static void tg_queue_log(uint32_t tg_id, int dc, size_t lines,
                         const char* result, const std::string& first) {
  int64_t ms = now_epoch_ms();
  std::string head = first.substr(0, 90);
  Serial.printf(
      "[tg] stage=queue id=%lu dc=%d lines=%lu result=%s "
      "queue_ms=%lld first=%s\n",
      (unsigned long)tg_id, dc, (unsigned long)lines, result,
      (long long)ms, head.c_str());
  persist_logf(LogLvl::kInfo,
               "[tg] stage=queue id=%lu dc=%d lines=%lu result=%s "
               "queue_ms=%lld first=%s",
               (unsigned long)tg_id, dc, (unsigned long)lines, result,
               (long long)ms, head.c_str());
}

static void log_line(jpeqlite::LogLevel level, uint16_t code,
                     const char* msg) {
  if (g_log) g_log->push(millis(), level, code, msg);
  Serial.printf("[%lu] %s\n", (unsigned long)millis(), msg);
  persist_log(level == jpeqlite::LogLevel::kError ? LogLvl::kError
              : level == jpeqlite::LogLevel::kWarn ? LogLvl::kWarn
                                                   : LogLvl::kInfo,
              msg);
}

// Push the current config into the modules that cache it.  Most
// call sites read cfg_snapshot() at use time; these four hold
// state.  Safe before the pipeline exists.
static void apply_config() {
  auto cfg = cfg_snapshot();
  g_eew_gate.configure(
      cfg.eew_min_scale,
      cfg.eew_send_mode ==
          jpeq_lite::runtime_config::EewSendMode::kFirstCancel);
  if (g_dm_mutex &&
      xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    g_weather.setStaleSec(
        static_cast<int64_t>(cfg.warning_stale_hours) * 3600);
    g_weather.setMinLevel(cfg.weather_min_level);
    xSemaphoreGive(g_dm_mutex);
  } else {
    g_weather.setStaleSec(
        static_cast<int64_t>(cfg.warning_stale_hours) * 3600);
    g_weather.setMinLevel(cfg.weather_min_level);
  }
  g_startup_suppress.setDurationMs(
      static_cast<uint32_t>(cfg.startup_suppress_sec) * 1000);
  if (g_pipeline) {
    if (g_pipeline_mutex &&
        xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      g_pipeline->set_runtime_config(cfg);
      xSemaphoreGive(g_pipeline_mutex);
    } else {
      g_pipeline->set_runtime_config(cfg);
    }
  }
}

// ---- SPI bus guard (SX1262 and TFT share SCK/MISO/MOSI) --------------
struct SpiGuard {
  SpiGuard() { xSemaphoreTake(g_spi_mutex, portMAX_DELAY); }
  ~SpiGuard() { xSemaphoreGive(g_spi_mutex); }
};
#if JPEQLITE_TFT_DISPLAY
namespace jpeq_display {
void spi_lock() { xSemaphoreTake(g_spi_mutex, portMAX_DELAY); }
void spi_unlock() { xSemaphoreGive(g_spi_mutex); }
}  // namespace jpeq_display
#endif

// ---- dictionary loading (LittleFS, two generations) ------------------
static uint8_t* read_file_psram(const char* path, size_t& size_out) {
  File f = LittleFS.open(path, "r");
  if (!f) return nullptr;
  size_out = f.size();
  uint8_t* buf = static_cast<uint8_t*>(
      heap_caps_malloc(size_out, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!buf) { f.close(); return nullptr; }
  size_t got = f.read(buf, size_out);
  f.close();
  if (got != size_out) { heap_caps_free(buf); return nullptr; }
  return buf;
}

static bool mount_littlefs() {
  if (g_fs_ready) return true;
  if (!LittleFS.begin(false, "/littlefs", 10, "littlefs")) {  // partition label in partitions.csv (default "spiffs" does not exist)
    log_line(jpeqlite::LogLevel::kError, 10, "LittleFS mount failed");
    return false;
  }
  g_fs_ready = true;
  return true;
}

// Load /config.json (defaults when absent/malformed; per-key
// rejections keep the default for that key and are logged).
static void load_runtime_config() {
  if (!g_fs_ready) {
    Serial.println("[cfg] LittleFS unavailable; defaults in use");
    return;
  }
  auto result = jpeq_lite::runtime_config::loadFromLittleFs();
  if (g_cfg_mutex &&
      xSemaphoreTake(g_cfg_mutex, portMAX_DELAY) == pdTRUE) {
    g_cfg = result.config;
    xSemaphoreGive(g_cfg_mutex);
  } else {
    g_cfg = result.config;
  }
  for (const auto& e : result.errors) {
    Serial.printf("[cfg] %s\n", e.c_str());
    persist_logf(LogLvl::kWarn, "[cfg] %s", e.c_str());
  }
  Serial.printf("[cfg] %s applied=%d errors=%lu\n",
                result.malformed
                    ? "malformed /config.json, defaults kept"
                    : "loaded /config.json",
                result.applied,
                (unsigned long)result.errors.size());
  persist_logf(result.malformed ? LogLvl::kWarn : LogLvl::kInfo,
               "[cfg] %s applied=%d errors=%lu",
               result.malformed
                   ? "malformed /config.json, defaults kept"
                   : "loaded /config.json",
               result.applied,
               (unsigned long)result.errors.size());
}

static bool load_dictionary() {
  if (!mount_littlefs()) return false;
  char gen = 'a';
  File active = LittleFS.open("/dict/active.txt", "r");
  if (active) {
    int c = active.read();
    if (c == 'a' || c == 'b') gen = static_cast<char>(c);
    active.close();
  }
  char path[48];
  std::snprintf(path, sizeof(path), "/dict/%c/dcr_dict.dict", gen);
  size_t size = 0;
  g_dcr_dict_bytes = read_file_psram(path, size);
  if (!g_dcr_dict_bytes) {
    log_line(jpeqlite::LogLevel::kError, 11, "dictionary file missing");
    return false;
  }
  std::string error;
  if (!g_dcr_dict.load(g_dcr_dict_bytes, size, true, &error)) {
    Serial.printf("dictionary rejected: %s\n", error.c_str());
    return false;
  }
  Serial.printf("dictionary gen %c: %lu entries, %lu bytes\n", gen,
                (unsigned long)g_dcr_dict.entry_count(),
                (unsigned long)g_dcr_dict.total_bytes());
  std::snprintf(path, sizeof(path), "/dict/%c/jpeq_dict.dict", gen);
  g_jpeq_dict_bytes = read_file_psram(path, size);
  if (g_jpeq_dict_bytes &&
      g_jpeq_dict.load(g_jpeq_dict_bytes, size, true, &error)) {
    g_jpeq_dict_ok = true;
    Serial.printf("jpeq dictionary gen %c: %lu entries, %lu bytes\n", gen,
                  (unsigned long)g_jpeq_dict.entry_count(),
                  (unsigned long)g_jpeq_dict.total_bytes());
  } else {
    log_line(jpeqlite::LogLevel::kError, 13,
             "jpeq dictionary missing/rejected: network markers only");
  }
  return true;
}

// ---- EEW latency instrumentation -------------------------------------
// Pending records wait for the TX task to pick the urgent chunk;
// completed records go to the ring and print immediately as LAT
// lines (paste-able).  Serial command "lat" dumps ring + stats.
// Latency ring (~5 KiB) also PSRAM-resident (nm audit 2026-12-14).
static jpeq_send::LatencyRing<64>* g_lat_ring = nullptr;
static SemaphoreHandle_t g_lat_mutex = nullptr;
static jpeq_send::LatencyRecord g_lat_pending[8];
static int g_lat_pending_head = 0, g_lat_pending_count = 0;
static uint32_t g_lat_seq = 0;

static uint32_t latency_push_pending(jpeq_send::LatencyRecord rec) {
  xSemaphoreTake(g_lat_mutex, portMAX_DELAY);
  rec.seq = ++g_lat_seq;
  if (g_lat_pending_count < 8) {
    g_lat_pending[(g_lat_pending_head + g_lat_pending_count) % 8] = rec;
    ++g_lat_pending_count;
  }
  xSemaphoreGive(g_lat_mutex);
  return rec.seq;
}

// Remove a reserved pending record (offer turned out suppressed).
// Records are pushed BEFORE offering so the TX task cannot pop the
// urgent chunk before its latency record exists (race seen on
// device: EEW chunks drained before push, LAT record lost).
static void latency_cancel_pending(uint32_t seq) {
  xSemaphoreTake(g_lat_mutex, portMAX_DELAY);
  for (int i = 0; i < g_lat_pending_count; ++i) {
    int idx = (g_lat_pending_head + i) % 8;
    if (g_lat_pending[idx].seq == seq) {
      for (int j = i; j + 1 < g_lat_pending_count; ++j)
        g_lat_pending[(g_lat_pending_head + j) % 8] =
            g_lat_pending[(g_lat_pending_head + j + 1) % 8];
      --g_lat_pending_count;
      break;
    }
  }
  xSemaphoreGive(g_lat_mutex);
}

static bool latency_pop_pending(jpeq_send::LatencyRecord& out) {
  bool ok = false;
  xSemaphoreTake(g_lat_mutex, portMAX_DELAY);
  if (g_lat_pending_count > 0) {
    out = g_lat_pending[g_lat_pending_head];
    g_lat_pending_head = (g_lat_pending_head + 1) % 8;
    --g_lat_pending_count;
    ok = true;
  }
  xSemaphoreGive(g_lat_mutex);
  return ok;
}

static void latency_complete(const jpeq_send::LatencyRecord& rec) {
  xSemaphoreTake(g_lat_mutex, portMAX_DELAY);
  if (g_lat_ring) g_lat_ring->push(rec);
  xSemaphoreGive(g_lat_mutex);
  Serial.println(jpeq_send::format_latency(rec).c_str());
}

static void latency_dump() {
  jpeqlite::LatencyStats t0t4, nocad;
  xSemaphoreTake(g_lat_mutex, portMAX_DELAY);
  size_t n = g_lat_ring ? g_lat_ring->size() : 0;
  std::vector<jpeq_send::LatencyRecord> copy;
  for (size_t i = 0; i < n; ++i) copy.push_back(g_lat_ring->at(i));
  xSemaphoreGive(g_lat_mutex);
  for (const auto& r : copy) {
    Serial.println(jpeq_send::format_latency(r).c_str());
    int64_t v = jpeq_send::lat_diff_us(r.t0, r.t4);
    if (v >= 0) {
      t0t4.add_us(static_cast<uint32_t>(v));
      nocad.add_us(static_cast<uint32_t>(v - r.cad_us));
    }
  }
  Serial.printf(
      "LATSTATS n=%lu t0_t4 median_us=%lu p95_us=%lu max_us=%lu "
      "t0_t4_nocad median_us=%lu p95_us=%lu\n",
      (unsigned long)t0t4.count(), (unsigned long)t0t4.median_us(),
      (unsigned long)t0t4.p95_us(), (unsigned long)t0t4.max_us(),
      (unsigned long)nocad.median_us(), (unsigned long)nocad.p95_us());
}

// ---- display state (spare-unit verification) --------------------------
// Written by RX/TX paths (brief mutex), drawn by the lowest-priority
// display task after sends.  RX = receive: what was received, as a
// short source summary (SAT/NET) or the received text itself (DM).
// TX = transmit: the English chunk actually transmitted.  Callers
// must never put the rendered outgoing telegram (or a DM reply) in
// the RX card; it appears in TX when send_chunk runs.  Putting the
// telegram's first line in RX made RX duplicate TX and left a stale
// telegram sitting in RX long after reception (2026-12-14).
struct DisplayState {
  char rx_label[72] = "RX -";
  char rx_text[224] = "(waiting)";
  char tx_label[96] = "TX -";
  char tx_text[224] = "(waiting)";
  uint8_t alert = 0;  // 0 none, 1 EEW (yellow), 2 J-ALERT (red)
  uint64_t alert_until_ms = 0;
  bool dirty = true;
  uint32_t activity_ms = 0;  // last RX/TX note (wake source)
};
static DisplayState g_disp;
#if JPEQLITE_TFT_DISPLAY
static void display_task(void*);
#endif
static SemaphoreHandle_t g_disp_mutex = nullptr;
static volatile bool g_shot_requested = false;

static void display_note_rx(const char* label, const char* text,
                            uint8_t alert) {
#if JPEQLITE_TFT_DISPLAY
  xSemaphoreTake(g_disp_mutex, portMAX_DELAY);
  std::snprintf(g_disp.rx_label, sizeof(g_disp.rx_label), "%s", label);
  std::snprintf(g_disp.rx_text, sizeof(g_disp.rx_text), "%s", text);
  if (alert > g_disp.alert) g_disp.alert = alert;
  if (alert) g_disp.alert_until_ms = millis() + 60000;
  g_disp.dirty = true;
  g_disp.activity_ms = millis();
  xSemaphoreGive(g_disp_mutex);
#else
  (void)label; (void)text; (void)alert;
#endif
}

static void display_note_tx(const char* label, const char* text,
                            uint8_t alert) {
#if JPEQLITE_TFT_DISPLAY
  xSemaphoreTake(g_disp_mutex, portMAX_DELAY);
  std::snprintf(g_disp.tx_label, sizeof(g_disp.tx_label), "%s", label);
  std::snprintf(g_disp.tx_text, sizeof(g_disp.tx_text), "%s", text);
  g_disp.alert = alert;
  if (alert) g_disp.alert_until_ms = millis() + 60000;
  g_disp.dirty = true;
  g_disp.activity_ms = millis();
  xSemaphoreGive(g_disp_mutex);
#else
  (void)label; (void)text; (void)alert;
#endif
}

// ---- send configuration / counters ------------------------------------
struct SendState {
  jpeq_send::MeshConfig mesh;
  jpeq_send::AesEncrypt aes;
  // Primary channel (LiteFast preset name unless renamed, default
  // key AQ==): NodeInfo discovery broadcasts go out on it, and
  // reception must decode it too -- stock firmware sends the
  // Routing ACK for a PKI DM on the primary channel, never PKI
  // (mesh_rx.hpp RxChannel).  Without this the ACK was dropped,
  // pending-ACK never cleared, and the 240 s resend duplicated
  // every DM reply line (2026-12-14).
  jpeq_send::MeshConfig primary;
  jpeq_send::AesEncrypt primary_aes;
  bool primary_ready = false;
  bool mesh_ready = false;    // channel key usable (or AA== plaintext)
  bool plaintext = false;
  uint32_t freq_hz = 923000000;
  std::string gateway_id;
  std::string mqtt_topic;
  jpeq_send::PacketIdCounter packet_ids;  // random start + counter
  // counters
  uint32_t lora_ok = 0, lora_fail = 0, lora_disabled = 0;
  uint32_t mqtt_pub = 0, mqtt_drop = 0, mqtt_reconnects = 0;
  uint32_t discord_ok = 0, discord_fail = 0, discord_drop = 0;
  uint32_t cad_busy_events = 0, cad_cap_events = 0;
  volatile bool mqtt_up = false;
};
static SendState g_send;

static uint32_t next_packet_id() {
  // Random start (first call seeds from esp_random), then counter
  // increment: no repeated (from, id) within a boot.
  return g_send.packet_ids.next(esp_random());
}

static bool init_send_config() {
  uint32_t node = JPEQ_NODE_ID;
  if (node == 0) {
    // Node ID must not collide with the DC Report receiver (!d73f1fb8):
    // raw MAC low-32 derivation did collide on the spare unit
    // (2026-12-14, DCR channel sender name was overwritten by JPLT).
    // Derive from the full 48-bit MAC with a JPEQLITE-specific salt
    // (FNV-1a over MAC bytes + "JPEQLITE") so Lite is always a
    // distinct node from any Meshtastic-firmware node on the same
    // or sibling hardware.
    uint64_t mac = ESP.getEfuseMac();
    uint32_t h = 2166136261u;
    for (int i = 0; i < 6; i++) {
      h ^= static_cast<uint8_t>(mac >> (8 * i));
      h *= 16777619u;
    }
    for (const char* p = "JPEQLITE"; *p; p++) {
      h ^= static_cast<uint8_t>(*p);
      h *= 16777619u;
    }
    node = h;
    if (node == 0 || node == 0xFFFFFFFFu || node == 0xd73f1fb8u)
      node ^= 0x4A504C54u;  // "JPLT"
    Serial.printf("[send] mac=%012llx derived node=!%08x\n",
                  static_cast<unsigned long long>(mac), node);
  }
  g_send.mesh.from_node = node;
  g_send.mesh.channel_name = JPEQ_MESH_CHANNEL_NAME;
  g_send.gateway_id = jpeq_send::node_id_string(node);
  g_send.freq_hz = jpeq_send::jp_litefast_freq_hz(JPEQ_MESH_PRIMARY_NAME);
  auto result = jpeq_send::expand_psk(JPEQ_MESH_CHANNEL_KEY,
                                      g_send.mesh.key);
  switch (result) {
    case jpeq_send::PskResult::kOk:
      g_send.mesh_ready = g_send.aes.set_key(g_send.mesh.key.data(),
                                             g_send.mesh.key.size());
      break;
    case jpeq_send::PskResult::kPadded:
      Serial.println("[send] WARNING channel key padded/truncated to 16B "
                     "(Python form); check send_config.h");
      g_send.mesh_ready = g_send.aes.set_key(g_send.mesh.key.data(),
                                             g_send.mesh.key.size());
      break;
    case jpeq_send::PskResult::kNoEncryption:
      g_send.plaintext = true;
      g_send.mesh_ready = true;
      Serial.println("[send] WARNING channel key AA==: plaintext channel");
      break;
    default:
      g_send.mesh_ready = false;
      Serial.println("[send] channel key empty/invalid: LoRa+MQTT disabled");
      break;
  }
  g_send.mesh.hash =
      jpeq_send::channel_hash(g_send.mesh.channel_name, g_send.mesh.key);
  g_send.primary.from_node = node;
  g_send.primary.channel_name =
      JPEQ_MESH_PRIMARY_NAME[0] ? JPEQ_MESH_PRIMARY_NAME : "LiteFast";
  jpeq_send::expand_psk("AQ==", g_send.primary.key);
  g_send.primary.hash = jpeq_send::channel_hash(
      g_send.primary.channel_name, g_send.primary.key);
  g_send.primary.hop_limit = g_send.mesh.hop_limit;
  g_send.primary_ready = g_send.primary_aes.set_key(
      g_send.primary.key.data(), g_send.primary.key.size());
  g_send.mqtt_topic = jpeq_send::mqtt_topic(
      JPEQ_MQTT_TOPIC_PREFIX, g_send.mesh.channel_name, g_send.gateway_id);
  Serial.printf(
      "[send] node=%s channel=%s hash=0x%02x freq=%lu.%03lu MHz "
      "key=%s mqtt=%s discord=%s\n",
      g_send.gateway_id.c_str(), g_send.mesh.channel_name.c_str(),
      g_send.mesh.hash, (unsigned long)(g_send.freq_hz / 1000000),
      (unsigned long)((g_send.freq_hz % 1000000) / 1000),
      g_send.plaintext ? "none(AA==)" : g_send.mesh_ready ? "set" : "MISSING",
      JPEQ_MQTT_HOST[0] ? JPEQ_MQTT_HOST : "disabled",
      JPEQ_DISCORD_WEBHOOK[0] ? "set" : "disabled");
  return g_send.mesh_ready;
}

// ---- SX1262 driver (raw SPI; see src/send/sx1262_cmds.hpp) ------------
class Sx1262 {
 public:
  bool begin(uint32_t freq_hz) {
    params_.freq_hz = freq_hz;
    pinMode(kPinNss, OUTPUT);
    pinMode(kPinRst, OUTPUT);
    pinMode(kPinAntSw, OUTPUT);
    pinMode(kPinDio1, INPUT);
    pinMode(kPinBusy, INPUT);
    digitalWrite(kPinNss, HIGH);
    digitalWrite(kPinAntSw, HIGH);  // RX position
    digitalWrite(kPinRst, LOW);
    delay(2);
    digitalWrite(kPinRst, HIGH);
    if (!wait_busy(100)) return fail("BUSY stuck after reset");
    using namespace jpeq_send;
    CmdBuf b;
    // Init order mirrors RadioLib 8.0 SX126x::modSetup/config
    // (device-proven on this spare unit 2026-12-14: RadioLib
    // transmit state=0, scan 45 ms; the previous order left
    // XOSC_START_ERR 0x0020 set and CAD/TX never completed).
    if (!cmd(b, cmd_set_standby(b, false))) return fail("standby");
    if (device_errors() & 0x0020) {  // XOSC_START_ERR
      CmdBuf clr = {0x07, 0x00, 0x00};  // ClearDeviceErrors
      if (!cmd(clr, 3)) return fail("clear errors");
    }
    if (!cmd(b, cmd_set_dio3_tcxo(b, params_.tcxo_voltage_code)))
      return fail("tcxo");
    if (!cmd(b, cmd_set_buffer_base_address(b))) return fail("buffer base");
    if (!cmd(b, cmd_set_packet_type_lora(b))) return fail("packet type");
    if (!cmd(b, cmd_set_fallback_rc(b))) return fail("fallback");
    if (!cmd(b, cmd_set_cad_params(b, params_.sf))) return fail("cad params");
    if (!cmd(b, cmd_clear_irq(b))) return fail("clear irq");
    if (!cmd(b, cmd_set_dio_irq_params(b, 0, 0))) return fail("dio irq none");
    if (!cmd(b, cmd_calibrate(b))) return fail("calibrate");
    delay(5);
    if (!wait_busy(50)) return fail("calibrate busy");
    if (!cmd(b, cmd_set_regulator_dc_dc(b))) return fail("regulator");
    if (!cmd(b, cmd_set_modulation_params(b, params_)))
      return fail("modulation");
    if (!cmd(b, cmd_calibrate_image_jp(b))) return fail("cal image");
    if (!wait_busy(50)) return fail("cal image busy");
    if (!cmd(b, cmd_set_rf_frequency(b, params_.freq_hz)))
      return fail("frequency");
    if (!cmd(b, cmd_set_pa_config(b))) return fail("pa config");
    if (!cmd(b, cmd_set_tx_params(b, params_.power_dbm)))
      return fail("tx params");
    if (!cmd(b, cmd_set_packet_params(b, params_, 0)))
      return fail("packet params");
    uint16_t sw = sync_word_reg(params_.sync_word);
    uint8_t sw_data[2] = {static_cast<uint8_t>(sw >> 8),
                          static_cast<uint8_t>(sw & 0xFF)};
    if (!write_register(0x0740, sw_data, 2)) return fail("sync word");
    uint8_t ocp = ocp_reg_value(140.0f);
    if (!write_register(0x08E7, &ocp, 1)) return fail("ocp");
    if (!cmd(b, cmd_set_dio2_rf_switch(b))) return fail("dio2 rf switch");
    if (!cmd(b, cmd_set_standby(b, false))) return fail("standby rc");
    ready_ = true;
    rx_active_ = false;
    Serial.printf("[lora] SX1262 status=0x%02x err=0x%04x dio1=%d "
                  "busy=%d\n",
                  status(), device_errors(), digitalRead(kPinDio1),
                  digitalRead(kPinBusy));
    Serial.printf("[lora] SX1262 ready freq=%lu Hz SF%u BW%lu sync=0x%02x "
                  "power=%d dBm\n",
                  (unsigned long)params_.freq_hz, params_.sf,
                  (unsigned long)params_.bw_hz, params_.sync_word,
                  params_.power_dbm);
    return true;
  }

  bool ready() const { return ready_; }
  const jpeq_send::Sx1262Params& params() const { return params_; }

  // Carrier sense + buffer load + SetTx.  On success the packet is
  // on air; call tx_wait_done() for completion.  t4_us is stamped
  // immediately before the SetTx SPI command (latency T4).
  // cad_us accumulates channel-wait time (CAD + backoff).
  bool tx_start(const uint8_t* packet, size_t len, bool urgent,
                uint64_t& t4_us, uint32_t& cad_us) {
    cad_us = 0;
    if (!ready_ || len == 0 || len > 255) return false;
    rx_stop();
    using namespace jpeq_send;
    CmdBuf b;
    uint64_t cad_begin = now_us();
    // CAD with capped wait: EEW/J-ALERT at most ~500 ms of channel
    // wait, normal at most ~4 s, then transmit anyway (receiver
    // behaviour: bounded tries, then send; a warning that never
    // goes out is worse than a possible collision).
    uint32_t cap_ms = urgent ? 500 : 4000;
    digitalWrite(kPinAntSw, HIGH);  // RX for CAD
    for (;;) {
      if (!cmd(b, cmd_clear_irq(b))) return false;
      if (!cmd(b, cmd_set_dio_irq_params(
                      b, kIrqCadDone | kIrqCadDetected,
                      kIrqCadDone | kIrqCadDetected)))
        return false;
      if (!cmd(b, cmd_set_cad_params(b, params_.sf))) return false;
      if (!cmd(b, cmd_set_cad(b))) return false;
      if (!wait_dio1(200)) {
        Serial.printf("[lora] CAD timeout irq=0x%04x status=0x%02x "
                      "err=0x%04x dio1=%d busy=%d, transmitting anyway\n",
                      read_irq(), status(), device_errors(),
                      digitalRead(kPinDio1), digitalRead(kPinBusy));
        ++g_send.cad_cap_events;
        break;
      }
      uint16_t irq = read_irq();
      if (!(irq & kIrqCadDetected)) break;  // channel free
      ++g_send.cad_busy_events;
      uint32_t waited_ms =
          static_cast<uint32_t>((now_us() - cad_begin) / 1000);
      if (waited_ms >= cap_ms) {
        Serial.printf("[lora] CAD busy cap %lu ms reached, "
                      "transmitting anyway\n", (unsigned long)cap_ms);
        ++g_send.cad_cap_events;
        break;
      }
      uint32_t backoff = urgent ? 30 + esp_random() % 90
                                : 200 + esp_random() % 600;
      vTaskDelay(pdMS_TO_TICKS(backoff));
    }
    cad_us = static_cast<uint32_t>(now_us() - cad_begin);
    if (!cmd(b, cmd_set_standby(b, false))) return false;
    if (!cmd(b, cmd_set_packet_params(b, params_,
                                      static_cast<uint8_t>(len))))
      return false;
    if (!write_buffer(packet, len)) return false;
    if (!cmd(b, cmd_clear_irq(b))) return false;
    if (!cmd(b, cmd_set_dio_irq_params(b, kIrqTxDone | kIrqTimeout,
                                       kIrqTxDone | kIrqTimeout)))
      return false;
    digitalWrite(kPinAntSw, LOW);  // TX position
    size_t n = cmd_set_tx(b, 0);
    t4_us = now_us();  // T4: SetTx issued next
    if (!cmd(b, n)) {
      digitalWrite(kPinAntSw, HIGH);
      return false;
    }
    tx_len_ = len;
    return true;
  }

  // Wait for TxDone (T5).  Timeout is airtime + 3 s.
  bool tx_wait_done(uint64_t& t5_us) {
    double air = jpeq_send::airtime_ms(params_, tx_len_);
    uint32_t timeout_ms = static_cast<uint32_t>(air) + 3000;
    bool dio = wait_dio1(timeout_ms);
    t5_us = now_us();
    uint16_t irq = dio ? read_irq() : 0;
    jpeq_send::CmdBuf b;
    cmd(b, jpeq_send::cmd_clear_irq(b));
    cmd(b, jpeq_send::cmd_set_standby(b, false));
    digitalWrite(kPinAntSw, HIGH);
    if (!dio) {
      Serial.printf("[lora] TX timeout waiting DIO1 irq=0x%04x "
                    "status=0x%02x err=0x%04x busy=%d\n",
                    read_irq(), status(), device_errors(),
                    digitalRead(kPinBusy));
      return false;
    }
    if (irq & jpeq_send::kIrqTimeout) {
      Serial.println("[lora] TX timeout IRQ");
      return false;
    }
    return (irq & jpeq_send::kIrqTxDone) != 0;
  }

  uint8_t status() {
    jpeq_send::CmdBuf b;
    size_t n = jpeq_send::cmd_get_status(b);
    uint8_t resp[2] = {0, 0};
    if (!wait_busy(100)) return 0;
    SpiGuard guard;
    SPI.beginTransaction(spi_settings_);
    digitalWrite(kPinNss, LOW);
    for (size_t i = 0; i < n; ++i) resp[i] = SPI.transfer(b[i]);
    digitalWrite(kPinNss, HIGH);
    SPI.endTransaction();
    return resp[1];
  }

  uint16_t device_errors() {
    uint8_t resp[4] = {0, 0, 0, 0};
    if (!wait_busy(100)) return 0xFFFF;
    SpiGuard guard;
    SPI.beginTransaction(spi_settings_);
    digitalWrite(kPinNss, LOW);
    resp[0] = SPI.transfer(0x17);  // GetDeviceErrors
    resp[1] = SPI.transfer(0x00);
    resp[2] = SPI.transfer(0x00);
    resp[3] = SPI.transfer(0x00);
    digitalWrite(kPinNss, HIGH);
    SPI.endTransaction();
    return static_cast<uint16_t>((resp[2] << 8) | resp[3]);
  }

  // Continuous RX for DM/channel reception.  The TX task owns the
  // radio: it starts RX when idle, polls DIO1 between pacing
  // slices, and returns to standby before any TX, so an EEW chunk
  // is delayed by at most one packet read (~1 ms SPI).
  bool rx_start() {
    if (!ready_ || rx_active_) return ready_;
    using namespace jpeq_send;
    CmdBuf b;
    digitalWrite(kPinAntSw, HIGH);  // RX position
    if (!cmd(b, cmd_set_standby(b, false))) return false;
    if (!cmd(b, cmd_set_packet_params(b, params_, 255))) return false;
    if (!cmd(b, cmd_clear_irq(b))) return false;
    if (!cmd(b, cmd_set_dio_irq_params(
                    b, kIrqRxDone | kIrqCrcErr | kIrqHeaderErr,
                    kIrqRxDone | kIrqCrcErr | kIrqHeaderErr)))
      return false;
    if (!cmd(b, cmd_set_rx(b))) return false;
    rx_active_ = true;
    return true;
  }
  bool rx_active() const { return rx_active_; }
  void rx_stop() {
    if (!rx_active_) return;
    jpeq_send::CmdBuf b;
    cmd(b, jpeq_send::cmd_set_standby(b, false));
    rx_active_ = false;
  }
  // If a packet arrived, read it out and re-arm RX.  Returns length
  // (>0), 0 = nothing, -1 = CRC/header error (counted, dropped).
  int rx_poll(uint8_t* out, size_t cap, int16_t& rssi, int8_t& snr_x4) {
    if (!rx_active_ || digitalRead(kPinDio1) == LOW) return 0;
    using namespace jpeq_send;
    uint16_t irq = read_irq();
    CmdBuf b;
    cmd(b, cmd_clear_irq(b));
    if (irq & (kIrqCrcErr | kIrqHeaderErr)) {
      rx_active_ = false;
      rx_start();
      return -1;
    }
    if (!(irq & kIrqRxDone)) return 0;
    // Buffer status: payload length + start pointer.
    size_t n = cmd_get_rx_buffer_status(b);
    uint8_t resp[4] = {0, 0, 0, 0};
    if (!wait_busy(100)) return -1;
    {
      SpiGuard guard;
      SPI.beginTransaction(spi_settings_);
      digitalWrite(kPinNss, LOW);
      for (size_t i = 0; i < n; ++i) resp[i] = SPI.transfer(b[i]);
      digitalWrite(kPinNss, HIGH);
      SPI.endTransaction();
    }
    size_t len = resp[2];
    uint8_t offset = resp[3];
    if (len == 0 || len > cap) {
      rx_active_ = false;
      rx_start();
      return -1;
    }
    // Packet status: RssiPkt = -raw/2, SnrPkt = raw/4.
    n = cmd_get_packet_status(b);
    uint8_t ps[5] = {0, 0, 0, 0, 0};
    if (wait_busy(100)) {
      SpiGuard guard;
      SPI.beginTransaction(spi_settings_);
      digitalWrite(kPinNss, LOW);
      for (size_t i = 0; i < n; ++i) ps[i] = SPI.transfer(b[i]);
      digitalWrite(kPinNss, HIGH);
      SPI.endTransaction();
    }
    rssi = static_cast<int16_t>(-static_cast<int>(ps[2]) / 2);
    snr_x4 = static_cast<int8_t>(ps[3]);
    if (!wait_busy(100)) return -1;
    {
      SpiGuard guard;
      SPI.beginTransaction(spi_settings_);
      digitalWrite(kPinNss, LOW);
      SPI.transfer(0x1E);    // ReadBuffer
      SPI.transfer(offset);
      SPI.transfer(0x00);    // NOP
      for (size_t i = 0; i < len; ++i) out[i] = SPI.transfer(0x00);
      digitalWrite(kPinNss, HIGH);
      SPI.endTransaction();
    }
    rx_active_ = false;
    rx_start();  // re-arm immediately; next packet may follow
    return static_cast<int>(len);
  }

 private:
  bool fail(const char* what) {
    Serial.printf("[lora] SX1262 init failed at %s "
                  "(check Wio-SX1262 B2B connection)\n", what);
    ready_ = false;
    return false;
  }
  bool wait_busy(uint32_t timeout_ms) {
    uint32_t start = millis();
    while (digitalRead(kPinBusy) == HIGH) {
      if (millis() - start > timeout_ms) return false;
      delayMicroseconds(100);
    }
    return true;
  }
  bool wait_dio1(uint32_t timeout_ms) {
    uint32_t start = millis();
    while (digitalRead(kPinDio1) == LOW) {
      if (millis() - start > timeout_ms) return false;
      vTaskDelay(pdMS_TO_TICKS(1));
    }
    return true;
  }
  // One SPI command transaction under the shared bus mutex.  BUSY is
  // awaited before asserting NSS (datasheet requirement).
  bool cmd(const jpeq_send::CmdBuf& b, size_t n) {
    if (!wait_busy(100)) return false;
    SpiGuard guard;
    SPI.beginTransaction(spi_settings_);
    digitalWrite(kPinNss, LOW);
    for (size_t i = 0; i < n; ++i) SPI.transfer(b[i]);
    digitalWrite(kPinNss, HIGH);
    SPI.endTransaction();
    return true;
  }
  bool write_register(uint16_t addr, const uint8_t* data, size_t n) {
    if (!wait_busy(100)) return false;
    jpeq_send::CmdBuf head;
    size_t hn = jpeq_send::cmd_write_register_head(head, addr);
    SpiGuard guard;
    SPI.beginTransaction(spi_settings_);
    digitalWrite(kPinNss, LOW);
    for (size_t i = 0; i < hn; ++i) SPI.transfer(head[i]);
    for (size_t i = 0; i < n; ++i) SPI.transfer(data[i]);
    digitalWrite(kPinNss, HIGH);
    SPI.endTransaction();
    return true;
  }
  bool write_buffer(const uint8_t* data, size_t n) {
    if (!wait_busy(100)) return false;
    SpiGuard guard;
    SPI.beginTransaction(spi_settings_);
    digitalWrite(kPinNss, LOW);
    SPI.transfer(0x0E);  // WriteBuffer
    SPI.transfer(0x00);  // offset
    for (size_t i = 0; i < n; ++i) SPI.transfer(data[i]);
    digitalWrite(kPinNss, HIGH);
    SPI.endTransaction();
    return true;
  }
  uint16_t read_irq() {
    jpeq_send::CmdBuf b;
    size_t n = jpeq_send::cmd_get_irq_status(b);
    uint8_t resp[4] = {0, 0, 0, 0};
    if (!wait_busy(100)) return 0;
    SpiGuard guard;
    SPI.beginTransaction(spi_settings_);
    digitalWrite(kPinNss, LOW);
    for (size_t i = 0; i < n; ++i) resp[i] = SPI.transfer(b[i]);
    digitalWrite(kPinNss, HIGH);
    SPI.endTransaction();
    return static_cast<uint16_t>((resp[2] << 8) | resp[3]);
  }

  jpeq_send::Sx1262Params params_;
  SPISettings spi_settings_{2000000, MSBFIRST, SPI_MODE0};  // RadioLib default
  bool ready_ = false;
  bool rx_active_ = false;
  size_t tx_len_ = 0;
};
static Sx1262 g_radio;

// ---- queued-copy mirrors (0.2.20 restart survival) ----------------------
// The mirrors track exactly what sits in the Discord/MQTT queues
// so housekeep can persist them; on boot they are re-queued.
// Matching on removal is by content (oldest match), which is the
// queue order for identical copies.  Every change marks the
// persisted state dirty; housekeep writes it within a second
// (not during EEW handling), so a panic in that second can still
// lose a just-queued copy -- recorded here, not hidden.
struct CopyMirrorLock {
  bool held = false;
  // ok() is false only when the mutex exists but could not be
  // taken: callers must then skip the mirror access entirely.
  // The 0.2.20 form fell through and touched the mirrors
  // unguarded on timeout, racing the other mirror users.
  bool ok() const { return held || g_copy_mirror_mutex == nullptr; }
  CopyMirrorLock() {
    if (g_copy_mirror_mutex &&
        xSemaphoreTake(g_copy_mirror_mutex, pdMS_TO_TICKS(1000)) ==
            pdTRUE)
      held = true;
  }
  ~CopyMirrorLock() {
    if (held) xSemaphoreGive(g_copy_mirror_mutex);
  }
};
static volatile uint32_t g_mirror_lock_timeouts = 0;
static void discord_mirror_add(const char* text, bool urgent) {
  CopyMirrorLock lock;
  if (!lock.ok()) { ++g_mirror_lock_timeouts; return; }
  if (g_discord_mirror.size() <
      jpeq_lite::state_store::kMaxDiscordCopies)
    g_discord_mirror.push_back({urgent, text});
  mark_persist_dirty();
}
static void discord_mirror_remove(const char* text, bool urgent) {
  CopyMirrorLock lock;
  if (!lock.ok()) { ++g_mirror_lock_timeouts; return; }
  for (auto it = g_discord_mirror.begin();
       it != g_discord_mirror.end(); ++it)
    if (it->urgent == urgent && it->text == text) {
      g_discord_mirror.erase(it);
      break;
    }
  mark_persist_dirty();
}
static void mqtt_mirror_add(int prio, const char* topic,
                            const uint8_t* data, std::size_t len,
                            bool front = false) {
  CopyMirrorLock lock;
  if (!lock.ok()) { ++g_mirror_lock_timeouts; return; }
  jpeq_lite::state_store::MqttCopyPersist copy;
  copy.priority = prio;
  copy.topic = topic;
  copy.data.assign(data, data + len);
  if (front)
    g_mqtt_mirror.insert(g_mqtt_mirror.begin(), std::move(copy));
  else if (g_mqtt_mirror.size() <
           jpeq_lite::state_store::kMaxMqttCopies)
    g_mqtt_mirror.push_back(std::move(copy));
  mark_persist_dirty();
}
static void mqtt_mirror_remove(int prio, const char* topic,
                               const uint8_t* data, std::size_t len) {
  CopyMirrorLock lock;
  if (!lock.ok()) { ++g_mirror_lock_timeouts; return; }
  for (auto it = g_mqtt_mirror.begin(); it != g_mqtt_mirror.end();
       ++it)
    if (it->priority == prio && it->topic == topic &&
        it->data.size() == len &&
        std::memcmp(it->data.data(), data, len) == 0) {
      g_mqtt_mirror.erase(it);
      break;
    }
  mark_persist_dirty();
}

// ---- MQTT uplink task ---------------------------------------------------
// Bounded envelope queue; the TX task only enqueues (never waits on
// the broker), so MQTT failure cannot delay LoRa.  Reconnect with
// exponential backoff 1 s -> 60 s; keepalive 60 s, PINGREQ after
// 30 s idle.  QoS 0 like Python.  While disconnected, envelopes
// queue (urgent evicts the oldest on overflow); Python drops when
// its client is down, queueing here is the deliberate improvement
// for EEW, bounded so memory stays fixed.
struct MqttJob {
  uint16_t len;
  uint8_t prio;
  char topic[96];  // per-job: channel, PKI and relay topics differ
  uint8_t data[320];
};
static QueueHandle_t g_mqtt_queue = nullptr;

static bool mqtt_enqueue_inner(const std::vector<uint8_t>& envelope,
                               int prio,
                               const std::string& topic) {
  if (!cfg_snapshot().use_mqtt) return false;  // USE_MQTT
  if (!JPEQ_MQTT_HOST[0] || envelope.size() > sizeof(MqttJob::data)) {
    if (JPEQ_MQTT_HOST[0]) {
      ++g_send.mqtt_drop;
      copy_health_outcome(g_mqtt_health,
                          jpeqlite_ops::CopyOutcome::kDrop,
                          prio <= 3);
    }
    return false;
  }
  MqttJob job;
  job.len = static_cast<uint16_t>(envelope.size());
  job.prio = static_cast<uint8_t>(prio);
  std::snprintf(job.topic, sizeof(job.topic), "%s",
                topic.empty() ? g_send.mqtt_topic.c_str()
                              : topic.c_str());
  std::memcpy(job.data, envelope.data(), envelope.size());
  if (xQueueSend(g_mqtt_queue, &job, 0) == pdTRUE) {
    copy_health_queued(g_mqtt_health, prio <= 3);
    mqtt_mirror_add(prio, job.topic, job.data, job.len);
    return true;
  }
  if (prio <= 3) {  // J/L, EEW, tsunami copy: evict and retry
    // Drain and pick the oldest non-urgent copy to sacrifice;
    // an emergency copy is never dropped while a routine copy
    // waits (evict_index_for_urgent, routing.hpp).
    // Retained drain buffer (0.2.19): mqtt_enqueue runs only
    // in the TX task (send_chunk / relay_tx_due), so one
    // retained buffer needs no lock and no per-overflow
    // allocation or job copies through a growing vector.
    static std::vector<MqttJob> held;
    held.clear();
    if (held.capacity() < 8) held.reserve(8);
    MqttJob tmp;
    while (held.size() < 8 &&
           xQueueReceive(g_mqtt_queue, &tmp, 0) == pdTRUE)
      held.push_back(tmp);
    if (!held.empty()) {
      int prios[8];
      for (size_t i = 0; i < held.size(); ++i) prios[i] = held[i].prio;
      int victim = jpeq_send::evict_index_for_urgent(prios,
                                                     held.size());
      ++g_send.mqtt_drop;
      copy_health_dequeued(g_mqtt_health);
      copy_health_outcome(g_mqtt_health,
                          jpeqlite_ops::CopyOutcome::kDrop,
                          held[victim].prio <= 3);
      mqtt_mirror_remove(held[victim].prio, held[victim].topic,
                         held[victim].data, held[victim].len);
      persist_logf(LogLvl::kWarn,
                   "[mqtt] queue full: evicted prio=%d copy for "
                   "urgent prio=%d (drops=%lu)",
                   held[victim].prio, prio,
                   (unsigned long)g_send.mqtt_drop);
      for (size_t i = 0; i < held.size(); ++i)
        if (static_cast<int>(i) != victim)
          xQueueSend(g_mqtt_queue, &held[i], 0);
      if (xQueueSend(g_mqtt_queue, &job, 0) == pdTRUE) {
        copy_health_queued(g_mqtt_health, prio <= 3);
        mqtt_mirror_add(prio, job.topic, job.data, job.len);
        return true;
      }
    }
  }
  ++g_send.mqtt_drop;
  copy_health_outcome(g_mqtt_health,
                      jpeqlite_ops::CopyOutcome::kDrop, prio <= 3);
  persist_logf(LogLvl::kWarn,
               "[mqtt] queue full: dropped prio=%d copy "
               "(drops=%lu)",
               prio, (unsigned long)g_send.mqtt_drop);
  return false;
}

// Enqueue entrance containment: an allocation failure here drops
// this MQTT copy only (recorded), never the LoRa chunk or the
// TX task.
static bool mqtt_enqueue(const std::vector<uint8_t>& envelope, int prio,
                         const std::string& topic = "") {
  bool queued = false;
  if (!run_contained("mqtt-enqueue", [&] {
        queued = mqtt_enqueue_inner(envelope, prio, topic);
      })) {
    ++g_send.mqtt_drop;
    copy_health_outcome(g_mqtt_health,
                        jpeqlite_ops::CopyOutcome::kDrop, prio <= 3);
    return false;
  }
  return queued;
}

static void mqtt_task(void*) {
  if (g_safe_mode) {
    // Copies stay queued (mirrors stay on flash); the broker
    // connection is non-emergency work and stays down.
    for (;;) { ++g_alive_mqtt; vTaskDelay(pdMS_TO_TICKS(1000)); }
  }
  WiFiClient plain;
  WiFiClientSecure tls;
  tls.useBuiltinCACertBundle();  // verify broker (SMTP/Discord form)
  Client* client = JPEQ_MQTT_TLS ? static_cast<Client*>(&tls)
                                 : static_cast<Client*>(&plain);
  uint32_t backoff_ms = 1000;
  // Stagger the first connect past the EEW WebSockets and the
  // first fetch cycle so boot-time handshakes do not pile up.
  uint64_t next_try_ms = millis() + 7000;
  uint64_t last_io_ms = 0;
  bool connected = false;
  for (;;) {
    ++g_alive_mqtt;
    if (!cfg_snapshot().use_mqtt) {  // USE_MQTT off: stay disconnected
      if (connected) {
        client->stop(); connected = false; g_send.mqtt_up = false;
      }
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!JPEQ_MQTT_HOST[0]) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (WiFi.status() != WL_CONNECTED) {
      if (connected) { client->stop(); connected = false; g_send.mqtt_up = false; }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!connected) {
      if (millis() < next_try_ms) {
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
      }
      client->stop();
      bool ok = false;
      if (JPEQ_MQTT_TLS) {
        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
        // Held fetch sessions are TLS contexts too; handshaking
        // next to them starves mbedTLS (PSA -141, 2026-12-15/16).
        close_all_fetch_sessions_locked();
        tls_reserve_release();
        ok = tls.connect(JPEQ_MQTT_HOST, JPEQ_MQTT_PORT);
        tls_reserve_acquire();
        xSemaphoreGive(g_tls_mutex);
      } else {
        ok = plain.connect(JPEQ_MQTT_HOST, JPEQ_MQTT_PORT, 3000);
      }
      if (ok) {
        auto conn = jpeq_send::mqtt_connect(g_send.gateway_id,
                                            JPEQ_MQTT_USER,
                                            JPEQ_MQTT_PASS, 60);
        ok = client->write(conn.data(), conn.size()) == conn.size();
      }
      if (ok) {
        uint8_t resp[4];
        size_t got = 0;
        uint32_t start = millis();
        while (got < 4 && millis() - start < 3000) {
          if (client->available() > 0) {
            int c = client->read();
            if (c >= 0) resp[got++] = static_cast<uint8_t>(c);
          } else {
            vTaskDelay(pdMS_TO_TICKS(5));
          }
        }
        ok = jpeq_send::mqtt_connack_rc(resp, got) == 0;
        if (!ok)
          Serial.printf("[mqtt] CONNACK rc=%d\n",
                        jpeq_send::mqtt_connack_rc(resp, got));
      }
      if (ok) {
        connected = true;
        g_send.mqtt_up = true;
        ++g_send.mqtt_reconnects;
        backoff_ms = 1000;
        last_io_ms = millis();
        Serial.printf("[mqtt] connected %s:%d topic=%s\n", JPEQ_MQTT_HOST,
                      JPEQ_MQTT_PORT, g_send.mqtt_topic.c_str());
        persist_log(LogLvl::kInfo, "[mqtt] connected");
      } else {
        client->stop();
        next_try_ms = millis() + jpeq_fetch::reconnectStaggerMs(
            backoff_ms, esp_random(), 2000);
        Serial.printf("[mqtt] connect failed, retry in %lu ms\n",
                      (unsigned long)backoff_ms);
        backoff_ms = backoff_ms < 60000 ? backoff_ms * 2 : 60000;
      }
      continue;
    }
    // Connected: drain incoming (PINGRESP etc.), publish queued.
    while (client->available() > 0) client->read();
    if (!client->connected()) {
      connected = false;
      g_send.mqtt_up = false;
      client->stop();
      next_try_ms = millis() + backoff_ms;
      Serial.println("[mqtt] disconnected");
      persist_log(LogLvl::kWarn, "[mqtt] disconnected");
      continue;
    }
    MqttJob job;
    if (xQueueReceive(g_mqtt_queue, &job, pdMS_TO_TICKS(100)) == pdTRUE) {
      note_processing(kProcMqtt);
      // The mirror entry leaves when the copy is taken; a failed
      // write re-queues it at the front and re-adds the mirror.
      mqtt_mirror_remove(job.prio, job.topic, job.data, job.len);
      std::vector<uint8_t> pub;
      bool built = run_contained("mqtt-publish-build", [&] {
        pub = jpeq_send::mqtt_publish(
            job.topic[0] ? job.topic : g_send.mqtt_topic, job.data,
            job.len);
      });
      if (built &&
          client->write(pub.data(), pub.size()) == pub.size()) {
        ++g_send.mqtt_pub;
        copy_health_dequeued(g_mqtt_health);
        copy_health_outcome(g_mqtt_health,
                            jpeqlite_ops::CopyOutcome::kSuccess,
                            job.prio <= 3);
        last_io_ms = millis();
      } else {
        // Partial write possible; requeue at front (same packet_id,
        // receivers dedup) and reconnect.
        xQueueSendToFront(g_mqtt_queue, &job, 0);
        mqtt_mirror_add(job.prio, job.topic, job.data, job.len,
                        true);
        copy_health_outcome(g_mqtt_health,
                            jpeqlite_ops::CopyOutcome::kFailure,
                            job.prio <= 3);
        connected = false;
        g_send.mqtt_up = false;
        client->stop();
        next_try_ms = millis() + backoff_ms;
        Serial.println("[mqtt] publish write failed, reconnecting");
        persist_logf(LogLvl::kWarn,
                     "[mqtt] publish FAILED reason=write prio=%d "
                     "len=%u pub=%lu drop=%lu; requeued, "
                     "reconnecting",
                     job.prio, job.len,
                     (unsigned long)g_send.mqtt_pub,
                     (unsigned long)g_send.mqtt_drop);
      }
      continue;
    }
    if (millis() - last_io_ms > 30000) {
      auto ping = jpeq_send::mqtt_pingreq();
      if (client->write(ping.data(), ping.size()) == ping.size()) {
        last_io_ms = millis();
      } else {
        connected = false;
        g_send.mqtt_up = false;
        client->stop();
        next_try_ms = millis() + backoff_ms;
      }
    }
  }
}

// ---- Discord webhook task -----------------------------------------------
// Own queue/task like Python's _discord_worker: POST
// {"content": chunk}, 1950-char split, urgent 2 attempts, success
// 200/204, 10 s timeout.  HTTPS verified with the built-in CA
// bundle (useBuiltinCACertBundle, same form as SMTP/MQTT TLS);
// the webhook URL itself is the secret.
struct DiscordJob {
  char text[2048];  // combined EEW/EQ post fits (1950-char split)
  uint8_t urgent;
};
static QueueHandle_t g_discord_queue = nullptr;

// DROP reasons are returned for the [tx] log so a missing
// Discord copy is explainable: disabled / no-webhook / dedup /
// queue-full (2026-12-22 audit; was a bare DROP).
static bool discord_enqueue_inner(const std::string& text, bool urgent,
                                  bool skip_dedup,
                                  const char** drop_reason) {
  auto drop = [&](const char* why) {
    if (drop_reason) *drop_reason = why;
    return false;
  };
  if (!cfg_snapshot().enable_discord)
    return drop("disabled");  // ENABLE_DISCORD
  if (!JPEQ_DISCORD_WEBHOOK[0]) return drop("no-webhook");
  // Discord-side 15 s duplicate suppression, separate from LoRa
  // (Python _is_recent_duplicate with route key "discord").
  static std::vector<std::pair<std::string, int64_t>> recent;
  int64_t now = now_epoch_sec();
  int64_t dedup_window = cfg_snapshot().duplicate_suppress_sec;
  recent.erase(std::remove_if(recent.begin(), recent.end(),
                              [&](const auto& r) {
                                return now - r.second > dedup_window;
                              }),
               recent.end());
  if (!skip_dedup) {
    for (const auto& r : recent)
      if (r.first == text) return drop("dedup");
  }
  DiscordJob job;
  std::snprintf(job.text, sizeof(job.text), "%s", text.c_str());
  job.urgent = urgent ? 1 : 0;
  bool queued = xQueueSend(g_discord_queue, &job, 0) == pdTRUE;
  if (!queued && urgent) {
    // Evict the oldest non-urgent copy; only when both queued
    // copies are urgent does the oldest urgent copy go
    // (evict_index_for_urgent).  The evicted copy is logged
    // with its head so a missing Discord line is explainable.
    // Retained drain buffer (0.2.19): discord_enqueue runs
    // only in the TX task.  Queue depth is 2; the old drain
    // bound of 4 copied 2 KiB jobs through a growing vector
    // on every urgent eviction.
    static std::vector<DiscordJob> held;
    held.clear();
    if (held.capacity() < 2) held.reserve(2);
    DiscordJob tmp;
    while (held.size() < 2 &&
           xQueueReceive(g_discord_queue, &tmp, 0) == pdTRUE)
      held.push_back(tmp);
    if (!held.empty()) {
      int prios[2];
      for (size_t i = 0; i < held.size(); ++i)
        prios[i] = held[i].urgent ? 1 : 7;
      int victim = jpeq_send::evict_index_for_urgent(prios,
                                                     held.size());
      ++g_send.discord_drop;
      copy_health_dequeued(g_discord_health);
      copy_health_outcome(g_discord_health,
                          jpeqlite_ops::CopyOutcome::kDrop,
                          held[victim].urgent != 0);
      discord_mirror_remove(held[victim].text,
                            held[victim].urgent != 0);
      char head[81];
      std::snprintf(head, sizeof(head), "%.80s", held[victim].text);
      for (char* c = head; *c; ++c)
        if (*c == '\n' || *c == '\r') *c = ' ';
      Serial.printf("[discord] evicted %s copy for urgent: %s\n",
                    held[victim].urgent ? "urgent" : "non-urgent",
                    head);
      persist_logf(LogLvl::kWarn,
                   "[discord] dropped reason=evicted-by-urgent "
                   "evicted_urgent=%d head=%s",
                   held[victim].urgent, head);
      for (size_t i = 0; i < held.size(); ++i)
        if (static_cast<int>(i) != victim)
          xQueueSend(g_discord_queue, &held[i], 0);
      queued = xQueueSend(g_discord_queue, &job, 0) == pdTRUE;
    }
  }
  if (!queued) {
    ++g_send.discord_drop;
    copy_health_outcome(g_discord_health,
                        jpeqlite_ops::CopyOutcome::kDrop, urgent);
    return drop("queue-full");
  }
  copy_health_queued(g_discord_health, urgent);
  discord_mirror_add(job.text, urgent);
  // Dedup is recorded only once actually queued: recording
  // before the queue send marked a dropped copy as sent and
  // suppressed its repeat (2026-12-22 audit).
  if (!skip_dedup) {
    recent.push_back({text, now});
    if (recent.size() > 64) recent.erase(recent.begin());
  }
  if (drop_reason) *drop_reason = "";
  return true;
}

// Enqueue entrance containment: an allocation failure here drops
// this Discord copy only (recorded with its urgency), never the
// LoRa chunk that follows it in send_chunk or the TX task.
// Disabled/no-webhook/dedup drops are not outcome failures: they
// are configuration or duplicate suppression, judged separately
// in build_test_message.
static bool discord_enqueue(const std::string& text, bool urgent,
                            bool skip_dedup = false,
                            const char** drop_reason = nullptr) {
  bool queued = false;
  if (!run_contained("discord-enqueue", [&] {
        queued =
            discord_enqueue_inner(text, urgent, skip_dedup,
                                  drop_reason);
      })) {
    ++g_send.discord_drop;
    copy_health_outcome(g_discord_health,
                        jpeqlite_ops::CopyOutcome::kDrop, urgent);
    if (drop_reason) *drop_reason = "alloc";
    return false;
  }
  return queued;
}

// One Discord job's connection, reused across its chunks so a
// multi-chunk post pays one TLS handshake instead of one per
// chunk (each old per-chunk handshake also closed the held
// fetch sessions, forcing the next polling cycle to
// re-handshake: two heap churns per chunk).  Closed at job end;
// no Discord TLS context is held idle between jobs, so the
// fetch budget is unchanged outside a post.
struct DiscordSession {
  WiFiClientSecure tls;
  WiFiClient plain;
  bool open = false;
  Client* client(bool use_tls) {
    return use_tls ? static_cast<Client*>(&tls)
                   : static_cast<Client*>(&plain);
  }
  void close() {
    tls.stop();
    plain.stop();
    open = false;
  }
};

// fail_reason/fail_detail (when given) name the failure for
// the persistent log: connect (detail = TLS lastError, -141 is
// heap OOM), write, http (detail = status), no-response.
static bool discord_post_once(DiscordSession& session,
                              const jpeq_send::WebhookUrl& url,
                              const std::string& chunk,
                              const char** fail_reason,
                              int* fail_detail) {
  auto fail = [&](const char* why, int detail) {
    if (fail_reason) *fail_reason = why;
    if (fail_detail) *fail_detail = detail;
    return false;
  };
  std::string body = jpeq_send::discord_body(chunk);
  std::string head = jpeq_send::discord_http_head(url, body.size());
  Client* client = session.client(url.tls);
  if (session.open && !client->connected()) session.close();
  if (!session.open) {
    bool ok;
    if (url.tls) {
      session.tls.useBuiltinCACertBundle();
      // Heap ~23 KiB free with fetch sessions held; third TLS
      // handshake fails (discord_ok=0). Close fetch sessions
      // first, same remedy as anomaly mail.
      close_all_fetch_sessions();
      xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
      tls_reserve_release();
      ok = session.tls.connect(url.host.c_str(), url.port);
      tls_reserve_acquire();
      xSemaphoreGive(g_tls_mutex);
    } else {
      ok = session.plain.connect(url.host.c_str(), url.port, 5000);
    }
    if (!ok) {
      // Third context next to both EEW WebSockets: a -141 here
      // defers this Discord job only; the EEW sockets stay up
      // and an urgent copy retries once (discord_task).
      int tls_err = 0;
      if (url.tls) {
        char err[64] = "";
        tls_err = session.tls.lastError(err, sizeof(err));
        log_tls_oom_job_defers(tls_err, "discord");
      }
      Serial.printf("[discord] connect FAILED tls_err=%d heap=%lu\n",
                    tls_err, (unsigned long)ESP.getFreeHeap());
      session.close();  // failed handshake must not leak its context
      return fail("connect", tls_err);
    }
    session.open = true;
  }
  if (client->write(reinterpret_cast<const uint8_t*>(head.data()),
                    head.size()) != head.size() ||
      client->write(reinterpret_cast<const uint8_t*>(body.data()),
                    body.size()) != body.size()) {
    session.close();
    return fail("write", 0);
  }
  // Drain the whole response (head + framed body) so the
  // connection can carry the next chunk.  Any framing doubt
  // closes the session; the status already read still counts.
  std::string resp;
  uint32_t start = millis();
  jpeq_fetch::HttpResponseHead rhead;
  size_t head_len = 0;
  bool head_done = false;
  while (millis() - start < 10000) {
    while (client->available() > 0) {
      int c = client->read();
      if (c < 0) break;
      resp.push_back(static_cast<char>(c));
      if (resp.size() > jpeq_fetch::kHttpMaxHeadBytes + 65536) break;
    }
    if (!head_done &&
        jpeq_fetch::parseHttpResponseHead(resp.data(), resp.size(),
                                          rhead, head_len) ==
            jpeq_fetch::HttpParseResult::kOk) {
      head_done = true;
    }
    if (head_done) {
      const size_t have = resp.size() - head_len;
      if (rhead.status == 204 || rhead.status == 304 ||
          (rhead.content_length >= 0 &&
           have >= static_cast<size_t>(rhead.content_length))) {
        break;
      }
      if (rhead.chunked) {
        jpeq_fetch::ChunkedDecoder decoder(65536);
        std::string sink;
        if (decoder.feed(
                reinterpret_cast<const uint8_t*>(resp.data() + head_len),
                have, sink) == jpeq_fetch::ChunkedDecoder::Result::kDone)
          break;
      }
      if (rhead.content_length < 0 && !rhead.chunked) break;
    }
    if (resp.size() > jpeq_fetch::kHttpMaxHeadBytes + 65536) break;
    if (!client->connected() && client->available() == 0) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  int status = jpeq_send::http_status_code(resp);
  const bool reusable = head_done && !rhead.connection_close &&
                        (rhead.status == 204 || rhead.status == 304 ||
                         rhead.chunked || rhead.content_length >= 0) &&
                        client->connected();
  if (!reusable) session.close();
  if (status == 200 || status == 204) return true;
  Serial.printf("[discord] POST status=%d\n", status);
  return fail(status == 0 ? "no-response" : "http", status);
}

static void discord_task(void*) {
  if (g_safe_mode) {
    for (;;) { ++g_alive_discord; vTaskDelay(pdMS_TO_TICKS(1000)); }
  }
  auto url = jpeq_send::parse_webhook_url(JPEQ_DISCORD_WEBHOOK);
  for (;;) {
    ++g_alive_discord;
    DiscordJob job;
    if (xQueueReceive(g_discord_queue, &job, pdMS_TO_TICKS(500)) !=
        pdTRUE)
      continue;
    note_processing(kProcDiscord);
    discord_mirror_remove(job.text, job.urgent != 0);
    if (!url.ok || WiFi.status() != WL_CONNECTED) {
      ++g_send.discord_drop;
      copy_health_dequeued(g_discord_health);
      copy_health_outcome(g_discord_health,
                          jpeqlite_ops::CopyOutcome::kDrop,
                          job.urgent != 0);
      const char* why = !url.ok ? "webhook-invalid" : "wifi-down";
      Serial.printf("[discord] dropped reason=%s\n", why);
      persist_logf(LogLvl::kWarn, "[discord] dropped reason=%s",
                   why);
      continue;
    }
    // Non-urgent copies wait (bounded) for a roomier heap
    // rather than failing a third-context handshake and
    // closing the fetch sessions; urgent copies never wait.
    if (url.tls) heap_guard_wait(job.urgent != 0, 20000, "discord");
    // Hold the non-emergency TLS slot for the whole post: fetch
    // waits (bounded, EEW-abandoning) instead of handshaking a
    // third context next to this one, and the fetch sessions are
    // closed before the Discord handshake inside
    // discord_post_once.  Emergency copies never wait for the
    // slot; they take it.
    if (url.tls) g_discord_tls_active = true;
    std::vector<std::string> chunks;
    if (!run_contained("discord-split", [&] {
          chunks = jpeq_send::discord_split(job.text);
        })) {
      g_discord_tls_active = false;
      ++g_send.discord_drop;
      copy_health_dequeued(g_discord_health);
      copy_health_outcome(g_discord_health,
                          jpeqlite_ops::CopyOutcome::kDrop,
                          job.urgent != 0);
      continue;
    }
    bool all_ok = true;
    const char* fail_reason = "";
    int fail_detail = 0;
    int fail_chunk = -1;
    DiscordSession session;
    for (size_t i = 0; i < chunks.size(); ++i) {
      int attempts = job.urgent ? 2 : 1;  // urgent retries once
      bool ok = false;
      for (int a = 0; a < attempts && !ok; ++a) {
        // Post entrance containment: allocation failure in the
        // body/head/response buffers fails this chunk (recorded
        // below), never the Discord task.
        ok = false;
        run_contained("discord-post", [&] {
          ok = discord_post_once(session, url, chunks[i],
                                 &fail_reason, &fail_detail);
        });
        if (!ok && fail_reason[0] == '\0') fail_reason = "alloc";
        if (!ok && a + 1 < attempts) vTaskDelay(pdMS_TO_TICKS(1000));
      }
      if (!ok) {
        all_ok = false;
        if (fail_chunk < 0) fail_chunk = static_cast<int>(i);
      }
      if (i + 1 < chunks.size()) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    session.close();
    g_discord_tls_active = false;
    if (all_ok) ++g_send.discord_ok; else ++g_send.discord_fail;
    copy_health_dequeued(g_discord_health);
    copy_health_outcome(
        g_discord_health,
        all_ok ? jpeqlite_ops::CopyOutcome::kSuccess
               : jpeqlite_ops::CopyOutcome::kFailure,
        job.urgent != 0);
    Serial.printf("[discord] POST %s chunks=%lu heap=%lu\n", all_ok ? "ok" : "FAILED", (unsigned long)chunks.size(), (unsigned long)ESP.getFreeHeap());
    if (all_ok) {
      persist_logf(LogLvl::kInfo, "[discord] POST ok chunks=%lu",
                   (unsigned long)chunks.size());
    } else {
      char head[81];
      std::snprintf(head, sizeof(head), "%.80s", job.text);
      for (char* c = head; *c; ++c)
        if (*c == '\n' || *c == '\r') *c = ' ';
      persist_logf(LogLvl::kWarn,
                   "[discord] POST FAILED reason=%s detail=%d "
                   "chunk=%d/%lu urgent=%d ok=%lu fail=%lu "
                   "drop=%lu head=%s",
                   fail_reason, fail_detail, fail_chunk + 1,
                   (unsigned long)chunks.size(), job.urgent,
                   (unsigned long)g_send.discord_ok,
                   (unsigned long)g_send.discord_fail,
                   (unsigned long)g_send.discord_drop, head);
    }
  }
}

// ---- transmit -----------------------------------------------------------
// One chunk out: build packet once, LoRa SetTx first, enqueue the
// MQTT/Discord copies while the packet is on air, then wait TxDone.
// The final Japanese guard already ran upstream in the pipeline.
struct TxHeld {
  jpeq_lite::SendItem item;
  uint64_t seq = 0;
  bool has_lat = false;
  jpeq_send::LatencyRecord lat;
};
static bool send_chunk(TxHeld& held);  // explicit: Arduino prototype gen
// Dictionary-unknown recording/mailing, defined with the mail
// section below (2026-12-17).
static void unknown_word_check_text(const std::string& source,
                                    const std::string& line);

static void send_packet(const std::vector<uint8_t>& data, uint32_t to_node,
                        bool want_ack, bool urgent, bool to_mqtt,
                        const char* what, uint64_t& t4_us,
                        uint64_t& t5_us, uint32_t& cad_us,
                        uint32_t& packet_id_out, bool& lora_ok,
                        const std::array<uint8_t, 32>* dm_key = nullptr,
                        int mqtt_prio = 4) {
  packet_id_out = next_packet_id();
  t4_us = 0;
  t5_us = 0;
  cad_us = 0;
  lora_ok = false;
  if (!g_send.mesh_ready) {
    ++g_send.lora_disabled;
    t4_us = now_us();
    return;
  }
  // PKI DM: channel hash 0, encrypted to the requester's public
  // key, with an MQTT copy on the PKI topic (same packet_id and
  // ciphertext) so an MQTT-only requester receives the reply.
  // Plain DM/channel: channel PSK packet.
  std::vector<uint8_t> packet;
  if (dm_key) {
    packet = jpeq_send::build_pki_air_packet(
        g_send.mesh.from_node, to_node, packet_id_out, want_ack, data,
        dm_key->data(), g_send.mesh.hop_limit);
  } else {
    packet = jpeq_send::build_air_packet(g_send.mesh, g_send.aes,
                                         to_node, packet_id_out,
                                         want_ack, data);
  }
  if (packet.empty()) {
    Serial.printf("[tx] %s oversize, LoRa/MQTT skipped\n", what);
    t4_us = now_us();
    return;
  }
  bool started = false;
  if (!cfg_snapshot().use_lora) {  // USE_LORA off: MQTT/Discord only
    ++g_send.lora_disabled;
  } else if (g_radio.ready()) {
    started = g_radio.tx_start(packet.data(), packet.size(), urgent,
                               t4_us, cad_us);
    if (!started) {
      ++g_send.lora_fail;
      Serial.printf("[tx] %s LoRa TX start failed id=%08lx\n", what,
                    (unsigned long)packet_id_out);
    }
  } else {
    ++g_send.lora_disabled;
  }
  if (t4_us == 0) t4_us = now_us();
  // MQTT copy enqueued while LoRa is on air (same packet_id/cipher).
  if (to_mqtt) {
    if (dm_key) {
      auto envelope = jpeq_send::build_pki_envelope(
          g_send.mesh.from_node, to_node, packet_id_out, want_ack,
          g_send.mesh.hop_limit, packet.data() + 16,
          packet.size() - 16, jpeq_send::pki_public_key(),
          g_send.gateway_id);
      mqtt_enqueue(envelope, mqtt_prio,
                   jpeq_send::mqtt_topic(JPEQ_MQTT_TOPIC_PREFIX, "PKI",
                                         g_send.gateway_id));
    } else {
      auto envelope = jpeq_send::build_envelope(
          g_send.mesh, to_node, packet_id_out, packet.data() + 16,
          packet.size() - 16, g_send.gateway_id);
      mqtt_enqueue(envelope, mqtt_prio);
    }
  }
  if (started) {
    lora_ok = g_radio.tx_wait_done(t5_us);
    if (lora_ok) ++g_send.lora_ok; else ++g_send.lora_fail;
  }
}

// Returns the LoRa result (testall per-pattern accounting).
static bool send_chunk(TxHeld& held) {
  const auto& item = held.item;
  int kind = static_cast<int>(item.kind);
  bool urgent = jpeq_send::is_urgent_kind(kind, item.priority);
  bool has_target = !item.target.empty();
  jpeq_send::Route route = jpeq_send::route_for(kind, has_target);
  if (item.lora_only) {  // testall: LoRa reception test only
    route.mqtt = false;
    route.discord = false;
  }
  uint32_t to_node = 0xFFFFFFFFu;
  if (has_target) {
    to_node = jpeq_send::parse_node_id(item.target);
    if (to_node == 0) {
      Serial.printf("[tx] bad DM target %s, chunk dropped\n",
                    item.target.c_str());
      return false;
    }
  }
  uint64_t t4 = 0, t5 = 0;
  uint32_t cad_us = 0, packet_id = 0;
  bool lora_ok = false;
  bool discord_queued = false;
  const char* discord_drop_reason = "";
  if (item.text.size() <= 231) {
    auto data = jpeq_send::build_data_text(item.text);
    // Discord copy enqueued first: the queue send is non-blocking
    // (microseconds), and the Discord task then works during the
    // LoRa airtime instead of after it.  MQTT copy is enqueued
    // inside send_packet right after SetTx, same reasoning.
    if (route.discord && !item.discord_skip)
      discord_queued = discord_enqueue(
          item.discord_text.empty() ? item.text : item.discord_text,
          jpeq_send::discord_urgent_for_priority(item.priority),
          item.skip_dedup || item.discord_skip_dedup,
          &discord_drop_reason);
    send_packet(data, to_node, has_target, urgent, route.mqtt, "chunk",
                t4, t5, cad_us, packet_id, lora_ok,
                item.dm_key ? &*item.dm_key : nullptr,
                item.priority);  // MQTT copy keeps the rank
    if (has_target && packet_id != 0) {
      // wantAck DM reply tracking (Python v3.9 _dm_ack_register).
      PendingAck entry;
      entry.packet_id = packet_id;
      entry.target = item.target;
      entry.text = item.text;
      entry.dm_key = item.dm_key;
      entry.resends = item.dm_resends;
      entry.sent_at_sec = static_cast<double>(now_epoch_sec());
      if (xSemaphoreTake(g_ack_mutex, portMAX_DELAY) == pdTRUE) {
        if (g_pending_ack.size() < 64) g_pending_ack.push_back(entry);
        xSemaphoreGive(g_ack_mutex);
      }
    }
  } else {
    Serial.printf("[tx] chunk %lu bytes exceeds LoRa budget, "
                  "Discord only\n", (unsigned long)item.text.size());
    t4 = now_us();
    if (route.discord && !item.discord_skip)
      discord_queued = discord_enqueue(
          item.discord_text.empty() ? item.text : item.discord_text,
          jpeq_send::discord_urgent_for_priority(item.priority),
          item.skip_dedup || item.discord_skip_dedup,
          &discord_drop_reason);
  }
  g_last_tx_ms = millis();
  char discord_state[32];
  if (discord_queued) {
    std::snprintf(discord_state, sizeof(discord_state), "Q");
  } else if (discord_drop_reason[0]) {
    std::snprintf(discord_state, sizeof(discord_state), "DROP:%s",
                  discord_drop_reason);
  } else {
    std::snprintf(discord_state, sizeof(discord_state), "DROP");
  }
  char clk[16];
  clock_string(clk, sizeof(clk));
  if (has_target)
    Serial.printf("[tx] DM reply sent mode=%s to=%s id=%08lx "
                  "lora=%s\n",
                  item.dm_key ? "PKI" : "plain", item.target.c_str(),
                  (unsigned long)packet_id,
                  lora_ok ? "OK" : "FAIL");
  int64_t send_ms = now_epoch_ms();
  long long wait_s = item.queued_epoch_sec > 0
                         ? (long long)(now_epoch_sec() -
                                       item.queued_epoch_sec)
                         : -1;
  Serial.printf(
      "[tx %s prio=%d kind=%d id=%08lx tg=%lu chunk=%u/%u "
      "wait_s=%lld send_ms=%lld lora=%s mqtt=%s discord=%s "
      "cad_ms=%lu] %s\n",
      clk, item.priority, kind, (unsigned long)packet_id,
      (unsigned long)item.tg_id, item.chunk_index + 1,
      item.chunk_count, wait_s, (long long)send_ms,
      lora_ok ? "OK" : g_radio.ready() ? "FAIL" : "DISABLED",
      item.lora_only ? "SKIP" : !JPEQ_MQTT_HOST[0] ? "OFF" : "Q",
      item.lora_only ? "SKIP"
                     : !JPEQ_DISCORD_WEBHOOK[0] ? "OFF"
                                                : discord_state,
      (unsigned long)(cad_us / 1000), item.text.c_str());
  persist_logf(lora_ok ? LogLvl::kInfo : LogLvl::kWarn,
               "[tx] prio=%d kind=%d id=%08lx tg=%lu chunk=%u/%u "
               "wait_s=%lld send_ms=%lld lora=%s mqtt=%s "
               "discord=%s %s",
               item.priority, kind, (unsigned long)packet_id,
               (unsigned long)item.tg_id, item.chunk_index + 1,
               item.chunk_count, wait_s, (long long)send_ms,
               lora_ok ? "OK" : g_radio.ready() ? "FAIL" : "DISABLED",
               item.lora_only ? "SKIP"
                              : !JPEQ_MQTT_HOST[0] ? "OFF" : "Q",
               item.lora_only
                   ? "SKIP"
                   : !JPEQ_DISCORD_WEBHOOK[0] ? "OFF"
                                              : discord_state,
               item.text.c_str());
  char label[96];
  std::snprintf(label, sizeof(label), "TX %s prio%d LoRa:%s MQTT:%s "
                "Discord:%s id=%08lx",
                clk, item.priority, lora_ok ? "OK" : "NG",
                item.lora_only ? "SKIP"
                               : !JPEQ_MQTT_HOST[0] ? "OFF" : "Q",
                item.lora_only ? "SKIP"
                               : !JPEQ_DISCORD_WEBHOOK[0] ? "OFF"
                                                          : "Q",
                (unsigned long)packet_id);
  display_note_tx(label, item.text.c_str(),
                  item.priority <= 1 ? 2 : urgent ? 1 : 0);
  if (held.has_lat) {
    held.lat.t4 = t4;
    held.lat.t5 = t5;
    held.lat.cad_us = cad_us;
    held.lat.packet_id = packet_id;
    held.lat.complete = true;
    latency_complete(held.lat);
  }
  return lora_ok;
}

// ---- testall (all-pattern LoRa test, 2026-12-14) ------------------
// TX-task side: per-pattern result logging, completion, and
// abort/stop (drop held + still-queued chunks of the run).  The
// builder task (testall_build_task, below) renders and queues.
static void testall_progress_log() {
  if (!g_testall_active || !g_testall_mutex) return;
  std::vector<std::string> lines;
  bool done = false;
  int sent = 0, total = 0, ok = 0;
  if (xSemaphoreTake(g_testall_mutex, portMAX_DELAY) == pdTRUE) {
    if (g_testall.queued_all) {
      for (size_t i = 0; i < g_testall.names.size(); ++i) {
        if (!g_testall.logged[i] && g_testall.total[i] > 0 &&
            g_testall.sent[i] >= g_testall.total[i]) {
          g_testall.logged[i] = 1;
          char buf[160];
          std::snprintf(
              buf, sizeof(buf),
              "[testall] pattern %lu/%lu %s chunks=%d result=%s",
              (unsigned long)(i + 1),
              (unsigned long)g_testall.names.size(),
              g_testall.names[i].c_str(), g_testall.total[i],
              g_testall.ok[i] == g_testall.total[i] ? "OK" : "FAIL");
          lines.push_back(buf);
        }
      }
      done = g_testall.sent_chunks >= g_testall.total_chunks;
      sent = g_testall.sent_chunks;
      total = g_testall.total_chunks;
      ok = g_testall.ok_chunks;
    }
    xSemaphoreGive(g_testall_mutex);
  }
  for (const auto& line : lines) {
    Serial.println(line.c_str());
    persist_log(LogLvl::kInfo, line.c_str());
  }
  if (done) {
    g_testall_active = false;
    Serial.printf("[testall] done sent=%d/%d ok=%d\n", sent, total,
                  ok);
    persist_logf(LogLvl::kInfo, "[testall] done sent=%d/%d ok=%d",
                 sent, total, ok);
  }
}

// Drop the run's remaining chunks (held set owned by the caller,
// pipeline queue under its mutex) and close the run.  `reason` is
// "EEW" (urgent traffic preempts: remaining examples are
// cancelled, not queued behind the EEW, mirroring pacetest) or
// "stop" (testall stop / qclear).
static void testall_abort(std::vector<TxHeld>& held,
                          const char* reason) {
  uint32_t run = 0;
  int sent = 0, total = 0;
  if (g_testall_mutex &&
      xSemaphoreTake(g_testall_mutex, portMAX_DELAY) == pdTRUE) {
    run = g_testall.run;
    sent = g_testall.sent_chunks;
    total = g_testall.total_chunks;
    xSemaphoreGive(g_testall_mutex);
  }
  // Close the run BEFORE removing queued chunks: the builder
  // re-checks g_testall_active inside g_pipeline_mutex before
  // each offer, so either it offers first and the removal below
  // catches that chunk, or it sees the run closed and offers
  // nothing.  (Builder runs on its own task since 2026-12-14.)
  g_testall_active = false;
  g_testall_stop_requested = false;
  size_t held_before = held.size();
  held.erase(std::remove_if(held.begin(), held.end(),
                            [run](const TxHeld& h) {
                              return h.item.test_run == run;
                            }),
             held.end());
  int dropped_held = static_cast<int>(held_before - held.size());
  int dropped_queued = 0;
  if (g_pipeline && g_pipeline_mutex &&
      xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
    dropped_queued = g_pipeline->remove_test_run(run);
    xSemaphoreGive(g_pipeline_mutex);
  }
  g_held_chunks = held.size();
  Serial.printf("[testall] %s sent=%d/%d dropped_held=%d "
                "dropped_queued=%d\n",
                std::strcmp(reason, "EEW") == 0
                    ? "ABORTED (EEW)"
                    : "stopped by command",
                sent, total, dropped_held, dropped_queued);
  persist_logf(LogLvl::kWarn,
               "[testall] %s sent=%d/%d dropped_held=%d "
               "dropped_queued=%d",
               reason, sent, total, dropped_held, dropped_queued);
}

static void send_nodeinfo() {
  const uint8_t* pub = jpeq_send::pki_public_key();
  auto data = jpeq_send::build_data_nodeinfo_with_key(
      g_send.gateway_id, JPEQ_NODE_LONG_NAME, JPEQ_NODE_SHORT_NAME,
      81, pub, pub ? 32 : 0);  // hw_model SEEED_XIAO_S3
  uint64_t t4 = 0, t5 = 0;
  uint32_t cad = 0, id = 0;
  bool ok = false;
  send_packet(data, 0xFFFFFFFFu, false, false, true, "nodeinfo", t4,
              t5, cad, id, ok);
  Serial.printf("[tx] NodeInfo %s id=%08lx\n", ok ? "OK" : "NG",
                (unsigned long)id);
  // Official firmware broadcasts NodeInfo on the PRIMARY channel.
  // Lite's channel copy above is invisible to nodes without the
  // JPEQLITE channel configured (2026-12-14: Cardputer primary
  // LiteFast did not list !3c65039e), so also broadcast on the
  // primary LiteFast channel (default key AQ==) for discovery.
  if (g_radio.ready() && cfg_snapshot().use_lora &&
      g_send.primary_ready) {
    const jpeq_send::MeshConfig& primary = g_send.primary;
    uint32_t pid = next_packet_id();
    auto packet = jpeq_send::build_air_packet(
        primary, g_send.primary_aes, 0xFFFFFFFFu, pid, false, data);
    uint64_t t4p = 0, t5p = 0;
    uint32_t cadp = 0;
    bool started = !packet.empty() &&
                   g_radio.tx_start(packet.data(), packet.size(),
                                    false, t4p, cadp);
    bool okp = started && g_radio.tx_wait_done(t5p);
    if (okp) ++g_send.lora_ok; else ++g_send.lora_fail;
    Serial.printf("[tx] NodeInfo primary %s id=%08lx hash=0x%02x\n",
                  okp ? "OK" : "NG", (unsigned long)pid, primary.hash);
  }
}

// ---- Meshtastic relay (rebroadcast; src/send/relay.hpp) --------------
// TX task owns the engine and the radio.  A queued relay is popped
// only when no urgent chunk is held, so a queued EEW/J-ALERT
// always goes first; the relay CAD cap is the urgent 500 ms cap so
// a busy channel cannot hold the TX task (and a just-arrived EEW)
// for the normal 4 s.  Relayed packets also get a gateway MQTT
// uplink (known channel hash or PKI only; via_mqtt packets are
// never re-uplinked, unknown hashes cannot be named truthfully).
static void relay_snapshot_update() {
  if (g_relay_mutex &&
      xSemaphoreTake(g_relay_mutex, pdMS_TO_TICKS(2)) == pdTRUE) {
    g_relay_snapshot = g_relay.counters();
    g_relay_queue_depth = static_cast<uint32_t>(g_relay.queue_size());
    g_relay_enabled_snapshot = g_relay.enabled();
    xSemaphoreGive(g_relay_mutex);
  }
}

static const char* relay_decision_name(jpeq_send::RelayDecision d) {
  using D = jpeq_send::RelayDecision;
  switch (d) {
    case D::kQueued: return "queued";
    case D::kDisabled: return "disabled";
    case D::kMalformed: return "malformed";
    case D::kOwn: return "own";
    case D::kDmToUs: return "dm-to-us";
    case D::kHopExhausted: return "hop-exhausted";
    case D::kNextHopOther: return "next-hop-other";
    case D::kDuplicate: return "duplicate";
    case D::kCancelledOurs: return "cancelled-ours";
    case D::kQueueFull: return "queue-full";
  }
  return "?";
}

// verbose: relaytest injections log every decision; real RX logs
// only queued/cancelled (the rest is in the relay counters).
static void relay_on_rx(const RxRaw& raw, bool verbose) {
  auto cfg = cfg_snapshot();
  g_relay.set_enabled(cfg.enable_relay && cfg.use_lora);
  auto decision = g_relay.on_rx(raw.data, raw.len, raw.snr_x4,
                                esp_random(), millis());
  relay_snapshot_update();
  if (verbose ||
      decision == jpeq_send::RelayDecision::kQueued ||
      decision == jpeq_send::RelayDecision::kCancelledOurs) {
    uint32_t from = 0, id = 0;
    if (raw.len >= 16) {
      std::memcpy(&from, raw.data + 4, 4);
      std::memcpy(&id, raw.data + 8, 4);
    }
    Serial.printf("[relay] %s from=%s id=%08lx hop=%d queue=%lu\n",
                  relay_decision_name(decision),
                  jpeq_send::node_id_string(from).c_str(),
                  (unsigned long)id,
                  raw.len >= 16 ? (raw.data[12] & 0x07) : -1,
                  (unsigned long)g_relay.queue_size());
  }
}

// Transmit one due relay if any.  Returns true when a relay was
// attempted (the TX task then loops, re-checking urgent chunks).
static bool relay_tx_due() {
  std::vector<uint8_t> packet;
  uint32_t from = 0, id = 0;
  if (!g_relay.pop_due(millis(), packet, from, id)) return false;
  uint64_t t4 = 0, t5 = 0;
  uint32_t cad_us = 0;
  bool started = g_radio.ready() &&
                 g_radio.tx_start(packet.data(), packet.size(),
                                  true /* 500 ms CAD cap */, t4, cad_us);
  bool ok = false;
  if (started) ok = g_radio.tx_wait_done(t5);
  g_relay.note_tx_result(ok);
  // Gateway MQTT uplink of the relayed packet.
  if (packet.size() >= 16 && !(packet[12] & 0x10)) {  // not via_mqtt
    std::string channel_id;
    if (packet[13] == 0) channel_id = "PKI";
    else if (packet[13] == g_send.mesh.hash)
      channel_id = g_send.mesh.channel_name;
    else if (packet[13] == g_send.primary.hash)
      channel_id = g_send.primary.channel_name;
    if (!channel_id.empty()) {
      auto envelope = jpeq_send::build_relay_envelope(
          packet.data(), packet.size(), channel_id,
          g_send.gateway_id);
      mqtt_enqueue(envelope, 4,
                   jpeq_send::mqtt_topic(JPEQ_MQTT_TOPIC_PREFIX,
                                         channel_id,
                                         g_send.gateway_id));
    } else {
      Serial.printf("[relay] MQTT uplink skipped, unknown hash "
                    "0x%02x\n", packet[13]);
    }
  }
  relay_snapshot_update();
  g_last_tx_ms = millis();
  Serial.printf("[relay] tx from=%s id=%08lx hop_after=%d lora=%s "
                "cad_ms=%lu\n",
                jpeq_send::node_id_string(from).c_str(),
                (unsigned long)id,
                packet.size() >= 16 ? (packet[12] & 0x07) : -1,
                ok ? "OK" : "FAIL", (unsigned long)(cad_us / 1000));
  persist_logf(ok ? LogLvl::kInfo : LogLvl::kWarn,
               "[relay] tx from=%s id=%08lx lora=%s",
               jpeq_send::node_id_string(from).c_str(),
               (unsigned long)id, ok ? "OK" : "FAIL");
  return true;
}

static void tx_task(void*) {
  std::vector<TxHeld> held;
  held.reserve(64);
  // Retained pick view (0.2.19 panic audit): building this
  // vector fresh on every 5 ms TX loop slice while pacing
  // held a normal chunk meant ~1600 allocations per 8 s
  // pacing interval, in the send path, for a read-only view.
  std::vector<jpeq_send::HeldChunk> held_view;
  held_view.reserve(64);
  uint64_t held_seq = 0;
  uint64_t next_allowed_ms = 0;
  // Python v3.6 case 2: own NodeInfo (with public key) first at
  // +300 s, then every 6 h.
  uint64_t next_nodeinfo_ms = millis() + 300000;
  uint64_t next_radio_retry_ms = 0;
  uint64_t next_ack_sweep_ms = millis() + 10000;
  jpeq_send::PaceTest pace;  // pacetest scheduler (pace_test.hpp)
  size_t last_queue_size = 0;
  for (;;) {
    ++g_alive_tx;
    // Synthetic relay injection (serial relaytest): same engine
    // path as a radio reception, for spare-unit verification
    // without a second node.
    {
      RxRaw injected;
      while (g_relay_inject_queue &&
             xQueueReceive(g_relay_inject_queue, &injected, 0) ==
                 pdTRUE)
        run_contained("relay-inject",
                      [&] { relay_on_rx(injected, true); });
    }
    // pacetest start/stop requests (serial).  The scheduler lives
    // here in the TX task; see pace_test.hpp for the contract.
    {
      PaceRequest req;
      while (g_pace_queue &&
             xQueueReceive(g_pace_queue, &req, 0) == pdTRUE) {
        if (req.stop) {
          if (pace.active())
            Serial.printf("[pace] stopped by command sent=%d/%d\n",
                          pace.sent(), pace.total());
          pace.stop();
        } else {
          char clk[16];
          clock_string(clk, sizeof(clk));
          std::string tag(clk);  // HH:MM:SS -> HHMMSS run tag
          tag.erase(std::remove(tag.begin(), tag.end(), ':'),
                    tag.end());
          pace.start({req.total, req.interval_ms}, millis(), tag);
          Serial.printf("[pace] start run=%s n=%d interval_ms=%lu\n",
                        tag.c_str(), req.total,
                        (unsigned long)req.interval_ms);
          persist_logf(LogLvl::kInfo, "[pace] start n=%d interval=%lu",
                       req.total, (unsigned long)req.interval_ms);
        }
      }
    }
    // Radio (re)init: at boot and every 60 s while absent.  Runs in
    // the TX task so radio access stays single-threaded.
    if (!g_radio.ready() && g_send.mesh_ready &&
        millis() >= next_radio_retry_ms) {
      if (!g_radio.begin(g_send.freq_hz))
        next_radio_retry_ms = millis() + 60000;
    }
    // Drain the pipeline queue into the held set (bounded).  This is
    // what lets a queued EEW preempt pacing: it is seen within one
    // pacing slice, not after the normal tail expires.
    size_t queue_now = last_queue_size;
    if (xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(100)) ==
        pdTRUE) {
      queue_now = g_pipeline->queue_size();
      xSemaphoreGive(g_pipeline_mutex);
    }
    bool queue_grew = queue_now > last_queue_size;
    while (held.size() < 64 || queue_grew) {
      queue_grew = false;  // one extra pop per growth check
      std::optional<jpeq_lite::SendItem> item;
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        item = g_pipeline->pop();
        xSemaphoreGive(g_pipeline_mutex);
      }
      if (!item) break;
      TxHeld h;
      h.item = *item;
      h.seq = ++held_seq;
      if (jpeq_send::is_urgent_kind(static_cast<int>(item->kind),
                                    item->priority)) {
        jpeq_send::LatencyRecord rec;
        if (latency_pop_pending(rec)) {
          rec.t3 = now_us();  // send task picked the chunk
          h.lat = rec;
          h.has_lat = true;
        }
      }
      held.push_back(std::move(h));
    }
    if (xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(100)) ==
        pdTRUE) {
      last_queue_size = g_pipeline->queue_size();
      xSemaphoreGive(g_pipeline_mutex);
    }
    g_held_chunks = held.size();
    bool urgent_held = false;
    for (const auto& h : held)
      if (h.item.interrupt) urgent_held = true;
    // pacetest never blocks EEW: abort the run (remaining chunks
    // cancelled) as soon as an urgent chunk is held or EEW
    // processing is active, before anything else is sent.
    if (pace.active() &&
        pace.poll(millis(), urgent_held || eew_active_now()) ==
            jpeq_send::PaceTest::Poll::kAbortedEew) {
      Serial.printf("[pace] ABORTED (EEW) sent=%d/%d\n", pace.sent(),
                    pace.total());
      persist_logf(LogLvl::kWarn, "[pace] aborted by EEW sent=%d/%d",
                   pace.sent(), pace.total());
    }
    // testall never blocks EEW either: urgent held traffic (or
    // satellite EEW processing) aborts the run before anything
    // else is sent; `testall stop` drops the remainder the same
    // way.  A chunk already on air is the only delay, as with
    // pacetest.  Normal traffic simply overtakes testall chunks
    // by priority and the run continues after it.
    if (g_testall_active && (urgent_held || eew_active_now()))
      testall_abort(held, "EEW");
    else if (g_testall_active && g_testall_stop_requested)
      testall_abort(held, "stop");
    else
      g_testall_stop_requested = false;
    testall_progress_log();
    if (!held.empty()) {
      held_view.clear();
      for (const auto& h : held)
        held_view.push_back(
            {h.item.priority, h.seq, h.item.interrupt});
      int pick = jpeq_send::pick_next(held_view.data(),
                                      held_view.size(), millis(),
                                      next_allowed_ms);
      if (pick >= 0) {
        TxHeld chunk = std::move(held[pick]);
        held.erase(held.begin() + pick);
        g_held_chunks = held.size();
        bool chunk_ok = false;
        note_processing(kProcTx);
        if (!run_contained("tx-chunk", [&] {
              chunk_ok = send_chunk(chunk);
            })) {
          persist_logf(LogLvl::kWarn,
                       "[alloc] tx chunk dropped prio=%d "
                       "kind=tx-chunk reason=alloc",
                       chunk.item.priority);
        }
        // Network (ported JPEQ) path flows as-is, but a
        // dictionary-unknown word in it is recorded and mailed
        // for dictionary correction (2026-12-17, YNGMT).
        // Satellite lines carry the [DCR] tag / are recorded on
        // the satellite path; DM replies and testall excluded.
        if (chunk.item.target.empty() && chunk.item.test_run == 0 &&
            chunk.item.text.find("[DCR]") == std::string::npos)
          unknown_word_check_text("JPEQ(インターネット側)",
                                  chunk.item.text);
        if (chunk.item.test_run != 0 &&
            xSemaphoreTake(g_testall_mutex, portMAX_DELAY) ==
                pdTRUE) {
          if (chunk.item.test_run == g_testall.run &&
              chunk.item.test_pattern >= 0 &&
              chunk.item.test_pattern <
                  static_cast<int>(g_testall.names.size())) {
            ++g_testall.sent[chunk.item.test_pattern];
            if (chunk_ok) ++g_testall.ok[chunk.item.test_pattern];
            ++g_testall.sent_chunks;
            if (chunk_ok) ++g_testall.ok_chunks;
          }
          xSemaphoreGive(g_testall_mutex);
        }
        testall_progress_log();
        next_allowed_ms =
            millis() +
            jpeq_send::pacing_after_chunk(
                chunk.item.interrupt,
                static_cast<int>(chunk.item.kind),
                chunk.item.chunk_index + 1 >=
                    chunk.item.chunk_count,
                static_cast<uint32_t>(
                    cfg_snapshot().tx_pacing_normal_ms),
                static_cast<uint32_t>(
                    cfg_snapshot().tx_pacing_urgent_ms));
        continue;
      }
    }
    // Direct jobs (Routing ACK/NAK, NodeInfo): prompt, but an
    // urgent held chunk always goes first.  A primary-channel job
    // must not wait on the own channel being usable.
    if (!urgent_held && g_radio.ready() &&
        (g_send.mesh_ready || g_send.primary_ready)) {
      TxDirect job;
      if (xQueueReceive(g_direct_queue, &job, 0) == pdTRUE) {
        std::vector<uint8_t> data(job.data, job.data + job.len);
        uint64_t t4 = 0, t5 = 0;
        uint32_t cad = 0, id = 0;
        bool ok = false;
        if (job.channel == 1) {
          // Primary LiteFast copy (dm_rx_policy.hpp): LoRa only,
          // no MQTT copy -- the MQTT envelope/topic is the own
          // JPEQLITE channel's, as with the primary NodeInfo
          // broadcast in send_nodeinfo().
          id = next_packet_id();
          if (cfg_snapshot().use_lora && g_send.primary_ready) {
            auto packet = jpeq_send::build_air_packet(
                g_send.primary, g_send.primary_aes, job.to_node, id,
                job.want_ack != 0, data);
            bool started = !packet.empty() &&
                           g_radio.tx_start(packet.data(),
                                            packet.size(), false, t4,
                                            cad);
            ok = started && g_radio.tx_wait_done(t5);
            if (ok) ++g_send.lora_ok; else ++g_send.lora_fail;
          } else {
            ++g_send.lora_disabled;
          }
        } else {
          send_packet(data, job.to_node, job.want_ack != 0, false,
                      true, job.what, t4, t5, cad, id, ok);
        }
        Serial.printf("[tx] %s -> %s %s id=%08lx ch=%s\n", job.what,
                      jpeq_send::node_id_string(job.to_node).c_str(),
                      ok ? "OK" : "NG", (unsigned long)id,
                      job.channel ? "primary" : "own");
        persist_logf(LogLvl::kInfo, "[tx] %s -> %s %s ch=%s",
                     job.what,
                     jpeq_send::node_id_string(job.to_node).c_str(),
                     ok ? "OK" : "NG",
                     job.channel ? "primary" : "own");
        next_allowed_ms = millis() + 1000;
        continue;
      }
    }
    // pacetest chunk: below due normal chunks and direct jobs,
    // above relay; bypasses normal pacing (the interval is the
    // measurement).  Broadcast on JPEQLITE, no MQTT/Discord copy,
    // so the receiver count is LoRa-only.
    if (pace.active() && !urgent_held && g_radio.ready() &&
        g_send.mesh_ready &&
        pace.poll(millis(), false) ==
            jpeq_send::PaceTest::Poll::kSend) {
      std::string text = pace.text();
      int index = pace.index();
      uint64_t due = pace.due_ms();
      uint64_t t4 = 0, t5 = 0;
      uint32_t cad = 0, id = 0;
      bool ok = false;
      uint64_t send_ms = millis();
      send_packet(jpeq_send::build_data_text(text), 0xFFFFFFFFu,
                  false, false, false, "pace", t4, t5, cad, id, ok);
      char clk[16];
      clock_string(clk, sizeof(clk));
      Serial.printf("[pace %s] %d/%d id=%08lx lora=%s cad_ms=%lu "
                    "late_ms=%lld\n",
                    clk, index, pace.total(), (unsigned long)id,
                    ok ? "OK" : "FAIL", (unsigned long)(cad / 1000),
                    (long long)(static_cast<int64_t>(send_ms) -
                                static_cast<int64_t>(due)));
      bool done = pace.note_sent(send_ms, ok);
      if (done) {
        Serial.printf("[pace] done sent=%d/%d failed=%d "
                      "late_max_ms=%llu\n",
                      pace.sent(), pace.total(), pace.failed(),
                      (unsigned long long)pace.late_max_ms());
        persist_logf(LogLvl::kInfo,
                     "[pace] done sent=%d/%d failed=%d",
                     pace.sent(), pace.total(), pace.failed());
      }
      next_allowed_ms = millis() + 1000;
      continue;
    }
    // Relay rebroadcast: due contention delay elapsed and no
    // urgent chunk held (EEW priority).  Pacing does not hold a
    // relay (mesh timeliness), but a relay does push the normal
    // pacing horizon out by 1 s like a direct job.
    if (jpeq_send::relay_may_transmit(urgent_held) &&
        g_radio.ready() && g_send.mesh_ready && relay_tx_due()) {
      next_allowed_ms = millis() + 1000;
      continue;
    }
    // DM ACK timeout sweep (Python: 240 s, one resend).
    if (millis() >= next_ack_sweep_ms) {
      next_ack_sweep_ms = millis() + 10000;
      std::vector<PendingAck> expired;
      double now_sec = static_cast<double>(now_epoch_sec());
      if (xSemaphoreTake(g_ack_mutex, portMAX_DELAY) == pdTRUE) {
        for (size_t i = 0; i < g_pending_ack.size();) {
          if (now_sec - g_pending_ack[i].sent_at_sec > 240.0) {
            expired.push_back(g_pending_ack[i]);
            g_pending_ack.erase(g_pending_ack.begin() + i);
          } else {
            ++i;
          }
        }
        xSemaphoreGive(g_ack_mutex);
      }
      for (const auto& entry : expired) {
        if (entry.resends >= 1) {
          Serial.printf("[dm] delivery failed (ACK timeout), giving "
                        "up: %s\n", entry.text.c_str());
          continue;
        }
        Serial.printf("[dm] ACK timeout, resending once: %s\n",
                      entry.text.c_str());
        if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
          g_pipeline->offer_dm_lines({entry.text}, entry.target,
                                     entry.dm_key, now_epoch_sec(),
                                     entry.resends + 1);
          xSemaphoreGive(g_pipeline_mutex);
        }
      }
    }
    // Idle: own NodeInfo broadcast (key distribution).
    if (g_radio.ready() && g_send.mesh_ready &&
        (g_nodeinfo_request || millis() >= next_nodeinfo_ms) &&
        millis() >= next_allowed_ms) {
      g_nodeinfo_request = false;
      send_nodeinfo();
      next_nodeinfo_ms = millis() + 6ull * 3600 * 1000;
      next_allowed_ms = millis() + 3000;
      continue;
    }
    // LoRa RX for DM/channel reception while pacing/idle.  One
    // packet read per slice; urgent chunks were handled above, so
    // EEW delay from RX is bounded by that read (~1 ms).
    if (g_radio.ready() && g_send.mesh_ready) {
      g_radio.rx_start();
      RxRaw raw;
      int16_t rssi = 0;
      int8_t snr_x4 = 0;
      int n = g_radio.rx_poll(raw.data, sizeof(raw.data), rssi, snr_x4);
      if (n > 0) {
        raw.len = static_cast<uint16_t>(n);
        raw.rssi = rssi;
        raw.snr_x4 = snr_x4;
        relay_on_rx(raw, false);  // rebroadcast decision, raw packet
        if (xQueueSend(g_rx_queue, &raw, 0) != pdTRUE)
          Serial.println("[rx] queue full, packet dropped");
        continue;
      }
      if (n < 0) ++g_lora_rx_bad;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ---- DM query reception (Python parity, 2026-12-13) -------------------
// LoRa RX (TX task) -> raw queue -> this task (priority below TX, so
// parsing can never delay EEW).  DM in -> DM out only; channel text
// is never answered.  Reply lines go through the pipeline at
// priority 90 with the requester's key when known (PKI), else plain
// channel-key DM (Python fallback).  wantAck replies are tracked;
// routing error / 240 s timeout resends once (Python v3.9).

static std::string jst_now_display() {
  return jpeq_lite::formatJst(now_epoch_sec(), true);
}

// Snapshot Lite state into DM reply inputs (English resolved here).
// Caller holds g_dm_mutex.  Trackers fill from network fetch and
// satellite-observed reports; empty state replies follow the
// Python empty forms.
static jpeq_lite::DmState dm_state_snapshot() {
  jpeq_lite::DmState st;
  st.eq_history = g_dm_history.eq();
  st.tsu_history = g_dm_history.tsu();
  const auto& renderer = g_pipeline->net_renderer();
  for (const auto& [area_code, kinds] : g_weather.allAreas()) {
    const char* en = nullptr;
    uint32_t url_code = 0;
    if (!jpeq_lite::weatherAreaEn(area_code, &en, &url_code) || !en)
      continue;  // Python skips areas outside MONITORED_AREAS
    jpeq_lite::DmWxArea area;
    area.area_en = en;
    for (const auto& k : kinds) {
      jpeq_lite::DmWxKind kind;
      char code[8];
      std::snprintf(code, sizeof(code), "%02d", k.code);
      kind.code = code;
      kind.lv = jpeq_lite::warningLevelFromCode(k.code);
      const char* kind_en = jpeq_lite::warningKindEn(k.code);
      kind.en = kind_en ? kind_en
                        : "UNK WARNING (code:" + std::string(code) + ")";
      if (k.issuedEpoch > 0)
        kind.since = jpeq_lite::formatJst(k.issuedEpoch, false);
      area.kinds.push_back(kind);
    }
    if (!area.kinds.empty()) st.wx_areas.push_back(area);
  }
  for (const auto& snap : g_typhoon_tracker.snapshots()) {
    if (snap.dissipated) continue;
    if (snap.typhoon_class_jp.find("台風") == std::string::npos)
      continue;  // Python: class must contain 台風
    jpeq_lite::DmTyphoon t;
    t.number = snap.report.number;
    t.name = snap.report.name;
    auto msg = renderer.renderTyphoons({snap.report}, jst_now_display(),
                                       jpeq_lite::RenderOptions{});
    for (const auto& line : msg.lines)
      if (line.text.find("Position:(") != std::string::npos)
        t.summary = line.text;
    if (t.summary.empty() && !msg.lines.empty())
      t.summary = msg.lines.back().text;
    st.typhoons.push_back(t);
  }
  std::sort(st.typhoons.begin(), st.typhoons.end(),
            [](const jpeq_lite::DmTyphoon& a,
               const jpeq_lite::DmTyphoon& b) {
              int na = a.number.empty() ? 9999 : std::atoi(a.number.c_str());
              int nb = b.number.empty() ? 9999 : std::atoi(b.number.c_str());
              return na < nb;
            });
  for (const auto& snap : g_river_tracker.snapshots()) {
    jpeq_lite::DmRiver r;
    r.river_en = renderer.riverEn(snap.river_name_jp, snap.pref_jp);
    r.pref = renderer.prefEn(snap.pref_jp);
    r.level = snap.level;
    r.issued_time = snap.issued_time;
    st.rivers.push_back(r);
  }
  std::sort(st.rivers.begin(), st.rivers.end(),
            [](const jpeq_lite::DmRiver& a, const jpeq_lite::DmRiver& b) {
              if (a.level != b.level) return a.level > b.level;
              return a.river_en < b.river_en;
            });
  for (const auto& snap : g_volcano_tracker.snapshots()) {
    if (snap.level < 2) continue;  // Python _dm_vol_active
    st.volcanoes.push_back(
        {renderer.volcanoEn(snap.volcano_name_jp), snap.level});
  }
  std::sort(st.volcanoes.begin(), st.volcanoes.end(),
            [](const jpeq_lite::DmVolcano& a,
               const jpeq_lite::DmVolcano& b) {
              if (a.level != b.level) return a.level > b.level;
              return a.volcano_en < b.volcano_en;
            });
  // #MW: active marine warnings from the pipeline (satellite
  // Dc14 state, restored across reboot).  Pipeline mutex taken
  // inside the DM mutex; no path takes them in the other order.
  if (g_pipeline && g_pipeline_mutex &&
      xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    for (const auto& [prefix, area] : g_pipeline->marine_dm_entries())
      st.marine.push_back({prefix, area});
    xSemaphoreGive(g_pipeline_mutex);
  }
  return st;
}

static void dm_save_state() {
  // LittleFS persistence for DM history + node keys (Python:
  // eq/tsunami history JSON, NodeDB).  Written on change only.
  std::string history, nodes;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    history = g_dm_history.serialize();
    nodes = g_node_db.serialize();
    xSemaphoreGive(g_dm_mutex);
  }
  LittleFS.mkdir("/state");
  File f = LittleFS.open("/state/dm_history.txt", "w");
  if (f) { f.print(history.c_str()); f.close(); }
  f = LittleFS.open("/state/nodes.txt", "w");
  if (f) { f.print(nodes.c_str()); f.close(); }
}

static void dm_load_state() {
  File f = LittleFS.open("/state/dm_history.txt", "r");
  if (f) {
    std::string text;
    while (f.available()) text += static_cast<char>(f.read());
    f.close();
    g_dm_history.deserialize(text);
  }
  f = LittleFS.open("/state/nodes.txt", "r");
  if (f) {
    std::string text;
    while (f.available()) text += static_cast<char>(f.read());
    f.close();
    g_node_db.deserialize(text, static_cast<double>(now_epoch_sec()));
  }
  Serial.printf("[dm] history eq=%lu tsu=%lu nodes=%lu\n",
                (unsigned long)g_dm_history.eq().size(),
                (unsigned long)g_dm_history.tsu().size(),
                (unsigned long)g_node_db.size());
}

// Queue one direct packet (ACK / NAK / NodeInfo) on the channel
// the policy chose (dm_rx_policy.hpp).  kBoth queues the primary
// LiteFast copy first -- the official form, and the only copy a
// Plai/Cardputer peer holding no JPEQLITE channel can decrypt --
// then the own-channel copy for a JPEQLITE-primary peer.
static void direct_enqueue(uint32_t to_node,
                           const std::vector<uint8_t>& data,
                           bool want_ack, const char* what,
                           jpeq_send::DirectChannel channel) {
  if (data.size() > sizeof(TxDirect::data)) return;
  using DC = jpeq_send::DirectChannel;
  const uint8_t copies[2] = {
      static_cast<uint8_t>(channel == DC::kOwn ? 0 : 1),
      static_cast<uint8_t>(channel == DC::kPrimary ? 1 : 0)};
  const int n = channel == DC::kBoth ? 2 : 1;
  for (int i = 0; i < n; ++i) {
    TxDirect job{};
    job.to_node = to_node;
    job.len = static_cast<uint16_t>(data.size());
    job.want_ack = want_ack ? 1 : 0;
    job.channel = copies[i];
    std::snprintf(job.what, sizeof(job.what), "%s", what);
    std::memcpy(job.data, data.data(), data.size());
    if (xQueueSend(g_direct_queue, &job, 0) != pdTRUE)
      Serial.printf("[dm] direct queue full, dropped %s ch=%s\n",
                    what, job.channel ? "primary" : "own");
  }
}

// Our NodeInfo Data including the PKI public key.  want_response
// turns it into a NodeInfo request that also teaches the peer our
// key (dm_rx_policy.hpp).
static std::vector<uint8_t> own_nodeinfo_data(bool want_response) {
  const uint8_t* pub = jpeq_send::pki_public_key();
  return jpeq_send::build_data_nodeinfo_with_key(
      g_send.gateway_id, JPEQ_NODE_LONG_NAME, JPEQ_NODE_SHORT_NAME,
      81, pub, pub ? 32 : 0, want_response);
}

// One accepted DM command -> reply lines -> pipeline (priority 90).
static void dm_handle_text(const std::string& text, uint32_t sender,
                           uint32_t packet_id,
                           const std::vector<uint8_t>& carried_key,
                           const char* route) {
  // Maintenance relay (2026-12-17, YNGMT): #msg <text> from an
  // allowlisted node broadcasts one line, [[JPEQ]] <text>.
  // Checked before the query commands; #msgx/plain text fall
  // through to the normal silent-ignore path.
  if (auto body = jpeq_lite::parseMsgCommand(text)) {
    std::string sender_id = jpeq_send::node_id_string(sender);
    // PKI DM only (2026-12-22 audit): a plain channel-key DM
    // proves nothing about the sender -- anyone holding the
    // channel key could forge the allowlisted node id and
    // broadcast as [[JPEQ]].  The route is logged either way.
    if (std::strcmp(route, "lora-pki") != 0) {
      Serial.printf("[dm] #msg rejected (not PKI) from=%s via=%s\n",
                    sender_id.c_str(), route);
      persist_logf(LogLvl::kWarn,
                   "[dm] #msg rejected (not PKI) from=%s via=%s",
                   sender_id.c_str(), route);
      return;
    }
    if (!jpeq_lite::msgSenderAllowed(
            sender, cfg_snapshot().msg_allowed_nodes)) {
      Serial.printf("[dm] #msg rejected (not allowlisted) "
                    "from=%s via=%s\n",
                    sender_id.c_str(), route);
      persist_logf(LogLvl::kInfo,
                   "[dm] #msg rejected (not allowlisted) "
                   "from=%s via=%s",
                   sender_id.c_str(), route);
      return;
    }
    double now_sec = static_cast<double>(now_epoch_sec());
    auto decision = g_dm_gate.check(sender, packet_id, now_sec);
    if (decision != jpeq_lite::DmGate::Decision::kAccept) {
      Serial.printf("[dm] #msg dropped (%s) from=%s\n",
                    decision ==
                            jpeq_lite::DmGate::Decision::kDuplicate
                        ? "duplicate"
                        : "cooldown",
                    sender_id.c_str());
      return;
    }
    if (body->empty()) {
      // Usage reply as a DM, existing command style.
      std::optional<std::array<uint8_t, 32>> key;
      if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
        if (carried_key.size() == 32) {
          std::array<uint8_t, 32> k;
          std::memcpy(k.data(), carried_key.data(), 32);
          key = k;
        }
        if (!key) key = g_node_db.key_of(sender);
        xSemaphoreGive(g_dm_mutex);
      }
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        g_pipeline->offer_dm_lines(
            {"[JPEQ] Usage: #msg <maintenance text>"}, sender_id,
            key, now_epoch_sec());
        xSemaphoreGive(g_pipeline_mutex);
      }
      return;
    }
    auto lines = jpeq_lite::buildMaintenanceLines(*body);
    int queued = 0;
    uint32_t tg_id = 0;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      queued = g_pipeline->offer_maintenance(lines, now_epoch_sec());
      tg_id = g_pipeline->last_tg_id();
      xSemaphoreGive(g_pipeline_mutex);
    }
    tg_queue_log(tg_id, 0, lines.size(),
                 queued ? "QUEUED" : "NOTHING", lines[0]);
    Serial.printf("[dm] #msg relay queued=%d from=%s via=%s\n",
                  queued, sender_id.c_str(), route);
    persist_logf(LogLvl::kInfo,
                 "[dm] #msg relay queued=%d from=%s via=%s",
                 queued, sender_id.c_str(), route);
    display_note_rx("RX DM #msg", body->c_str(), 0);
    return;
  }
  auto parsed = jpeq_lite::parseDmCommand(text);
  if (!parsed) return;  // not a command: silent (Python)
  double now_sec = static_cast<double>(now_epoch_sec());
  auto decision = g_dm_gate.check(sender, packet_id, now_sec);
  if (decision != jpeq_lite::DmGate::Decision::kAccept) {
    persist_logf(LogLvl::kInfo, "[dm] dropped (%s) from=%s via=%s",
                 decision == jpeq_lite::DmGate::Decision::kDuplicate
                     ? "duplicate"
                     : "cooldown",
                 jpeq_send::node_id_string(sender).c_str(), route);
    Serial.printf("[dm] dropped (%s) from=%s id=%08lx via=%s\n",
                  decision == jpeq_lite::DmGate::Decision::kDuplicate
                      ? "duplicate"
                      : "cooldown",
                  jpeq_send::node_id_string(sender).c_str(),
                  (unsigned long)packet_id, route);
    return;
  }
  ++g_dm_accepted;
  std::string sender_id = jpeq_send::node_id_string(sender);
  Serial.printf("[dm] command '%s' from=%s id=%08lx via=%s\n",
                text.c_str(), sender_id.c_str(),
                (unsigned long)packet_id, route);
  persist_logf(LogLvl::kInfo, "[dm] command '%s' from=%s via=%s",
               text.c_str(), sender_id.c_str(), route);
  tg_fetch_log("DM", "dm-query", text.c_str());
  // Key handling: carried PKI key first, then NodeDB (Python order).
  std::optional<std::array<uint8_t, 32>> key;
  bool request_nodeinfo = false;
  jpeq_lite::DmState state;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    if (carried_key.size() == 32) {
      auto r = g_node_db.note_key(sender, carried_key.data(), 32, now_sec);
      if (r == jpeq_send::NodeDb::KeyResult::kReplaced)
        Serial.printf("[dm] stale key replaced for %s (keyfix=%lu)\n",
                      sender_id.c_str(),
                      (unsigned long)g_node_db.keyfix_count());
      if (r != jpeq_send::NodeDb::KeyResult::kKeptStale) {
        std::array<uint8_t, 32> k;
        std::memcpy(k.data(), carried_key.data(), 32);
        key = k;
      }
    }
    if (!key) key = g_node_db.key_of(sender);
    request_nodeinfo = g_node_db.should_request_nodeinfo(sender, now_sec);
    state = dm_state_snapshot();
    xSemaphoreGive(g_dm_mutex);
  }
  // v3.6 case 1: unregistered sender -> NodeInfo request (the reply
  // itself is never delayed by this).  Primary + own channel: a
  // sender holding only LiteFast cannot decrypt an own-only
  // request (dm_rx_policy.hpp).
  if (request_nodeinfo) {
    Serial.printf("[dm] requesting NodeInfo from %s (unregistered)\n",
                  sender_id.c_str());
    direct_enqueue(sender, own_nodeinfo_data(true), true,
                   "nodeinfo-req",
                   jpeq_send::nodeinfo_request_direct_channel());
  }
  auto lines = jpeq_lite::buildDmReplyLines(*parsed, state,
                                            jst_now_display());
  if (!key)
    Serial.printf("[dm] reply plain fallback (no public key): %s\n",
                  sender_id.c_str());
  int queued = 0;
  uint32_t tg_id = 0;
  if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
    queued = g_pipeline->offer_dm_lines(lines, sender_id, key,
                                        now_epoch_sec());
    tg_id = g_pipeline->last_tg_id();
    xSemaphoreGive(g_pipeline_mutex);
  }
  tg_queue_log(tg_id, 0, lines.size(), queued ? "QUEUED" : "NOTHING",
               lines.empty() ? std::string() : lines[0]);
  g_dm_replies += queued;
  Serial.printf("[dm] reply queued=%d/%lu mode=%s to=%s\n", queued,
                (unsigned long)lines.size(),
                key ? "PKI" : "plain", sender_id.c_str());
  persist_logf(LogLvl::kInfo,
               "[dm] reply queued=%d lines=%lu mode=%s to=%s",
               queued, (unsigned long)lines.size(),
               key ? "PKI" : "plain", sender_id.c_str());
  for (const auto& line : lines)
    Serial.printf("[dm] reply -> %s: %s\n", sender_id.c_str(),
                  line.c_str());
  char label[72];
  std::snprintf(label, sizeof(label), "RX DM %s", sender_id.c_str());
  // RX card = received text.  The reply (lines) is outgoing and is
  // shown in the TX card by send_chunk when actually transmitted.
  display_note_rx(label, text.c_str(), 0);
  g_dm_save_dirty = true;  // housekeep writes flash (PSRAM stack)
}

// Routing response for a wantAck DM reply (Python v3.9).
static void dm_handle_routing(uint32_t from, uint32_t request_id,
                              uint32_t error_reason) {
  PendingAck entry;
  bool found = false;
  if (xSemaphoreTake(g_ack_mutex, portMAX_DELAY) == pdTRUE) {
    for (size_t i = 0; i < g_pending_ack.size(); ++i) {
      if (g_pending_ack[i].packet_id == request_id) {
        entry = g_pending_ack[i];
        g_pending_ack.erase(g_pending_ack.begin() + i);
        found = true;
        break;
      }
    }
    xSemaphoreGive(g_ack_mutex);
  }
  if (!found) return;
  if (entry.target != jpeq_send::node_id_string(from)) {
    Serial.printf("[dm] routing response from unexpected %s "
                  "id=%08lx ignored\n",
                  jpeq_send::node_id_string(from).c_str(),
                  (unsigned long)request_id);
    return;
  }
  if (error_reason == 0) {
    Serial.printf("[dm] ACK confirmed: target=%s id=%08lx\n",
                  entry.target.c_str(), (unsigned long)request_id);
    persist_logf(LogLvl::kInfo, "[dm] ACK confirmed target=%s",
                 entry.target.c_str());
    return;
  }
  Serial.printf("[dm] routing error %lu from=%s id=%08lx\n",
                (unsigned long)error_reason,
                jpeq_send::node_id_string(from).c_str(),
                (unsigned long)request_id);
  if (entry.resends >= 1) {
    Serial.printf("[dm] delivery failed, giving up: %s\n",
                  entry.text.c_str());
    return;
  }
  int queued = 0;
  if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
    queued = g_pipeline->offer_dm_lines({entry.text}, entry.target,
                                        entry.dm_key,
                                        now_epoch_sec(),
                                        entry.resends + 1);
    xSemaphoreGive(g_pipeline_mutex);
  }
  Serial.printf("[dm] resend queued=%d mode=%s to=%s\n", queued,
                entry.dm_key ? "PKI" : "plain", entry.target.c_str());
}

static void dm_packet_run(RxRaw& raw) {
    note_processing(kProcDm);
    ++g_lora_rx;
    bool sender_key_known = false;
    // Own channel first, primary second: Routing ACKs for PKI DM
    // replies arrive on the primary channel (mesh_rx.hpp).
    const jpeq_send::RxChannel rx_channels[2] = {
        {g_send.mesh.hash, g_send.plaintext ? nullptr : &g_send.aes},
        {g_send.primary.hash,
         g_send.primary_ready ? &g_send.primary_aes : nullptr}};
    auto rx = jpeq_send::decode_rx_packet(
        raw.data, raw.len, g_send.mesh.from_node, rx_channels, 2,
        [&sender_key_known](const jpeq_send::RxHeader& h,
                            const uint8_t* p, size_t n,
                            std::vector<uint8_t>& sender_key) {
          // PKI packets do not carry the sender key; it must be
          // known from NodeInfo (NodeDB), as in Meshtastic firmware.
          std::optional<std::array<uint8_t, 32>> key;
          if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
            key = g_node_db.key_of(h.from);
            xSemaphoreGive(g_dm_mutex);
          }
          if (!key) return std::optional<std::vector<uint8_t>>{};
          sender_key_known = true;
          sender_key.assign(key->begin(), key->end());
          return jpeq_send::pki_decrypt(h, p, n, key->data());
        });
    uint32_t from = rx.header.from;
    if (from == g_send.mesh.from_node) return;  // own echo
    double now_sec = static_cast<double>(now_epoch_sec());
    // Undecryptable: only packets addressed to us are actionable.
    // A PKI DM from a sender whose key we lack (first contact)
    // must be NAKed PKI_UNKNOWN_PUBKEY or the sender never sends
    // its NodeInfo and every retry fails the same way
    // (dm_rx_policy.hpp).  Other-channel broadcast / other nodes'
    // DMs stay silent here; relay already handled the raw packet.
    if (rx.kind == jpeq_send::RxKind::kPkiUndecryptable ||
        rx.kind == jpeq_send::RxKind::kOtherChannel ||
        rx.kind == jpeq_send::RxKind::kNotForUs ||
        rx.kind == jpeq_send::RxKind::kMalformed) {
      ++g_lora_rx_bad;
      if (!rx.is_dm_to_us) return;
      ++g_dm_undecryptable;
      auto action = g_dm_rx_policy.on_undecryptable(
          true, rx.header.channel_hash, rx.header.want_ack(), from,
          now_sec);
      char snr_text[16];
      fmt_snr_x4(snr_text, sizeof(snr_text), raw.snr_x4);
      Serial.printf(
          "[rx] undecryptable DM from=%s id=%08lx hash=0x%02x "
          "want_ack=%d sender_key=%s rssi=%d snr=%s action=%s\n",
          jpeq_send::node_id_string(from).c_str(),
          (unsigned long)rx.header.id, rx.header.channel_hash,
          rx.header.want_ack() ? 1 : 0,
          sender_key_known ? "known(stale?)" : "unknown",
          (int)raw.rssi, snr_text,
          jpeq_send::undecryptable_action_name(action));
      persist_logf(LogLvl::kWarn,
                   "[rx] undecryptable DM from=%s hash=0x%02x "
                   "action=%s",
                   jpeq_send::node_id_string(from).c_str(),
                   rx.header.channel_hash,
                   jpeq_send::undecryptable_action_name(action));
      using A = jpeq_send::UndecryptableAction;
      if (action == A::kNakPkiUnknown || action == A::kNakNoChannel) {
        ++g_dm_nak_sent;
        direct_enqueue(
            from,
            jpeq_send::build_data_routing_error(
                rx.header.id,
                action == A::kNakPkiUnknown
                    ? jpeq_send::kRoutingErrPkiUnknownPubkey
                    : jpeq_send::kRoutingErrNoChannel),
            false,
            action == A::kNakPkiUnknown ? "nak-pki" : "nak-nochan",
            jpeq_send::nak_direct_channel());
      } else if (action == A::kNodeInfoRequest) {
        direct_enqueue(from, own_nodeinfo_data(true), true,
                       "nodeinfo-req",
                       jpeq_send::nodeinfo_request_direct_channel());
      }
      // PKI key unknown: NAK alone did not bring the sender's
      // NodeInfo to us on the real device (2026-12-14 05:54 JST,
      // repeated undecryptable DMs, key never learned; again
      // 10:13 JST from Cardputer !a0ca69e0, where NAK + request
      // went out on JPEQLITE only and the peer, holding only
      // LiteFast, could decrypt neither).  Also actively request
      // NodeInfo on primary + own channel (throttled); stock
      // firmware answers directed to us with its key on the
      // channel the request arrived on.
      if (rx.header.channel_hash == 0 &&
          action != A::kNodeInfoRequest &&
          g_dm_rx_policy.should_request_nodeinfo(from, now_sec)) {
        Serial.printf("[rx] requesting NodeInfo from %s "
                      "(PKI key unknown)\n",
                      jpeq_send::node_id_string(from).c_str());
        persist_logf(LogLvl::kInfo,
                     "[rx] requesting NodeInfo from %s "
                     "(PKI key unknown)",
                     jpeq_send::node_id_string(from).c_str());
        direct_enqueue(from, own_nodeinfo_data(true), true,
                       "nodeinfo-req",
                       jpeq_send::nodeinfo_request_direct_channel());
      }
      return;
    }
    // Addressed to another node: NodeInfo is still learned
    // (promiscuous, as stock firmware), everything else is not
    // ours -- in particular other nodes' DM text is not logged
    // and their Routing responses do not touch our ACK tracking.
    bool to_us = rx.is_dm_to_us;
    bool broadcast = rx.header.to == 0xFFFFFFFFu;
    if (!to_us && !broadcast &&
        rx.data.portnum != jpeq_send::kPortNodeInfo)
      return;
    if (rx.data.portnum == jpeq_send::kPortNodeInfo) {
      auto info = jpeq_send::parse_nodeinfo(rx.data.payload.data(),
                                            rx.data.payload.size());
      bool has_user = info && (!info->long_name.empty() ||
                               !info->short_name.empty() ||
                               info->public_key.size() == 32);
      if (has_user) {
        if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
          g_node_db.note_nodeinfo(from, info->long_name,
                                  info->short_name, now_sec);
          if (info->public_key.size() == 32) {
            auto r = g_node_db.note_key(from, info->public_key.data(),
                                        32, now_sec);
            if (r == jpeq_send::NodeDb::KeyResult::kReplaced)
              Serial.printf("[dm] stale key replaced for %s "
                            "(NodeInfo, keyfix=%lu)\n",
                            jpeq_send::node_id_string(from).c_str(),
                            (unsigned long)g_node_db.keyfix_count());
            else if (r == jpeq_send::NodeDb::KeyResult::kNew)
              Serial.printf("[dm] learned public key for %s "
                            "(NodeInfo)\n",
                            jpeq_send::node_id_string(from).c_str());
          }
          xSemaphoreGive(g_dm_mutex);
        }
        Serial.printf("[rx] NodeInfo %s %s (%s) key=%s rssi=%d\n",
                      jpeq_send::node_id_string(from).c_str(),
                      info->long_name.c_str(), info->short_name.c_str(),
                      info->public_key.size() == 32 ? "yes" : "no",
                      (int)raw.rssi);
        g_dm_save_dirty = true;
      }
      // NodeInfo request (want_response): answer with our own
      // NodeInfo+key, directed to the requester on the channel
      // the request arrived on (stock setReplyTo inherits
      // p->channel; a LiteFast-only peer's request heard on
      // primary must be answered there, not on JPEQLITE),
      // throttled per sender.  Without this a peer that has not
      // heard our 300 s/6 h broadcast cannot learn our key and a
      // stock node refuses to send us a DM at all.
      if (rx.data.want_response &&
          g_dm_rx_policy.should_reply_nodeinfo(from, now_sec)) {
        Serial.printf("[rx] NodeInfo request from=%s -> replying "
                      "with own NodeInfo+key\n",
                      jpeq_send::node_id_string(from).c_str());
        direct_enqueue(
            from, own_nodeinfo_data(false), false, "nodeinfo-reply",
            jpeq_send::nodeinfo_reply_direct_channel(
                rx.channel_index));
      }
      if (to_us && rx.header.want_ack())
        direct_enqueue(from,
                       jpeq_send::build_data_routing_ack(rx.header.id),
                       false, "ack",
                       jpeq_send::ack_direct_channel(rx.channel_index));
      return;
    }
    if (rx.data.portnum == jpeq_send::kPortRouting) {
      if (!to_us) return;
      auto err = jpeq_send::parse_routing_error(
          rx.data.payload.data(), rx.data.payload.size());
      if (err && rx.data.request_id)
        dm_handle_routing(from, rx.data.request_id, *err);
      return;
    }
    if (rx.data.portnum != jpeq_send::kPortText) return;
    std::string text(rx.data.payload.begin(), rx.data.payload.end());
    char snr_text[16];
    fmt_snr_x4(snr_text, sizeof(snr_text), raw.snr_x4);
    Serial.printf("[rx %s %s id=%08lx rssi=%d snr=%s] %s\n",
                  to_us ? "DM" : "CH",
                  jpeq_send::node_id_string(from).c_str(),
                  (unsigned long)rx.header.id, (int)raw.rssi,
                  snr_text, text.c_str());
    if (!to_us) return;  // channel text is never answered
    ++g_dm_rx;
    // wantAck DM -> Routing ACK back (Meshtastic behaviour; the
    // requester's node retransmits until ACKed).  Sent even for
    // non-commands and cooldown drops: the ACK is link-layer.
    // Channel: the one the DM arrived on; a PKI DM (no channel)
    // is ACKed on primary + own, as a LiteFast-only sender
    // cannot decrypt an own-only ACK (dm_rx_policy.hpp).
    if (rx.header.want_ack())
      direct_enqueue(from,
                     jpeq_send::build_data_routing_ack(rx.header.id),
                     false, "ack",
                     jpeq_send::ack_direct_channel(rx.channel_index));
    dm_handle_text(text, from, rx.header.id, rx.sender_public_key,
                   rx.kind == jpeq_send::RxKind::kPki ? "lora-pki"
                                                      : "lora-plain");
}

static void dm_task(void*) {
  RxRaw raw;
  for (;;) {
    if (xQueueReceive(g_rx_queue, &raw, pdMS_TO_TICKS(1000)) != pdTRUE)
      continue;
    // Entrance containment: allocation failure handling one
    // packet drops that packet (logged), never the DM task.
    run_contained("dm-packet", [&] { dm_packet_run(raw); });
  }
}

// ---- satellite input -------------------------------------------------
// Frame routing (urgent queue / normal queue / empty-MT44 drop)
// lives in src/sat_frame_route.hpp so host tests cover the exact
// classification the sketch uses.

// Satellite-silence supervision (2026-12-17): frames arrive every
// ~2 s while tracking, so 30 s without one is abnormal and must
// be logged and acted on, not passed over in silence (zero
// frames 10:18-10:23 JST after the rollback flash, nothing in
// the log about it).  Logic + host tests: src/sat_link_watch.hpp,
// firmware/sat_watch_test.cpp.
static jpeqlite_sat::SatSilenceWatch g_sat_watch;
// Entry classification counters + last receiver heartbeat
// fields (0.2.19): fixed-size, string built on demand only
// (serial satstat / health line), nothing posted to LoRa.
static jpeqlite_sat::SatEntryStats g_sat_stats;
static jpeqlite_sat::ReceiverFields g_receiver_fields;
// SPRESENSE v1.9 alive11/alive12 reception stamps (0 = never),
// so satstat/health can show how fresh the signal breakdown is.
static volatile uint32_t g_alive11_ms = 0, g_alive12_ms = 0;
static jpeqlite_sat::ReceiverState receiver_state_now() {
  uint32_t now = millis();
  return jpeqlite_sat::classify_receiver_state(
      g_sat_watch.have_frame(), g_sat_watch.frame_age_ms(now),
      g_sat_watch.have_housekeeping(),
      g_sat_watch.housekeeping_age_ms(now), g_receiver_fields);
}

static void route_sat_line(const char* line, uint64_t t0_us) {
  // UART line mixing resync (2026-12-22 audit): a $QZQSM frame
  // spliced into a housekeeping line was consumed as
  // housekeeping and the satellite frame lost (2 observed).
  // Extract a complete embedded sentence and route it as the
  // frame it is; the housekeeping part still counts as the
  // receiver-alive proof.
  {
    char rescued[128];
    size_t n = jpeqlite_sat::extract_qzqsm_sentence(
        line, rescued, sizeof(rescued));
    if (n > 0 && std::strcmp(rescued, line) != 0) {
      if (jpeqlite_sat::contains_housekeeping_fragment(line)) {
        g_sat_watch.on_housekeeping(millis());
        jpeqlite_sat::parse_receiver_fields(line, g_receiver_fields);
      }
      static jpeqlite_sat::SatLogGate rescue_gate;
      if (rescue_gate.should_log(millis())) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "satellite frame rescued from mixed line "
                      "suppressed=%lu %.90s",
                      (unsigned long)rescue_gate.suppressed(),
                      rescued);
        log_line(jpeqlite::LogLevel::kWarn, 25, msg);
      }
      route_sat_line(rescued, t0_us);
      return;
    }
  }
  if (jpeqlite_sat::is_spresense_housekeeping(line) ||
      jpeqlite_sat::contains_housekeeping_fragment(line)) {
    // Receiver CPU/UART alive proof (boot / 60 s heartbeat /
    // status answer), including a fragment whose head was
    // eaten by line mixing.  Recorded for the silence log but
    // does NOT clear the frame silence: a receiver that never
    // acquires must still be reported.  Logged at most once a
    // minute with the suppressed count (alive lines arrive
    // ~10/minute and flooded the log).
    g_sat_watch.on_housekeeping(millis());
    g_sat_stats.housekeeping.fetch_add(1, std::memory_order_relaxed);
    jpeqlite_sat::parse_receiver_fields(line, g_receiver_fields);
    if (std::strstr(line, "alive11") != nullptr)
      g_alive11_ms = millis();
    if (std::strstr(line, "alive12") != nullptr)
      g_alive12_ms = millis();
    static jpeqlite_sat::SatLogGate hk_gate;
    if (hk_gate.should_log(millis())) {
      char msg[160];
      std::snprintf(msg, sizeof(msg),
                    "spresense housekeeping suppressed=%lu: %.80s",
                    (unsigned long)hk_gate.suppressed(), line);
      log_line(jpeqlite::LogLevel::kInfo, 25, msg);
    }
    return;
  }
  dcr::Frame frame;
  if (!dcr::parseLine(line, frame)) {
    g_sat_stats.rejected_line.fetch_add(1, std::memory_order_relaxed);
    // Record what was rejected (length + sanitized head) so a
    // non-$QZQSM housekeeping line, a malformed $QZQSM, and UART
    // garbage can be told apart from the log alone
    // (2026-12-17: frames 0 accepted, cause not identifiable).
    char head[91];
    size_t len = std::strlen(line);
    size_t n = len < sizeof(head) - 1 ? len : sizeof(head) - 1;
    for (size_t i = 0; i < n; ++i) {
      unsigned char c = static_cast<unsigned char>(line[i]);
      head[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '.';
    }
    head[n] = '\0';
    static jpeqlite_sat::SatLogGate reject_gate;
    if (reject_gate.should_log(millis())) {
      char msg[192];
      std::snprintf(msg, sizeof(msg),
                    "satellite line rejected len=%u "
                    "suppressed=%lu head=%s",
                    static_cast<unsigned>(len),
                    (unsigned long)reject_gate.suppressed(), head);
      log_line(jpeqlite::LogLevel::kWarn, 20, msg);
    }
    return;
  }
  {
    // Link-alive proof without per-frame spam: frames arrive
    // every ~4 s while tracking, so log the first accepted
    // frame and then every 15th (~1 min).
    static uint32_t accepted = 0;
    ++accepted;
    if (accepted == 1 || accepted % 15 == 0) {
      char msg[96];
      std::snprintf(msg, sizeof(msg),
                    "satellite frame accepted n=%lu svid=%d mt=%d",
                    static_cast<unsigned long>(accepted), frame.svid,
                    frame.mt);
      log_line(jpeqlite::LogLevel::kInfo, 24, msg);
    }
  }
  if (frame.mt == 43 || frame.mt == 44) {
    // Raw-frame log once per distinct MT43/MT44 frame: enables
    // bit-level audit afterwards (MT44 since 2026-12-18; MT43
    // added 2026-12-20 after the Vn=0 / marine code 1024 frame
    // left no raw record).  The $QZQSM line is ~80 chars, so the
    // 192-byte message and the 256-byte log-line cap keep it
    // whole through HTTP log transfer.
    static jpeqlite_sat::RawFrameLogGate raw_gate;
    if (raw_gate.first_sighting(frame)) {
      char msg[192];
      std::snprintf(msg, sizeof(msg), "satellite raw mt%d svid=%d %.120s",
                    frame.mt, frame.svid, line);
      log_line(jpeqlite::LogLevel::kInfo, 24, msg);
    }
  }
  g_sat_watch.on_frame(millis());
  g_sat_stats.note_frame(frame);
  if (frame.mt == 63) {
    // MT63 null frame: the L1S link heartbeat.  It proves the
    // receiver is tracking; it carries no report, so it must not
    // reach the pipeline (which would count it as an unknown
    // category and log/display it every ~4 s).
    return;
  }
  jpeqlite_sat::SatFrameRoute route =
      jpeqlite_sat::classify_sat_frame(frame);
  if (route == jpeqlite_sat::SatFrameRoute::kDropEmptyMt44) {
    // Empty/null DCX: tracking proof only.  Do not let it occupy
    // the normal queue ahead of, or displace, a real report.
    return;
  }
  SatLine item;
  std::snprintf(item.text, sizeof(item.text), "%s", line);
  item.t0_us = t0_us;
  item.urgent = jpeqlite_sat::sat_frame_urgent_kind(route);
  // Kind label for drop/eviction logs: MT43 Dc<n>, MT44 prov<n>.
  char kind[24];
  if (frame.mt == 43)
    std::snprintf(kind, sizeof(kind), "MT43-Dc%d",
                  dcr::gi(frame.raw, 17, 4));
  else if (frame.mt == 44) {
    dcr::Mt44 m;
    std::snprintf(kind, sizeof(kind), "MT44-prov%d",
                  dcr::decodeMt44(frame.raw, m) ? m.a3 : -1);
  } else
    std::snprintf(kind, sizeof(kind), "MT%d", frame.mt);
  // Queue drop/eviction counts live in g_sat_stats (0.2.19)
  // so satstat shows them next to the entry classes.
  auto queue_full = [](QueueHandle_t q, int depth) {
    return q && uxQueueMessagesWaiting(q) >=
                    static_cast<UBaseType_t>(depth);
  };
  using jpeqlite_sat::SatQueueAction;
  if (!item.urgent) {
    if (xQueueSend(g_router_queue, &item, 0) == pdTRUE) {
      g_sat_stats.queued_normal.fetch_add(1,
                                          std::memory_order_relaxed);
    } else {
      uint32_t sat_drop_normal = g_sat_stats.drop_normal_full.fetch_add(
                                     1, std::memory_order_relaxed) +
                                 1;
      char msg[128];
      std::snprintf(msg, sizeof(msg),
                    "satellite normal queue full, dropped %s "
                    "drops=%lu",
                    kind, (unsigned long)sat_drop_normal);
      log_line(jpeqlite::LogLevel::kWarn, 21, msg);
    }
    return;
  }
  if (xQueueSend(g_eew_queue, &item, 0) == pdTRUE) {
    g_sat_stats.queued_urgent.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // Urgent queue full (24): the incoming EEW/J-L frame is kept.
  // It overflows into the normal queue, evicting the oldest
  // normal frame when that queue is full too; only when the
  // normal queue holds nothing but overflowed urgent frames
  // does the oldest urgent frame go (sat_queue_action).
  bool normal_full = queue_full(
      g_router_queue, jpeqlite_sat::kSatNormalQueueDepth);
  // Retained drain buffer (0.2.19 panic audit): this path
  // allocated a fresh vector and copied up to 16 SatLines on
  // every urgent overflow, in the satellite RX task, exactly
  // when queues were full.  route_sat_line runs only in
  // sat_rx_task, so one retained buffer needs no lock; its
  // capacity is reserved once and reused.
  static std::vector<SatLine> held;
  held.clear();
  if (held.capacity() <
      static_cast<size_t>(jpeqlite_sat::kSatNormalQueueDepth))
    held.reserve(jpeqlite_sat::kSatNormalQueueDepth);
  if (normal_full) {
    SatLine tmp;
    while (held.size() <
               static_cast<size_t>(
                   jpeqlite_sat::kSatNormalQueueDepth) &&
           xQueueReceive(g_router_queue, &tmp, 0) == pdTRUE)
      held.push_back(tmp);
  }
  bool normal_has_normal = false;
  for (const auto& h : held)
    if (!h.urgent) normal_has_normal = true;
  // The router task may have taken frames between the full
  // check and the drain above.  Judge fullness on what was
  // actually drained, so a queue that now has room takes the
  // overflow instead of evicting anything.
  if (normal_full &&
      held.size() < static_cast<size_t>(
                        jpeqlite_sat::kSatNormalQueueDepth))
    normal_full = false;
  SatQueueAction action = jpeqlite_sat::sat_queue_action(
      true, true, normal_full, normal_has_normal);
  if (action == SatQueueAction::kOverflowToNormal) {
    // Restore any drained frames first (the stale-full case
    // above), then the incoming urgent frame behind them.
    for (const auto& h : held) xQueueSend(g_router_queue, &h, 0);
    uint32_t sat_overflow =
        g_sat_stats.overflow_urgent.fetch_add(
            1, std::memory_order_relaxed) +
        1;
    if (xQueueSend(g_router_queue, &item, 0) == pdTRUE) {
      char msg[160];
      std::snprintf(msg, sizeof(msg),
                    "satellite urgent queue full, %s kept via "
                    "normal queue overflow=%lu",
                    kind, (unsigned long)sat_overflow);
      log_line(jpeqlite::LogLevel::kWarn, 21, msg);
      return;
    }
    action = SatQueueAction::kEvictOldestUrgent;  // raced full
  }
  if (action == SatQueueAction::kEvictNormalOverflow) {
    size_t victim = 0;
    while (victim < held.size() && held[victim].urgent) ++victim;
    uint32_t sat_evict_normal =
        g_sat_stats.evict_normal.fetch_add(
            1, std::memory_order_relaxed) +
        1;
    uint32_t sat_overflow =
        g_sat_stats.overflow_urgent.fetch_add(
            1, std::memory_order_relaxed) +
        1;
    char msg[192];
    std::snprintf(msg, sizeof(msg),
                  "satellite queues full, evicted oldest normal "
                  "frame, kept urgent %s evict_normal=%lu "
                  "overflow=%lu",
                  kind, (unsigned long)sat_evict_normal,
                  (unsigned long)sat_overflow);
    log_line(jpeqlite::LogLevel::kWarn, 21, msg);
    for (size_t i = 0; i < held.size(); ++i)
      if (i != victim) xQueueSend(g_router_queue, &held[i], 0);
    xQueueSend(g_router_queue, &item, 0);
    return;
  }
  // Both queues hold only urgent frames: restore the normal
  // queue, drop the oldest urgent frame, keep the newest.
  for (const auto& h : held) xQueueSend(g_router_queue, &h, 0);
  SatLine evicted;
  uint32_t sat_evict_urgent =
      g_sat_stats.evict_urgent.fetch_add(1,
                                         std::memory_order_relaxed) +
      1;
  if (xQueueReceive(g_eew_queue, &evicted, 0) == pdTRUE)
    xQueueSend(g_eew_queue, &item, 0);
  char msg[192];
  std::snprintf(msg, sizeof(msg),
                "satellite queues full of urgent frames, evicted "
                "oldest urgent, kept %s evict_urgent=%lu",
                kind, (unsigned long)sat_evict_urgent);
  log_line(jpeqlite::LogLevel::kWarn, 21, msg);
}

static void sat_rx_task(void*) {
  WiFiUDP udp;
  bool joined = false;
  char buf[192];
  for (;;) {
    ++g_alive_sat;
    if (!joined && WiFi.status() == WL_CONNECTED) {
      joined = udp.beginMulticast(kDcrMulticast, kDcrUdpPort) != 0;
      if (joined) log_line(jpeqlite::LogLevel::kInfo, 22,
                           "joined $DCR1 multicast 239.0.0.43:49343");
    }
    int packet = joined ? udp.parsePacket() : 0;
    if (packet > 0) {
      int n = udp.read(buf, sizeof(buf) - 1);
      uint64_t t0 = now_us();  // receive complete (latency T0)
      if (n > 0) {
        buf[n] = '\0';
        try {
          route_sat_line(buf, t0);
        } catch (const std::bad_alloc&) {
          g_sat_stats.alloc_fail.fetch_add(
              1, std::memory_order_relaxed);
        }
      }
    }
#if DCR_UART_ENABLE
    {
      static bool uart_started = false;
      static jpeqlite_sat::SatLineAssembler assembler;
      if (!uart_started) {
        Serial1.begin(115200, SERIAL_8N1, 44, 43);
        uart_started = true;
        g_sat_watch.begin(millis());
        log_line(jpeqlite::LogLevel::kInfo, 23,
                 "DCR UART tap listening RX=GPIO44 115200");
      }
      while (Serial1.available() > 0) {
        int c = Serial1.read();
        if (c < 0) break;
        g_sat_watch.on_uart_byte(millis());
        if (assembler.feed(c)) {
          try {
            route_sat_line(assembler.line(), now_us());
          } catch (const std::bad_alloc&) {
            g_sat_stats.alloc_fail.fetch_add(
                1, std::memory_order_relaxed);
          }
        }
      }
      // Silence supervision: log it, ask the receiver for its
      // status on GPIO43 TX (wired all along, never written
      // before 2026-12-17), and eventually re-init the local
      // UART in case it wedged.  Each action is rate-limited
      // inside the watch; a frame or housekeeping line re-arms.
      uint32_t now_ms = millis();
      uint32_t actions = g_sat_watch.poll(now_ms);
      if (actions & jpeqlite_sat::SatSilenceWatch::kLogSilence) {
        char msg[224];
        std::snprintf(
            msg, sizeof(msg),
            "satellite silence state=%s frame_age=%lus "
            "uart_age=%lus have_frame=%d hk_age=%lus "
            "gnss=%d l1s=%d selm=%d garbage=%lu overlong=%lu",
            jpeqlite_sat::receiver_state_name(receiver_state_now()),
            static_cast<unsigned long>(
                g_sat_watch.frame_age_ms(now_ms) / 1000),
            static_cast<unsigned long>(
                g_sat_watch.uart_age_ms(now_ms) / 1000),
            g_sat_watch.have_frame() ? 1 : 0,
            static_cast<unsigned long>(
                g_sat_watch.have_housekeeping()
                    ? g_sat_watch.housekeeping_age_ms(now_ms) / 1000
                    : 999999),
            g_receiver_fields.gnss_started,
            g_receiver_fields.l1s_tracked, g_receiver_fields.sel_mask,
            static_cast<unsigned long>(assembler.garbage_bytes()),
            static_cast<unsigned long>(assembler.overlong_lines()));
        log_line(jpeqlite::LogLevel::kWarn, 26, msg);
      }
      if (actions & jpeqlite_sat::SatSilenceWatch::kReRequest) {
        Serial1.print("status\n");
        log_line(jpeqlite::LogLevel::kWarn, 27,
                 "satellite silence: status re-request sent to "
                 "SPRESENSE (GPIO43 TX)");
      }
      if (actions & jpeqlite_sat::SatSilenceWatch::kResetUart) {
        // Reception separation (0.2.19): re-initialising the
        // local UART can eat bytes that arrive during the
        // reset.  Only do it when the wire itself has also
        // been silent; bytes arriving without a valid frame
        // are a receiver/sky state (see receiver_state_now),
        // not a wedged local UART, and reception continues
        // untouched in that case.
        if (g_sat_watch.uart_age_ms(now_ms) >= 30000) {
          Serial1.end();
          Serial1.begin(115200, SERIAL_8N1, 44, 43);
          log_line(jpeqlite::LogLevel::kWarn, 28,
                   "satellite silence: Serial1 re-initialised "
                   "(wire silent too)");
        } else {
          log_line(jpeqlite::LogLevel::kWarn, 28,
                   "satellite silence: Serial1 reset skipped, "
                   "UART bytes still arriving");
        }
      }
    }
#endif
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static const char* offer_result_name(
    jpeq_lite_integration::OfferResult r) {
  using R = jpeq_lite_integration::OfferResult;
  switch (r) {
    case R::kQueued: return "QUEUED";
    case R::kSuppressedExactDup: return "DUP";
    case R::kSuppressedArbiter: return "SUPPRESSED";
    case R::kHeartbeat: return "HEARTBEAT";
    case R::kEmpty: return "EMPTY";
    case R::kUnknownCategory: return "UNKNOWN";
    case R::kBadFrame: return "BAD";
    case R::kNothingQueued: return "NOTHING";
    case R::kDisabled: return "DISABLED";
    case R::kBuffered: return "BUFFERED";
    case R::kBelowThreshold: return "BELOW-THRESHOLD";
  }
  return "?";
}

// Defined with the anomaly-mail section below; used here so a
// satellite telegram containing a dictionary-unknown word can be
// recorded and mailed for dictionary correction (2026-12-17,
// YNGMT).  The telegram itself is sent as-is, "(code N)" included.
static void alert_mail_enqueue(const std::string& subject,
                               const std::string& body,
                               const std::string& hist = "");
static void unknown_word_check(
    int mt, int dc, const std::vector<std::string>& unknown_lines,
    const std::vector<std::string>& sent_lines,
    const std::string& raw_line);
static void unknown_word_check_text(const std::string& source,
                                    const std::string& line);

static void offer_frame_locked(const SatLine& item) {
  dcr::Frame frame;
  if (!dcr::parseLine(item.text, frame)) return;
  if (frame.kind != dcr::FrameKind::kHeartbeat) {
    char key[32];
    if (frame.mt == 43)
      std::snprintf(key, sizeof(key), "MT43-Dc%d",
                    dcr::gi(frame.raw, 17, 4));
    else
      std::snprintf(key, sizeof(key), "MT%d", frame.mt);
    tg_fetch_log("DCR", "satellite", key);
  }
  jpeq_lite_integration::OfferResult result;
  uint32_t tg_id = 0;
  if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
    try {
      result = g_pipeline->offer_satellite_frame(frame,
                                                 now_epoch_sec());
      tg_id = g_pipeline->last_tg_id();
    } catch (const std::bad_alloc&) {
      // Allocation failure must not escape the task (uncaught
      // bad_alloc aborts) nor leave the mutex held.  Partial
      // aggregation state is left as-is: a repeat frame
      // replaces/adds its entries, and unflushed state was
      // never marked sent (2026-12-24 panic audit).
      xSemaphoreGive(g_pipeline_mutex);
      Serial.println("[sat] offer dropped: allocation failure");
      return;
    }
    xSemaphoreGive(g_pipeline_mutex);
  } else {
    return;
  }
  {
    using R = jpeq_lite_integration::OfferResult;
    auto& st = g_sat_stats;
    switch (result) {
      case R::kQueued:
        st.offer_queued.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kSuppressedExactDup:
        st.offer_duplicate.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kSuppressedArbiter:
        st.offer_suppressed.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kBuffered:
        st.offer_buffered.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kNothingQueued:
        st.offer_nothing.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kUnknownCategory:
      case R::kBadFrame:
        st.offer_unknown.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kBelowThreshold:
        st.offer_below_threshold.fetch_add(1,
                                           std::memory_order_relaxed);
        break;
      case R::kDisabled:
        st.offer_disabled.fetch_add(1, std::memory_order_relaxed);
        break;
      case R::kHeartbeat:
      case R::kEmpty:
        break;  // counted at entry (mt63 / null MT44)
    }
  }
  if (frame.kind != dcr::FrameKind::kHeartbeat) {
    std::vector<std::string> lines;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      lines = g_pipeline->last_lines();
      xSemaphoreGive(g_pipeline_mutex);
    }
    tg_queue_log(tg_id,
                 frame.mt == 43 ? dcr::gi(frame.raw, 17, 4) : 0,
                 lines.size(), offer_result_name(result),
                 lines.empty() ? std::string() : lines[0]);
    if (frame.mt == 44 &&
        result == jpeq_lite_integration::OfferResult::kQueued) {
      std::string reason;
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        reason = g_pipeline->last_mt44_test_reason();
        xSemaphoreGive(g_pipeline_mutex);
      }
      if (!reason.empty()) {
        Serial.printf("[sat] MT44 [[TEST]] reason=%s\n",
                      reason.c_str());
        persist_logf(LogLvl::kInfo,
                     "[sat] MT44 [[TEST]] reason=%s",
                     reason.c_str());
      }
    }
    // Dictionary-unknown words in a satellite telegram: the
    // telegram goes out as-is; record the occurrence and mail a
    // dictionary-correction request (deduped per distinct line,
    // so the ~2 s satellite repeat does not mail every time).
    std::vector<std::string> unknown_lines;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      unknown_lines = g_pipeline->last_unknown_lines();
      xSemaphoreGive(g_pipeline_mutex);
    }
    int category = 0;
    if (frame.mt == 43) {
      category = dcr::gi(frame.raw, 17, 4);  // Dc number
    } else if (frame.mt == 44) {
      dcr::Mt44 m;
      if (dcr::decodeMt44(frame.raw, m)) category = m.a3;  // provider
    }
    unknown_word_check(frame.mt, category, unknown_lines, lines,
                       item.text);
  }
  // Record tsunami broadcasts into DM history (Python records at
  // broadcast time, cap 50, persisted).
  if (result == jpeq_lite_integration::OfferResult::kQueued &&
      frame.mt == 43) {
    int dc = dcr::gi(frame.raw, 17, 4);
    if (dc == 5 || dc == 6) {
      std::vector<std::string> lines;
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        lines = g_pipeline->last_lines();
        xSemaphoreGive(g_pipeline_mutex);
      }
      if (!lines.empty()) {
        if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
          g_dm_history.addTsu({jst_now_display(), lines});
          xSemaphoreGive(g_dm_mutex);
        }
        g_dm_save_dirty = true;
      }
    }
  }
  uint64_t t_done = now_us();
  // Satellite offer does parse+render+guard+split+queue in one call,
  // so T1/T2/TQ collapse to its return (see latency.hpp).
  if (item.urgent &&
      result == jpeq_lite_integration::OfferResult::kQueued) {
    jpeq_send::LatencyRecord rec;
    rec.kind = item.urgent == 2 ? jpeq_send::LatencyKind::kJalert
                                : jpeq_send::LatencyKind::kEew;
    rec.t0 = item.t0_us;
    rec.t1 = rec.t2 = rec.tq = t_done;
    latency_push_pending(rec);
  }
  char clk[16];
  clock_string(clk, sizeof(clk));
  char label[72];
  if (frame.mt == 43) {
    std::snprintf(label, sizeof(label), "RX %s SAT MT43 Dc%d %s", clk,
                  dcr::gi(frame.raw, 17, 4), offer_result_name(result));
  } else if (frame.mt == 44) {
    dcr::Mt44 m;
    int provider = dcr::decodeMt44(frame.raw, m) ? m.a3 : -1;
    std::snprintf(label, sizeof(label), "RX %s SAT MT44 prov%d %s", clk,
                  provider, offer_result_name(result));
  } else {
    std::snprintf(label, sizeof(label), "RX %s SAT MT%d %s", clk,
                  frame.mt, offer_result_name(result));
  }
  if (result != jpeq_lite_integration::OfferResult::kHeartbeat) {
    // RX card = received summary only: neither the raw $DCR1/$QZQSM
    // envelope (its numeric fields look like abnormal values) nor
    // the rendered outgoing telegram (that belongs in TX).
    char summary[96];
    if (frame.mt == 43) {
      std::snprintf(summary, sizeof(summary),
                    "satellite frame received: MT43 Dc%d (%s)",
                    dcr::gi(frame.raw, 17, 4),
                    offer_result_name(result));
    } else if (frame.mt == 44) {
      dcr::Mt44 m;
      int provider = dcr::decodeMt44(frame.raw, m) ? m.a3 : -1;
      std::snprintf(summary, sizeof(summary),
                    "satellite frame received: MT44 prov%d (%s)",
                    provider, offer_result_name(result));
    } else {
      std::snprintf(summary, sizeof(summary),
                    "satellite frame received: MT%d (%s)", frame.mt,
                    offer_result_name(result));
    }
    display_note_rx(label, summary,
                    item.urgent == 2 ? 2 : item.urgent == 1 ? 1 : 0);
  }
  if (result != jpeq_lite_integration::OfferResult::kHeartbeat)
    persist_logf(LogLvl::kInfo, "[sat] %s", label);
  if (result ==
      jpeq_lite_integration::OfferResult::kUnknownCategory) {
    Serial.printf("unknown satellite category, raw: %s\n", item.text);
  }
}

static void eew_task(void*) {
  SatLine item;
  for (;;) {
    if (xQueueReceive(g_eew_queue, &item, portMAX_DELAY) == pdTRUE) {
      note_processing(kProcSatEew);
      mark_eew_active();  // 30 s window, same form as network EEW
      try {
        offer_frame_locked(item);
      } catch (const std::bad_alloc&) {
        // Post-offer bookkeeping (line copies, unknown-word
        // check, display note) allocates outside the pipeline
        // offer's own containment.  An uncaught bad_alloc
        // aborts the task; contain it, count it, keep
        // receiving.  The telegram itself already queued or
        // was already judged before this point.
        g_sat_stats.alloc_fail.fetch_add(1,
                                         std::memory_order_relaxed);
        Serial.println("[sat] eew offer bookkeeping: allocation "
                       "failure contained");
      }
    }
  }
}

static void router_task(void*) {
  SatLine item;
  for (;;) {
    if (xQueueReceive(g_router_queue, &item, pdMS_TO_TICKS(1000)) ==
        pdTRUE) {
      note_processing(kProcSatRouter);
      // An urgent frame here is urgent-queue overflow kept
      // instead of dropped; it gets the same EEW-active window.
      if (item.urgent) mark_eew_active();
      try {
        offer_frame_locked(item);
      } catch (const std::bad_alloc&) {
        g_sat_stats.alloc_fail.fetch_add(1,
                                         std::memory_order_relaxed);
        Serial.println("[sat] router offer bookkeeping: "
                       "allocation failure contained");
      }
    }
    // Marine aggregation (2026-12-24): the held Dc14 batch is
    // due 120 s after its first frame; this 1 s tick sends it.
    // Marine priority is unchanged, so urgent traffic queued
    // meanwhile still goes first.
    if (g_pipeline &&
        xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(100)) ==
            pdTRUE) {
      int queued = 0;
      std::vector<std::string> lines;
      try {
        queued = g_pipeline->flush_marine(now_epoch_sec());
        if (queued > 0) lines = g_pipeline->last_lines();
      } catch (const std::bad_alloc&) {
        // As in offer_frame_locked: keep the task and the
        // mutex alive; the held batch stays pending and the
        // next tick retries (queue dedup covers any chunks
        // that did enter before the failure).
        queued = 0;
        Serial.println("[marine] flush deferred: allocation "
                       "failure");
      }
      xSemaphoreGive(g_pipeline_mutex);
      if (queued > 0) {
        g_sat_stats.marine_flush_queued.fetch_add(
            static_cast<uint32_t>(queued), std::memory_order_relaxed);
        persist_logf(LogLvl::kInfo,
                     "[marine] aggregated batch queued lines=%lu "
                     "router_stack_hwm=%lu %s",
                     (unsigned long)lines.size(),
                     (unsigned long)uxTaskGetStackHighWaterMark(
                         nullptr),
                     lines.empty() ? "" : lines[0].c_str());
      }
    }
    // Deferred network EEW and weather collection live in
    // ws_p2p_task / net_task respectively.
  }
}

// Network EEW entry point with latency stamps: caller stamps t0
// at frame-receive-complete and t1 after parse/gate; this renders
// (T2), offers (TQ) and registers the pending latency record.
static bool offer_network_eew_timed(
    const jpeq_lite::EewEvent& ev, const jpeq_lite::RenderOptions& opt,
    uint64_t t0_us, uint64_t t1_us,
    const std::string& previous_summary = "") {
  mark_eew_active();  // 30 s deferral window from reception
  auto msg = g_pipeline->net_renderer().renderEew(ev, opt,
                                                  previous_summary);
  uint64_t t2 = now_us();
  jpeq_send::LatencyRecord rec;
  rec.kind = jpeq_send::LatencyKind::kEew;
  rec.t0 = t0_us;
  rec.t1 = t1_us;
  rec.t2 = t2;
  rec.tq = t2;  // refined below; TX may pop before offer returns
  uint32_t seq = latency_push_pending(rec);
  jpeq_lite_integration::OfferResult result;
  uint32_t tg_id = 0;
  if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
    result = g_pipeline->offer_network_message(msg, now_epoch_sec());
    tg_id = g_pipeline->last_tg_id();
    xSemaphoreGive(g_pipeline_mutex);
  } else {
    latency_cancel_pending(seq);
    return false;
  }
  tg_queue_log(tg_id, msg.dc, msg.lines.size(),
               offer_result_name(result),
               msg.lines.empty() ? std::string() : msg.lines[0].text);
  if (result != jpeq_lite_integration::OfferResult::kQueued) {
    latency_cancel_pending(seq);
    return false;
  }
  char clk[16];
  clock_string(clk, sizeof(clk));
  char label[72];
  std::snprintf(label, sizeof(label), "RX %s NET EEW QUEUED", clk);
  // RX = received summary; the rendered telegram goes to TX.
  char summary[160];
  std::snprintf(summary, sizeof(summary), "EEW received via %s: %s #%d",
                ev.source == jpeq_lite::EewSource::kWolfx ? "Wolfx"
                                                           : "P2PQuake",
                ev.eventId.c_str(), ev.serial ? *ev.serial : 0);
  display_note_rx(label, summary, 1);
  return true;
}

// ---- network inputs (2026-12-13 wiring) --------------------------------
// P2PQuake + Wolfx TLS WebSockets held simultaneously, one
// task each (EEW first priority, below satellite RX, above
// router/TX); JMA polling in net_task
// (weather R8+XML dual path, volcano, river, megaquake, typhoon,
// tsunami JMA fallback, history fetch, memorial, [[SCH_TX]]).
// Behaviour mirrors Python _periodic_loop / _dispatch_payload
// (PARITY-DETAILS-v0.1.md).  J-ALERT is satellite-primary: no
// Yahoo polling here, ever.

static bool startup_suppressed() {
  return g_startup_suppress.suppressed(millis());
}

// Offer a rendered network message; returns queued chunk count.
static int offer_net_message(const jpeq_lite::NetMessage& msg) {
  int queued = 0;
  uint32_t tg_id = 0;
  jpeq_lite_integration::OfferResult r =
      jpeq_lite_integration::OfferResult::kNothingQueued;
  if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
    try {
      r = g_pipeline->offer_network_message(msg, now_epoch_sec());
    } catch (const std::bad_alloc&) {
      xSemaphoreGive(g_pipeline_mutex);
      ++g_alloc_contained;
      persist_logf(LogLvl::kWarn,
                   "[alloc] contained kind=net-offer dc=%d "
                   "heap=%lu; message dropped, next cycle/"
                   "re-reception recovers where the source "
                   "repeats",
                   msg.dc, (unsigned long)ESP.getFreeHeap());
      return 0;
    }
    tg_id = g_pipeline->last_tg_id();
    queued = r == jpeq_lite_integration::OfferResult::kQueued ? 1 : 0;
    xSemaphoreGive(g_pipeline_mutex);
  }
  tg_queue_log(tg_id, msg.dc, msg.lines.size(), offer_result_name(r),
               msg.lines.empty() ? std::string() : msg.lines[0].text);
  return queued;
}

static void record_tsunami_broadcast(
    const std::vector<std::string>& lines) {
  if (lines.empty()) return;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    g_dm_history.addTsu({jst_now_display(), lines});
    xSemaphoreGive(g_dm_mutex);
  }
  g_dm_save_dirty = true;
}

// Persist current state (trackers + processed ids + memorial /
// scheduled keys).  Called on change and once a minute.
static void persist_save_locked() {
  // Safe mode: no state file writes at all.  In-RAM slot keys
  // still advance, so [[SCH_TX]]/memorial do not repeat within
  // the boot; a later normal boot re-derives from the last
  // saved state (err toward sending).
  if (g_safe_mode) return;
  using namespace jpeq_lite::state_store;
  PersistedState st;
  st.saved_epoch = now_epoch_sec();
  st.memorial_sent_keys = g_persist.memorial_sent_keys;
  st.scheduled_test_last_slot = g_persist.scheduled_test_last_slot;
  st.scheduled_test_last_epoch = g_persist.scheduled_test_last_epoch;
  st.processed_hashes = g_processed_ids.hashes();
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    for (const auto& [area, codes] : g_weather.sentSnapshot()) {
      WeatherSentArea a;
      a.area_code = area;
      a.kind_codes = codes;
      st.weather_sent.push_back(a);
    }
    for (const auto& snap : g_volcano_tracker.snapshots()) {
      VolcanoPersist v;
      v.name_jp = snap.volcano_name_jp;
      v.level = snap.level;
      // Persist what was actually broadcast.  Saving the current
      // state as sent loses a change that arrived while the unit
      // was down / before the send went out.
      v.sent_level = snap.sent_level;
      v.sent_valid = snap.sent_valid;
      v.condition = snap.condition;
      v.sent_condition = snap.sent_condition;
      v.warning_type_jp = snap.warning_type_jp;
      v.sent_warning_type_jp = snap.sent_warning_type;
      v.issued_time = snap.issued_time;
      v.updated_epoch = snap.updated_epoch;
      st.volcanoes.push_back(v);
    }
    for (const auto& snap : g_river_tracker.snapshots()) {
      RiverPersist r;
      r.name_jp = snap.river_name_jp;
      r.river_code = snap.river_code;
      r.pref_jp = snap.pref_jp;
      r.level = snap.level;
      r.sent_level = snap.sent_level;
      r.sent_valid = snap.sent_valid;
      r.issued_time = snap.issued_time;
      r.updated_epoch = snap.updated_epoch;
      st.rivers.push_back(r);
    }
    for (const auto& snap : g_typhoon_tracker.snapshots()) {
      TyphoonPersist t;
      t.number = snap.report.number;
      t.name = snap.report.name;
      t.class_jp = snap.typhoon_class_jp;
      t.last_seen_epoch = snap.last_seen_epoch;
      t.dissipated = snap.dissipated;
      st.typhoons.push_back(t);
    }
    for (const auto& [name, grade_code] : g_tsunami_tracker.grades()) {
      TsunamiAreaPersist a;
      a.name_jp = name;
      a.grade = grade_code.first;
      a.region_code = grade_code.second;
      st.tsunami.areas.push_back(a);
    }
    st.tsunami.event_id = g_tsunami_tracker.last_event_id();
    st.tsunami.issue_epoch = g_tsunami_tracker.issue_epoch();
    xSemaphoreGive(g_dm_mutex);
  }
  // 0.2.20 restart survival.  Judgement per kind:
  //  * held startup messages: tracker sent-snapshots are already
  //    recorded, so re-reception does not recover them --
  //    persisted here and re-held at boot.
  //  * tornado stages: a repeat under a new feed id would
  //    resend -- persisted.
  //  * queued Discord/MQTT copies: the LoRa chunk already went
  //    out -- queue mirrors persisted and re-queued at boot.
  //  * aggregating marine batch: NOT persisted; sent state is
  //    applied only at flush, so the repeated broadcast is
  //    re-offered after reboot (pipeline.hpp) -- re-reception
  //    recovery, unchanged.
  // Snapshot under g_held_mutex, serialise the copies: net_task
  // keeps mutating the originals meanwhile (0.2.21 race fix).
  std::vector<std::pair<std::string, int>> tornado_snapshot;
  std::vector<jpeq_lite::NetMessage> held_snapshot;
  {
    HeldLock lock;
    tornado_snapshot = g_tornado_stages.entries();
    held_snapshot = g_suppressed_pending;
  }
  for (const auto& [key, stage] : tornado_snapshot)
    st.tornado_stages.push_back({key, stage});
  for (const auto& msg : held_snapshot) {
    HeldMessagePersist h;
    h.dc = msg.dc;
    h.is_test = msg.is_test;
    h.is_update = msg.is_update;
    h.clear_subjects = msg.cross.clear_subjects;
    h.force_emit = msg.cross.force_emit;
    h.source_tag = msg.source_tag;
    h.subject_key = msg.subject_key;
    h.content_key = msg.content_key;
    bool fits = msg.lines.size() <= kMaxHeldLines &&
                msg.cross.facets.size() <= kMaxHeldFacets;
    for (const auto& line : msg.lines) {
      if (line.text.size() > kMaxHeldTextBytes) fits = false;
      h.lines.push_back({line.priority, line.text});
    }
    for (const auto& facet : msg.cross.facets) {
      if (facet.subject.size() > kMaxHeldKeyBytes ||
          facet.name.size() > kMaxHeldKeyBytes ||
          facet.value.size() > kMaxHeldKeyBytes)
        fits = false;
      h.facets.push_back({facet.subject, facet.name, facet.value});
    }
    if (fits && st.held_messages.size() < kMaxHeldMessages)
      st.held_messages.push_back(std::move(h));
    else
      Serial.println("[state] held message over persist caps; "
                     "kept in RAM only");
  }
  {
    CopyMirrorLock lock;
    if (!lock.ok()) {
      // Never write a state file with the copy sections
      // silently emptied; retry on the next housekeep second.
      ++g_mirror_lock_timeouts;
      g_persist_dirty = true;
      return;
    }
    st.discord_copies = g_discord_mirror;
    st.mqtt_copies = g_mqtt_mirror;
  }
  st.wdt_stale_task = g_persist.wdt_stale_task;
  st.wdt_stale_age_sec = g_persist.wdt_stale_age_sec;
  st.wdt_stale_epoch = g_persist.wdt_stale_epoch;
  if (!saveToLittleFs(st))
    Serial.println("[state] persist save failed");
}

static void persist_save_now() {
  if (g_state_mutex &&
      xSemaphoreTake(g_state_mutex, portMAX_DELAY) == pdTRUE) {
    persist_save_locked();
    xSemaphoreGive(g_state_mutex);
  } else {
    persist_save_locked();
  }
}

// Callers (net/ws/dm tasks, PSRAM stacks) only mark dirty; the
// flash write itself runs in housekeep (internal stack).  A
// PSRAM-stack task writing flash asserts when the cache is
// disabled, so no other task may call persist_save_now().
static void mark_persist_dirty() { g_persist_dirty = true; }
static void persist_save() { mark_persist_dirty(); }

static bool g_restored_weather = false;
// Restore persisted state into trackers (seed form: no broadcast).
static void persist_restore() {
  using namespace jpeq_lite::state_store;
  auto loaded = loadFromLittleFs();
  if (loaded.error)
    Serial.printf("[state] persisted state corrupt (%s); first "
                  "fetch sends in-force warnings (no seeding)\n",
                  loaded.error_message.c_str());
  g_persist = loaded.state;
  g_processed_ids.load(g_persist.processed_hashes);
  // 0.2.20 restart survival (see persist_save_locked): tornado
  // stages, held startup messages (re-held; net_task flushes
  // them when the startup window ends, exactly as if no reboot
  // had intervened), and queued copies (re-queued into the
  // Discord/MQTT queues and mirrors; the workers start after
  // setup, so nothing posts before WiFi is up -- the Discord
  // worker drops with a recorded reason if WiFi is still down,
  // as it does for any queued copy).
  if (g_safe_mode) {
    // Safe mode: dedup/tracker state above and below is still
    // restored, but held messages, queued copies and tornado
    // stages are not re-presented -- the re-presentation path
    // is one of the suspects for the young-boot crash, and the
    // copies remain in the state file for the next normal boot.
    persist_logf(LogLvl::kWarn,
                 "[state] safe mode: held/copies/tornado "
                 "restore skipped (held=%lu discord=%lu "
                 "mqtt=%lu tornado=%lu kept on flash)",
                 (unsigned long)g_persist.held_messages.size(),
                 (unsigned long)g_persist.discord_copies.size(),
                 (unsigned long)g_persist.mqtt_copies.size(),
                 (unsigned long)g_persist.tornado_stages.size());
  } else {
    std::vector<std::pair<std::string, int>> stages;
    for (const auto& t : g_persist.tornado_stages)
      stages.push_back({t.key, t.stage});
    g_tornado_stages.restore(stages);
    for (const auto& h : g_persist.held_messages) {
      jpeq_lite::NetMessage msg;
      msg.dc = h.dc;
      msg.is_test = h.is_test;
      msg.is_update = h.is_update;
      msg.source_tag = h.source_tag;
      msg.subject_key = h.subject_key;
      msg.content_key = h.content_key;
      msg.cross.clear_subjects = h.clear_subjects;
      msg.cross.force_emit = h.force_emit;
      for (const auto& line : h.lines)
        msg.lines.push_back({line.text, line.priority});
      for (const auto& facet : h.facets)
        msg.cross.add(facet.subject, facet.name, facet.value);
      HeldLock lock;
      if (g_suppressed_pending.size() < 32)
        g_suppressed_pending.push_back(std::move(msg));
    }
    int restored_discord = 0, restored_mqtt = 0;
    for (const auto& copy : g_persist.discord_copies) {
      DiscordJob job;
      std::snprintf(job.text, sizeof(job.text), "%s",
                    copy.text.c_str());
      job.urgent = copy.urgent ? 1 : 0;
      if (g_discord_queue &&
          xQueueSend(g_discord_queue, &job, 0) == pdTRUE) {
        copy_health_queued(g_discord_health, copy.urgent);
        discord_mirror_add(job.text, copy.urgent);
        ++restored_discord;
      }
    }
    for (const auto& copy : g_persist.mqtt_copies) {
      MqttJob job;
      job.len = static_cast<uint16_t>(copy.data.size());
      job.prio = static_cast<uint8_t>(copy.priority);
      std::snprintf(job.topic, sizeof(job.topic), "%s",
                    copy.topic.c_str());
      std::memcpy(job.data, copy.data.data(), copy.data.size());
      if (g_mqtt_queue &&
          xQueueSend(g_mqtt_queue, &job, 0) == pdTRUE) {
        copy_health_queued(g_mqtt_health, copy.priority <= 3);
        mqtt_mirror_add(copy.priority, job.topic, job.data,
                        job.len);
        ++restored_mqtt;
      }
    }
    if (!g_persist.tornado_stages.empty() ||
        !g_persist.held_messages.empty() || restored_discord ||
        restored_mqtt)
      persist_logf(LogLvl::kInfo,
                   "[state] restored tornado_stages=%lu held=%lu "
                   "discord_copies=%d mqtt_copies=%d",
                   (unsigned long)g_persist.tornado_stages.size(),
                   (unsigned long)g_suppressed_pending.size(),
                   restored_discord, restored_mqtt);
  }
  {
    if (!g_persist.wdt_stale_task.empty())
      persist_logf(LogLvl::kError,
                   "[wdt] previous stale task=%s age=%llds "
                   "epoch=%lld (recorded before reboot)",
                   g_persist.wdt_stale_task.c_str(),
                   (long long)g_persist.wdt_stale_age_sec,
                   (long long)g_persist.wdt_stale_epoch);
  }
  int64_t now = now_epoch_sec();
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    // Weather sent snapshot (saved every cycle but, until
    // 0.2.18, never restored: startup seeding covered it, and
    // seeding also swallowed warnings issued while down).
    // Restoring it lets the first observation diff against
    // what was already broadcast: unchanged stays silent, a
    // kind added or lifted while down still sends.  Seeding
    // the first observation instead would mark that diff as
    // already sent.
    for (const auto& a : g_persist.weather_sent) {
      g_weather.restoreSentSnapshot(
          a.area_code, a.kind_codes,
          g_persist.saved_epoch > 0 ? g_persist.saved_epoch : now);
      g_restored_weather = true;
    }
    for (const auto& v : g_persist.volcanoes) {
      jpeq_lite::ParsedVolcano p;
      p.volcano_name_jp = v.name_jp;
      p.level = v.level;
      p.condition = v.condition;
      p.warning_type_jp = v.warning_type_jp;
      p.report_time = v.issued_time;
      g_volcano_tracker.seed(p, now);
      g_volcano_tracker.restoreSent(v.name_jp, v.sent_valid,
                                    v.sent_level, v.sent_condition,
                                    v.sent_warning_type_jp);
    }
    for (const auto& r : g_persist.rivers) {
      jpeq_lite::ParsedRiver p;
      p.river_name_jp = r.name_jp;
      p.river_code = r.river_code;
      p.level = r.level;
      p.report_time = r.issued_time;
      if (!r.pref_jp.empty()) p.pref_names_jp = {r.pref_jp};
      g_river_tracker.seed(p, now);
      g_river_tracker.restoreSent(r.name_jp, r.river_code,
                                  r.sent_valid, r.sent_level);
    }
    if (!g_persist.tsunami.areas.empty()) {
      jpeq_lite::ParsedTsunami p;
      p.event_id = g_persist.tsunami.event_id;
      for (const auto& a : g_persist.tsunami.areas) {
        jpeq_lite::TsunamiArea area;
        area.name_jp = a.name_jp;
        area.grade = a.grade;
        p.areas.push_back(area);
        p.area_codes.push_back(a.region_code);
      }
      // Keep the original issue epoch so cancel suppression is
      // measured from issue, not from this restart.
      g_tsunami_tracker.seed(
          p, g_persist.tsunami.issue_epoch > 0
                 ? g_persist.tsunami.issue_epoch
                 : now);
    }
    for (const auto& t : g_persist.typhoons) {
      if (t.dissipated) continue;
      jpeq_lite::ParsedTyphoon parsed;
      parsed.report.number = t.number;
      parsed.report.name = t.name;
      parsed.typhoon_class_jp = t.class_jp;
      g_typhoon_tracker.seed(
          {parsed}, t.last_seen_epoch > 0 ? t.last_seen_epoch : now);
    }
    xSemaphoreGive(g_dm_mutex);
  }
  Serial.printf("[state] restored weather=%lu volcano=%lu river=%lu "
                "typhoon=%lu tsunami_areas=%lu processed=%lu "
                "memorial=%lu\n",
                (unsigned long)g_persist.weather_sent.size(),
                (unsigned long)g_persist.volcanoes.size(),
                (unsigned long)g_persist.rivers.size(),
                (unsigned long)g_persist.typhoons.size(),
                (unsigned long)g_persist.tsunami.areas.size(),
                (unsigned long)g_processed_ids.size(),
                (unsigned long)g_persist.memorial_sent_keys.size());
  persist_logf(LogLvl::kInfo,
               "[state] restored weather=%lu volcano=%lu "
               "river=%lu typhoon=%lu tsunami_areas=%lu "
               "processed=%lu",
               (unsigned long)g_persist.weather_sent.size(),
               (unsigned long)g_persist.volcanoes.size(),
               (unsigned long)g_persist.rivers.size(),
               (unsigned long)g_persist.typhoons.size(),
               (unsigned long)g_persist.tsunami.areas.size(),
               (unsigned long)g_processed_ids.size());
}

// ---- EEW / EQ / tsunami dispatch (WebSocket frames) --------------------
static std::vector<std::pair<std::string, std::string>>
    g_eew_prev_summary;  // eventId -> detail summary (cancel quote)
static std::vector<std::string> g_eew_sent_events;  // map URL first only
static std::vector<std::pair<std::string, int>> g_eq_seen;  // id -> code
// Cross-source eq identity (origin minute + hypocenter name
// JP): P2PQuake _id and Wolfx/JMA EventID are different ID
// spaces, so Wolfx eqlist redundancy dedups on this.
static std::vector<std::string> g_eq_cross_keys;
static std::string eq_cross_key_of(const jpeq_lite::EqReport& eq) {
  return eq.time_display.substr(0, 16) + "|" +
         eq.hypocenter_name_jp;
}
// VXSE/P2P stage sent per origin minute: 51 flash, 52 hypocenter,
// 53 final.  P2P 554 counts as 51, P2P/Wolfx 551 as 53, so the JMA
// VXSE redundancy path only sends what no route has sent yet.
static std::vector<std::pair<std::string, int>> g_eq_stage;
static std::string eq_origin_key(const std::string& t) {
  return t.size() >= 16 ? t.substr(0, 16) : t;
}
static int eq_stage_of(const std::string& key) {
  for (auto& [k, v] : g_eq_stage) if (k == key) return v;
  return 0;
}
static void eq_note_stage(const std::string& key, int stage) {
  if (key.empty()) return;
  for (auto& [k, v] : g_eq_stage)
    if (k == key) { if (stage > v) v = stage; return; }
  g_eq_stage.push_back({key, stage});
  if (g_eq_stage.size() > 256) g_eq_stage.erase(g_eq_stage.begin());
}
static volatile bool g_eq_catchup_pending = false;

static std::string eew_prev_summary_of(const std::string& event_id) {
  for (const auto& [id, summary] : g_eew_prev_summary)
    if (id == event_id) return summary;
  return "";
}

// Caller holds g_eew_mutex (see the wrapper below): the gate
// and the prev-summary/sent-event lists are shared by the
// P2PQuake and Wolfx tasks under simultaneous hold.
static void handle_network_eew_locked(const jpeq_lite::EewEvent& ev,
                                      uint64_t t0_us,
                                      bool is_test = false) {
  uint64_t t1 = now_us();
  double now_sec = static_cast<double>(now_epoch_sec());
  auto decision = g_eew_gate.evaluate(ev, now_sec);
  using D = jpeq_lite::EewGate::Decision;
  const char* decision_name =
      decision == D::kSend ? "send"
      : decision == D::kSendCancel ? "send-cancel"
      : decision == D::kDropInvalid ? "drop-invalid"
      : decision == D::kDropDuplicate ? "drop-duplicate"
      : decision == D::kDropFiltered ? "drop-filtered-below-scale"
      : decision == D::kDropNotFirst ? "drop-not-first"
      : decision == D::kDefer ? "defer-throttle"
                               : "unknown";
  const char* src_name =
      ev.source == jpeq_lite::EewSource::kWolfx ? "Wolfx"
                                                : "P2PQuake";
  if (decision == D::kDefer) {
    mark_eew_active();  // a send is pending inside the window
    Serial.printf("[eew] deferred serial=%d event=%s\n",
                  ev.serial ? *ev.serial : -1, ev.eventId.c_str());
    persist_logf(LogLvl::kInfo,
                 "[eew] decision=%s src=%s event=%s serial=%d "
                 "maxScale=%d cancel=%d",
                 decision_name, src_name, ev.eventId.c_str(),
                 ev.serial ? *ev.serial : -1, ev.maxScale,
                 ev.isCancel ? 1 : 0);
    return;
  }
  if (decision != D::kSend && decision != D::kSendCancel) {
    Serial.printf("[eew] dropped decision=%s serial=%d maxScale=%d\n",
                  decision_name, ev.serial ? *ev.serial : -1,
                  ev.maxScale);
    persist_logf(LogLvl::kInfo,
                 "[eew] decision=%s src=%s event=%s serial=%d "
                 "maxScale=%d cancel=%d",
                 decision_name, src_name, ev.eventId.c_str(),
                 ev.serial ? *ev.serial : -1, ev.maxScale,
                 ev.isCancel ? 1 : 0);
    return;
  }
  auto cfg = cfg_snapshot();
  if (!cfg.enable_eew) {  // ENABLE_EEW: state consumed, send skipped
    Serial.printf("[eew] send skipped (disabled) %s\n",
                  ev.eventId.c_str());
    persist_logf(LogLvl::kInfo, "[eew] send skipped (disabled) %s",
                 ev.eventId.c_str());
    return;
  }
  bool first_send =
      std::find(g_eew_sent_events.begin(), g_eew_sent_events.end(),
                ev.eventId) == g_eew_sent_events.end();
  jpeq_lite::RenderOptions opt;
  opt.is_test = is_test;
  // EEW_MAP_URL_MODE (Python: independent of ENABLE_MAP_URL).
  opt.include_map_url =
      !ev.isCancel &&
      (cfg.eew_map_url_mode ==
           jpeq_lite::runtime_config::EewMapUrlMode::kAll ||
       (cfg.eew_map_url_mode ==
            jpeq_lite::runtime_config::EewMapUrlMode::kFirst &&
        first_send));
  std::string prev = ev.isCancel ? eew_prev_summary_of(ev.eventId) : "";
  bool queued = offer_network_eew_timed(ev, opt, t0_us, t1, prev);
  Serial.printf("[eew] %s serial=%d cancel=%d queued=%d\n",
                ev.eventId.c_str(), ev.serial ? *ev.serial : -1,
                ev.isCancel ? 1 : 0, queued ? 1 : 0);
  persist_logf(LogLvl::kInfo,
               "[eew] %s serial=%d cancel=%d queued=%d maxScale=%d",
               ev.eventId.c_str(), ev.serial ? *ev.serial : -1,
               ev.isCancel ? 1 : 0, queued ? 1 : 0, ev.maxScale);
  if (ev.isCancel) {
    g_eew_prev_summary.erase(
        std::remove_if(g_eew_prev_summary.begin(),
                       g_eew_prev_summary.end(),
                       [&](const auto& kv) {
                         return kv.first == ev.eventId;
                       }),
        g_eew_prev_summary.end());
    g_eew_sent_events.erase(
        std::remove(g_eew_sent_events.begin(),
                    g_eew_sent_events.end(), ev.eventId),
        g_eew_sent_events.end());
  }
  if (!ev.isCancel) {
    if (first_send) {
      g_eew_sent_events.push_back(ev.eventId);
      if (g_eew_sent_events.size() > 64)
        g_eew_sent_events.erase(g_eew_sent_events.begin());
    }
    std::string summary =
        g_pipeline->net_renderer().eewDetailSummary(ev);
    bool replaced = false;
    for (auto& [id, s] : g_eew_prev_summary)
      if (id == ev.eventId) { s = summary; replaced = true; }
    if (!replaced) {
      g_eew_prev_summary.push_back({ev.eventId, summary});
      if (g_eew_prev_summary.size() > 64)
        g_eew_prev_summary.erase(g_eew_prev_summary.begin());
    }
  }
}

// EEW entry from either WebSocket task (and the serial test
// path): serialised so simultaneous P2PQuake+Wolfx arrivals
// cannot race the gate -- first arrival sends, the second
// copy is the gate's duplicate.
static void handle_network_eew(const jpeq_lite::EewEvent& ev,
                               uint64_t t0_us, bool is_test = false) {
  if (g_eew_mutex) xSemaphoreTake(g_eew_mutex, portMAX_DELAY);
  try {
    handle_network_eew_locked(ev, t0_us, is_test);
  } catch (const std::bad_alloc&) {
    ++g_alloc_contained;
    persist_logf(LogLvl::kError,
                 "[alloc] contained kind=eew-render event=%s "
                 "heap=%lu; this report dropped, the other EEW "
                 "route and later serials still arrive",
                 ev.eventId.c_str(),
                 (unsigned long)ESP.getFreeHeap());
  }
  if (g_eew_mutex) xSemaphoreGive(g_eew_mutex);
}

static void record_eq_history(const jpeq_lite::ParsedEq& parsed) {
  const auto& eq = parsed.report;
  jpeq_lite::DmEqEvent ev;
  ev.time = eq.time_display;
  ev.epicenter_en =
      g_pipeline->net_renderer().epicenterEn(eq.hypocenter_name_jp);
  ev.has_name = !eq.hypocenter_name_jp.empty();
  ev.mag_valid = eq.magnitude.has_value() || eq.magnitude_over10;
  ev.magnitude = eq.magnitude ? *eq.magnitude : 0.0;
  ev.max_scale = eq.max_scale;
  ev.code = parsed.code;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    g_dm_history.addEq(ev);
    xSemaphoreGive(g_dm_mutex);
  }
}

static void handle_network_eq(const jpeq_lite::ParsedEq& parsed,
                              bool send_it,
                              const char* source_tag = "P2P") {
  const auto& eq = parsed.report;
  auto cfg = cfg_snapshot();
  if (parsed.code == 554) {
    eq_note_stage(eq_origin_key(eq.time_display), 51);
    // 554 is the seismic-intensity flash (震度速報), not a
    // preliminary earthquake report: it has no hypocenter, must
    // not enter EQ history, and must not block the 551 that
    // follows for the same event.
    Serial.printf("[eq] 554 intensity flash recorded only I=%d\n",
                  eq.max_scale);
    return;
  }
  // Cross-source dedup (2026-12-17): same origin minute +
  // hypocenter from P2P/JMA/Wolfx/satellite-adjacent routes is
  // one earthquake; first arrival wins.  Corrections and
  // cancellations still go out.  (Previously only Wolfx was
  // checked and JMA-after-P2P duplicated, e.g. Northern
  // IBARAKI M3.6 sent as both [P2P] and [JMA].)
  if (parsed.code == 551 && !eq.correction && !eq.cancelled &&
      !eq.hypocenter_name_jp.empty()) {
    std::string cross = eq_cross_key_of(eq);
    if (std::find(g_eq_cross_keys.begin(), g_eq_cross_keys.end(),
                  cross) != g_eq_cross_keys.end()) {
      Serial.printf("[eq] cross-source duplicate skipped src=%s %s\n",
                    source_tag, cross.c_str());
      return;
    }
  }
  if (parsed.code == 551)
    eq_note_stage(eq_origin_key(eq.time_display), 53);
  // Dedup: known id dropped unless existing was 554 preliminary
  // (handle_event); completeness refinement is approximated by
  // code, the material Lite retains.
  for (auto& [id, code] : g_eq_seen) {
    if (id == eq.event_id && !eq.event_id.empty()) {
      if (eq.correction) break;  // 訂正: re-broadcast corrected form
      Serial.printf("[eq] duplicate %s dropped\n", eq.event_id.c_str());
      return;
    }
  }
  if (!eq.event_id.empty()) {
    bool known = false;
    for (auto& [id, code] : g_eq_seen)
      if (id == eq.event_id) known = true;
    if (!known) {
      g_eq_seen.push_back({eq.event_id, parsed.code});
      if (g_eq_seen.size() > 250) g_eq_seen.erase(g_eq_seen.begin());
    }
  }
  {
    std::string cross = eq_cross_key_of(eq);
    if (std::find(g_eq_cross_keys.begin(), g_eq_cross_keys.end(),
                  cross) == g_eq_cross_keys.end()) {
      g_eq_cross_keys.push_back(cross);
      if (g_eq_cross_keys.size() > 250)
        g_eq_cross_keys.erase(g_eq_cross_keys.begin());
    }
  }
  record_eq_history(parsed);
  g_dm_save_dirty = true;
  if (!send_it) return;  // 554 preliminary: record only
  if (!cfg.enable_eq) {  // ENABLE_EQ: history kept, send skipped
    Serial.printf("[eq] send skipped (disabled) %s\n",
                  eq.event_id.c_str());
    persist_logf(LogLvl::kInfo, "[eq] send skipped (disabled) %s",
                 eq.event_id.c_str());
    return;
  }
  // Distant (Foreign) and hypocenter-only (Destination) reports
  // carry maxScale -1 and no points; they are still broadcast.
  bool hypocenter_only = eq.max_scale < 0 &&
                         (eq.issue_type == "Foreign" ||
                          eq.issue_type == "Destination" ||
                          !eq.hypocenter_name_jp.empty());
  if (!hypocenter_only && eq.max_scale < cfg.min_sendo_scale)
    return;  // MIN_SENDO_SCALE
  jpeq_lite::RenderOptions opt;
  opt.include_map_url = cfg.enable_map_url;  // ENABLE_MAP_URL
  auto msg = g_pipeline->net_renderer().renderEq(eq, opt);
  msg.source_tag = source_tag;
  int queued = offer_net_message(msg);
  char mag_text[16];
  fmt_tenths(mag_text, sizeof(mag_text),
             eq.magnitude ? *eq.magnitude : -1.0);
  Serial.printf("[eq] %s M=%s I=%d queued=%d\n", eq.event_id.c_str(),
                mag_text, eq.max_scale, queued);
  persist_logf(LogLvl::kInfo, "[eq] %s M=%s I=%d queued=%d",
               eq.event_id.c_str(), mag_text, eq.max_scale,
               queued);
  char clk[16];
  clock_string(clk, sizeof(clk));
  char label[72];
  std::snprintf(label, sizeof(label), "RX %s NET EQ", clk);
  // RX = received summary; the rendered telegram goes to TX.
  char summary[160];
  std::snprintf(summary, sizeof(summary),
                "EQ received via %s: %s M%s I=%d queued=%d",
                source_tag, eq.event_id.c_str(), mag_text,
                eq.max_scale, queued);
  display_note_rx(label, summary, 1);
}

static void handle_network_tsunami(const jpeq_lite::ParsedTsunami& parsed) {
  std::optional<jpeq_lite::TsunamiTracker::Outcome> outcome;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    // JMA cross-check result is supplied by the fallback poll;
    // unknown here, so cancellation suppression uses the 300 s
    // unknown window exactly as Python when the check fails.
    outcome = g_tsunami_tracker.apply(parsed, now_epoch_sec(),
                                      std::nullopt);
    xSemaphoreGive(g_dm_mutex);
  }
  if (!outcome || !outcome->send) {
    Serial.println("[tsu] repeat/suppressed, not sent");
    return;
  }
  if (!cfg_snapshot().enable_tsunami) {  // ENABLE_TSUNAMI
    Serial.println("[tsu] send skipped (disabled)");
    persist_log(LogLvl::kInfo, "[tsu] send skipped (disabled)");
    g_persist_dirty = true;
    return;
  }
  auto msg = g_pipeline->net_renderer().renderTsunami(
      outcome->report, jpeq_lite::RenderOptions{});
  msg.source_tag = "P2P";  // P2PQuake 552 path
  int queued = offer_net_message(msg);
  std::vector<std::string> lines;
  for (const auto& line : msg.lines) lines.push_back(line.text);
  if (queued) record_tsunami_broadcast(lines);
  Serial.printf("[tsu] cancelled=%d areas=%lu queued=%d\n",
                parsed.cancelled ? 1 : 0,
                (unsigned long)parsed.areas.size(), queued);
  persist_logf(LogLvl::kInfo, "[tsu] cancelled=%d areas=%lu queued=%d",
               parsed.cancelled ? 1 : 0,
               (unsigned long)parsed.areas.size(), queued);
  g_persist_dirty = true;
}

static int json_code_of(const std::string& payload) {
  size_t pos = payload.find("\"code\"");
  if (pos == std::string::npos) return 0;
  pos = payload.find(':', pos);
  if (pos == std::string::npos) return 0;
  return std::atoi(payload.c_str() + pos + 1);
}

static void dispatch_p2p_frame(const std::string& payload,
                               uint64_t t0_us) {
  ++g_net_rx_frames;
  g_p2p_last_rx_ms = millis();
  int code = json_code_of(payload);
  if (code == 551 || code == 552 || code == 554 || code == 556) {
    char key[24];
    std::snprintf(key, sizeof(key), "code%d", code);
    tg_fetch_log("P2P", code == 552 ? "tsunami"
                         : code == 556 ? "eew" : "eq", key);
  }
  if (code == 556) {
    if (auto ev = jpeq_lite::parseP2pQuakeEew(payload))
      handle_network_eew(*ev, t0_us);
    else
      persist_logf(LogLvl::kWarn,
                   "[eew] parse FAILED src=P2PQuake code=556 "
                   "bytes=%lu",
                   (unsigned long)payload.size());
    return;
  }
  if (code == 552) {
    if (auto parsed = jpeq_lite::parseP2pQuakeTsunami(payload))
      handle_network_tsunami(*parsed);
    else
      persist_logf(LogLvl::kWarn,
                   "[tsu] parse FAILED src=P2PQuake code=552 "
                   "bytes=%lu",
                   (unsigned long)payload.size());
    return;
  }
  if (code == 554 || code == 551) {
    if (auto parsed = jpeq_lite::parseP2pQuakeEq(payload))
      handle_network_eq(*parsed, code == 551);
    else
      persist_logf(LogLvl::kWarn,
                   "[eq] parse FAILED src=P2PQuake code=%d "
                   "bytes=%lu",
                   code, (unsigned long)payload.size());
    return;
  }
  if (code == 9611) return;  // userquake evaluation, not EEW/EQ
  // Other codes ignored (Python _dispatch_payload).
}

static void dispatch_wolfx_frame(const std::string& payload,
                                 uint64_t t0_us) {
  ++g_net_rx_frames;
  auto kind = jpeq_lite::classifyWolfxFrame(payload);
  if (kind == jpeq_lite::WolfxKind::kHeartbeat) return;
  tg_fetch_log("WFX",
               "eew",
               "wolfx");
  if (kind == jpeq_lite::WolfxKind::kEew) {
    if (auto ev = jpeq_lite::parseWolfxEew(payload))
      handle_network_eew(*ev, t0_us);
    else
      persist_logf(LogLvl::kWarn,
                   "[eew] parse FAILED src=Wolfx bytes=%lu",
                   (unsigned long)payload.size());
    return;
  }
  static uint32_t wolfx_unknown = 0;
  if (++wolfx_unknown == 1 || wolfx_unknown % 100 == 0)
    persist_logf(LogLvl::kWarn,
                 "[eew] unknown Wolfx frame kind=%d bytes=%lu "
                 "count=%lu",
                 static_cast<int>(kind),
                 (unsigned long)payload.size(),
                 (unsigned long)wolfx_unknown);
}

// Simultaneous EEW hold (2026-12-17, Python parity): P2PQuake
// and Wolfx are both connected at once, first arrival wins,
// and the shared EewGate dedup (same JMA eventId:serial on
// both routes) drops the second copy.  Each socket has its
// own task so one route's blocking reconnect (TLS handshake
// up to seconds) never delays polling the other route's EEW
// frames; dispatch into the gate is serialised by g_eew_mutex.
//
// TLS budget: both WebSockets plus one fetch session is three
// held contexts.  The 2026-12-13 measurement (third handshake
// failing PSA -141) predates the reserve top-up and the
// one-fetch-host rule, so three are attempted; a -141 defers
// the non-EEW job only and never drops an EEW socket
// (0.2.18, log_tls_oom_job_defers).  Reconnect handshakes
// themselves close the held fetch sessions first, so a
// WebSocket reconnect is never the third context.
static bool ws_connect(jpeq_fetch::WsClient& client, const char* url) {
  // One TLS handshake at a time: mbedTLS buffers are internal
  // RAM (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC) and concurrent
  // handshakes exhaust the heap on device.  Held fetch
  // sessions count against the same budget: reconnecting
  // next to them failed PSA -141 (20 failures in the
  // 2026-12-14..16 log), so close them first; the polling
  // cycle re-handshakes.
  xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
  close_all_fetch_sessions_locked();
  tls_reserve_release();
  bool connected = client.connectUrl(url);
  tls_reserve_acquire();
  xSemaphoreGive(g_tls_mutex);
  return connected;
}

static jpeq_fetch::WsClient::Options ws_options() {
  jpeq_fetch::WsClient::Options opt;
  opt.tls.verify = jpeq_fetch::WsTlsVerify::kCustomPem;
  opt.tls.ca_pem = jpeq_fetch::kCaGtsRootR4;
  return opt;
}

static void ws_p2p_task(void*) {
  jpeq_fetch::WsClient p2p(ws_options());
  auto ws_cfg = cfg_snapshot();
  jpeq_lite::Backoff backoff(ws_cfg.ws_backoff_init_sec,
                             ws_cfg.ws_backoff_max_sec);
  uint64_t next_connect_ms = 0;
  uint64_t next_ping_ms = millis() + 30000;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      if (p2p.connected()) p2p.disconnect(false);
      g_ws_p2p_up = false;
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!p2p.connected() && millis() >= next_connect_ms) {
      if (ws_connect(p2p, jpeq_lite::endpoints::kP2pQuakeWs)) {
        backoff.reset();
        g_health_p2pquake.recordSuccess(now_epoch_sec());
        static bool p2p_ever_connected = false;
        if (p2p_ever_connected) g_eq_catchup_pending = true;
        p2p_ever_connected = true;
        Serial.println("[ws] P2PQuake connected");
        persist_log(LogLvl::kInfo, "[ws] P2PQuake connected");
      } else {
        g_health_p2pquake.recordFailure(now_epoch_sec());
        next_connect_ms = millis() + jpeq_fetch::reconnectStaggerMs(
            static_cast<uint32_t>(backoff.nextDelaySec()) * 1000,
            esp_random(), 2000);
        Serial.printf("[ws] P2PQuake connect failed (%s http=%d "
                      "heap=%u max=%u), retry in %ds\n",
                      p2p.lastConnectError(), p2p.lastHttpStatus(),
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)ESP.getMaxAllocHeap(),
                      backoff.currentSec());
        persist_logf(LogLvl::kWarn,
                     "[ws] P2PQuake connect failed (%s http=%d "
                     "heap=%u max=%u), retry in %ds",
                     p2p.lastConnectError(), p2p.lastHttpStatus(),
                     (unsigned)ESP.getFreeHeap(),
                     (unsigned)ESP.getMaxAllocHeap(),
                     backoff.currentSec());
      }
    }
    if (p2p.connected()) {
      if (jpeq_fetch::wsSilentTooLong(p2p.stats().last_rx_us,
                                      esp_timer_get_time())) {
        // Ping goes out every 30 s; 60 s without any frame
        // (pong included) means the socket is dead.  Wolfx,
        // held simultaneously, covers EEW while P2PQuake
        // reconnects.
        p2p.disconnect(false);
        g_health_p2pquake.recordFailure(now_epoch_sec());
        next_connect_ms = millis() + jpeq_fetch::reconnectStaggerMs(
            static_cast<uint32_t>(backoff.nextDelaySec()) * 1000,
            esp_random(), 2000);
        Serial.println("[ws] P2PQuake silent 60s, dropping "
                       "(Wolfx covers)");
        persist_log(LogLvl::kWarn,
                    "[ws] P2PQuake silent 60s, reconnecting");
      }
    }
    g_ws_p2p_up = p2p.connected();
    bool busy = false;
    if (p2p.connected()) {
      int n;
      while ((n = p2p.poll([](const std::string& payload, bool is_text,
                              int64_t recv_us) {
                if (is_text) {
                  note_processing(kProcWsP2p);
                  run_contained("ws-p2p-frame", [&] {
                    dispatch_p2p_frame(
                        payload, static_cast<uint64_t>(recv_us));
                  });
                }
              })) > 0)
        busy = true;
      if (n < 0) {
        g_health_p2pquake.recordFailure(now_epoch_sec());
        next_connect_ms = millis() + jpeq_fetch::reconnectStaggerMs(
            static_cast<uint32_t>(backoff.nextDelaySec()) * 1000,
            esp_random(), 2000);
        Serial.println("[ws] P2PQuake disconnected");
        persist_log(LogLvl::kWarn, "[ws] P2PQuake disconnected");
      }
    }
    g_ws_p2p_up = p2p.connected();
    if (millis() >= next_ping_ms) {
      next_ping_ms = millis() + 30000;
      if (p2p.connected()) p2p.sendPing();
    }
    // Deferred EEW (serial >= 4 throttle, latest wins).  Gate
    // state is shared with the Wolfx task: hold g_eew_mutex
    // across take + offer.
    if (g_eew_mutex) xSemaphoreTake(g_eew_mutex, portMAX_DELAY);
    std::optional<jpeq_lite::EewEvent> deferred;
    try {
      deferred = g_eew_gate.takeDeferred(
          static_cast<double>(now_epoch_sec()));
    } catch (const std::bad_alloc&) {
      ++g_alloc_contained;
      persist_log(LogLvl::kError,
                  "[alloc] contained kind=eew-deferred");
    }
    if (deferred) {
      if (!cfg_snapshot().enable_eew) {
        Serial.println("[eew] deferred send skipped (disabled)");
      } else {
        uint64_t t0 = now_us();
        jpeq_lite::RenderOptions opt;
        try {
          offer_network_eew_timed(*deferred, opt, t0, t0, "");
        } catch (const std::bad_alloc&) {
          ++g_alloc_contained;
          persist_log(LogLvl::kError,
                      "[alloc] contained kind=eew-deferred-render");
        }
        Serial.println("[eew] deferred report sent");
        persist_log(LogLvl::kInfo, "[eew] deferred report sent");
      }
    }
    if (g_eew_mutex) xSemaphoreGive(g_eew_mutex);
    if (!busy) vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static void ws_wolfx_task(void*) {
  jpeq_fetch::WsClient wolfx(ws_options());
  auto ws_cfg = cfg_snapshot();
  jpeq_lite::Backoff backoff(ws_cfg.ws_backoff_init_sec,
                             ws_cfg.ws_backoff_max_sec);
  // Boot stagger only: P2PQuake (primary) handshakes first.
  // Reconnects after a drop are not delayed beyond backoff.
  uint64_t next_connect_ms = millis() + 3000;
  uint64_t next_ping_ms = millis() + 30000;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      if (wolfx.connected()) wolfx.disconnect(false);
      g_ws_wolfx_up = false;
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    // No yield: Wolfx disconnects only for its own socket
    // state (silence below, poll error, WiFi loss), never for
    // another job's TLS failure.
    if (wolfx.connected() &&
        jpeq_fetch::wsSilentTooLong(wolfx.stats().last_rx_us,
                                    esp_timer_get_time())) {
      // Ping every 30 s and heartbeat frames arrive on this
      // route, so 60 s of silence is a half-open socket.
      // P2PQuake covers EEW while Wolfx reconnects; the
      // forecast form is absent only for the reconnect gap,
      // not for a 30-minute yield.
      wolfx.disconnect(false);
      g_health_wolfx.recordFailure(now_epoch_sec());
      next_connect_ms = millis() + jpeq_fetch::reconnectStaggerMs(
          static_cast<uint32_t>(backoff.nextDelaySec()) * 1000,
          esp_random(), 2000);
      Serial.println("[ws] Wolfx silent 60s, dropping "
                     "(P2PQuake covers)");
      persist_log(LogLvl::kWarn,
                  "[ws] Wolfx silent 60s, reconnecting");
    }
    if (!wolfx.connected() && millis() >= next_connect_ms) {
      if (ws_connect(wolfx, jpeq_lite::endpoints::kWolfxWs)) {
        backoff.reset();
        g_health_wolfx.recordSuccess(now_epoch_sec());
        Serial.println("[ws] Wolfx connected");
        persist_log(LogLvl::kInfo, "[ws] Wolfx connected");
      } else {
        g_health_wolfx.recordFailure(now_epoch_sec());
        next_connect_ms = millis() + jpeq_fetch::reconnectStaggerMs(
            static_cast<uint32_t>(backoff.nextDelaySec()) * 1000,
            esp_random(), 2000);
        Serial.printf("[ws] Wolfx connect failed (%s http=%d), "
                      "retry in %ds\n",
                      wolfx.lastConnectError(),
                      wolfx.lastHttpStatus(), backoff.currentSec());
        persist_logf(LogLvl::kWarn,
                     "[ws] Wolfx connect failed (%s http=%d), "
                     "retry in %ds",
                     wolfx.lastConnectError(),
                     wolfx.lastHttpStatus(), backoff.currentSec());
      }
    }
    g_ws_wolfx_up = wolfx.connected();
    bool busy = false;
    if (wolfx.connected()) {
      int n;
      while ((n = wolfx.poll([](const std::string& payload,
                                bool is_text, int64_t recv_us) {
                if (is_text) {
                  note_processing(kProcWsWolfx);
                  run_contained("ws-wolfx-frame", [&] {
                    dispatch_wolfx_frame(
                        payload, static_cast<uint64_t>(recv_us));
                  });
                }
              })) > 0)
        busy = true;
      if (n < 0) {
        g_health_wolfx.recordFailure(now_epoch_sec());
        next_connect_ms = millis() + jpeq_fetch::reconnectStaggerMs(
            static_cast<uint32_t>(backoff.nextDelaySec()) * 1000,
            esp_random(), 2000);
        Serial.println("[ws] Wolfx disconnected");
        persist_log(LogLvl::kWarn, "[ws] Wolfx disconnected");
      }
    }
    g_ws_wolfx_up = wolfx.connected();
    if (millis() >= next_ping_ms) {
      next_ping_ms = millis() + 30000;
      if (wolfx.connected()) wolfx.sendPing();
    }
    if (!busy) vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ---- HTTPS polling helpers ----------------------------------------------

// Pinned root per input host (see src/fetch/ca_roots.hpp for why
// the Mozilla bundle is not used for these): JMA anchors at
// GlobalSign Root R46, P2PQuake/Wolfx at GTS Root R4.
static void pin_tls_root(const char* url,
                         jpeq_fetch::HttpGetOptions& opt) {
  if (std::strstr(url, "jma.go.jp") != nullptr) {
    opt.tls.verify = jpeq_fetch::HttpTlsVerify::kCustomPem;
    opt.tls.ca_pem = jpeq_fetch::kCaGlobalSignRootR46;
  } else if (std::strstr(url, "p2pquake.net") != nullptr ||
             std::strstr(url, "wolfx.jp") != nullptr) {
    opt.tls.verify = jpeq_fetch::HttpTlsVerify::kCustomPem;
    opt.tls.ca_pem = jpeq_fetch::kCaGtsRootR4;
  }
}

// Keep-alive sessions, one slot per fetch host (www.jma.go.jp,
// www.data.jma.go.jp, api.p2pquake.net, api.wolfx.jp) but only
// one of them open at a time.  Fresh TLS handshakes for every GET
// fragmented the internal heap until no handshake could allocate
// its buffers (measured 2026-12-13); a held session allocates
// once for a run of GETs to its host.  Holding two hosts' sessions
// next to the EEW WebSockets starved the next handshake instead
// (PSA -141, R8 all-office failures 2026-12-15/16), so a TLS
// fetch closes every other host's session first
// (fetchSessionShouldClose in src/fetch/http_get.hpp).  All
// fetches serialise on g_tls_mutex, so no extra locking.
struct FetchSessionSlot {
  std::string host;
  jpeq_fetch::HttpSession session;
};
static FetchSessionSlot g_fetch_sessions[4];
static jpeq_fetch::HttpSession* fetch_session_for(const char* url) {
  jpeq_fetch::HttpUrlParts parts;
  if (!jpeq_fetch::parseHttpUrl(url, parts)) return nullptr;
  FetchSessionSlot* empty = nullptr;
  for (auto& slot : g_fetch_sessions) {
    if (slot.host == parts.host) return &slot.session;
    if (slot.host.empty() && !empty) empty = &slot;
  }
  if (!empty) empty = &g_fetch_sessions[0];
  empty->session.close();
  empty->host = parts.host;
  return &empty->session;
}

static void close_fetch_session(const char* host) {
  xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
  for (auto& slot : g_fetch_sessions)
    if (slot.host == host) slot.session.close();
  tls_reserve_top_up();  // heap emptiest right after a close
  xSemaphoreGive(g_tls_mutex);
}

// Caller holds g_tls_mutex.
static void close_all_fetch_sessions_locked() {
  for (auto& slot : g_fetch_sessions) slot.session.close();
  tls_reserve_top_up();  // heap emptiest right after a close
}

static void close_all_fetch_sessions() {
  xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
  close_all_fetch_sessions_locked();
  xSemaphoreGive(g_tls_mutex);
}

static int fetch_sessions_open() {
  int open = 0;
  for (auto& slot : g_fetch_sessions)
    if (slot.session.isOpen()) ++open;
  return open;
}

// Prepare one fetch attempt; caller holds g_tls_mutex and passes
// the slot fetch_session_for() returned (nullptr on a bad URL).
// Closes every other host's open session so this fetch never
// handshakes -- predicted, or via the stale-keep-alive retry
// inside HttpSession::get -- next to a second held fetch context,
// and releases the handshake reserve only when a handshake will
// actually run (releasing/re-acquiring it for every reused GET
// would itself churn a large internal block ~70x per cycle).
// Returns true when the caller must re-acquire the reserve after
// the GET.  A bad URL or plain-http target closes nothing and
// keeps the reserve.
static bool fetch_prepare_locked(const char* url,
                                 jpeq_fetch::HttpSession* session,
                                 const jpeq_fetch::HttpGetOptions& opt) {
  jpeq_fetch::HttpUrlParts parts;
  if (!session || !jpeq_fetch::parseHttpUrl(url, parts) || !parts.tls)
    return false;
  for (auto& slot : g_fetch_sessions) {
    if (jpeq_fetch::fetchSessionShouldClose(
            slot.host.c_str(), slot.session.isOpen(),
            parts.host.c_str(), parts.tls))
      slot.session.close();
  }
  const bool handshake = !session->wouldReuse(url, opt.tls);
  if (handshake) {
    // The sessions just closed freed their buffers; grow the
    // reserve into that space first, then hand the whole block
    // to the handshake.
    tls_reserve_top_up();
    tls_reserve_release();
  }
  return handshake;
}

// Retry backoff between transport-failure attempts (Python
// request_with_retry: sleep 1 s, then 2 s).  The TLS mutex is NOT
// held while sleeping.  EEW preemption: if an EEW starts during the
// backoff, the retry is abandoned and the fetch reports failure;
// the next polling cycle retries naturally.  (Python has no EEW
// preemption of fetches; Lite's R8 sweep already aborts for EEW,
// an intentional hardware difference.)
static bool fetch_retry_backoff(int attempt, const char* url) {
  uint32_t wait_ms = jpeq_fetch::httpRetryBackoffMs(attempt);
  Serial.printf("[fetch] transport failure, retry in %lu ms: %s\n",
                (unsigned long)wait_ms, url);
  for (uint32_t slept = 0; slept < wait_ms; slept += 50) {
    if (eew_active_now()) {
      Serial.println("[fetch] retry abandoned for EEW");
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return !eew_active_now();
}

// One logical GET with Python request_with_retry parity: transport
// failures only (never an HTTP status), `attempts` tries total
// (R8 office 3, everything else 2), 1 s / 2 s backoff, connect 5 s /
// read 15 s per attempt.  total_ms, when set, bounds each attempt
// (Python's (5, 15) timeout is per attempt, not shared across
// retries).  The body buffer is cleared before every attempt so a
// partial body from a failed attempt never leaks into the retry.
// fetch_ok/fetch_ng count the logical outcome once, as before.
// Non-emergency TLS serialisation (0.2.20): while a Discord post
// holds the slot, fetch waits instead of handshaking a third
// context next to the EEW WebSockets and the Discord session.
// Bounded (20 s); EEW activity abandons the fetch at once (the
// next polling cycle retries), so the EEW path is never held.
// Emergency Discord copies never wait for fetch: they close the
// fetch sessions first (discord_post_once), and a fetch already
// in flight holds g_tls_mutex for its transfer, which is the
// serialisation point for that overlap.
static bool wait_for_discord_slot() {
  if (!g_discord_tls_active) return true;
  uint32_t start = millis();
  while (g_discord_tls_active && millis() - start < 20000) {
    if (eew_active_now()) return false;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return !eew_active_now();
}

static bool http_get_string(const char* url, std::string& body,
                            size_t cap, uint32_t total_ms = 0,
                            int attempts = 2) {
  if (!wait_for_discord_slot()) return false;
  if (!fetch_gate_allows(url)) return false;  // host in backoff
  jpeq_fetch::HttpGetOptions opt;
  opt.max_body_bytes = cap;
  opt.total_timeout_ms = total_ms;
  pin_tls_root(url, opt);
  jpeq_fetch::HttpGetResult result;
  int sessions_open_snapshot = 0;
  size_t reserve_snapshot = 0;
  for (int attempt = 0;; ++attempt) {
    body.clear();
    body.reserve(cap < 65536 ? cap : 65536);
    xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
    auto* session = fetch_session_for(url);
    const bool handshake = fetch_prepare_locked(url, session, opt);
    result = session
        ? session->get(url,
                       [&body](const uint8_t* data, size_t len) {
                         body.append(reinterpret_cast<const char*>(data),
                                     len);
                         return true;
                       },
                       opt)
        : jpeq_fetch::httpGetString(url, body, opt);
    if (handshake) tls_reserve_acquire();
    sessions_open_snapshot = fetch_sessions_open();
    reserve_snapshot = g_tls_reserve_size;
    xSemaphoreGive(g_tls_mutex);
    // Sequential TLS handshakes are CPU-heavy; without a real delay
    // between fetches the core-1 idle task starves and the task
    // watchdog reboots the unit mid-cycle (measured 2026-12-13,
    // IDLE1 trigger during the first successful JMA cycle).
    vTaskDelay(pdMS_TO_TICKS(50));
    if (result.ok()) {
      ++g_net_fetch_ok;
      fetch_note_success(url);
      if (g_fetch_log_gate.should_log_recovery())
        persist_logf(LogLvl::kInfo,
                     "[fetch] GET recovered %s heap=%lu max=%lu",
                     url, (unsigned long)ESP.getFreeHeap(),
                     (unsigned long)ESP.getMaxAllocHeap());
      return true;
    }
    // -141: fail at once into the host backoff below; no retry
    // into the same heap state, and no EEW socket is dropped.
    log_tls_oom_job_defers(result.tls_error_code, "fetch");
    if (!jpeq_fetch::httpShouldRetry(result.error, result.status,
                                     result.truncated, attempt,
                                     attempts,
                                     result.tls_error_code) ||
        !fetch_retry_backoff(attempt, url)) {
      break;
    }
  }
  ++g_net_fetch_ng;
  fetch_note_failure(
      url, jpeq_fetch::httpIsTransportError(result.error));
  if (g_fetch_log_gate.should_log_failure(millis()))
    Serial.printf("[fetch] GET %s status=%d error=%d bytes=%lu "
                  "heap=%lu max=%lu reserve=%u sessions=%d "
                  "tls_err=%d suppressed=%lu %s\n",
                  url, result.status, static_cast<int>(result.error),
                  (unsigned long)result.body_bytes,
                  (unsigned long)ESP.getFreeHeap(),
                  (unsigned long)ESP.getMaxAllocHeap(),
                  (unsigned)reserve_snapshot, sessions_open_snapshot,
                  result.tls_error_code,
                  (unsigned long)g_fetch_log_gate.suppressed(),
                  result.tls_error.c_str());
  return false;
}

// Large bodies (Atom feeds, telegrams, history) live in PSRAM:
// a 512 KiB std::string would exhaust internal heap next to two
// TLS WebSockets.  Parsers take string_view over this buffer.
struct PsramBody {
  char* data = nullptr;
  size_t size = 0;
  size_t capacity = 0;
  ~PsramBody() { heap_caps_free(data); }
  PsramBody() = default;
  PsramBody(const PsramBody&) = delete;
  PsramBody& operator=(const PsramBody&) = delete;
  std::string_view view() const {
    return data ? std::string_view(data, size) : std::string_view();
  }
};

// tls_error_code_out, when given, receives the final attempt's
// WiFiClientSecure::lastError (0 unless the handshake failed), so
// the R8 sweep can recognise TLS heap starvation (-141).
static bool http_get_psram(const char* url, PsramBody& body, size_t cap,
                           uint32_t total_ms = 0, int attempts = 2,
                           int* tls_error_code_out = nullptr) {
  if (!wait_for_discord_slot()) {
    if (tls_error_code_out) *tls_error_code_out = 0;
    return false;
  }
  if (!fetch_gate_allows(url)) {
    if (tls_error_code_out) *tls_error_code_out = 0;
    return false;  // host in backoff; no TLS attempt is made
  }
  jpeq_fetch::HttpGetOptions opt;
  opt.max_body_bytes = cap;
  opt.total_timeout_ms = total_ms;
  pin_tls_root(url, opt);
  bool oom = false;
  jpeq_fetch::HttpGetResult result;
  int sessions_open_snapshot = 0;
  size_t reserve_snapshot = 0;
  for (int attempt = 0;; ++attempt) {
    body.size = 0;  // drop any partial body from a failed attempt
    oom = false;
    xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
    auto* session = fetch_session_for(url);
    const bool handshake = fetch_prepare_locked(url, session, opt);
    auto on_body = [&](const uint8_t* data, size_t len) {
          if (body.size + len > body.capacity) {
            size_t want = body.capacity ? body.capacity : 16384;
            while (want < body.size + len) want *= 2;
            char* grown = static_cast<char*>(heap_caps_realloc(
                body.data, want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!grown) {
              oom = true;
              return false;
            }
            body.data = grown;
            body.capacity = want;
          }
          std::memcpy(body.data + body.size, data, len);
          body.size += len;
          return true;
        };
    result = session ? session->get(url, on_body, opt)
                     : jpeq_fetch::httpGet(url, on_body, opt);
    if (handshake) tls_reserve_acquire();
    sessions_open_snapshot = fetch_sessions_open();
    reserve_snapshot = g_tls_reserve_size;
    xSemaphoreGive(g_tls_mutex);
    vTaskDelay(pdMS_TO_TICKS(50));  // idle-task watchdog, see above
    if (result.ok() && !oom) {
      if (tls_error_code_out) *tls_error_code_out = 0;
      ++g_net_fetch_ok;
      fetch_note_success(url);
      if (g_fetch_log_gate.should_log_recovery())
        persist_logf(LogLvl::kInfo,
                     "[fetch] GET recovered %s heap=%lu max=%lu",
                     url, (unsigned long)ESP.getFreeHeap(),
                     (unsigned long)ESP.getMaxAllocHeap());
      return true;
    }
    log_tls_oom_job_defers(result.tls_error_code, "fetch");
    if (oom ||
        !jpeq_fetch::httpShouldRetry(result.error, result.status,
                                     result.truncated, attempt,
                                     attempts,
                                     result.tls_error_code) ||
        !fetch_retry_backoff(attempt, url)) {
      break;
    }
  }
  ++g_net_fetch_ng;
  fetch_note_failure(
      url, jpeq_fetch::httpIsTransportError(result.error));
  if (tls_error_code_out) *tls_error_code_out = result.tls_error_code;
  if (g_fetch_log_gate.should_log_failure(millis()))
    Serial.printf("[fetch] GET %s status=%d error=%d bytes=%lu oom=%d "
                  "heap=%lu max=%lu reserve=%u sessions=%d "
                  "tls_err=%d suppressed=%lu %s\n",
                  url, result.status, static_cast<int>(result.error),
                  (unsigned long)result.body_bytes, oom ? 1 : 0,
                  (unsigned long)ESP.getFreeHeap(),
                  (unsigned long)ESP.getMaxAllocHeap(),
                  (unsigned)reserve_snapshot, sessions_open_snapshot,
                  result.tls_error_code,
                  (unsigned long)g_fetch_log_gate.suppressed(),
                  result.tls_error.c_str());
  return false;
}

// Detail telegram fetch with one short-interval retry (0.2.20):
// tornado/weather detail failures used to wait for the next
// 60 s cycle (and the host backoff).  One retry after 5 s, only
// when EEW is inactive, no Discord post holds the TLS slot, and
// the heap is not tight (detail_retry_allowed); the wait itself
// abandons on EEW activity.  The retry still passes the host
// backoff gate inside http_get_psram, so a host in backoff is
// not hammered.  `stats` may be nullptr.
static bool http_get_detail_retry(const char* url, PsramBody& body,
                                  size_t cap,
                                  jpeqlite_ops::CycleStats* stats) {
  int tls_err = 0;
  if (http_get_psram(url, body, cap, 0, 2, &tls_err)) return true;
  if (!jpeqlite_ops::detail_retry_allowed(
          eew_active_now(), g_discord_tls_active, heap_tight_now(),
          0))
    return false;
  for (int slept = 0; slept < 5000; slept += 50) {
    if (eew_active_now() || g_discord_tls_active) return false;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (stats) ++stats->detail_retry;
  return http_get_psram(url, body, cap, 0, 1, &tls_err);
}

// Fetch a JMA Atom feed.  extra.xml is shared by weather, river,
// megaquake and tsunami checks in the same minute; cache entries
// for 50 s so one TLS fetch serves all of them (Python fetches
// per check on a PC; on ESP32 the repeated handshakes would eat
// the cycle).  Entries are sorted oldest-first, as the Python
// handlers process them.  Returned pointer is cache-owned and
// only used from net_task.
static const std::vector<jpeq_lite::AtomEntry>* fetch_feed(
    const char* url, jpeq_lite::SourceHealth& health,
    const std::vector<std::string>& href_filter = {},
    bool latest_per_code_region = false) {
  struct CachedFeed {
    std::string key;
    std::vector<jpeq_lite::AtomEntry> entries;
    uint64_t fetched_ms = 0;
    bool valid = false;
  };
  static CachedFeed cache[6];
  std::string key = url;
  for (const auto& f : href_filter) key += "|" + f;
  CachedFeed* slot = nullptr;
  for (auto& c : cache) {
    if (c.valid && c.key == key) {
      if (millis() - c.fetched_ms < 50000) return &c.entries;
      slot = &c;
      break;
    }
    if (!c.valid && !slot) slot = &c;
  }
  if (!slot) slot = &cache[0];
  PsramBody body;
  // extra_l.xml is 2.7 MiB (4551 entries); the old 512 KiB cap
  // truncated it every time, so the long feed and the typhoon
  // check never succeeded.  Body lives in PSRAM; entries are
  // href-filtered during the scan.
  const size_t cap =
      std::strstr(url, "extra_l") != nullptr ? 3 * 1024 * 1024
                                             : 512 * 1024;
  if (!http_get_psram(url, body, cap)) {
    health.recordFailure(now_epoch_sec());
    // Aggregated: first failure + one summary per 10 min with
    // the suppressed count (was ~500 lines/hour in the
    // 2026-12-20..22 outage, flooding the persistent log).
    static jpeq_fetch::FetchLogGate feed_log_gate;
    if (feed_log_gate.should_log_failure(millis()))
      persist_logf(LogLvl::kWarn,
                   "[fetch] feed fetch failed %s "
                   "suppressed=%lu heap=%lu max=%lu",
                   url,
                   (unsigned long)feed_log_gate.suppressed(),
                   (unsigned long)ESP.getFreeHeap(),
                   (unsigned long)ESP.getMaxAllocHeap());
    return nullptr;
  }
  auto entries = jpeq_lite::scanAtomEntriesFiltered(
      body.view(), 2048, href_filter, nullptr,
      latest_per_code_region);
  if (!entries) {
    health.recordFailure(now_epoch_sec());
    Serial.printf("[fetch] feed parse failed %s\n", url);
    persist_logf(LogLvl::kWarn, "[fetch] feed parse failed %s", url);
    return nullptr;
  }
  slot->key = key;
  slot->entries = std::move(*entries);
  slot->fetched_ms = millis();
  slot->valid = true;
  health.recordSuccess(now_epoch_sec());
  return &slot->entries;
}

static bool entry_too_old(const jpeq_lite::AtomEntry& entry) {
  auto epoch = jpeq_lite::parseIso8601ToEpoch(entry.updated);
  return epoch && now_epoch_sec() - *epoch >= 86400;
}

static std::string region_code_of(const std::string& href) {
  size_t us = href.rfind('_');
  if (us == std::string::npos || href.size() < us + 11) return "";
  std::string tail = href.substr(us + 1, 6);
  for (char c : tail)
    if (c < '0' || c > '9') return "";
  return tail;
}

// ---- anomaly notification e-mail (Python v3.3 parity) -------------------
// Outage mail after 3 consecutive complete R8 failures, one
// recovery mail.  Sending runs in its own low-priority task (SMTP
// can take 20 s); settings from send_config.h ALERT_*; unconfigured
// means log-only, exactly as Python.
struct MailJob {
  char subject[160];
  char body[1024];
  char hist[640];  // appended to /unknown_words.log by mail_task
  uint8_t kind = 0;  // 0 = body above, 1 = log mail, 2 = log HTTP
  // kind 1: categorized log attachment contents built by
  // housekeep (internal stack reads flash; mail_task stack is
  // PSRAM and must not).  mail_task deletes the vector after
  // sending.  log_epoch/log_uptime_ms stamp the filename.
  // kind 2: raw log chunk for one HTTP POST to the old JPEQ PC;
  // mail_task deletes the string after sending.
  // exported_bytes: snapshot bytes this job covers; housekeep
  // trims exactly that many after success, never the whole
  // snapshot, so lines parked during the send survive.
  std::vector<std::string>* log_attachments = nullptr;
  std::string* log_body = nullptr;
  std::size_t exported_bytes = 0;
  int64_t log_epoch = 0;
  uint64_t log_uptime_ms = 0;
  uint8_t hist_done = 0;  // unknown-word history already queued
};
static volatile bool g_log_export_queued = false;
static volatile bool g_log_export_sent = false;  // housekeep trims
static volatile std::size_t g_log_export_sent_bytes = 0;
static uint64_t g_log_export_retry_ms = 0;
// Continuous HTTP failure tracking for the mail fallback
// decision (log_http::chooseTransport).  mail_task stamps the
// first failure; housekeep clears both when the pending export
// has drained or HTTP succeeds.
static volatile uint64_t g_log_http_fail_since_ms = 0;
static volatile uint32_t g_log_http_fail_count = 0;
static QueueHandle_t g_mail_queue = nullptr;
/* Unknown-word history lines for housekeep (internal stack) to
 * append to /unknown_words.log: mail/sat tasks have PSRAM
 * stacks and flash writes from them assert (2026-12-17). */
struct HistLine { char text[640]; };
static QueueHandle_t g_hist_queue = nullptr;
static jpeq_smtp::SmtpConfig alert_mail_config() {
  jpeq_smtp::SmtpConfig cfg;
  cfg.host = ALERT_SMTP_HOST;
  cfg.port = ALERT_SMTP_PORT;
  cfg.user = ALERT_SMTP_USER;
  cfg.password = ALERT_SMTP_PASSWORD;
  cfg.from = ALERT_SMTP_FROM[0] ? ALERT_SMTP_FROM : ALERT_MAIL_FROM;
  cfg.to = ALERT_MAIL_TO;
  return cfg;
}
static jpeq_lite::log_http::LogHttpConfig log_http_config() {
  jpeq_lite::log_http::LogHttpConfig cfg;
  cfg.host = JPEQLITE_LOG_HTTP_HOST;
  cfg.port = JPEQLITE_LOG_HTTP_PORT;
  cfg.path = JPEQLITE_LOG_HTTP_PATH;
  cfg.token = JPEQLITE_LOG_HTTP_TOKEN;
  return cfg;
}
static std::string rfc5322_date_jst() {
  time_t t = time(nullptr);
  if (t <= 1577836800) return "";
  struct tm tmv;
  localtime_r(&t, &tmv);  // configTime JST
  static const char* kDow[] = {"Sun", "Mon", "Tue", "Wed",
                               "Thu", "Fri", "Sat"};
  static const char* kMon[] = {"Jan", "Feb", "Mar", "Apr", "May",
                               "Jun", "Jul", "Aug", "Sep", "Oct",
                               "Nov", "Dec"};
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d "
                                  "+0900",
                kDow[tmv.tm_wday], tmv.tm_mday, kMon[tmv.tm_mon],
                tmv.tm_year + 1900, tmv.tm_hour, tmv.tm_min,
                tmv.tm_sec);
  return buf;
}
static void alert_mail_enqueue_inner(const std::string& subject,
                                     const std::string& body,
                                     const std::string& hist) {
  if (!jpeq_smtp::configured(alert_mail_config())) {
    Serial.println("[mail] not configured (send_config.h ALERT_*); "
                   "log only");
    return;
  }
  if (!g_mail_queue) return;
  MailJob job;
  job.kind = 0;
  job.log_attachments = nullptr;
  std::snprintf(job.subject, sizeof(job.subject), "%s",
                subject.c_str());
  std::snprintf(job.body, sizeof(job.body), "%s", body.c_str());
  std::snprintf(job.hist, sizeof(job.hist), "%s", hist.c_str());
  if (xQueueSend(g_mail_queue, &job, 0) != pdTRUE)
    Serial.println("[mail] queue full, dropped");
}
static void alert_mail_enqueue(const std::string& subject,
                               const std::string& body,
                               const std::string& hist) {
  run_contained("mail-enqueue", [&] {
    alert_mail_enqueue_inner(subject, body, hist);
  });
}

// Dictionary-unknown word handling (2026-12-17, YNGMT; test
// stage, two data systems): both paths flow as-is, unknown
// lines included, and every distinct occurrence on either path
// is kept in the history (/unknown_words.log + persistent log)
// and mailed to ALERT_MAIL_TO as a dictionary-correction
// request.  Identical lines are recorded/mailed once per boot
// (satellite telegrams repeat every ~2 s); a different line is
// a new occurrence and mails again.  Missing-field placeholders
// count as unknown (YNGMT, same day).
static void unknown_word_record(const std::string& source,
                                const std::string& line,
                                const std::string& note,
                                const std::vector<std::string>& context,
                                const std::string& raw_line = "") {
  static const char* kMarkers[] = {
      "(code ", "(untranslated)", "Unknown municipality name",
      "(Japanese free text omitted", " missing)",
      "UNK WARNING (code:"};
  static std::vector<uint64_t> seen;  // FNV-1a of source/line
  bool hit = false;
  for (const char* m : kMarkers)
    if (line.find(m) != std::string::npos) hit = true;
  // Japanese-flowed unknown lines carry no marker; record them
  // too (fixed-frame "Japanese original" is intentional).
  if (line.find("Japanese original") == std::string::npos &&
      jpeq_lite::contains_japanese(line))
    hit = true;
  if (!hit) return;
  uint64_t h = 1469598103934665603ull;
  auto mix = [&h](const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      h ^= static_cast<uint8_t>(s[i]);
      h *= 1099511628211ull;
    }
  };
  mix(source.data(), source.size());
  mix("/", 1);
  mix(line.data(), line.size());
  for (uint64_t v : seen)
    if (v == h) return;
  if (seen.size() < 256) seen.push_back(h);
  std::string when = jst_now_display();
  persist_logf(LogLvl::kWarn, "[unknown] %s %s", source.c_str(),
               line.c_str());
  Serial.printf("[unknown] %s %s\n", source.c_str(), line.c_str());
  // Tie the raw frame to this occurrence in the transferred log
  // (separate line so the 256-byte log cap cannot truncate it).
  if (!raw_line.empty())
    persist_logf(LogLvl::kWarn, "[unknown-raw] %s raw=%s",
                 source.c_str(), raw_line.c_str());
  // No flash writes here: the satellite task stack lives in
  // PSRAM and spi_flash asserts on it (crash loop 2026-12-17
  // 04:58).  mail_task appends the history file instead.
  std::string body =
      "JPEQ Liteに、辞書にない語が出ました。\n" + note +
      "辞書への登録・修正をお願いします。\n\n";
  body += "日時: " + when + " JST\n";
  body += "経路: " + source + "\n\n";
  body += "該当行:\n" + line + "\n";
  if (!raw_line.empty())
    body += "\n生フレーム:\n" + raw_line + "\n";
  if (!context.empty()) {
    body += "\n送信した残りの行:\n";
    for (const std::string& l : context) body += l + "\n";
  }
  body += "\n履歴は機内の /unknown_words.log にも残してあります。\n";
  alert_mail_enqueue(
      "[JPEQ Lite] 辞書未登録の語 (" + source + ")", body,
      when + " " + source + " " + line +
          (raw_line.empty() ? "" : " raw=" + raw_line));
}
static void unknown_word_check(
    int mt, int dc, const std::vector<std::string>& lines,
    const std::vector<std::string>& sent_lines,
    const std::string& raw_line) {
  char src[48];
  if (mt == 44)
    std::snprintf(src, sizeof(src), "衛星 MT44 provider%d", dc);
  else
    std::snprintf(src, sizeof(src), "衛星 MT%d Dc%d", mt, dc);
  for (const std::string& line : lines)
    unknown_word_record(src, line,
                        "電文はそのまま送信済みです。", sent_lines,
                        raw_line);
}
static void unknown_word_check_text(const std::string& source,
                                    const std::string& line) {
  // Network-side unknown forms only; satellite forms are
  // recorded on the satellite path (avoid double mail).
  if (line.find("(untranslated)") == std::string::npos &&
      line.find("UNK WARNING (code:") == std::string::npos &&
      line.find("(code ") == std::string::npos &&
      !jpeq_lite::contains_japanese(line))
    return;
  unknown_word_record(source, line,
                      "電文はそのまま送信済みです。", {});
}
static void mail_job_run(MailJob& job) {
    note_processing(kProcMail);
    if (job.hist[0] && !job.hist_done && g_hist_queue) {
      HistLine hl;
      std::snprintf(hl.text, sizeof(hl.text), "%s", job.hist);
      xQueueSend(g_hist_queue, &hl, 0);
      job.hist_done = 1;
    }
    // Heap-pressure deferral (0.2.20): mail is never urgent, so
    // under heap pressure it does not proceed even after the
    // heap-guard wait cap -- it goes back to the front of the
    // queue for the next cycle.  The unknown-word record itself
    // is already in the persistent log/history, so nothing is
    // lost by the delay.  Log HTTP export (kind 2, plain HTTP)
    // has no TLS context and is not deferred.
    if (job.kind != 2) {
      heap_guard_wait(false, 300000,
                      job.kind == 1 ? "log-mail" : "mail");
      jpeqlite_ops::TlsInputs tls_in;
      tls_in.heap_tight = heap_tight_now();
      if (jpeqlite_ops::tls_decision(jpeqlite_ops::TlsJob::kMail,
                                     tls_in) ==
          jpeqlite_ops::TlsDecision::kDeferNextCycle) {
        persist_logf(LogLvl::kWarn,
                     "[mail] deferred to next cycle kind=%d "
                     "heap=%lu max=%lu",
                     job.kind, (unsigned long)ESP.getFreeHeap(),
                     (unsigned long)ESP.getMaxAllocHeap());
        xQueueSendToFront(g_mail_queue, &job, 0);
        vTaskDelay(pdMS_TO_TICKS(60000));
        return;
      }
    }
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("[mail] dropped (WiFi unavailable)");
      if (job.kind == 1 || job.kind == 2) {
        // Log export stays pending on flash; only the RAM copy
        // is dropped, and housekeep re-queues after the delay.
        // WiFi being down is not an HTTP failure of the PC, so
        // the mail-fallback clock does not start here.
        delete job.log_attachments;
        delete job.log_body;
        g_log_export_queued = false;
        g_log_export_retry_ms = millis() + 60000;
      }
      return;
    }
    if (job.kind == 2) {
      // Rotated log chunk straight to the old JPEQ PC by HTTP
      // POST (receiver script stores it under the JPEQLITE
      // folder).  Plain HTTP on the LAN: no TLS context, so no
      // fetch-session closing and no TLS mutex.  The snapshot
      // on flash is trimmed by housekeep only on success; on
      // failure it stays pending and housekeep retries with
      // backoff (mail only on the long-outage triggers).
      std::string filename =
          jpeq_lite::log_store::logAttachmentFilename(
              job.log_epoch, job.log_uptime_ms, 1, 1);
      int status = 0;
      bool ok = job.log_body && !job.log_body->empty() &&
                jpeq_lite::log_http::postLog(
                    log_http_config(), filename, *job.log_body,
                    status);
      persist_logf(ok ? LogLvl::kInfo : LogLvl::kWarn,
                   "[log] http export %s file=%s bytes=%lu "
                   "status=%d",
                   ok ? "sent" : "FAILED", filename.c_str(),
                   (unsigned long)job.exported_bytes, status);
      delete job.log_body;
      g_log_export_queued = false;
      if (ok) {
        g_log_http_fail_since_ms = 0;
        g_log_http_fail_count = 0;
        g_log_export_sent_bytes = job.exported_bytes;
        g_log_export_sent = true;
      } else {
        if (g_log_http_fail_since_ms == 0)
          g_log_http_fail_since_ms = millis();
        ++g_log_http_fail_count;
        g_log_export_retry_ms =
            millis() + jpeq_lite::log_http::retryDelayMs(
                           g_log_http_fail_count);
      }
      return;
    }
    if (job.kind == 1) {
      // Discarded log generation as .log attachment file(s),
      // categorized inside the file, to ALERT_MAIL_TO.  This is
      // the route when HTTP export is unconfigured, and the
      // fallback when the PC has been unreachable for a day or
      // the pending backlog passes its pressure bound.
      // (jpeqtx@gmail.com in send_config.h).  Body is a short
      // note only; the log itself is never mail body text.
      // Log mail is the long-outage fallback; it can wait
      // (bounded) for a roomier heap instead of squeezing a
      // third TLS context next to both EEW WebSockets.
      bool all_ok =
          job.log_attachments && !job.log_attachments->empty();
      std::size_t total = all_ok ? job.log_attachments->size() : 0;
      for (std::size_t i = 0; all_ok && i < total; ++i) {
        char subject[160];
        std::snprintf(subject, sizeof(subject),
                      "[JPEQ Lite] ログ (%u/%u)",
                      (unsigned)(i + 1), (unsigned)total);
        std::string filename =
            jpeq_lite::log_store::logAttachmentFilename(
                job.log_epoch, job.log_uptime_ms, i + 1, total);
        std::string note =
            "JPEQ Liteのログを添付ファイルで送ります。\n"
            "ファイル名: " +
            filename + "\n";
        xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
        close_all_fetch_sessions_locked();
        tls_reserve_release();
        g_mail_tls_active = true;
        bool ok = jpeq_smtp::sendAlertMailWithAttachment(
            alert_mail_config(), subject, note,
            rfc5322_date_jst(), filename,
            (*job.log_attachments)[i]);
        g_mail_tls_active = false;
        tls_reserve_acquire();
        xSemaphoreGive(g_tls_mutex);
        persist_logf(ok ? LogLvl::kInfo : LogLvl::kWarn,
                     "[mail] log %u/%u %s stage=%s code=%d",
                     (unsigned)(i + 1), (unsigned)total,
                     ok ? "sent" : "FAILED",
                     jpeq_smtp::lastMailStage(),
                     jpeq_smtp::lastMailCode());
        if (!ok) all_ok = false;
      }
      delete job.log_attachments;
      g_log_export_queued = false;
      if (all_ok) {
        g_log_export_sent_bytes = job.exported_bytes;
        g_log_export_sent = true;
      } else {
        g_log_export_retry_ms = millis() + 600000;
      }
      return;
    }
    // SMTP TLS handshake shares the fetch TLS budget: serialise
    // with fetches and use the handshake reserve.  Held keep-alive
    // fetch sessions are TLS contexts too; with P2PQuake up, SMTP
    // was the third context and its connect failed every time
    // (2026-12-14, 587 and 465 alike, DNS and heap normal).
    // Mail is rare, so close the fetch sessions first; the next
    // polling cycle re-handshakes.  With both EEW WebSockets
    // held this is again a third context; if the heap cannot
    // hold it, mail fails and retries later.  No EEW socket is
    // disconnected for a mail handshake (0.2.18).
    xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
    close_all_fetch_sessions_locked();
    tls_reserve_release();
    g_mail_tls_active = true;
    const bool mail_ok = jpeq_smtp::sendAlertMail(
        alert_mail_config(), job.subject, job.body,
        rfc5322_date_jst());
    persist_logf(mail_ok ? LogLvl::kInfo : LogLvl::kWarn,
                 "[mail] %s stage=%s code=%d",
                 mail_ok ? "sent" : "FAILED",
                 jpeq_smtp::lastMailStage(), jpeq_smtp::lastMailCode());
    g_mail_tls_active = false;
    tls_reserve_acquire();
    xSemaphoreGive(g_tls_mutex);
}

static void mail_task(void*) {
  for (;;) {
    MailJob job;
    if (xQueueReceive(g_mail_queue, &job, pdMS_TO_TICKS(1000)) !=
        pdTRUE)
      continue;
    // Safe mode: only log export (kind 1/2) runs, so the crash
    // record still reaches the PC; deep safe mode runs nothing.
    if (g_deep_safe_mode ||
        (g_safe_mode && job.kind != 1 && job.kind != 2)) {
      persist_logf(LogLvl::kWarn,
                   "[mail] safe mode: job kind=%d dropped",
                   job.kind);
      delete job.log_attachments;
      delete job.log_body;
      if (job.kind == 1 || job.kind == 2) {
        g_log_export_queued = false;
        g_log_export_retry_ms = millis() + 60000;
      }
      continue;
    }
    // Entrance containment: allocation failure in mail building
    // drops this job (logged by kind); log-export jobs stay
    // pending on flash and housekeep re-queues them.
    if (!run_contained("mail", [&] { mail_job_run(job); })) {
      g_mail_tls_active = false;
      if (job.kind == 1 || job.kind == 2) {
        delete job.log_attachments;
        delete job.log_body;
        g_log_export_queued = false;
        g_log_export_retry_ms = millis() + 60000;
      }
    }
  }
}

// ---- weather cycle (R8 + XML dual path) ----------------------------------
// Held startup messages live in g_suppressed_pending (defined
// with the operational-health globals; persisted across reboot).
static bool g_weather_first_cycle = true;
static uint64_t g_xml_extra_l_last_ms = 0;
static bool g_extra_l_due = true;  // first cycle + catch-up re-arm
static int g_r8_consecutive_complete_failures = 0;
static bool g_r8_outage_notified = false;
static int64_t g_r8_outage_started_epoch = 0;  // 0 = no outage
static std::vector<std::pair<int64_t, int>> g_r8_partial_events;

static void weather_send_changes() {
  int64_t now = now_epoch_sec();
  std::vector<jpeq_lite::AreaSendChange> changes;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    changes = g_weather.collectSendable(now);
    xSemaphoreGive(g_dm_mutex);
  }
  if (changes.empty()) return;
  if (!cfg_snapshot().enable_warning) {  // ENABLE_WARNING
    Serial.printf("[wx] %lu area changes skipped (disabled)\n",
                  (unsigned long)changes.size());
    persist_logf(LogLvl::kInfo,
                 "[wx] %lu area changes skipped (disabled)",
                 (unsigned long)changes.size());
    return;
  }
  auto msg = g_pipeline->net_renderer().renderWeatherChanges(
      changes, now, jpeq_lite::RenderOptions{});
  if (startup_suppressed()) {
    // Hold, do not consume (2026-12-25): Python drops changes
    // inside its 120 s window; Lite holds the rendered message
    // like volcano/river and sends it when the window ends, so
    // a warning issued during startup is not lost.
    bool held_ok;
    {
      HeldLock lock;
      held_ok = g_suppressed_pending.size() < 32;
      if (held_ok) g_suppressed_pending.push_back(msg);
    }
    if (!held_ok)
      persist_logf(LogLvl::kWarn,
                   "[wx] held-message queue full, %lu area "
                   "changes dropped at startup",
                   (unsigned long)changes.size());
    g_weather_cycle_stats.sent +=
        static_cast<uint32_t>(changes.size());
    Serial.printf("[wx] %lu area changes held for startup "
                  "window end\n",
                  (unsigned long)changes.size());
    persist_save();
    return;
  }
  offer_net_message(msg);
  g_weather_cycle_stats.sent +=
      static_cast<uint32_t>(changes.size());
  g_last_warning_send_epoch = now;
  Serial.printf("[wx] sent changes for %lu areas\n",
                (unsigned long)changes.size());
  persist_logf(LogLvl::kInfo, "[wx] sent changes for %lu areas",
               (unsigned long)changes.size());
  persist_save();
}

static void weather_send_lifted() {
  int64_t now = now_epoch_sec();
  if (startup_suppressed()) return;  // records kept (Python)
  std::vector<std::pair<uint32_t, std::vector<jpeq_lite::LiftedKind>>>
      lifted;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    lifted = g_weather.collectLifted(now, g_last_warning_send_epoch);
    xSemaphoreGive(g_dm_mutex);
  }
  if (lifted.empty()) return;
  if (!cfg_snapshot().enable_warning) {
    Serial.printf("[wx] lifted for %lu areas skipped (disabled)\n",
                  (unsigned long)lifted.size());
    persist_logf(LogLvl::kInfo,
                 "[wx] lifted for %lu areas skipped (disabled)",
                 (unsigned long)lifted.size());
    return;
  }
  std::vector<jpeq_lite::WeatherLiftedArea> areas;
  for (auto& [code, items] : lifted) {
    jpeq_lite::WeatherLiftedArea area;
    area.area_code = code;
    area.items = items;
    int max_level = 0;
    if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
      for (const auto& k : g_weather.kindsOf(code))
        max_level = std::max(
            max_level, jpeq_lite::warningLevelFromCode(k.code));
      xSemaphoreGive(g_dm_mutex);
    }
    area.current_max_level = max_level;
    areas.push_back(area);
  }
  jpeq_lite::RenderOptions lifted_opt;
  lifted_opt.now_epoch = now;
  auto msg = g_pipeline->net_renderer().renderWeatherLifted(areas,
                                                            lifted_opt);
  offer_net_message(msg);
  g_weather_cycle_stats.sent +=
      static_cast<uint32_t>(lifted.size());
  g_last_warning_send_epoch = now;
  Serial.printf("[wx] sent lifted for %lu areas\n",
                (unsigned long)areas.size());
  persist_logf(LogLvl::kInfo, "[wx] sent lifted for %lu areas",
               (unsigned long)areas.size());
  persist_save();
}

static void weather_xml_feed(const char* url, bool& any_success) {
  static const char* kCodes[] = {"VPWW55", "VPWW56", "VPWW57",
                                 "VPWW58", "VPWW59", "VPWW60",
                                 "VPWW61", "VPWW53"};
  std::vector<std::string> filter;
  for (const char* c : kCodes) filter.push_back(c);
  auto entries = fetch_feed(url, g_health_r8xml, filter, true);
  if (!entries) {
    ++g_weather_cycle_stats.list_fail;
    return;
  }
  any_success = true;
  g_weather_cycle_stats.list +=
      static_cast<uint32_t>(entries->size());
  // Latest telegram per (code, region) only: extra_l carries
  // thousands of VPWW entries, and XmlWarningState keeps the
  // newest snapshot per region/code anyway.
  std::vector<jpeq_lite::AtomEntry> latest;
  for (const auto& entry : *entries) {
    const char* code = nullptr;
    for (const char* c : kCodes)
      if (entry.href.find(c) != std::string::npos) code = c;
    if (!code) continue;
    const std::string group =
        std::string(code) + "|" + region_code_of(entry.href);
    bool replaced = false;
    for (auto& kept : latest) {
      const char* kept_code = nullptr;
      for (const char* c : kCodes)
        if (kept.href.find(c) != std::string::npos) kept_code = c;
      if (kept_code &&
          std::string(kept_code) + "|" +
                  region_code_of(kept.href) ==
              group) {
        if (entry.updated > kept.updated) kept = entry;
        replaced = true;
        break;
      }
    }
    if (!replaced) latest.push_back(entry);
  }
  // Newest first, and bound detail fetches per cycle: the first
  // successful extra_l parse has ~236 unprocessed groups, and
  // fetching every detail telegram in one cycle starved the
  // heap and the R8 sweep (2026-12-14).  Processed ids persist,
  // so catch-up continues on later cycles; the caller re-arms
  // the extra_l fetch when this cap is hit.
  std::sort(latest.begin(), latest.end(),
            [](const jpeq_lite::AtomEntry& a,
               const jpeq_lite::AtomEntry& b) {
              return a.updated > b.updated;
            });
  g_weather_cycle_stats.target +=
      static_cast<uint32_t>(latest.size());
  int detail_fetches = 0;
  for (const auto& entry : latest) {
    const char* code = nullptr;
    for (const char* c : kCodes)
      if (entry.href.find(c) != std::string::npos) code = c;
    if (!code) continue;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) {
      ++g_weather_cycle_stats.duplicate;
      continue;
    }
    if (entry_too_old(entry)) {
      ++g_weather_cycle_stats.stale;
      continue;
    }
    if (detail_fetches >= 16) {
      g_extra_l_due = true;
      Serial.println("[wx] XML detail catch-up capped this cycle");
      break;
    }
    ++detail_fetches;
    PsramBody body;
    if (!http_get_detail_retry(entry.href.c_str(), body,
                               256 * 1024,
                               &g_weather_cycle_stats)) {
      ++g_weather_cycle_stats.detail_fail;
      continue;
    }
    auto snap = jpeq_lite::parseVpww(body.view(), region_code_of(entry.href),
                                     code);
    if (!snap) {
      ++g_weather_cycle_stats.detail_fail;
      continue;
    }
    if (snap->is_test) ++g_weather_cycle_stats.training;
    for (uint32_t unknown : snap->unknown_areas)
      Serial.printf("[wx] unknown area code %06u (vpww=%s) not "
                    "ingested\n",
                    unknown, code);
    if (!snap->is_test) g_xml_warnings.addSnapshot(*snap);
    g_processed_ids.recordId(eid);
  }
}

static uint32_t g_weather_cycle_count = 0;
// One line per sweep: how many warning kinds (level >= 3) the
// merged observation carries and the maximum level, so a sweep
// that judged "no warning" can be told from a sweep that never
// looked.  Areas counted once per kind present.
static void weather_sweep_alert_log(
    const std::vector<jpeq_lite::AreaObservation>& merged,
    const char* source) {
  int kinds = 0, areas = 0, max_level = 0;
  for (const auto& obs : merged) {
    bool area_has = false;
    for (int code : obs.kindCodes) {
      int lv = jpeq_lite::warningLevelFromCode(code);
      if (lv >= 3) {
        ++kinds;
        area_has = true;
        if (lv > max_level) max_level = lv;
      }
    }
    if (area_has) ++areas;
  }
  Serial.printf("[wx] sweep alerts source=%s areas=%d kinds=%d "
                "maxLv=%d\n",
                source, areas, kinds, max_level);
  persist_logf(LogLvl::kInfo,
               "[wx] sweep alerts source=%s areas=%d kinds=%d "
               "maxLv=%d",
               source, areas, kinds, max_level);
}
// One decision line per weather cycle (0.2.20), then reset.
// Lifted sends between cycles accumulate into the next line.
// expired stays 0 on this path: stale kinds are excluded inside
// collectSendable and are not separately visible here.
static void weather_cycle_log() {
  char line[256];
  g_weather_cycle_stats.format(line, sizeof(line), "wx");
  Serial.println(line);
  persist_log(LogLvl::kInfo, line);
  g_weather_cycle_stats.reset();
}
static void weather_cycle() {
  note_processing(kProcFetchWeather);
  ++g_weather_cycle_count;
  // reserve/sessions are an unsynchronised diagnostic snapshot
  // (another task may be mid-handshake); they exist so a future
  // -141 can be read against the reserve and held-session count,
  // which the 2026-12-14..16 log could not show.
  Serial.printf("[heap] cycle=%lu start free=%u max=%u psram_free=%u "
                "reserve=%u sessions=%d fetch_ok=%lu fetch_ng=%lu\n",
                (unsigned long)g_weather_cycle_count,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap(),
                (unsigned)ESP.getFreePsram(),
                (unsigned)g_tls_reserve_size, fetch_sessions_open(),
                (unsigned long)g_net_fetch_ok,
                (unsigned long)g_net_fetch_ng);
  bool xml_any = false;
  weather_xml_feed(jpeq_lite::endpoints::kJmaExtraXml, xml_any);
  // Python stamps _xml_last_extra_l_fetch from epoch 0, so the
  // long feed is fetched on the first cycle; millis() starts
  // near 0 here, so track the first fetch explicitly instead of
  // waiting 600 s after every boot.
  if (g_r8_consecutive_complete_failures > 0 || g_extra_l_due ||
      millis() - g_xml_extra_l_last_ms >= 600000) {
    g_extra_l_due = false;
    g_xml_extra_l_last_ms = millis();
    weather_xml_feed(jpeq_lite::endpoints::kJmaExtraLongXml, xml_any);
  }
  // R8 sweep: 58 offices, sequential (Python 10-parallel; Lite
  // measures the sweep time and reports it).
  std::size_t area_count = 0;
  const auto* areas = jpeq_lite::weatherAreas(area_count);
  std::vector<uint32_t> offices;
  for (std::size_t i = 0; i < area_count; ++i)
    if (std::find(offices.begin(), offices.end(), areas[i].url_code) ==
        offices.end())
      offices.push_back(areas[i].url_code);
  struct OfficeResult {
    bool ok = false;
    jpeq_lite::R8Result result;
  };
  std::vector<std::pair<uint32_t, OfficeResult>> office_results;
  office_results.reserve(offices.size());
  int failed_offices = 0;
  int consecutive_tls_oom = 0;
  uint64_t sweep_start = millis();
  for (size_t office_index = 0; office_index < offices.size();
       ++office_index) {
    const uint32_t office = offices[office_index];
    char url[96];
    std::snprintf(url, sizeof(url),
                  "https://www.jma.go.jp/bosai/warning/data/r8/"
                  "%06u.json",
                  office);
    PsramBody body;
    OfficeResult res;
    int tls_error_code = 0;
    if (http_get_psram(url, body, 64 * 1024, 20000, 3,
                       &tls_error_code)) {
      if (auto parsed = jpeq_lite::parseR8Json(body.view(), office)) {
        res.ok = true;
        res.result = *parsed;
      }
    }
    if (!res.ok) ++failed_offices;
    office_results.push_back({office, std::move(res)});
    // TLS heap starvation is a property of this unit's heap, not
    // of the office: once several offices in a row fail the
    // handshake with PSA -141 (a -141 fails at once into host
    // backoff, without retry), the rest would repeat the
    // same handshake into the same heap state.  Measured
    // 2026-12-15/16: 58/58 offices, ~187 s per sweep, net_task
    // blocked throughout.  Abort the sweep (outage accounting
    // below unchanged); the next cycle retries.  Python has no
    // such guard -- a hardware-memory deviation, like the EEW
    // pause below.
    if (jpeq_fetch::isTlsOomError(tls_error_code)) {
      ++consecutive_tls_oom;
    } else {
      consecutive_tls_oom = 0;
    }
    if (jpeq_fetch::fetchSweepShouldAbort(consecutive_tls_oom) &&
        office_index + 1 < offices.size()) {
      const size_t not_attempted = offices.size() - office_index - 1;
      Serial.printf("[wx] R8 sweep aborted after %d consecutive "
                    "TLS heap failures (tls_err=%d); %lu offices "
                    "not attempted\n",
                    consecutive_tls_oom, tls_error_code,
                    (unsigned long)not_attempted);
      persist_logf(LogLvl::kWarn,
                   "[wx] R8 sweep aborted after %d consecutive TLS "
                   "heap failures; %lu offices not attempted",
                   consecutive_tls_oom,
                   (unsigned long)not_attempted);
      // Unattempted offices count as failed; with no success at
      // all that is the complete-failure accounting below, with
      // some successes it stays a partial failure and the merge
      // below falls back to XML / prior state for missing areas.
      failed_offices += static_cast<int>(not_attempted);
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(10));  // let housekeep feed the WDT
    if (eew_active_now()) {
      // EEW in progress: finish the sweep next cycle rather than
      // holding TLS/heap against the EEW path.
      Serial.println("[wx] R8 sweep paused for EEW");
      g_weather_cycle_stats.list +=
          static_cast<uint32_t>(offices.size());
      g_weather_cycle_stats.target +=
          static_cast<uint32_t>(offices.size());
      g_weather_cycle_stats.detail_fail +=
          static_cast<uint32_t>(failed_offices);
      weather_cycle_log();
      return;
    }
  }
  g_weather_cycle_stats.list +=
      static_cast<uint32_t>(offices.size());
  g_weather_cycle_stats.target +=
      static_cast<uint32_t>(offices.size());
  g_weather_cycle_stats.detail_fail +=
      static_cast<uint32_t>(failed_offices);
  Serial.printf("[wx] R8 sweep %lu offices, %d failed, %lu ms\n",
                (unsigned long)offices.size(), failed_offices,
                (unsigned long)(millis() - sweep_start));
  // Persist failures always, successes only every 10th sweep:
  // one success line per minute flooded the 2x64 KiB log and
  // pushed send/schedule lines out of `log tail` reach within
  // ~80 minutes (measured 2026-12-14), which broke same-day
  // comparison against the Python logs.  The retained lines
  // still carry fetch_ok/fetch_ng counters, and the serial
  // line above is unchanged every sweep.
  static uint32_t r8_persist_counter = 0;
  if (failed_offices || (r8_persist_counter++ % 10) == 0)
    persist_logf(failed_offices ? LogLvl::kWarn : LogLvl::kInfo,
                 "[wx] R8 sweep %lu offices, %d failed, %lu ms "
                 "fetch_ok=%lu fetch_ng=%lu",
                 (unsigned long)offices.size(), failed_offices,
                 (unsigned long)(millis() - sweep_start),
                 (unsigned long)g_net_fetch_ok,
                 (unsigned long)g_net_fetch_ng);
  auto xml = g_xml_warnings.assemble();
  auto xml_obs_of = [&](uint32_t area) -> const jpeq_lite::AreaObservation* {
    for (const auto& obs : xml.areas)
      if (obs.areaCode == area) return &obs;
    return nullptr;
  };
  auto xml_epoch_of = [&](uint32_t area) -> int64_t {
    for (const auto& [a, e] : xml.area_epoch)
      if (a == area) return e;
    return 0;
  };
  int64_t now = now_epoch_sec();
  if (failed_offices == static_cast<int>(offices.size())) {
    ++g_r8_consecutive_complete_failures;
    g_health_r8.recordFailure(now);
    if (g_r8_outage_started_epoch == 0)
      g_r8_outage_started_epoch = now;
    if (g_r8_consecutive_complete_failures >= 3 &&
        !g_r8_outage_notified) {
      g_r8_outage_notified = true;
      char started[32];
      {
        time_t st = static_cast<time_t>(g_r8_outage_started_epoch);
        struct tm tmv;
        localtime_r(&st, &tmv);
        std::snprintf(started, sizeof(started),
                      "%04d/%02d/%02d %02d:%02d:%02d",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
      }
      char msg[256];
      std::snprintf(
          msg, sizeof(msg),
          "R8 weather fetch outage: %d consecutive complete "
          "failures since %s. Weather warning updates continue "
          "via the XML fallback route where available.",
          g_r8_consecutive_complete_failures, started);
      Serial.printf("[wx] %s\n", msg);
      persist_logf(LogLvl::kError, "[wx] %s", msg);
      char body[768];
      std::snprintf(
          body, sizeof(body),
          "気象警報R8の取得が %s から %d 回連続で完全に"
          "失敗しています。\n障害の間、警報の更新はXML副経路で"
          "継続します（XMLでカバーできない区域は更新が"
          "止まります）。\n\n%s",
          started, g_r8_consecutive_complete_failures, msg);
      alert_mail_enqueue("[JPEQ] R8取得障害の発生", body);
    }
    if (xml.covered.empty()) {
      weather_cycle_log();
      return;
    }
    std::vector<jpeq_lite::AreaObservation> merged;
    for (uint32_t area : xml.covered) {
      if (const auto* obs = xml_obs_of(area)) merged.push_back(*obs);
    }
    weather_sweep_alert_log(merged, "xml-only");
    if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
      // Always apply: restored areas diff against their sent
      // snapshot, unrestored areas send their in-force
      // warnings.  Nothing is seeded away.
      g_weather.apply(merged, now);
      xSemaphoreGive(g_dm_mutex);
    }
    // Complete R8 failure: XML-only coverage is partial, so the
    // first-cycle flag stays until a full R8 cycle; uncovered
    // areas apply when they first appear.
    weather_send_changes();
    weather_cycle_log();
    return;
  }
  if (failed_offices > 0) {
    g_r8_partial_events.push_back({now, failed_offices});
    if (g_r8_partial_events.size() > 50)
      g_r8_partial_events.erase(g_r8_partial_events.begin());
  }
  if (g_r8_outage_started_epoch != 0) {
    const int64_t duration_sec = now - g_r8_outage_started_epoch;
    const bool was_notified = g_r8_outage_notified;
    const int fail_count_before =
        g_r8_consecutive_complete_failures;
    int partial_cycles = 0, partial_max = 0;
    for (const auto& [t, c] : g_r8_partial_events) {
      if (t >= g_r8_outage_started_epoch - 600) {
        ++partial_cycles;
        if (c > partial_max) partial_max = c;
      }
    }
    g_r8_outage_started_epoch = 0;
    g_r8_partial_events.clear();
    if (was_notified) {
      const long long mins = duration_sec / 60;
      const long long secs = duration_sec % 60;
      char msg[320];
      int written = std::snprintf(
          msg, sizeof(msg),
          "R8 weather fetch recovered after %lldm %llds "
          "(consecutive complete failures: %d).",
          mins, secs, fail_count_before);
      if (partial_cycles > 0 && written > 0 &&
          written < static_cast<int>(sizeof(msg)))
        std::snprintf(msg + written, sizeof(msg) - written,
                      " Partial failures observed around the "
                      "outage: %d cycle(s), max %d office(s) "
                      "failed.",
                      partial_cycles, partial_max);
      Serial.printf("[wx] %s\n", msg);
      persist_logf(LogLvl::kInfo, "[wx] %s", msg);
      char body[640];
      std::snprintf(body, sizeof(body),
                    "気象警報R8の取得が回復しました。障害時間 "
                    "%lld分%lld秒、完全失敗 %d 回。\n\n%s",
                    mins, secs, fail_count_before, msg);
      alert_mail_enqueue("[JPEQ] R8取得の回復", body);
    }
  }
  g_r8_outage_notified = false;
  g_r8_consecutive_complete_failures = 0;
  g_health_r8.recordSuccess(now);
  // Merge per area: newer reportDatetime wins; failed office
  // areas fall back to XML; areas in neither keep prior state.
  std::vector<jpeq_lite::AreaObservation> merged;
  merged.reserve(area_count);
  for (std::size_t i = 0; i < area_count; ++i) {
    uint32_t area = areas[i].code;
    uint32_t office = areas[i].url_code;
    const OfficeResult* ores = nullptr;
    for (const auto& [code, res] : office_results)
      if (code == office) ores = &res;
    const jpeq_lite::AreaObservation* xml_obs = xml_obs_of(area);
    bool xml_covered =
        std::find(xml.covered.begin(), xml.covered.end(), area) !=
        xml.covered.end();
    if (!ores || !ores->ok) {
      if (xml_covered && xml_obs) {
        auto obs = *xml_obs;
        obs.liftedOk = true;
        merged.push_back(obs);
      }
      continue;  // neither: keep prior state
    }
    const jpeq_lite::AreaObservation* r8_obs = nullptr;
    for (const auto& obs : ores->result.areas)
      if (obs.areaCode == area) r8_obs = &obs;
    int64_t r8_dt = r8_obs && r8_obs->reportEpoch
                        ? *r8_obs->reportEpoch
                        : ores->result.latest_epoch;
    jpeq_lite::AreaObservation obs;
    obs.areaCode = area;
    obs.liftedOk = true;
    if (xml_obs && xml_epoch_of(area) > r8_dt) {
      obs = *xml_obs;
      obs.liftedOk = true;
    } else if (r8_obs) {
      obs = *r8_obs;
      obs.liftedOk = true;
    } else if (xml_covered &&
               xml_epoch_of(area) > ores->result.latest_epoch) {
      obs.reportEpoch = xml_epoch_of(area);
    }
    merged.push_back(obs);
  }
  weather_sweep_alert_log(merged, "r8+xml");
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    if (g_weather_first_cycle)
      Serial.printf("[wx] first cycle: restored=%d; restored "
                    "areas diff, unrestored areas send\n",
                    g_restored_weather ? 1 : 0);
    g_weather.apply(merged, now);
    xSemaphoreGive(g_dm_mutex);
  }
  // Partial office failure on the first cycle leaves those
  // offices' areas unseen; keep the first-cycle flag until a
  // cycle with no failed offices so the first-cycle log stays
  // truthful.  Unseen areas apply (diff or send) whenever
  // they first appear; absent areas keep prior state.
  if (failed_offices == 0) g_weather_first_cycle = false;
  weather_send_changes();
  weather_cycle_log();
}

// ---- volcano / river / megaquake / typhoon feeds -------------------------
static bool g_volcano_first = true, g_river_first = true;

static void offer_or_hold(const jpeq_lite::NetMessage& msg) {
  // Weather/volcano/river during startup suppression: hold the
  // rendered message and flush when the window ends; nothing
  // is consumed silently inside the window.
  if (startup_suppressed()) {
    bool held_ok;
    {
      HeldLock lock;
      held_ok = g_suppressed_pending.size() < 32;
      if (held_ok) g_suppressed_pending.push_back(msg);
    }
    if (!held_ok)
      persist_logf(LogLvl::kWarn,
                   "[startup] held-message queue full, message "
                   "dropped lines=%lu",
                   (unsigned long)msg.lines.size());
    persist_save();  // held message survives a reboot (0.2.20)
    return;
  }
  offer_net_message(msg);
  g_last_warning_send_epoch = now_epoch_sec();
}

static bool g_volcano_seeded_from_list = false;
static void volcano_cycle() {
  if (!g_volcano_seeded_from_list) {
    // In-force warnings (Aso Level 2 since 2026-09-01 etc.)
    // from the bosai list; eqvol.xml only carries recent VFVO50
    // changes.  Retry each cycle until it lands once.
    // A volcano already tracked from restored state at the
    // same level is left alone (its sent snapshot governs;
    // list/feed condition strings differ and would re-send).
    // A tracked volcano whose level changed while down, and
    // any untracked one, is applied and broadcast: with no
    // restored record at this level there is no evidence it
    // was ever sent, so it goes out (held for the startup
    // window like the feed path), and the sent snapshot
    // persisted below keeps later restarts silent.
    PsramBody body;
    if (http_get_psram(jpeq_lite::endpoints::kJmaVolcanoWarningJson,
                       body, 256 * 1024)) {
      auto seeded = jpeq_lite::parseVolcanoWarningJson(body.view());
      std::vector<jpeq_lite::VolcanoTracker::Outcome> outcomes;
      if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
        std::vector<std::pair<std::string, int>> tracked;
        for (const auto& snap : g_volcano_tracker.snapshots())
          tracked.push_back({snap.volcano_name_jp, snap.level});
        for (const auto& parsed : seeded) {
          bool same_level = false;
          for (const auto& [name, level] : tracked)
            if (name == parsed.volcano_name_jp &&
                level == parsed.level)
              same_level = true;
          if (!same_level) {
            auto outcome = g_volcano_tracker.apply(
                parsed, now_epoch_sec());
            if (outcome) outcomes.push_back(*outcome);
          }
        }
        xSemaphoreGive(g_dm_mutex);
      }
      if (cfg_snapshot().enable_volcano) {
        for (const auto& outcome : outcomes) {
          if (outcome.report)
            offer_or_hold(g_pipeline->net_renderer().renderVolcano(
                *outcome.report, jpeq_lite::RenderOptions{}));
          if (outcome.lifted)
            offer_or_hold(
                g_pipeline->net_renderer().renderVolcanoLifted(
                    *outcome.lifted,
                    [] { jpeq_lite::RenderOptions o; o.now_epoch = now_epoch_sec(); return o; }()));
        }
      }
      g_volcano_seeded_from_list = true;
      Serial.printf("[vol] in-force list %lu warnings, %lu "
                    "new/changed broadcast\n",
                    (unsigned long)seeded.size(),
                    (unsigned long)outcomes.size());
      persist_logf(LogLvl::kInfo,
                   "[vol] in-force list %lu warnings, %lu "
                   "new/changed broadcast",
                   (unsigned long)seeded.size(),
                   (unsigned long)outcomes.size());
      persist_save();
    }
  }
  auto entries = fetch_feed(jpeq_lite::endpoints::kJmaEqvolXml,
                            g_health_volcano);
  if (!entries) return;
  for (const auto& entry : *entries) {
    std::string vol_code;
    for (const char* c : {"VFVO50", "VFVO52", "VFVO54", "VFVO55",
                          "VFVO56", "VFVO60"})
      if (entry.href.find(c) != std::string::npos) vol_code = c;
    if (vol_code.empty()) continue;  // VFVO53 scheduled: not sent
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) continue;
    if (vol_code != "VFVO50") {
      // Eruption event telegram: stale (>6 h) entries still in
      // the feed after a restart are recorded, not re-sent.
      auto updated = jpeq_lite::parseIso8601ToEpoch(entry.updated);
      if (updated && now_epoch_sec() - *updated >= 6 * 3600) {
        g_processed_ids.recordId(eid);
        continue;
      }
      PsramBody ev_body;
      if (!http_get_psram(entry.href.c_str(), ev_body, 256 * 1024))
        continue;
      auto ev = jpeq_lite::parseVolcanoEvent(ev_body.view(),
                                             vol_code);
      if (!ev) continue;
      g_processed_ids.recordId(eid);
      if (ev->is_test) continue;  // training: recorded, not sent
      if (!cfg_snapshot().enable_volcano) continue;
      auto lines = jpeq_lite::volcanoEventLines(
          *ev,
          g_pipeline->net_renderer().volcanoEn(ev->volcano_name_jp),
          jst_now_display());
      for (size_t li = 0; li < lines.size(); ++li) {
        if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) ==
            pdTRUE) {
          g_pipeline->offer_network_text(
              lines[li],
              jpeq_lite::normalPriorityForText(lines[li]),
              now_epoch_sec(), false, li == 0 ? "JMA" : "");
          xSemaphoreGive(g_pipeline_mutex);
        }
      }
      Serial.printf("[vol] sent %s %s\n", vol_code.c_str(),
                    lines[1].c_str());
      persist_logf(LogLvl::kInfo, "[vol] sent %s %s",
                   vol_code.c_str(), lines[1].c_str());
      persist_save();
      continue;
    }
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    auto parsed = jpeq_lite::parseVfvo50(body.view());
    if (!parsed) continue;
    g_processed_ids.recordId(eid);
    if (parsed->is_test) continue;
    std::optional<jpeq_lite::VolcanoTracker::Outcome> outcome;
    if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
      // Always apply: a restored sent snapshot suppresses the
      // unchanged repeat; without one the in-force warning is
      // broadcast instead of seeded away.
      outcome = g_volcano_tracker.apply(*parsed, now_epoch_sec());
      xSemaphoreGive(g_dm_mutex);
    }
    if (outcome) {
      if (!cfg_snapshot().enable_volcano) {  // ENABLE_VOLCANO
        Serial.println("[vol] send skipped (disabled)");
        persist_log(LogLvl::kInfo, "[vol] send skipped (disabled)");
      } else if (outcome->report)
        offer_or_hold(g_pipeline->net_renderer().renderVolcano(
            *outcome->report, jpeq_lite::RenderOptions{}));
      if (cfg_snapshot().enable_volcano && outcome->lifted)
        offer_or_hold(g_pipeline->net_renderer().renderVolcanoLifted(
            *outcome->lifted,
            [] { jpeq_lite::RenderOptions o; o.now_epoch = now_epoch_sec(); return o; }()));
      persist_save();
    }
  }
  if (g_volcano_first) {
    g_volcano_first = false;
    Serial.println("[vol] first pass done");
  }
}

static void river_cycle() {
  auto entries = fetch_feed(jpeq_lite::endpoints::kJmaExtraXml,
                            g_health_river);
  if (!entries) return;
  for (const auto& entry : *entries) {
    if (entry.href.find("VXKO") == std::string::npos) continue;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) continue;
    if (entry_too_old(entry)) continue;
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    auto parsed = jpeq_lite::parseVxko(body.view());
    if (!parsed) continue;
    g_processed_ids.recordId(eid);
    if (parsed->is_test) continue;
    std::optional<jpeq_lite::RiverTracker::Outcome> outcome;
    if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
      // Always apply, as volcano: restored snapshot suppresses
      // repeats, no restored record means broadcast.
      outcome = g_river_tracker.apply(*parsed, now_epoch_sec());
      xSemaphoreGive(g_dm_mutex);
    }
    if (outcome) {
      if (!cfg_snapshot().enable_river_flood) {  // ENABLE_RIVER_FLOOD
        Serial.println("[river] send skipped (disabled)");
        persist_log(LogLvl::kInfo,
                    "[river] send skipped (disabled)");
      } else if (outcome->report)
        offer_or_hold(g_pipeline->net_renderer().renderRiver(
            *outcome->report,
            [] { jpeq_lite::RenderOptions o; o.now_epoch = now_epoch_sec(); return o; }()));
      if (cfg_snapshot().enable_river_flood && outcome->lifted)
        offer_or_hold(g_pipeline->net_renderer().renderRiverLifted(
            *outcome->lifted,
            [] { jpeq_lite::RenderOptions o; o.now_epoch = now_epoch_sec(); return o; }()));
      persist_save();
    }
  }
  if (g_river_first) {
    g_river_first = false;
    Serial.println("[river] first pass (state reconstruction) done");
  }
}

static void megaquake_cycle() {
  if (!cfg_snapshot().enable_megaquake) return;  // ENABLE_MEGAQUAKE
  // VYSE50 (Nankai) / VYSE60 (Hokkaido-Sanriku) arrive in
  // eqvol.xml; the old VXSE61/62 + extra.xml pairing could
  // never fire on the real telegrams.
  auto entries = fetch_feed(jpeq_lite::endpoints::kJmaEqvolXml,
                            g_health_megaquake);
  if (!entries) return;
  for (const auto& entry : *entries) {
    bool vy60 = entry.id.find("VYSE60") != std::string::npos ||
                entry.href.find("VYSE60") != std::string::npos;
    bool vy50 = entry.id.find("VYSE50") != std::string::npos ||
                entry.href.find("VYSE50") != std::string::npos;
    if (!vy50 && !vy60) continue;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) continue;
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    auto parsed = jpeq_lite::parseMegaquake(body.view(), vy60);
    if (!parsed) continue;
    g_processed_ids.recordId(eid);
    if (parsed->is_test) continue;  // training: recorded, not sent
    if (parsed->is_test) continue;  // training/test telegram
    if (parsed->unknown_headline)
      Serial.printf("[mega] unknown headline, fixed INFO form: %s\n",
                    parsed->headline_jp.c_str());
    auto lines = jpeq_lite::megaquakeLines(*parsed, jst_now_display());
    for (size_t li = 0; li < lines.size(); ++li) {
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        g_pipeline->offer_network_text(
            lines[li], jpeq_lite::normalPriorityForText(lines[li]),
            now_epoch_sec(), false, li == 0 ? "JMA" : "");
        xSemaphoreGive(g_pipeline_mutex);
      }
    }
    Serial.printf("[mega] sent %s\n", lines[0].c_str());
    persist_logf(LogLvl::kInfo, "[mega] sent %s", lines[0].c_str());
    persist_save();
  }
}


// Weather disaster flash (VPBS50, extra.xml): record-breaking
// short-duration heavy rain and linear rain band occurrence /
// imminent forecast.  Legacy VPOA50 takes the same path.  Other
// VPBS50 keywords (heavy snow etc.) are recorded, not sent.
// Training telegrams and entries older than 3 h are recorded only.
static void vpbs_cycle() {
  auto entries = fetch_feed(jpeq_lite::endpoints::kJmaExtraXml,
                            g_health_megaquake);
  if (!entries) return;
  for (const auto& entry : *entries) {
    if (entry.href.find("VPBS50") == std::string::npos &&
        entry.href.find("VPOA50") == std::string::npos)
      continue;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) continue;
    auto updated = jpeq_lite::parseIso8601ToEpoch(entry.updated);
    if (updated && now_epoch_sec() - *updated >= 3 * 3600) {
      g_processed_ids.recordId(eid);  // stale: record, never send
      continue;
    }
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    auto parsed = jpeq_lite::parseVpbs50(body.view());
    if (!parsed) continue;
    g_processed_ids.recordId(eid);
    if (parsed->is_test) continue;  // training: recorded, not sent
    if (parsed->kind == jpeq_lite::ParsedVpbs::Kind::kOther) {
      Serial.println("[vpbs] other keyword, not sent");
      continue;
    }
    std::vector<std::string> area_ens;
    for (uint32_t code : parsed->area_codes) {
      const char* en = nullptr;
      uint32_t url_code = 0;
      std::string one;
      if (jpeq_lite::weatherAreaEn(code, &en, &url_code) && en)
        one = en;
      else
        one = "(code " + std::to_string(code) + ")";
      if (std::find(area_ens.begin(), area_ens.end(), one) ==
          area_ens.end())
        area_ens.push_back(one);
    }
    auto lines =
        jpeq_lite::vpbsLines(*parsed, area_ens, jst_now_display());
    for (size_t li = 0; li < lines.size(); ++li) {
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        g_pipeline->offer_network_text(
            lines[li],
            jpeq_lite::normalPriorityForText(lines[li]),
            now_epoch_sec(), false, li == 0 ? "JMA" : "");
        xSemaphoreGive(g_pipeline_mutex);
      }
    }
    Serial.printf("[vpbs] sent %s\n", lines[1].c_str());
    persist_logf(LogLvl::kInfo, "[vpbs] sent %s", lines[1].c_str());
    persist_save();
  }
}

// Wolfx earthquake redundancy: HTTP poll of jma_eqlist.json every
// cycle (the API has no jma_eq WebSocket type, and Lite cannot
// hold a third TLS socket for the eqlist WebSocket).  First poll
// seeds the seen set.  A new EventID is held one cycle; if
// P2PQuake has not delivered the same earthquake (origin minute
// + hypocenter name) by then, the Wolfx report is sent.  Origin
// older than 30 min is never sent.
static bool g_wolfx_eqlist_seeded = false;
static std::vector<std::string> g_wolfx_eqlist_seen;
static std::vector<std::pair<uint64_t, jpeq_lite::ParsedEq>>
    g_wolfx_eqlist_pending;
static void wolfx_eqlist_cycle() {
  // The pinned GTS Root R4 is correct for api.wolfx.jp (verified
  // 2026-12-14 from the Surface host: same leaf CN=wolfx.jp,
  // SAN *.wolfx.jp, WE1 -> GTS Root R4 as ws-api.wolfx.jp, and
  // openssl verify against the pinned root alone passes).  The
  // on-device error=3 (kConnect) is the handshake running out of
  // internal heap while the JMA/P2PQuake fetch sessions are held
  // (free ~27-31 KiB, max block ~10-12 KiB at cycle start,
  // 2026-12-14), the same failure shape as Discord/SMTP.  Close
  // the held fetch sessions first so the Wolfx handshake has
  // heap; they re-establish on their next cycle.  (The fetch
  // helpers now close other hosts' sessions themselves; this
  // explicit close also tops the handshake reserve back up
  // before the fetch.)  The Wolfx session itself is not held
  // afterwards (one-shot), so the number of held TLS contexts
  // does not grow by one.
  close_all_fetch_sessions();
  PsramBody body;
  const bool fetched = http_get_psram(
      jpeq_lite::endpoints::kWolfxEqList, body, 256 * 1024);
  close_fetch_session("api.wolfx.jp");
  if (!fetched) {
    g_health_wolfx.recordFailure(now_epoch_sec());
    return;
  }
  auto entries = jpeq_lite::parseWolfxEqList(
      std::string(body.view()));
  if (entries.empty()) {
    g_health_wolfx.recordFailure(now_epoch_sec());
    return;
  }
  g_health_wolfx.recordSuccess(now_epoch_sec());
  Serial.printf("[wolfx] eqlist ok entries=%lu heap=%lu max=%lu\n",
                (unsigned long)entries.size(),
                (unsigned long)ESP.getFreeHeap(),
                (unsigned long)ESP.getMaxAllocHeap());
  if (!g_wolfx_eqlist_seeded) {
    for (const auto& parsed : entries)
      g_wolfx_eqlist_seen.push_back(parsed.report.event_id);
    g_wolfx_eqlist_seeded = true;
    Serial.printf("[wolfx] eqlist seeded %lu events\n",
                  (unsigned long)g_wolfx_eqlist_seen.size());
    return;
  }
  for (const auto& parsed : entries) {
    const std::string& id = parsed.report.event_id;
    if (std::find(g_wolfx_eqlist_seen.begin(),
                  g_wolfx_eqlist_seen.end(), id) !=
        g_wolfx_eqlist_seen.end())
      continue;
    bool pending = false;
    for (const auto& [since, held] : g_wolfx_eqlist_pending)
      if (held.report.event_id == id) pending = true;
    if (pending) continue;
    auto epoch =
        jpeq_lite::parseTimeToEpoch(parsed.report.time_display);
    int64_t age = epoch ? now_epoch_sec() - *epoch : 0;
    if (age > 1800 || age < -600) {
      g_wolfx_eqlist_seen.push_back(id);
      continue;
    }
    g_wolfx_eqlist_pending.emplace_back(millis(), parsed);
  }
  std::vector<std::pair<uint64_t, jpeq_lite::ParsedEq>> keep;
  for (auto& [since, parsed] : g_wolfx_eqlist_pending) {
    if (millis() - since < 45000) {
      keep.emplace_back(since, parsed);
      continue;
    }
    g_wolfx_eqlist_seen.push_back(parsed.report.event_id);
    std::string cross = eq_cross_key_of(parsed.report);
    if (std::find(g_eq_cross_keys.begin(), g_eq_cross_keys.end(),
                  cross) != g_eq_cross_keys.end()) {
      Serial.printf("[wolfx] eqlist %s already delivered by P2P\n",
                    parsed.report.event_id.c_str());
      continue;
    }
    Serial.printf("[wolfx] eqlist redundancy send %s\n",
                  parsed.report.event_id.c_str());
    persist_logf(LogLvl::kInfo, "[wolfx] eqlist redundancy send %s",
                 parsed.report.event_id.c_str());
    handle_network_eq(parsed, true, "WFX");
  }
  g_wolfx_eqlist_pending = std::move(keep);
  if (g_wolfx_eqlist_seen.size() > 500)
    g_wolfx_eqlist_seen.erase(g_wolfx_eqlist_seen.begin(),
                              g_wolfx_eqlist_seen.begin() + 250);
}

// Tornado advisory (VPHW50/VPHW51, extra.xml).  VPHW51 carries
// sighting information -- a new fact, not a duplicate -- so it is
// sent as a sighting update; stage dedup per (area, validity)
// keeps 50-after-51 and repeated 51 from duplicating.  Validity
// is about an hour, so entries older than 2 h and expired
// telegrams are recorded, not sent.
static std::string xml_tag_text(std::string_view xml,
                                const char* tag) {
  std::string open = std::string("<") + tag + ">";
  std::string close = std::string("</") + tag + ">";
  size_t a = xml.find(open);
  if (a == std::string_view::npos) return "";
  a += open.size();
  size_t b = xml.find(close, a);
  if (b == std::string_view::npos) return "";
  return std::string(xml.substr(a, b - a));
}

static void tornado_cycle() {
  note_processing(kProcFetchTornado);
  // Decision accounting (0.2.20): one line per cycle, including
  // the list-fetch failure that used to return in silence, so a
  // missed advisory can be traced to its stage from the log.
  jpeqlite_ops::CycleStats stats;
  auto log_cycle = [&] {
    char line[256];
    stats.format(line, sizeof(line), "tornado");
    Serial.println(line);
    persist_log(LogLvl::kInfo, line);
  };
  auto entries = fetch_feed(jpeq_lite::endpoints::kJmaExtraXml,
                            g_health_megaquake);
  if (!entries) {
    stats.list_fail = 1;
    log_cycle();
    return;
  }
  stats.list = static_cast<uint32_t>(entries->size());
  // Collect first, send after: VPHW50 and VPHW51 for the same
  // area+validity in one feed cycle are one advisory (2026-12-18
  // screenshot: both went out).  Keep only the sighting version.
  // The feed entry id rides with the candidate: it is recorded
  // processed only once the candidate is sent or judged a
  // duplicate, so a queue/allocation failure retries next cycle
  // instead of losing the advisory (err toward sending).
  struct Candidate {
    uint32_t area_code = 0;
    std::string when;
    std::string valid;
    bool sighting = false;
    std::string eid;
  };
  std::vector<Candidate> candidates;
  for (const auto& entry : *entries) {
    bool sighting = entry.href.find("VPHW51") != std::string::npos;
    if (!sighting &&
        entry.href.find("VPHW50") == std::string::npos) continue;
    ++stats.target;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) {
      ++stats.duplicate;
      continue;
    }
    auto updated = jpeq_lite::parseIso8601ToEpoch(entry.updated);
    if (updated && now_epoch_sec() - *updated >= 7200) {
      g_processed_ids.recordId(eid);  // stale: record, never send
      ++stats.stale;
      continue;
    }
    PsramBody body;
    if (!http_get_detail_retry(entry.href.c_str(), body,
                               256 * 1024, &stats)) {
      ++stats.detail_fail;  // not processed: next cycle retries
      continue;
    }
    std::string_view xml = body.view();
    if (xml_tag_text(xml, "Status") != "通常") {
      g_processed_ids.recordId(eid);  // training/test: not sent
      ++stats.training;
      continue;
    }
    std::string valid = xml_tag_text(xml, "ValidDateTime");
    auto valid_epoch = jpeq_lite::parseIso8601ToEpoch(valid);
    if (valid_epoch && now_epoch_sec() > *valid_epoch) {
      g_processed_ids.recordId(eid);
      ++stats.expired;
      continue;
    }
    std::string report = xml_tag_text(xml, "ReportDateTime");
    std::string when = jst_now_display();
    if (report.size() >= 16) {
      when = report.substr(0, 4) + "/" + report.substr(5, 2) +
             "/" + report.substr(8, 2) + " " + report.substr(11, 5);
    }
    uint32_t area_code = 0;
    size_t area_pos = xml.find("<Area>");
    if (area_pos != std::string_view::npos) {
      std::string code =
          xml_tag_text(xml.substr(area_pos), "Code");
      area_code =
          static_cast<uint32_t>(std::strtoul(code.c_str(), nullptr, 10));
    }
    Candidate cand{area_code, when, valid, sighting, eid};
    bool replaced = false;
    for (auto& c : candidates) {
      if (c.area_code == cand.area_code && c.valid == cand.valid) {
        // Same advisory in one cycle: the sighting version
        // replaces the advisory; the replaced entry is a
        // duplicate of the kept one and is recorded processed.
        if (cand.sighting && !c.sighting) {
          g_processed_ids.recordId(c.eid);
          c = cand;
        } else {
          g_processed_ids.recordId(cand.eid);
        }
        ++stats.duplicate;
        replaced = true;
        break;
      }
    }
    if (!replaced) candidates.push_back(cand);
  }
  for (const auto& cand : candidates) {
    std::string area_en;
    uint32_t office = 0;
    jpeq_lite::weatherAreaNameEn(cand.area_code, area_en, office);
    std::string key = std::to_string(office ? office : cand.area_code) +
                      "|" + cand.valid;
    int stage = cand.sighting ? 51 : 50;
    // Stage record is persisted (g_tornado_stages): after a
    // reboot a 50 repeat of a validity whose 51 already sent is
    // still a duplicate, and a 51 never sent is not suppressed.
    bool tornado_send;
    {
      HeldLock lock;
      tornado_send = g_tornado_stages.should_send(key, stage);
    }
    if (!tornado_send) {
      g_processed_ids.recordId(cand.eid);
      ++stats.duplicate;
      persist_save();
      continue;
    }
    std::string valid_hhmm =
        cand.valid.size() >= 16 ? cand.valid.substr(11, 5) : "";
    auto msg = jpeq_lite::renderTornadoAdvisory(
        cand.area_code, cand.when, valid_hhmm, cand.sighting);
    jpeq_lite_integration::OfferResult result =
        jpeq_lite_integration::OfferResult::kNothingQueued;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      try {
        result = g_pipeline->offer_network_message(
            msg, now_epoch_sec());
      } catch (const std::bad_alloc&) {
        xSemaphoreGive(g_pipeline_mutex);
        ++stats.detail_fail;
        persist_logf(LogLvl::kWarn,
                     "[tornado] offer dropped kind=tornado "
                     "reason=alloc; entry left unprocessed for "
                     "next cycle");
        continue;
      }
      xSemaphoreGive(g_pipeline_mutex);
    }
    using R = jpeq_lite_integration::OfferResult;
    if (result != R::kQueued &&
        result != R::kSuppressedExactDup &&
        result != R::kSuppressedArbiter) {
      // Nothing queued (overflow etc.): leave the entry
      // unprocessed and the stage unrecorded so the next cycle
      // retries.  A duplicate judgement, by contrast, means the
      // content already went out on another route.
      ++stats.detail_fail;
      persist_logf(LogLvl::kWarn,
                   "[tornado] offer not queued result=%s; entry "
                   "left unprocessed for next cycle",
                   offer_result_name(result));
      continue;
    }
    {
      HeldLock lock;
      g_tornado_stages.record(key, stage);
    }
    g_processed_ids.recordId(cand.eid);
    if (result == R::kQueued) {
      ++stats.sent;
      Serial.printf("[tornado] sent %s\n",
                    msg.lines[1].text.c_str());
      persist_logf(LogLvl::kInfo, "[tornado] sent %s",
                   msg.lines[1].text.c_str());
    } else {
      ++stats.duplicate;
    }
    persist_save();
  }
  log_cycle();
}

static bool typhoon_cycle(bool force) {
  auto entries = fetch_feed(
      jpeq_lite::endpoints::kJmaExtraLongXml, g_health_typhoon,
      {"VPTW60", "VPTW61", "VPTW62", "VPTW63", "VPTW64", "VPTW65"});
  if (!entries) return false;  // fetch failed: slot not consumed
  // Latest telegram per typhoon number (entry order: keep last).
  std::vector<jpeq_lite::ParsedTyphoon> batch;
  for (const auto& entry : *entries) {
    bool vptw = false;
    for (const char* c : {"VPTW60", "VPTW61", "VPTW62", "VPTW63",
                          "VPTW64", "VPTW65"})
      if (entry.href.find(c) != std::string::npos) vptw = true;
    if (!vptw || entry_too_old(entry)) continue;
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    auto parsed = jpeq_lite::parseVptw(body.view());
    if (!parsed || parsed->is_test) continue;  // training/test
    bool replaced = false;
    for (auto& existing : batch)
      if (existing.report.number == parsed->report.number) {
        existing = *parsed;
        replaced = true;
      }
    if (!replaced) batch.push_back(*parsed);
  }
  std::vector<jpeq_lite::TyphoonReport> reports;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    if (force) {
      // Scheduled forced send: seed tracker with the batch (so
      // transitions/hash stay truthful) and send all active.
      auto transitions = g_typhoon_tracker.apply(batch,
                                                 now_epoch_sec());
      (void)transitions;
      for (const auto& parsed : batch)
        reports.push_back(parsed.report);
      auto dissipated =
          g_typhoon_tracker.checkDissipated(now_epoch_sec());
      for (auto& r : dissipated) reports.push_back(r);
    } else {
      reports = g_typhoon_tracker.apply(batch, now_epoch_sec());
      auto dissipated =
          g_typhoon_tracker.checkDissipated(now_epoch_sec());
      for (auto& r : dissipated) reports.push_back(r);
    }
    xSemaphoreGive(g_dm_mutex);
  }
  if (reports.empty()) {
    Serial.println("[ty] no typhoon reports to send");
    return true;
  }
  auto cfg = cfg_snapshot();
  if (!cfg.enable_typhoon_info) {  // ENABLE_TYPHOON_INFO
    Serial.println("[ty] send skipped (disabled)");
    persist_log(LogLvl::kInfo, "[ty] send skipped (disabled)");
    persist_save();
    return true;
  }
  jpeq_lite::RenderOptions ty_opt;
  ty_opt.include_map_url = cfg.enable_typhoon_map_url;
  auto msg = g_pipeline->net_renderer().renderTyphoons(
      reports, jst_now_display(), ty_opt);
  offer_net_message(msg);
  Serial.printf("[ty] sent %lu typhoon reports (force=%d)\n",
                (unsigned long)reports.size(), force ? 1 : 0);
  persist_logf(LogLvl::kInfo, "[ty] sent %lu typhoon reports (force=%d)",
               (unsigned long)reports.size(), force ? 1 : 0);
  persist_save();
  return true;
}

// JMA VXSE51/52/53 earthquake redundancy (eqvol.xml, 60 s): sends
// only stages no route has sent for that origin minute (see
// g_eq_stage).  VXSE52 hypocenter-only is recorded, not sent with
// invented intensity; VXSE53 completes it.
static void vxse_cycle() {
  const auto* entries = fetch_feed(
      jpeq_lite::endpoints::kJmaEqvolXml, g_health_r8xml,
      {"VXSE51", "VXSE52", "VXSE53"});
  if (!entries) return;
  for (const auto& entry : *entries) {
    int stage = 0;
    for (int c : {51, 52, 53})
      if (entry.href.find("VXSE" + std::to_string(c)) !=
          std::string::npos)
        stage = c;
    if (!stage) continue;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (g_processed_ids.containsId(eid)) continue;
    auto updated = jpeq_lite::parseIso8601ToEpoch(entry.updated);
    if (updated && now_epoch_sec() - *updated >= 1800) {
      g_processed_ids.recordId(eid);  // outside redundancy window
      continue;
    }
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    auto parsed = jpeq_lite::parseVxseEq(body.view());
    g_processed_ids.recordId(eid);
    if (!parsed || parsed->is_test) continue;
    std::string key = eq_origin_key(parsed->report.time_display);
    if (key.empty()) continue;
    if (eq_stage_of(key) >= stage) continue;
    if (stage == 52 && parsed->report.max_scale <= 0) {
      eq_note_stage(key, 52);
      Serial.printf("[vxse] 52 hypocenter recorded %s\n", key.c_str());
      continue;
    }
    parsed->code = 551;
    if (stage == 51) parsed->report.preliminary = true;
    eq_note_stage(key, stage);
    Serial.printf("[vxse] %d redundancy send %s\n", stage,
                  key.c_str());
    handle_network_eq(*parsed, true, "JMA");
  }
}

// VPZJ51 typhoon landfall/genesis + marine warnings (extra_l.xml,
// 600 s).  Routine commentary is not sent; only explicit landfall
// / genesis facts.  Marine warnings send changes only (first
// cycle seeds the snapshot).
static void typhoon_marine_cycle() {
  const auto* entries = fetch_feed(
      jpeq_lite::endpoints::kJmaExtraLongXml, g_health_typhoon,
      {"VPZJ51", "VPZU50", "VPZU51", "VPCU50"});
  if (!entries) return;
  static std::optional<std::vector<std::string>> marine_snapshot;
  static std::vector<std::string> typhoon_events_sent;
  std::vector<std::string> marine_now;
  bool marine_seen = false;
  int64_t marine_issue_epoch = 0;  // latest marine entry update
  auto send2 = [](const std::string& a, const std::string& b) {
    for (int i = 0; i < 2; ++i) {
      const std::string& line = i == 0 ? a : b;
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        g_pipeline->offer_network_text(
            line, jpeq_lite::normalPriorityForText(line),
            now_epoch_sec(), false, i == 0 ? "JMA" : "");
        xSemaphoreGive(g_pipeline_mutex);
      }
    }
  };
  for (const auto& entry : *entries) {
    bool is_vpzj = entry.href.find("VPZJ51") != std::string::npos;
    bool is_marine = entry.href.find("VPZU50") != std::string::npos ||
                     entry.href.find("VPZU51") != std::string::npos ||
                     entry.href.find("VPCU50") != std::string::npos;
    if (!is_vpzj && !is_marine) continue;
    std::string eid = entry.id.empty() ? entry.href : entry.id;
    if (is_vpzj && g_processed_ids.containsId(eid)) continue;
    auto updated = jpeq_lite::parseIso8601ToEpoch(entry.updated);
    if (updated && now_epoch_sec() - *updated >= 86400) {
      if (is_vpzj) g_processed_ids.recordId(eid);
      continue;
    }
    PsramBody body;
    if (!http_get_psram(entry.href.c_str(), body, 256 * 1024))
      continue;
    std::string_view xml = body.view();
    if (xml_tag_text(xml, "Status") != "通常") continue;
    if (is_vpzj) {
      g_processed_ids.recordId(eid);
      std::string blob = xml_tag_text(xml, "Title") + " " +
                         xml_tag_text(xml, "Text");
      bool typhoon = blob.find("台風") != std::string::npos ||
                     blob.find("熱帯低気圧") != std::string::npos;
      const char* event = nullptr;
      if (typhoon && blob.find("上陸") != std::string::npos)
        event = "<LANDFALL>";
      else if (typhoon && blob.find("発生") != std::string::npos)
        event = "<GENESIS>";
      if (!event) continue;
      std::string number;
      size_t np = blob.find("台風第");
      if (np != std::string::npos) {
        size_t i = np + std::string("台風第").size();
        while (i < blob.size() && blob[i] >= '0' && blob[i] <= '9')
          number += blob[i++];
      }
      std::string when = jst_now_display();
      std::string key = number + "|" + event + "|" +
                        when.substr(0, 10);
      if (std::find(typhoon_events_sent.begin(),
                    typhoon_events_sent.end(), key) !=
          typhoon_events_sent.end())
        continue;
      typhoon_events_sent.push_back(key);
      if (typhoon_events_sent.size() > 64)
        typhoon_events_sent.erase(typhoon_events_sent.begin());
      std::string tag =
          number.empty() ? "[TY]" : "[TY No." + number + "]";
      send2("[[TYPHOON INFO]] " + when,
            tag + " " + event + " " + when);
      Serial.printf("[vpzj] typhoon %s No.%s sent\n", event,
                    number.c_str());
    } else {
      marine_seen = true;
      if (updated && *updated > marine_issue_epoch)
        marine_issue_epoch = *updated;
      size_t pos = 0;
      while (true) {
        size_t item = xml.find("<Item>", pos);
        if (item == std::string_view::npos) break;
        size_t end = xml.find("</Item>", item);
        if (end == std::string_view::npos) break;
        std::string_view chunk = xml.substr(item, end - item);
        pos = end + 7;
        std::string kind = xml_tag_text(chunk, "Name");
        if (kind.empty() || kind == "海上警報なし") continue;
        // Only marine warning kinds (headline may carry others).
        if (kind.find("海上") == std::string::npos) continue;
        std::string code = xml_tag_text(chunk, "Code");
        marine_now.push_back(kind + "|" + code);
      }
    }
  }
  if (!marine_seen) return;
  std::sort(marine_now.begin(), marine_now.end());
  marine_now.erase(std::unique(marine_now.begin(), marine_now.end()),
                   marine_now.end());
  if (!marine_snapshot) {
    marine_snapshot = marine_now;
    Serial.printf("[marine] seeded %lu active\n",
                  (unsigned long)marine_now.size());
    return;
  }
  auto kind_en = [](const std::string& item) {
    std::string kind = item.substr(0, item.find('|'));
    std::string code = item.substr(item.find('|') + 1);
    // Same [MW] kind wording as satellite Dc14 / #MW
    // (2026-12-18, YNGMT: eliminate all marine notation
    // variation).  Network items carry no area name here, so
    // the area code stands in the area position.
    const char* en = "Other";
    if (kind == "海上風警報") en = "<Lv.1> Wind";
    else if (kind == "海上強風警報") en = "<Lv.2> Gale";
    else if (kind == "海上暴風警報") en = "<Lv.3> Storm";
    else if (kind == "海上台風警報") en = "<Lv.4> Typhoon";
    else if (kind == "海上濃霧警報") en = "Dense fog";
    else if (kind == "海上着氷警報") en = "Icing";
    else if (kind == "海上うねり警報") en = "Swell";
    std::string out = en;
    out += ": ";
    out += code.empty() ? "(area code missing)"
                        : "(code " + code + ")";
    return out;
  };
  std::string when = jst_now_display();
  // Fetch marine (2026-12-24): the snapshot diff is already
  // the complete set, so group by kind immediately (no 120 s
  // wait; that wait exists only because satellite Dc14
  // arrives frame by frame).  Title once, [MW] kind: code |
  // code lines <=200 B, same form as the satellite path.
  // This path keeps its own snapshot state and is not merged
  // into the satellite aggregation buffer: the two paths
  // carry different identities (area code vs region), and
  // merging them would break each path's dedup.
  auto send_grouped = [&](const std::vector<std::string>& items,
                          bool lifted) {
    std::vector<std::pair<std::string, std::vector<std::string>>>
        groups;
    for (const auto& item : items) {
      std::string rendered = kind_en(item);
      size_t sep = rendered.rfind(": ");
      std::string prefix =
          "[MW] " + (lifted ? std::string("<LIFTED> ")
                            : rendered.substr(0, sep));
      std::string area = rendered.substr(sep + 2);
      if (lifted) prefix = "[MW] <LIFTED>: " + rendered.substr(0, sep);
      auto it = std::find_if(
          groups.begin(), groups.end(),
          [&](const auto& g) { return g.first == prefix; });
      if (it == groups.end()) {
        groups.push_back({prefix, {}});
        it = groups.end() - 1;
      }
      if (std::find(it->second.begin(), it->second.end(), area) ==
          it->second.end())
        it->second.push_back(area);
    }
    bool title_sent = false;
    for (const auto& g : groups) {
      std::string line = g.first + ": ";
      bool first_area = true;
      auto emit = [&](const std::string& l) {
        if (!title_sent) {
          // Delayed suffix (0.2.20, threshold/notation decision
          // pending; ops_health.hpp): judged from the feed
          // entry's announcement time against now.  The title
          // form is otherwise unchanged and an old announcement
          // is still sent.
          std::string suffix;
          if (marine_issue_epoch > 0) {
            time_t it = static_cast<time_t>(marine_issue_epoch);
            struct tm tmv;
            localtime_r(&it, &tmv);
            char issued[24];
            std::snprintf(issued, sizeof(issued),
                          "%04d/%02d/%02d %02d:%02d",
                          tmv.tm_year + 1900, tmv.tm_mon + 1,
                          tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
            suffix = jpeqlite_ops::marine_delayed_suffix(
                issued, now_epoch_sec());
          }
          send2("[[MARINE WARNING]] " + when + suffix, l);
          title_sent = true;
        } else {
          if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) ==
              pdTRUE) {
            g_pipeline->offer_network_text(
                l, jpeq_lite::normalPriorityForText(l),
                now_epoch_sec(), false, "");
            xSemaphoreGive(g_pipeline_mutex);
          }
        }
      };
      for (const auto& area : g.second) {
        std::string add = first_area ? area : " | " + area;
        if (!first_area && line.size() + add.size() > 200) {
          emit(line);
          line = g.first + ": " + area;
        } else {
          line += add;
        }
        first_area = false;
      }
      emit(line);
    }
  };
  std::vector<std::string> marine_new, marine_lifted;
  for (const auto& item : marine_now)
    if (std::find(marine_snapshot->begin(), marine_snapshot->end(),
                  item) == marine_snapshot->end())
      marine_new.push_back(item);
  for (const auto& item : *marine_snapshot)
    if (std::find(marine_now.begin(), marine_now.end(), item) ==
        marine_now.end())
      marine_lifted.push_back(item);
  send_grouped(marine_new, false);
  send_grouped(marine_lifted, true);
  marine_snapshot = marine_now;
}

// Tsunami JMA direct path + fallback (120 s): VTSE41 (warning /
// advisory / forecast) and VTSE51/52 (observations) live in
// eqvol.xml, not extra.xml.  VTSE41 is applied through the same
// tracker as P2PQuake 552, so issuance is broadcast even when the
// 552 route is down and grade-map repeats dedup against it.
// VTSE51/52 observation heights are broadcast once per telegram.
// The multi-language JSON check remains as the all-lifted
// fallback while a warning is active.
static void tsunami_fallback_cycle() {
  bool saw_vtse41 = false;
  bool vtse41_active = false;
  if (const auto* entries = fetch_feed(
          jpeq_lite::endpoints::kJmaEqvolXml, g_health_r8xml,
          {"VTSE41", "VTSE51", "VTSE52"})) {
    for (const auto& entry : *entries) {
      bool is41 = entry.href.find("VTSE41") != std::string::npos;
      bool is_obs = entry.href.find("VTSE51") != std::string::npos ||
                    entry.href.find("VTSE52") != std::string::npos;
      if (!is41 && !is_obs) continue;
      std::string eid = entry.id.empty() ? entry.href : entry.id;
      if (g_processed_ids.containsId(eid)) {
        if (is41) saw_vtse41 = true;
        continue;
      }
      if (entry_too_old(entry)) {
        g_processed_ids.recordId(eid);
        continue;
      }
      PsramBody detail;
      if (!http_get_psram(entry.href.c_str(), detail, 256 * 1024))
        continue;
      if (is41) {
        auto parsed = jpeq_lite::parseVtsegTsunami(detail.view());
        if (!parsed) continue;
        g_processed_ids.recordId(eid);
        saw_vtse41 = true;
        if (parsed->is_test) continue;  // training/test telegram
        vtse41_active = !parsed->areas.empty();
        handle_network_tsunami(*parsed);
      } else {
        auto obs = jpeq_lite::parseVtsegObservation(detail.view());
        if (!obs) continue;
        g_processed_ids.recordId(eid);
        if (obs->empty() || (*obs)[0].is_test) continue;
        if (!cfg_snapshot().enable_tsunami) continue;
        std::vector<std::string> lines;
        lines.push_back("[[TSUNAMI OBS]] " + jst_now_display());
        for (const auto& o : *obs) {
          if (lines.size() >= 9) break;
          std::string name =
              g_pipeline->net_renderer().seaAreaEn(o.name_jp);
          std::string line = "[TSUNAMI OBS] " + name;
          if (!o.height.empty()) line += " | Height " + o.height;
          if (!o.arrival.empty()) line += " | " + o.arrival;
          lines.push_back(line);
        }
        if (lines.size() < 2) continue;
        for (size_t li = 0; li < lines.size(); ++li) {
          if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) ==
              pdTRUE) {
            g_pipeline->offer_network_text(
                lines[li],
                jpeq_lite::normalPriorityForText(lines[li]),
                now_epoch_sec(), false, li == 0 ? "JMA" : "");
            xSemaphoreGive(g_pipeline_mutex);
          }
        }
        record_tsunami_broadcast(lines);
        persist_save();
      }
    }
  }
  bool active = false;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    active = g_tsunami_tracker.active();
    xSemaphoreGive(g_dm_mutex);
  }
  if (!active || vtse41_active) return;
  std::optional<bool> still_active;
  if (saw_vtse41) still_active = false;
  if (!still_active) {
    std::string json;
    if (http_get_string(jpeq_lite::endpoints::kJmaTsunamiJson, json,
                        64 * 1024)) {
      still_active = false;
      for (const char* code : {"\"51\"", "\"52\"", "\"53\"", "\"54\"",
                               "\"55\""})
        if (json.find(code) != std::string::npos) still_active = true;
    }
  }
  if (!still_active) {
    Serial.println("[tsu] JMA check unavailable, skip force lift");
    return;
  }
  if (*still_active) return;
  std::vector<std::string> lines = {"[[TSUNAMI WR]] <ALL LIFTED>"};
  std::vector<std::string> names_en;
  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
    for (const auto& [name, grade_code] : g_tsunami_tracker.grades())
      names_en.push_back(
          g_pipeline->net_renderer().seaAreaEn(name));
    g_tsunami_tracker.noteExternalCancel();
    xSemaphoreGive(g_dm_mutex);
  }
  std::string joined;
  for (size_t i = 0; i < names_en.size(); ++i) {
    if (i) joined += " | ";
    joined += names_en[i];
  }
  if (!joined.empty())
    lines.push_back("[[TSUNAMI WR]] <Partially LIFTED> " + joined);
  if (!cfg_snapshot().enable_tsunami) {
    Serial.println("[tsu] fallback lifted send skipped (disabled)");
    persist_log(LogLvl::kInfo,
                "[tsu] fallback lifted send skipped (disabled)");
    persist_save();
    return;
  }
  for (size_t li = 0; li < lines.size(); ++li) {
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      g_pipeline->offer_network_text(
          lines[li], jpeq_lite::normalPriorityForText(lines[li]),
          now_epoch_sec(), false, li == 0 ? "JMA" : "");
      xSemaphoreGive(g_pipeline_mutex);
    }
  }
  record_tsunami_broadcast(lines);
  Serial.println("[tsu] all lifted by JMA fallback check");
  persist_log(LogLvl::kInfo,
              "[tsu] all lifted by JMA fallback check");
  persist_save();
}

// ---- history fetch at startup (no send) ----------------------------------
static std::vector<std::string> split_json_array_objects(
    std::string_view json) {
  std::vector<std::string> out;
  int depth = 0;
  bool in_string = false, escaped = false;
  size_t start = std::string::npos;
  for (size_t i = 0; i < json.size(); ++i) {
    char c = json[i];
    if (in_string) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') in_string = false;
      continue;
    }
    if (c == '"') in_string = true;
    else if (c == '{') {
      if (depth == 0) start = i;
      ++depth;
    } else if (c == '}') {
      --depth;
      if (depth == 0 && start != std::string::npos) {
        out.emplace_back(json.substr(start, i - start + 1));
        start = std::string::npos;
        if (out.size() >= 250) break;
      }
    }
  }
  return out;
}

static void history_fetch() {
  auto cfg = cfg_snapshot();
  struct Job { int code; int limit; };
  // 554 (intensity flash) is not fetched into EQ history.
  for (Job job : {Job{551, cfg.history_fetch_limit_eq},
                  Job{552, cfg.history_fetch_limit_ts}}) {
    char url[128];
    std::snprintf(url, sizeof(url),
                  "https://api.p2pquake.net/v2/history?codes=%d"
                  "&limit=%d",
                  job.code, job.limit);
    PsramBody body;
    // Python history fetch: 2 attempts, 1 s backoff on transport
    // failure (the retry layer in http_get_psram).
    bool fetched = http_get_psram(url, body, 1024 * 1024);
    if (!fetched) continue;
    auto objects = split_json_array_objects(body.view());
    int kept = 0;
    // History arrives newest-first; DmHistoryStore inserts at the
    // front, so ingest oldest-first to keep newest at the front
    // (DM replies read in stored order).
    for (auto it = objects.rbegin(); it != objects.rend(); ++it) {
      const auto& object = *it;
      if (job.code == 552) {
        if (auto parsed = jpeq_lite::parseP2pQuakeTsunami(object)) {
          // History only: seed tracker if this is the newest and
          // still active; broadcast history lines synthesized by
          // DM fallback from payload history in Python.  Lite
          // records the rendered lines as broadcast history.
          auto msg = g_pipeline->net_renderer().renderTsunami(
              [&] {
                jpeq_lite::TsunamiReport r;
                r.cancelled = parsed->cancelled;
                r.areas = parsed->areas;
                r.now_display = parsed->issue_display;
                r.hypocenter_name_jp = parsed->hypocenter_name_jp;
                r.magnitude = parsed->magnitude;
                return r;
              }(),
              jpeq_lite::RenderOptions{});
          std::vector<std::string> lines;
          for (const auto& line : msg.lines) lines.push_back(line.text);
          if (lines.size() >= 2) {
            if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
              g_dm_history.addTsu(
                  {parsed->issue_display.empty()
                       ? jst_now_display()
                       : parsed->issue_display,
                   lines});
              xSemaphoreGive(g_dm_mutex);
            }
            ++kept;
          }
        }
      } else {
        if (auto parsed = jpeq_lite::parseP2pQuakeEq(object)) {
          if (parsed->report.max_scale >= cfg.min_sendo_scale ||
              parsed->report.max_scale < 0) {  // distant/hypocenter
            // Catch-up send: an earthquake issued while this unit
            // was restarting/flashing (2026-12-14 10:22 Hyuganada,
            // missed during a restart) must not be dropped just
            // because history fetch is normally no-send.  Send a
            // 551 whose origin is within 15 min and which is not
            // already in the persisted DM history (same origin
            // time + scale = already broadcast by this unit).
            bool catch_up = false;
            if (job.code == 551 && parsed->code == 551) {
              std::string t = parsed->report.time_display;
              // "YYYY/MM/DD HH:MM[:SS]" -> epoch (JST).
              if (t.size() >= 16) {
                struct tm tmv {};
                tmv.tm_year = std::atoi(t.substr(0, 4).c_str()) - 1900;
                tmv.tm_mon = std::atoi(t.substr(5, 2).c_str()) - 1;
                tmv.tm_mday = std::atoi(t.substr(8, 2).c_str());
                tmv.tm_hour = std::atoi(t.substr(11, 2).c_str());
                tmv.tm_min = std::atoi(t.substr(14, 2).c_str());
                tmv.tm_sec =
                    t.size() >= 19
                        ? std::atoi(t.substr(17, 2).c_str())
                        : 0;
                int64_t origin =
                    static_cast<int64_t>(mktime(&tmv));
                int64_t age = now_epoch_sec() - origin;
                if (origin > 0 && age >= 0 && age <= 900) {
                  catch_up = true;
                  if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) ==
                      pdTRUE) {
                    for (const auto& ev : g_dm_history.eq()) {
                      if (ev.time == t &&
                          ev.max_scale ==
                              parsed->report.max_scale &&
                          ev.code == 551)
                        catch_up = false;
                    }
                    xSemaphoreGive(g_dm_mutex);
                  }
                }
              }
            }
            if (catch_up) {
              Serial.printf(
                  "[history] catch-up send %s (issued while "
                  "down)\n",
                  parsed->report.time_display.c_str());
              persist_logf(LogLvl::kWarn,
                           "[history] catch-up send %s",
                           parsed->report.time_display.c_str());
              handle_network_eq(*parsed, true);
            } else {
              record_eq_history(*parsed);
            }
            ++kept;
          }
        }
      }
    }
    if (job.code == 552 && !objects.empty()) {
      // Catch-up: the newest 552 is the current tsunami state.
      // If it differs from the restored tracker state (issued or
      // lifted while this unit was down) and is recent, apply it
      // through the normal path; grade-map repeats dedup inside
      // the tracker, and a cancel with no active state is a no-op.
      if (auto parsed = jpeq_lite::parseP2pQuakeTsunami(objects[0])) {
        std::string t = parsed->issue_display;
        bool recent = true;
        if (t.size() >= 16) {
          struct tm tmv {};
          tmv.tm_year = std::atoi(t.substr(0, 4).c_str()) - 1900;
          tmv.tm_mon = std::atoi(t.substr(5, 2).c_str()) - 1;
          tmv.tm_mday = std::atoi(t.substr(8, 2).c_str());
          tmv.tm_hour = std::atoi(t.substr(11, 2).c_str());
          tmv.tm_min = std::atoi(t.substr(14, 2).c_str());
          int64_t age = now_epoch_sec() -
                        static_cast<int64_t>(mktime(&tmv));
          recent = age >= -300 && age <= 7200;
        }
        if (recent) handle_network_tsunami(*parsed);
      }
    }
    Serial.printf("[history] code=%d objects=%lu kept=%d\n", job.code,
                  (unsigned long)objects.size(), kept);
  }
  g_dm_save_dirty = true;  // housekeep writes flash
  // History is one-shot: release its TLS buffers for the JMA
  // sessions that must live for the whole run.
  close_fetch_session("api.p2pquake.net");
}

// ---- memorial + scheduled test -------------------------------------------
static std::string build_test_message(const char* tag, bool discord_self) {
  auto cfg = cfg_snapshot();
  bool lora_ok = cfg.use_lora && g_radio.ready();
  // Discord/MQTT by recorded copy outcomes (0.2.20), not by
  // configuration/connection alone: DROP and posting failures
  // used to leave Discord ACTIVE, and MQTT publish failures were
  // invisible.  Emergency copies count first (an unrecovered
  // emergency failure is INACTIVE), a quiet period with no
  // attempts is not a failure, and the 3 h [[SCH_TX]] cadence
  // bounds how old a success may be once failures follow it
  // (ops_health.hpp CopyHealth).  discord_self is the Discord
  // copy of this very message being judged from inside its own
  // post path; configuration still gates it.
  auto discord_health = copy_health_snapshot(g_discord_health);
  auto mqtt_health = copy_health_snapshot(g_mqtt_health);
  bool discord_ok = discord_health.active(
      cfg.enable_discord,
      discord_self || (JPEQ_DISCORD_WEBHOOK[0] != '\0'), true,
      millis());
  bool mqtt_ok = mqtt_health.active(cfg.use_mqtt,
                                    JPEQ_MQTT_HOST[0] != '\0',
                                    g_send.mqtt_up, millis());
  // Fetch and satellite reception are part of "working"
  // (2026-12-22 audit: <ALL WORKING> went out through a
  // 41-hour fetch outage and a ~9.8-hour satellite silence).
  // Satellite counts active only with a frame inside 180 s;
  // before the first frame after boot it is inactive, which
  // is the truthful state for a receiver still acquiring.
  bool fetch_ok = !g_safe_mode && !fetch_degraded();
  bool sat_ok = g_sat_watch.have_frame() &&
                g_sat_watch.frame_age_ms(millis()) <= 180000;
  int active = (lora_ok ? 1 : 0) + (mqtt_ok ? 1 : 0) +
               (discord_ok ? 1 : 0) + (fetch_ok ? 1 : 0) +
               (sat_ok ? 1 : 0);
  const char* state = active == 5   ? "<ALL WORKING>"
                      : active == 0 ? "<NOT WORKING>"
                                    : "<PARTIALLY WORKING>";
  char weather_level_text[16];
  std::snprintf(weather_level_text, sizeof(weather_level_text),
                "Lv.≥ %d", cfg.weather_min_level);
  char buf[320];
  std::snprintf(
      buf, sizeof(buf),
      "%s %s|LoRa:%s|MQTT:%s|Discord:%s|FETCH:%s|SATELLITE:%s|"
      "EQ Intensity:EEW ≥ %s, "
      "EQ ≥ %s|TSUNAMI WR:%s|MEGAQUAKE:%s|WEATHER WR:%s|"
      "J-ALERT:%s",
      tag, state, lora_ok ? "ACTIVE" : "INACTIVE",
      mqtt_ok ? "ACTIVE" : "INACTIVE",
      discord_ok ? "ACTIVE" : "INACTIVE",
      fetch_ok ? "ACTIVE" : "INACTIVE",
      sat_ok ? "ACTIVE" : "INACTIVE",
      cfg.enable_eew ? jpeq_lite::scaleToLabel(cfg.eew_min_scale)
                     : "OFF",
      cfg.enable_eq ? jpeq_lite::scaleToLabel(cfg.min_sendo_scale)
                    : "OFF",
      cfg.enable_tsunami ? "ACTIVE" : "INACTIVE",
      cfg.enable_megaquake ? "ACTIVE" : "INACTIVE",
      cfg.enable_warning ? weather_level_text : "INACTIVE",
      cfg.enable_jalert ? "ACTIVE" : "INACTIVE");
  if (g_safe_mode) {
    std::string out = buf;
    out += g_deep_safe_mode ? "|MODE:DEEP-SAFE" : "|MODE:SAFE";
    return out;
  }
  return buf;
}

static int64_t g_last_test_send_epoch = 0;

static void schedule_cycle() {
  if (!g_net_started) return;  // Python checks in periodic loop
  // Runs from housekeep (1 s) so a long R8 sweep in net_task can
  // never make the exact memorial/SCH_TX minute be missed.
  bool locked = g_state_mutex &&
                xSemaphoreTake(g_state_mutex, 0) == pdTRUE;
  if (g_state_mutex && !locked) return;  // retry next second
  struct Unlock {
    bool active;
    ~Unlock() {
      if (active) xSemaphoreGive(g_state_mutex);
    }
  } unlock{locked};
  time_t now_t = time(nullptr);
  struct tm tm_jst;
  localtime_r(&now_t, &tm_jst);  // configTime JST
  if (tm_jst.tm_year < 120) return;  // clock not synced yet
  char date_key[16];
  std::snprintf(date_key, sizeof(date_key), "%04d%02d%02d",
                tm_jst.tm_year + 1900, tm_jst.tm_mon + 1,
                tm_jst.tm_mday);
  // [[SCH_TX]] at minute 0 of SCHEDULED_TEST_HOURS (default
  // 9/12/15/18/21), gated by USE_SCHEDULED_TEST.
  auto cfg = cfg_snapshot();
  bool sch_hour = false;
  if (cfg.use_scheduled_test)
    for (int i = 0; i < cfg.scheduled_test_hour_count; ++i)
      if (tm_jst.tm_hour == cfg.scheduled_test_hours[i])
        sch_hour = true;
  // Catch-up window: minute 0-9.  The slot is consumed only when
  // the message actually queued (queue failure / cooldown retry).
  if (sch_hour && tm_jst.tm_min < 10) {
    char slot[24];
    std::snprintf(slot, sizeof(slot), "%sT%02d", date_key,
                  tm_jst.tm_hour);
    if (g_persist.scheduled_test_last_slot != slot &&
        now_epoch_sec() - g_last_test_send_epoch >= 60) {
      std::string msg = build_test_message("[[SCH_TX]]", false);
      uint32_t tg_id = 0;
      int queued = 0;
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        queued = g_pipeline->offer_network_text(
            msg, jpeq_lite::priority::kScheduled,
                                                now_epoch_sec());
        tg_id = g_pipeline->last_tg_id();
        xSemaphoreGive(g_pipeline_mutex);
      }
      if (queued > 0) {
        g_last_test_send_epoch = now_epoch_sec();
        g_persist.scheduled_test_last_slot = slot;
        g_persist.scheduled_test_last_epoch = now_epoch_sec();
        tg_fetch_log("SCH", "scheduled", slot);
        tg_queue_log(tg_id, 0, 1, "QUEUED", msg);
        Serial.printf("[sch] %s\n", msg.c_str());
        persist_logf(LogLvl::kInfo, "[sch] %s", msg.c_str());
        persist_save_locked();
      }
    }
  }
  // Disaster Prevention Day, Sep 1 09:00 (priority 4, Discord copy).
  if (tm_jst.tm_mon == 8 && tm_jst.tm_mday == 1 &&
      tm_jst.tm_hour == 9) {  // 09:00 + 60 min catch-up
    std::string key = std::to_string(tm_jst.tm_year + 1900) +
                      ":Disaster Prevention Day";
    if (!jpeq_lite::state_store::memorialAlreadySent(g_persist,
                                                     key)) {
      const char* msg =
          "[[JPEQ]] Today is DISASTER PREVENTION DAY. In "
          "addition, the week beginning September 1 has been "
          "designated as DISASTER PREVENTION WEEK.";
      int queued = 0;
      if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
        queued = g_pipeline->offer_network_text(
            msg, jpeq_lite::priority::kScheduled,
                                                now_epoch_sec());
        xSemaphoreGive(g_pipeline_mutex);
      }
      if (queued > 0) {
        jpeq_lite::state_store::markMemorialSent(g_persist, key);
        persist_save_locked();
        Serial.println("[memorial] Disaster Prevention Day sent");
      }
    }
  }
  // Memorial broadcasts at the exact month/day/hour/minute.
  for (int i = 0; i < jpeq_schedule::kMemorialCount; ++i) {
    const auto& e = jpeq_schedule::kMemorial[i];
    int due_min = e.hour * 60 + e.minute;
    int now_min = tm_jst.tm_hour * 60 + tm_jst.tm_min;
    if (tm_jst.tm_mon + 1 != e.month || tm_jst.tm_mday != e.day ||
        now_min < due_min || now_min >= due_min + 60)
      continue;  // exact minute + 60 min catch-up, same day
    std::string key = std::to_string(tm_jst.tm_year + 1900) + ":" +
                      e.name;
    if (jpeq_lite::state_store::memorialAlreadySent(g_persist, key))
      continue;
    std::string body = std::string("[[MEMORIAL]] ") + e.name + " | " +
                       e.date_time + " | Mag: " + e.magnitude;
    if (e.tsunami[0] && std::strcmp(e.tsunami, "No tsunami") != 0)
      body += std::string(" | Tsunami: ") + e.tsunami;
    body += std::string(" | Casualties: ") + e.casualties;
    std::vector<std::string> batch = {body};
    if (e.characteristics[0]) batch.push_back(e.characteristics);
    uint32_t tg_id = 0;
    int queued = 0;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      queued = g_pipeline->offer_memorial_batch(batch,
                                                now_epoch_sec());
      tg_id = g_pipeline->last_tg_id();
      xSemaphoreGive(g_pipeline_mutex);
    }
    if (queued <= 0) continue;  // slot kept for catch-up retry
    tg_fetch_log("SCH", "memorial", e.name);
    tg_queue_log(tg_id, 0, batch.size(), "QUEUED", body);
    jpeq_lite::state_store::markMemorialSent(g_persist, key);
    persist_save_locked();
    Serial.printf("[memorial] sent %s\n", e.name);
    persist_logf(LogLvl::kInfo, "[memorial] sent %s", e.name);
  }
}

// ---- polling task ----------------------------------------------------------
static void net_task(void*) {
  // Wait for WiFi + NTP time (TLS and JST schedules need it).
  while (WiFi.status() != WL_CONNECTED ||
         now_epoch_sec() < 1577836800)
    vTaskDelay(pdMS_TO_TICKS(500));
  if (g_safe_mode) {
    // No fetch cycles at all: weather/tornado/volcano/river/
    // typhoon/tsunami polling is the non-emergency load that
    // stops; EEW WebSockets and satellite routes are separate
    // tasks and keep running.  g_net_started still rises so
    // [[SCH_TX]] reports the degraded state on schedule.
    g_startup_suppress.begin(millis());
    g_net_started = true;
    persist_log(LogLvl::kWarn,
                "[net] safe mode: fetch cycles stopped, "
                "EEW/satellite/LoRa routes continue");
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
  }
  note_processing(kProcFetchOther);
  run_contained("fetch-history", [] { history_fetch(); });
  // Python: 120 s suppression runs from periodic-loop start,
  // after the startup history fetch.
  g_startup_suppress.begin(millis());
  g_net_started = true;
  Serial.printf("[net] polling started; startup suppression "
                "%d s (held, then sent; restored state diffs, "
                "unrestored warnings send)\n",
                cfg_snapshot().startup_suppress_sec);
  persist_logf(LogLvl::kInfo,
               "[net] polling started; startup suppression %d s",
               cfg_snapshot().startup_suppress_sec);
  uint64_t last_weather = 0, last_mega = 0, last_river = 0,
           last_volcano = 0, last_tornado = 0, last_tsu = 0,
           last_vpbs = 0, last_wolfx_eqlist = 0,
           last_vxse = 0, last_marine = 0,
           last_persist = millis();
  std::string last_typhoon_slot;
  bool first_loop = true;
  for (;;) {
    uint64_t now_ms = millis();
    // Flush weather/volcano/river messages held during
    // suppression.
    std::vector<jpeq_lite::NetMessage> held_flush;
    if (!startup_suppressed()) {
      HeldLock lock;
      held_flush.swap(g_suppressed_pending);
    }
    if (!held_flush.empty()) {
      for (const auto& msg : held_flush)
        offer_net_message(msg);
      Serial.printf("[net] flushed %lu held messages after "
                    "startup suppression\n",
                    (unsigned long)held_flush.size());
      // No immediate persist of the cleared held list: if the
      // unit reboots before these queued chunks transmit, the
      // persisted held copies re-offer them (arbiter dedup
      // suppresses a true duplicate); the next periodic persist
      // clears the record.  Err toward sending.
      g_last_warning_send_epoch = now_epoch_sec();
    }
    run_contained("weather-lifted",
                  [] { weather_send_lifted(); });
    // Typhoon scheduled forced send at 0,3,...,21 minute 0.
    {
      time_t now_t = time(nullptr);
      struct tm tm_jst;
      localtime_r(&now_t, &tm_jst);
      if (tm_jst.tm_hour % 3 == 0 && tm_jst.tm_min < 10 &&
          tm_jst.tm_year >= 120) {
        char slot[24];
        std::snprintf(slot, sizeof(slot), "%04d%02d%02dT%02d",
                      tm_jst.tm_year + 1900, tm_jst.tm_mon + 1,
                      tm_jst.tm_mday, tm_jst.tm_hour);
        bool typhoon_handled = false;
        if (last_typhoon_slot != slot)
          run_contained("fetch-typhoon", [&] {
            typhoon_handled = typhoon_cycle(true);
          });
        if (typhoon_handled)
          last_typhoon_slot = slot;  // only on handled fetch
      }
    }
    // JMA_FETCH_INTERVAL_SEC drives weather/megaquake/river/
    // volcano; tsunami fallback has its own interval.  Read per
    // loop so cfg set takes effect without reboot.
    auto cfg = cfg_snapshot();
    uint64_t jma_ms =
        static_cast<uint64_t>(cfg.jma_fetch_interval_sec) * 1000;
    uint64_t tsu_ms =
        static_cast<uint64_t>(cfg.tsunami_fallback_interval_sec) *
        1000;
    if (first_loop || now_ms - last_weather >= jma_ms) {
      last_weather = millis();  // stamp at cycle start (Python parity)
      run_contained("fetch-weather", [] { weather_cycle(); });
    }
    if (first_loop || now_ms - last_mega >= jma_ms) {
      last_mega = millis();  // stamp at cycle start (Python parity)
      run_contained("fetch-megaquake", [] { megaquake_cycle(); });
    }
    if (first_loop || now_ms - last_river >= jma_ms) {
      last_river = millis();  // stamp at cycle start (Python parity)
      run_contained("fetch-river", [] { river_cycle(); });
    }
    if (first_loop || now_ms - last_volcano >= jma_ms) {
      last_volcano = millis();  // stamp at cycle start (Python parity)
      run_contained("fetch-volcano", [] { volcano_cycle(); });
    }
    if (first_loop || now_ms - last_tornado >= jma_ms) {
      last_tornado = millis();
      run_contained("fetch-tornado", [] { tornado_cycle(); });
    }
    if (first_loop || now_ms - last_vpbs >= jma_ms) {
      last_vpbs = millis();
      run_contained("fetch-vpbs", [] { vpbs_cycle(); });
    }
    if (first_loop || now_ms - last_wolfx_eqlist >= jma_ms) {
      last_wolfx_eqlist = millis();
      run_contained("fetch-wolfx-eqlist", [] { wolfx_eqlist_cycle(); });
    }
    if (first_loop || now_ms - last_tsu >= tsu_ms) {
      last_tsu = millis();  // stamp at cycle start (Python parity)
      run_contained("fetch-tsunami", [] { tsunami_fallback_cycle(); });
    }
    if (g_eq_catchup_pending) {
      g_eq_catchup_pending = false;
      Serial.println("[history] WS reconnect EQ catch-up");
      run_contained("fetch-history",
                    [] { history_fetch(); });  // 551 catch-up
    }
    if (first_loop || now_ms - last_vxse >= 60000) {
      last_vxse = millis();
      run_contained("fetch-vxse", [] { vxse_cycle(); });
    }
    if (first_loop || now_ms - last_marine >= 600000) {
      last_marine = millis();
      run_contained("fetch-marine", [] { typhoon_marine_cycle(); });
    }
    if (now_ms - last_persist >= 60000) {
      persist_save();
      last_persist = now_ms;
    }
    first_loop = false;
    vTaskDelay(pdMS_TO_TICKS(10000));  // Python 10 s loop
  }
}

// ---- display task -------------------------------------------------------
// Adafruit ILI9341/GFX (vendored, src/display/adafruit/) with PSRAM
// canvas regions: unchanged regions are never redrawn, and a changed
// region is blitted in 4-row bands with the SPI mutex released
// between bands, aborting if EEW handling starts.  No clear-then-
// draw, so no vertical flicker; EEW path is never delayed beyond
// one band.  Lowest priority, after sends.
#if JPEQLITE_TFT_DISPLAY
static jpeq_display::TftDisplay g_tft;

static bool display_abort() { return eew_active_now(); }

// XPT2046 resistive touch (MSP2807), polled: T_CS=D1(GPIO2),
// T_CLK/T_DIN/T_DO share the SPI bus (D8/D10/D9), T_IRQ is not
// connected.  Read sequence and 2 MHz SPI settings are the ones
// device-verified in Msp2807Test.ino (2026-12-12): pressure
// 0xB0, raw X 0xD0, raw Y 0x90, screen x from raw Y and screen
// y from raw X at rotation 3.  Calibration values saved by the
// receiver firmware (/touchcal.bin, 4 floats: ryLeft, ryRight,
// rxTop, rxBottom for the 20..300 / 20..220 targets) are used
// when present and sane; otherwise defaults for this panel
// orientation are used (raw Y increases left->right, raw X
// decreases top->bottom at rotation 3).  Only the RX/TX card
// band matters for tap handling, so default accuracy is enough;
// every accepted tap logs raw and screen coordinates so the
// mapping can be checked against the real panel.
struct TouchCal {
  float ry_left = 300.0f, ry_right = 3800.0f;
  float rx_top = 3800.0f, rx_bottom = 300.0f;
  bool from_file = false;
};
static TouchCal g_touch_cal;
static volatile bool g_touch_cal_save_dirty = false;

static void touch_cal_load() {
  if (!g_fs_ready) return;
  File f = LittleFS.open("/touchcal.bin", "r");
  if (!f) return;
  float v[4];
  size_t got = f.read(reinterpret_cast<uint8_t*>(v), sizeof(v));
  f.close();
  if (got != sizeof(v)) return;
  for (float x : v)
    if (!(x > 100.0f && x < 4000.0f)) return;
  if ((v[1] > v[0] ? v[1] - v[0] : v[0] - v[1]) < 1000.0f ||
      (v[3] > v[2] ? v[3] - v[2] : v[2] - v[3]) < 1000.0f)
    return;
  g_touch_cal.ry_left = v[0];
  g_touch_cal.ry_right = v[1];
  g_touch_cal.rx_top = v[2];
  g_touch_cal.rx_bottom = v[3];
  g_touch_cal.from_file = true;
}

static uint16_t xpt_read(uint8_t cmd) {
  static const SPISettings touch_spi(2000000, MSBFIRST, SPI_MODE0);
  SpiGuard guard;  // shared with SX1262 and TFT
  SPI.beginTransaction(touch_spi);
  digitalWrite(jpeq_display::kPinTouchCs, LOW);
  SPI.transfer(cmd);
  uint8_t hi = SPI.transfer(0x00);
  uint8_t lo = SPI.transfer(0x00);
  digitalWrite(jpeq_display::kPinTouchCs, HIGH);
  SPI.endTransaction();
  return static_cast<uint16_t>((hi << 8 | lo) >> 3);
}

// One poll.  Returns true while the panel is pressed, with the
// screen position (clamped to the panel) and the raw values.
static bool touch_raw(uint16_t* raw_x, uint16_t* raw_y) {
  if (xpt_read(0xB0) < 100) return false;  // pressure, as verified
  uint16_t rx = xpt_read(0xD0);
  uint16_t ry = xpt_read(0x90);
  if (rx <= 100 || rx >= 4000 || ry <= 100 || ry >= 4000)
    return false;
  *raw_x = rx;
  *raw_y = ry;
  return true;
}

static bool touch_poll(int* sx, int* sy, uint16_t* raw_x,
                       uint16_t* raw_y) {
  uint16_t rx = 0, ry = 0;
  if (!touch_raw(&rx, &ry)) return false;
  *raw_x = rx;
  *raw_y = ry;
  int x = 20 + static_cast<int>((ry - g_touch_cal.ry_left) * 280.0f /
                                (g_touch_cal.ry_right -
                                 g_touch_cal.ry_left));
  int y = 20 + static_cast<int>((rx - g_touch_cal.rx_top) * 200.0f /
                                (g_touch_cal.rx_bottom -
                                 g_touch_cal.rx_top));
  *sx = x < 0 ? 0 : x > 319 ? 319 : x;
  *sy = y < 0 ? 0 : y > 239 ? 239 : y;
  return true;
}

static void display_task(void*) {
  using namespace jpeq_display;
  g_tft.begin();
  // touch_cal_load() runs in setup(): this task's stack is in
  // PSRAM, and LittleFS flash access from a PSRAM stack trips
  // esp_task_stack_is_sane_cache_disabled (crash loop measured
  // 2026-12-16).  Never touch flash from display_task.
  Serial.printf(
      "[display] MSP2807 ready (Adafruit ILI9341, 320x240), "
      "touch cal %s ry=%.0f..%.0f rx=%.0f..%.0f\n",
      g_touch_cal.from_file ? "file" : "default",
      (double)g_touch_cal.ry_left, (double)g_touch_cal.ry_right,
      (double)g_touch_cal.rx_top, (double)g_touch_cal.rx_bottom);
  // Modern dark UI (2026-12-13): anti-aliased Noto Sans (ui_fonts.h),
  // header bar, status pills, RX/TX cards.  All text is measured
  // before drawing and right-aligned items end 10px from the edge,
  // so nothing is clipped (the old fixed-x clock lost its last
  // digit off-panel).
  const uint16_t bg = TftDisplay::rgb(11, 15, 20);
  const uint16_t card = TftDisplay::rgb(19, 26, 34);
  const uint16_t card_edge = TftDisplay::rgb(38, 52, 70);
  const uint16_t ink = TftDisplay::rgb(235, 240, 245);
  const uint16_t sub = TftDisplay::rgb(140, 160, 180);
  const uint16_t faint = TftDisplay::rgb(110, 130, 150);
  const uint16_t green = TftDisplay::rgb(46, 204, 113);
  const uint16_t amber = TftDisplay::rgb(245, 176, 65);
  const uint16_t red = TftDisplay::rgb(231, 76, 60);
  const uint16_t grey = TftDisplay::rgb(110, 120, 130);
  // Big locals are static, not stack: this task runs once and is
  // never re-entered, and its frame measured 4336 bytes against a
  // 6144-byte stack in the 2026-12-17 settings build, so the
  // first Serial.printf tripped the stack canary every boot
  // (see kDisplayTaskStackBytes in settings_ui.hpp).
  static char prev_title[64] = "", prev_status[256] = "",
              prev_footer[128] = "";
  static char prev_rx[320] = "", prev_tx[320] = "";
  bool first = true;
  // RX/TX card expansion (2026-12-16, YNGMT): tapping the RX
  // card expands RX and leaves only the TX icon strip, and
  // vice versa.  Tapping the expanded card returns to the
  // normal split; tapping the icon strip expands that card.
  // 0 = normal split, 1 = RX expanded, 2 = TX expanded.
  int expand_mode = 0;
  // Settings screen (2026-12-17, YNGMT): SET pill opens it;
  // working copy edited with -/+; SAVE applies + persists via
  // housekeep (never flash from this PSRAM-stack task), CANCEL
  // discards, RESET restores defaults into the working copy.
  bool settings_open = false;
  bool settings_dirty = true;
  int settings_page = 0;
  static jpeq_lite::runtime_config::RuntimeConfig settings_work =
      jpeq_lite::runtime_config::defaults();
  const int kSettingsPerPage = 5;
  const int kSettingsPages =
      (static_cast<int>(jpeq_settings::Item::kCount) +
       kSettingsPerPage - 1) / kSettingsPerPage;
  uint32_t last_touch_ms = millis();
  bool display_on = true;
  g_tft.set_brightness(cfg_snapshot().display_brightness);

  // Touch calibration (2026-12-17, YNGMT: coordinates totally
  // wrong, SET unreachable).  The guessed defaults are not a
  // calibration: with no /touchcal.bin the panel cannot be
  // trusted, so run the same 4-cross calibration verified in
  // Msp2807Test.ino (targets 20..300 / 20..220) before the main
  // UI, apply it immediately, and let housekeep persist it
  // (display task stack is PSRAM: never flash from here).
  if (!g_touch_cal.from_file && g_tft.ready()) {
    static const int kCalX[4] = {20, 300, 300, 20};
    static const int kCalY[4] = {20, 20, 220, 220};
    uint16_t cal_rx[4] = {0, 0, 0, 0}, cal_ry[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
      for (int region = 0; region < 2; ++region) {
        int ry0 = region * 120;
        g_tft.draw_region(0, ry0, kWidth, 120, bg,
            [&](GFXcanvas16& c) {
              if (region == 0)
                TftDisplay::draw_text_aa(c, 70, 116, 310, UiFont16B,
                                         "TOUCH EACH CROSS", ink);
              int cy = kCalY[i] - ry0;
              if (cy >= 0 && cy < 120) {
                c.fillRect(kCalX[i] - 12, cy - 2, 25, 5, red);
                c.fillRect(kCalX[i] - 2, cy - 12, 5, 25, red);
              }
            }, display_abort);
      }
      uint32_t sum_x = 0, sum_y = 0;
      int got = 0;
      while (got < 8) {
        uint16_t rx = 0, ry = 0;
        if (touch_raw(&rx, &ry)) {
          sum_x += rx; sum_y += ry; ++got;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
      }
      cal_rx[i] = static_cast<uint16_t>(sum_x / 8);
      cal_ry[i] = static_cast<uint16_t>(sum_y / 8);
      Serial.printf("[display] cal point %d screen=(%d,%d) "
                    "raw_x=%u raw_y=%u\n", i, kCalX[i], kCalY[i],
                    (unsigned)cal_rx[i], (unsigned)cal_ry[i]);
      uint16_t rx = 0, ry = 0;
      while (touch_raw(&rx, &ry)) vTaskDelay(pdMS_TO_TICKS(20));
      vTaskDelay(pdMS_TO_TICKS(200));
    }
    g_touch_cal.ry_left = (cal_ry[0] + cal_ry[3]) / 2.0f;
    g_touch_cal.ry_right = (cal_ry[1] + cal_ry[2]) / 2.0f;
    g_touch_cal.rx_top = (cal_rx[0] + cal_rx[1]) / 2.0f;
    g_touch_cal.rx_bottom = (cal_rx[3] + cal_rx[2]) / 2.0f;
    g_touch_cal.from_file = true;
    g_touch_cal_save_dirty = true;  // housekeep writes the file
    Serial.printf("[display] touch calibrated ry=%.0f..%.0f "
                  "rx=%.0f..%.0f\n",
                  (double)g_touch_cal.ry_left,
                  (double)g_touch_cal.ry_right,
                  (double)g_touch_cal.rx_top,
                  (double)g_touch_cal.rx_bottom);
    first = true;
  }
  int cand_x = -1, cand_y = -1, cand_n = 0;
  uint16_t cand_raw_x = 0, cand_raw_y = 0;
  bool touch_latched = false;
  for (;;) {
    // Touch poll (50 ms loop): a tap needs two consecutive
    // samples at nearly the same place, then latches until
    // release, so one press toggles exactly once.
    {
      int sx = 0, sy = 0;
      uint16_t raw_x = 0, raw_y = 0;
      if (touch_poll(&sx, &sy, &raw_x, &raw_y)) {
        if (!touch_latched) {
          if (cand_n > 0 && (sx > cand_x ? sx - cand_x : cand_x - sx) <= 48 &&
              (sy > cand_y ? sy - cand_y : cand_y - sy) <= 48) {
            cand_x = (cand_x + sx) / 2;
            cand_y = (cand_y + sy) / 2;
            ++cand_n;
          } else {
            cand_x = sx;
            cand_y = sy;
            cand_n = 1;
          }
          cand_raw_x = raw_x;
          cand_raw_y = raw_y;
          if (cand_n >= 2) {
            touch_latched = true;
            cand_n = 0;
            last_touch_ms = millis();
            if (!display_on) {
              display_on = true;
              g_tft.set_display_on(true);
              g_tft.set_brightness(
                  cfg_snapshot().display_brightness);
              Serial.println("[display] wake on touch");
              first = true;
              settings_dirty = true;
            } else if (settings_open) {
              // Rows y34..194 (5 x 32), buttons y198..238.
              if (cand_y >= 34 && cand_y < 194) {
                int row = (cand_y - 34) / 32;
                int idx = settings_page * kSettingsPerPage + row;
                if (idx < static_cast<int>(jpeq_settings::Item::kCount)) {
                  auto item = static_cast<jpeq_settings::Item>(idx);
                  int dir = cand_x >= 272 ? 1 : cand_x >= 196 ? -1 : 0;
                  if (jpeq_settings::is_toggle(item) && dir == 0)
                    dir = 1;
                  if (dir != 0 &&
                      jpeq_settings::adjust(settings_work, item, dir)) {
                    settings_dirty = true;
                    if (item == jpeq_settings::Item::kBrightness)
                      g_tft.set_brightness(
                          settings_work.display_brightness);
                  }
                }
              } else if (cand_y >= 198) {
                // Two button rows (width-adaptive, labels never
                // crushed): PREV NEXT RESET / CANCEL SAVE.
                int col = cand_x / 107;
                if (cand_y < 218) {
                  if (col == 0 && settings_page > 0) --settings_page;
                  if (col == 1 && settings_page + 1 < kSettingsPages)
                    ++settings_page;
                  if (col == 2)
                    settings_work =
                        jpeq_lite::runtime_config::defaults();
                  settings_dirty = true;
                } else if (col == 0) {
                  g_tft.set_brightness(
                      cfg_snapshot().display_brightness);
                  settings_open = false;  // CANCEL: discard copy
                  first = true;
                } else if (col == 2) {
                  if (g_cfg_mutex)
                    xSemaphoreTake(g_cfg_mutex, portMAX_DELAY);
                  g_cfg = settings_work;
                  if (g_cfg_mutex) xSemaphoreGive(g_cfg_mutex);
                  apply_config();
                  g_tft.set_brightness(
                      settings_work.display_brightness);
                  g_cfg_save_dirty = true;  // housekeep persists
                  settings_open = false;
                  first = true;
                  Serial.println("[display] settings saved");
                }
              }
            } else if (cand_y >= 24 && cand_y < 56 && cand_x >= 256) {
              settings_work = cfg_snapshot();
              settings_page = 0;
              settings_open = true;
              settings_dirty = true;
              Serial.printf(
                  "[display] touch raw_x=%u raw_y=%u "
                  "screen=(%d,%d) mode=settings-open\n",
                  (unsigned)cand_raw_x, (unsigned)cand_raw_y,
                  cand_x, cand_y);
            } else {
            // Card band is y 66..222 in every mode; the split
            // point moves with the mode.
            const int rx_h = expand_mode == 1 ? 128
                             : expand_mode == 2 ? 28 : 68;
            if (cand_y >= 66 && cand_y < 222) {
              const bool in_rx = cand_y < 66 + rx_h;
              if (expand_mode == 0)
                expand_mode = in_rx ? 1 : 2;
              else if (expand_mode == 1)
                expand_mode = in_rx ? 0 : 2;
              else
                expand_mode = in_rx ? 1 : 0;
              Serial.printf(
                  "[display] touch raw_x=%u raw_y=%u "
                  "screen=(%d,%d) mode=%s\n",
                  (unsigned)cand_raw_x, (unsigned)cand_raw_y,
                  cand_x, cand_y,
                  expand_mode == 1 ? "rx-expanded"
                  : expand_mode == 2 ? "tx-expanded" : "normal");
            }
          }
        }
        }
      } else {
        cand_n = 0;
        touch_latched = false;
      }
    }
    static DisplayState snap;  // static: see prev_* note above
    xSemaphoreTake(g_disp_mutex, portMAX_DELAY);
    snap = g_disp;
    if (millis() > g_disp.alert_until_ms) snap.alert = 0;
    g_disp.dirty = false;
    xSemaphoreGive(g_disp_mutex);
    {
      static uint32_t seen_activity_ms = 0;
      if (!display_on && snap.activity_ms != seen_activity_ms) {
        // Wake on RX/TX (touch wake is in the touch handler).
        display_on = true;
        last_touch_ms = millis();
        g_tft.set_display_on(true);
        g_tft.set_brightness(cfg_snapshot().display_brightness);
        first = true;
        settings_dirty = true;
        Serial.println("[display] wake on RX/TX");
      }
      seen_activity_ms = snap.activity_ms;
      if (jpeq_display::display_timed_out(
              cfg_snapshot().display_auto_off_sec, display_on,
              settings_open, millis(), last_touch_ms)) {
        display_on = false;
        g_tft.set_display_on(false);
        Serial.println("[display] auto off (timeout)");
      }
    }
    if (!eew_active_now() && g_tft.ready() && display_on &&
        settings_open) {
      if (settings_dirty) {
        // Only clear dirty when every region blitted: clearing it
        // before drawing left a partial/white screen unredrawn
        // forever if a band aborted (2026-12-17 whiteout).
        bool draw_ok = true;
        g_tft.assert_panel();
        char head[48];
        std::snprintf(head, sizeof(head), "SETTINGS  %d/%d",
                      settings_page + 1, kSettingsPages);
        draw_ok &= g_tft.draw_region(0, 0, kWidth, 34,
                          TftDisplay::rgb(16, 35, 59),
            [&](GFXcanvas16& c) {
              TftDisplay::draw_text_aa(c, 10, 22, kWidth - 10,
                                       UiFont16B, head, ink);
            }, display_abort);
        for (int row = 0; row < kSettingsPerPage; ++row) {
          int idx = settings_page * kSettingsPerPage + row;
          int y = 34 + row * 32;
          draw_ok &= g_tft.draw_region(0, y, kWidth, 32, bg,
              [&](GFXcanvas16& c) {
                if (idx >=
                    static_cast<int>(jpeq_settings::Item::kCount))
                  return;
                auto item = static_cast<jpeq_settings::Item>(idx);
                TftDisplay::draw_text_aa(
                    c, 10, 20, 190, UiFont12,
                    jpeq_settings::label(item), ink);
                std::string val =
                    jpeq_settings::value_text(settings_work, item);
                int vw = TftDisplay::text_width(UiFont11B, val.c_str());
                c.fillRoundRect(196, 4, 34, 24, 6, card);
                c.drawRoundRect(196, 4, 34, 24, 6, card_edge);
                TftDisplay::draw_text_aa(c, 208, 20, 228, UiFont11B,
                                         "-", ink);
                TftDisplay::draw_text_aa(c, 234 + (34 - vw) / 2, 20,
                                         268, UiFont11B, val.c_str(),
                                         amber);
                c.fillRoundRect(272, 4, 34, 24, 6, card);
                c.drawRoundRect(272, 4, 34, 24, 6, card_edge);
                TftDisplay::draw_text_aa(c, 283, 20, 304, UiFont11B,
                                         "+", ink);
              }, display_abort);
        }
        draw_ok &= g_tft.draw_region(0, 194, kWidth, 46, bg,
            [&](GFXcanvas16& c) {
              const char* labels[2][3] = {{"PREV", "NEXT", "RESET"},
                                          {"CANCEL", "", "SAVE"}};
              for (int r = 0; r < 2; ++r)
                for (int col = 0; col < 3; ++col) {
                  if (!labels[r][col][0]) continue;
                  int x = 6 + col * 107;
                  int y = 4 + r * 20;
                  c.fillRoundRect(x, y, 100, 18, 6, card);
                  c.drawRoundRect(x, y, 100, 18, 6, card_edge);
                  int tw = TftDisplay::text_width(UiFont11B,
                                                  labels[r][col]);
                  TftDisplay::draw_text_aa(
                      c, x + (100 - tw) / 2, y + 13, x + 96,
                      UiFont11B, labels[r][col],
                      (r == 1 && col == 2) ? green : ink);
                }
            }, display_abort);
        if (draw_ok) settings_dirty = false;
        Serial.printf("[display] settings draw ok=%d page=%d\n",
                      draw_ok ? 1 : 0, settings_page);
      }
    } else if (!eew_active_now() && g_tft.ready() && display_on) {
      // Header bar: alert colour + name + right-aligned clock.
      char clk[16];
      clock_string(clk, sizeof(clk));
      char title[64];
      std::snprintf(title, sizeof(title), "%d|%s", snap.alert, clk);
      if (first || std::strcmp(title, prev_title) != 0) {
        uint16_t head_bg = snap.alert == 2 ? TftDisplay::rgb(192, 32, 24)
                           : snap.alert == 1 ? TftDisplay::rgb(250, 200, 40)
                                             : TftDisplay::rgb(16, 35, 59);
        uint16_t head_fg = snap.alert == 1 ? TftDisplay::rgb(20, 20, 20)
                                           : TftDisplay::rgb(255, 255, 255);
        if (g_tft.draw_region(0, 0, kWidth, 26, head_bg,
                [&](GFXcanvas16& c) {
                  char name[32];
                  std::snprintf(name, sizeof(name), "JPEQLITE %s",
                                kFwVersionText);
                  TftDisplay::draw_text_aa(c, 10, 19, 200, UiFont16B,
                                           name, head_fg);
                  int w = TftDisplay::text_width(UiFont16B, clk);
                  TftDisplay::draw_text_aa(c, kWidth - 10 - w, 19,
                                           kWidth - 10, UiFont16B, clk,
                                           head_fg);
                }, display_abort))
          std::snprintf(prev_title, sizeof(prev_title), "%s", title);
      }
      // Status pills + channel line.
      const bool wifi_ok = WiFi.status() == WL_CONNECTED;
      const int st_wifi = wifi_ok ? 1 : 2;
      const int st_lora = g_radio.ready() ? 1 : 2;
      const int st_mqtt = !JPEQ_MQTT_HOST[0] ? 0
                          : g_send.mqtt_up ? 1 : 2;
      const int st_disc = JPEQ_DISCORD_WEBHOOK[0] ? 1 : 0;
      char chan[128], ip[24];
      std::snprintf(chan, sizeof(chan), "%s  #%02x  %lu.%03luMHz  %s",
                    g_send.mesh.channel_name.c_str(), g_send.mesh.hash,
                    (unsigned long)(g_send.freq_hz / 1000000),
                    (unsigned long)((g_send.freq_hz % 1000000) / 1000),
                    g_send.gateway_id.c_str());
      std::snprintf(ip, sizeof(ip), "%s",
                    wifi_ok ? WiFi.localIP().toString().c_str() : "-");
      char status[256];
      std::snprintf(status, sizeof(status), "%d%d%d%d|%s|%s", st_wifi,
                    st_lora, st_mqtt, st_disc, chan, ip);
      if (first || std::strcmp(status, prev_status) != 0) {
        struct Pill { const char* label; int state; };
        const Pill pills[4] = {{"WiFi", st_wifi}, {"LoRa", st_lora},
                               {"MQTT", st_mqtt}, {"Discord", st_disc}};
        if (g_tft.draw_region(0, 26, kWidth, 40, bg,
                [&](GFXcanvas16& c) {
                  int x = 8;
                  for (const Pill& p : pills) {
                    int tw = TftDisplay::text_width(UiFont11B, p.label);
                    int pw = tw + 24;
                    c.fillRoundRect(x, 4, pw, 18, 9,
                                    TftDisplay::rgb(24, 34, 46));
                    c.drawRoundRect(x, 4, pw, 18, 9,
                                    TftDisplay::rgb(44, 60, 80));
                    uint16_t dot = p.state == 1 ? green
                                   : p.state == 2 ? red : grey;
                    c.fillCircle(x + 10, 13, 3, dot);
                    TftDisplay::draw_text_aa(c, x + 17, 17, x + pw - 4,
                                             UiFont11B, p.label, ink);
                    x += pw + 6;
                  }
                  c.fillRoundRect(266, 4, 44, 18, 9,
                                  TftDisplay::rgb(24, 34, 46));
                  c.drawRoundRect(266, 4, 44, 18, 9,
                                  TftDisplay::rgb(44, 60, 80));
                  int sw = TftDisplay::text_width(UiFont11B, "SET");
                  TftDisplay::draw_text_aa(c, 266 + (44 - sw) / 2, 17,
                                           306, UiFont11B, "SET",
                                           amber);
                  TftDisplay::draw_text_aa(c, 10, 36, 232, UiFont11,
                                           chan, faint);
                  int iw = TftDisplay::text_width(UiFont11, ip);
                  TftDisplay::draw_text_aa(c, kWidth - 10 - iw, 36,
                                           kWidth - 10, UiFont11, ip,
                                           sub);
                }, display_abort))
          std::snprintf(prev_status, sizeof(prev_status), "%s", status);
      }
      // RX / TX cards.
      auto draw_card = [&](int y, int h, const char* chip,
                           uint16_t accent, const char* label,
                           const char* text, int max_lines) {
        return g_tft.draw_region(0, y, kWidth, h, bg,
            [&](GFXcanvas16& c) {
              c.fillRoundRect(6, 2, kWidth - 12, h - 6, 8, card);
              c.drawRoundRect(6, 2, kWidth - 12, h - 6, 8, card_edge);
              c.fillRoundRect(12, 7, 30, 14, 4, accent);
              int cw = TftDisplay::text_width(UiFont11B, chip);
              TftDisplay::draw_text_aa(c, 12 + (30 - cw) / 2, 18, 42,
                                       UiFont11B, chip,
                                       TftDisplay::rgb(10, 14, 18));
              TftDisplay::draw_text_aa(c, 48, 18, kWidth - 12, UiFont11B,
                                       label, sub);
              TftDisplay::draw_wrapped_aa(c, 12, 35, kWidth - 12,
                                          UiFont12, text, ink, 14,
                                          max_lines);
            }, display_abort);
      };
      // Collapsed card: icon chip only, still tappable.
      auto draw_strip = [&](int y, const char* chip,
                            uint16_t accent) {
        return g_tft.draw_region(0, y, kWidth, 28, bg,
            [&](GFXcanvas16& c) {
              c.fillRoundRect(6, 2, kWidth - 12, 22, 8, card);
              c.drawRoundRect(6, 2, kWidth - 12, 22, 8, card_edge);
              c.fillRoundRect(12, 6, 30, 14, 4, accent);
              int cw = TftDisplay::text_width(UiFont11B, chip);
              TftDisplay::draw_text_aa(c, 12 + (30 - cw) / 2, 17, 42,
                                       UiFont11B, chip,
                                       TftDisplay::rgb(10, 14, 18));
            }, display_abort);
      };
      const int rx_y = 66;
      const int rx_h = expand_mode == 1 ? 128
                       : expand_mode == 2 ? 28 : 68;
      const int tx_y = rx_y + rx_h;
      const int tx_h = 222 - tx_y;
      char rx[320];
      std::snprintf(rx, sizeof(rx), "%d|%s\n%s", expand_mode,
                    snap.rx_label, snap.rx_text);
      if (first || std::strcmp(rx, prev_rx) != 0) {
        bool ok = rx_h == 28
            ? draw_strip(rx_y, "RX", green)
            : draw_card(rx_y, rx_h, "RX", green, snap.rx_label,
                        snap.rx_text, expand_mode == 1 ? 7 : 3);
        if (ok) std::snprintf(prev_rx, sizeof(prev_rx), "%s", rx);
      }
      char tx[320];
      std::snprintf(tx, sizeof(tx), "%d|%s\n%s", expand_mode,
                    snap.tx_label, snap.tx_text);
      if (first || std::strcmp(tx, prev_tx) != 0) {
        bool ok = tx_h == 28
            ? draw_strip(tx_y, "TX", amber)
            : draw_card(tx_y, tx_h, "TX", amber, snap.tx_label,
                        snap.tx_text, expand_mode == 2 ? 7 : 4);
        if (ok) std::snprintf(prev_tx, sizeof(prev_tx), "%s", tx);
      }
      // Footer counters.
      char footer[128];
      std::snprintf(footer, sizeof(footer),
                    "TX ok%lu ng%lu    MQTT %lu/%lu    Discord %lu/%lu    "
                    "Q%lu",
                    (unsigned long)g_send.lora_ok,
                    (unsigned long)g_send.lora_fail,
                    (unsigned long)g_send.mqtt_pub,
                    (unsigned long)g_send.mqtt_drop,
                    (unsigned long)g_send.discord_ok,
                    (unsigned long)g_send.discord_drop,
                    (unsigned long)(g_pipeline ? pipeline_queue_size() +
                                                      g_held_chunks : 0));
      if (first || std::strcmp(footer, prev_footer) != 0) {
        if (g_tft.draw_region(0, 222, kWidth, 18, bg,
                [&](GFXcanvas16& c) {
                  TftDisplay::draw_text_aa(c, 10, 13, kWidth - 10,
                                           UiFont11, footer, faint);
                }, display_abort))
          std::snprintf(prev_footer, sizeof(prev_footer), "%s", footer);
      }
      first = false;
    }
    if (g_shot_requested && !eew_active_now()) {
      g_shot_requested = false;
      g_tft.dump_shot();  // lowest priority, never during EEW
    }
    vTaskDelay(pdMS_TO_TICKS(50));  // touch poll cadence
  }
}
#endif  // JPEQLITE_TFT_DISPLAY

static void log_flush_now();  // defined with the log code below

// ---- OTA (unsigned/local form) / housekeeping -------------------------
// Flow: manifest fetch+validate -> stream firmware image into the
// inactive slot while hashing (esp_ota sequential writes; the boot
// partition is NOT switched yet) -> staged state persisted ->
// apply only when the quiet condition holds (esp_ota_set_boot_
// partition + reboot) -> first boot is PENDING_VERIFY and the
// health gate confirms or rolls back.  A reboot before apply
// keeps running the old image; the staged image stays applicable.
// Download pauses between chunks while EEW handling is active;
// a flash sector erase already in progress cannot be paused, so
// an EEW arriving in that window waits out that one erase (the
// design doc's stated flash-stall bound).
// Unsigned form: manifests are accepted without a signature only
// from the operator-configured OTA_MANIFEST_URL host (entry URLs
// must be on that same authority, or the GitHub hosts for an
// https manifest).  Signing scheme/key holder, distribution host
// and auto-apply remain YNGMT decisions; OTA_AUTO_APPLY defaults
// off and the empty URL disables OTA entirely.
static void ota_set_status(const char* fmt, ...) {
  char buf[192];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (g_ota_mutex &&
      xSemaphoreTake(g_ota_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    std::snprintf(g_ota_status, sizeof(g_ota_status), "%s", buf);
    xSemaphoreGive(g_ota_mutex);
  } else {
    std::snprintf(g_ota_status, sizeof(g_ota_status), "%s", buf);
  }
  Serial.printf("[ota] %s\n", buf);
  persist_logf(LogLvl::kInfo, "[ota] %s", buf);
}

static std::string ota_canonical_version(const jpeqlite::Version& v) {
  return std::to_string(v.major) + "." + std::to_string(v.minor) +
         "." + std::to_string(v.patch);
}

static void ota_state_save() {
  if (!g_fs_ready) return;
  std::string text;
  if (g_ota_mutex &&
      xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
    text = jpeqlite::ota_state_to_json(g_ota_state);
    xSemaphoreGive(g_ota_mutex);
  }
  File f = LittleFS.open("/ota_state.json.tmp", "w");
  if (!f) return;
  f.write(reinterpret_cast<const uint8_t*>(text.data()), text.size());
  f.close();
  LittleFS.remove("/ota_state.json");
  LittleFS.rename("/ota_state.json.tmp", "/ota_state.json");
}

static void ota_state_load() {
  if (!g_fs_ready) return;
  File f = LittleFS.open("/ota_state.json", "r");
  if (!f) return;
  std::string text;
  while (f.available() && text.size() < 1024)
    text += static_cast<char>(f.read());
  f.close();
  g_ota_state = jpeqlite::ota_state_from_json(text);
  Serial.printf("[ota] state staged=%s failed=%s applied=%s\n",
                g_ota_state.staged_version.empty()
                    ? "-"
                    : g_ota_state.staged_version.c_str(),
                g_ota_state.failed_version.empty()
                    ? "-"
                    : g_ota_state.failed_version.c_str(),
                g_ota_state.applied_version.empty()
                    ? "-"
                    : g_ota_state.applied_version.c_str());
}

static uint32_t quiet_blockers_now() {
  jpeqlite::QuietInputs in;
  in.eew_active = eew_active_now();
  in.tx_queue_depth =
      (g_pipeline ? static_cast<uint32_t>(pipeline_queue_size())
                  : 0) +
      g_held_chunks;
  // g_last_tx_ms == 0 means no TX yet this boot: not "recent TX".
  in.ms_since_last_tx =
      g_last_tx_ms == 0 ? UINT64_MAX : millis() - g_last_tx_ms;
  in.uptime_ms = millis();
  in.ms_since_brownout =
      esp_reset_reason() == ESP_RST_BROWNOUT ? millis() : UINT64_MAX;
  in.health_pending = g_health_gate != nullptr;
  if (g_safe_mode) {
    // Repair path: a looping unit may transmit marine/SCH_TX
    // often enough that the normal 300 s since-TX rule would
    // postpone the fix indefinitely.  EEW-active and a
    // non-empty TX queue still block; only the time rules
    // shrink.
    jpeqlite::QuietThresholds th;
    th.min_ms_since_last_tx = 30000;
    th.min_uptime_ms = 30000;
    return jpeqlite::quiet_blockers(in, th);
  }
  return jpeqlite::quiet_blockers(in);
}

static bool quiet_now() { return quiet_blockers_now() == 0; }

// One GET on the OTA task's own session (never the fetch slots).
// Plain http needs no TLS serialisation; https takes the TLS
// mutex + handshake reserve for the transfer, as the fetch paths
// do, and closes the fetch sessions first when it must handshake:
// held fetch contexts starve a handshake (PSA -141, 2026-12-15/16),
// and the polling cycle re-handshakes afterwards.  The session
// is closed after every transfer (0.2.18): an idle OTA TLS
// context otherwise sat next to the two EEW sockets and the
// fetch session indefinitely, making the steady state four
// contexts.  The cost is one extra handshake per OTA GET
// (manifest, then download), at a 6-hour check cadence.
static bool ota_http_get(const char* url,
                         const jpeq_fetch::HttpBodyCallback& on_body,
                         size_t max_body, uint32_t total_ms) {
  jpeq_fetch::HttpUrlParts parts;
  if (!jpeq_fetch::parseHttpUrl(url, parts)) return false;
  jpeq_fetch::HttpGetOptions opt;
  opt.max_body_bytes = max_body;
  opt.total_timeout_ms = total_ms;
  opt.read_timeout_ms = 30000;
  opt.max_redirects = 3;
  opt.allow_http_downgrade = false;
  static jpeq_fetch::HttpSession session;  // OTA task only
  jpeq_fetch::HttpGetResult result;
  if (parts.tls) {
    xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
    const bool handshake = !session.wouldReuse(url, opt.tls);
    if (handshake) {
      close_all_fetch_sessions_locked();
      tls_reserve_release();
    }
    g_ota_tls_active = true;
    result = session.get(url, on_body, opt);
    g_ota_tls_active = false;
    if (handshake) tls_reserve_acquire();
    session.close();  // inside the mutex: no idle 4th context
    xSemaphoreGive(g_tls_mutex);
  } else {
    result = session.get(url, on_body, opt);
    session.close();
  }
  if (!result.ok()) {
    log_tls_oom_job_defers(result.tls_error_code, "ota");
    Serial.printf("[ota] GET %s status=%d error=%d bytes=%lu\n", url,
                  result.status, static_cast<int>(result.error),
                  (unsigned long)result.body_bytes);
  }
  return result.ok();
}

// Dictionary OTA commit lives with the serial dictionary glue
// below (same two-generation commit); declared here for the OTA
// task.  kind: 0 = dcr, 1 = jpeq (dict_upload::Kind order).
namespace dict_glue {
bool ota_commit_dictionary(int kind,
                           const std::vector<uint8_t>& bytes,
                           const std::string& sha256_hex,
                           std::string& reply);
}  // namespace dict_glue

static void ota_check(bool force) {
  auto cfg = cfg_snapshot();
  std::string manifest_url = cfg.ota_manifest_url;
  if (manifest_url.empty()) {
    ota_set_status("disabled (OTA_MANIFEST_URL empty)");
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    ota_set_status("check deferred: WiFi not connected");
    return;
  }
  ++g_ota_checks;
  jpeq_fetch::HttpUrlParts parts;
  if (!jpeq_fetch::parseHttpUrl(manifest_url.c_str(), parts)) {
    ota_set_status("manifest URL unparsable");
    return;
  }
  std::string authority = parts.host;
  const uint16_t default_port = parts.tls ? 443 : 80;
  if (parts.port != default_port)
    authority += ":" + std::to_string(parts.port);
  ota_set_status("checking %s (unsigned/local form)", manifest_url.c_str());
  std::string json;
  bool fetched = ota_http_get(
      manifest_url.c_str(),
      [&json](const uint8_t* data, size_t len) {
        json.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      16384, 30000);
  if (!fetched) {
    ota_set_status("manifest fetch failed");
    return;
  }
  jpeqlite::Manifest manifest;
  std::string error;
  if (!jpeqlite::parse_manifest(json, manifest, error)) {
    ota_set_status("manifest parse failed: %s", error.c_str());
    return;
  }
  if (OTA_SIGN_KEY_HEX[0] != '\0') {
    std::string sign_error;
    if (!jpeqlite::verify_manifest_signature(json, OTA_SIGN_KEY_HEX,
                                             sign_error)) {
      ota_set_status("manifest refused: %s", sign_error.c_str());
      return;
    }
  }
  jpeqlite::ValidateOptions opt;
  opt.current_firmware = {JPEQLITE_FW_MAJOR, JPEQLITE_FW_MINOR,
                          JPEQLITE_FW_PATCH};
  opt.current_dictionary = {0, 1, 0};
  opt.allow_downgrade = false;
  opt.require_signature = OTA_SIGN_KEY_HEX[0] != '\0';
  opt.allow_http = !parts.tls;    // only the configured LAN host
  opt.max_firmware_size = kAppSlotBytes;
  opt.max_dictionary_total = kDictGenerationCap;
  opt.allowed_hosts = {authority};
  if (parts.tls) {
    opt.allowed_hosts.push_back("raw.githubusercontent.com");
    opt.allowed_hosts.push_back("github.com");
  }
  auto problems = jpeqlite::validate_manifest(manifest, opt);
  if (!problems.empty()) {
    for (const auto& p : problems)
      Serial.printf("[ota] manifest rejected: %s\n", p.c_str());
    ota_set_status("manifest rejected: %s", problems[0].c_str());
    return;
  }
  const jpeqlite::ManifestEntry* firmware = nullptr;
  std::vector<const jpeqlite::ManifestEntry*> dictionaries;
  for (const auto& e : manifest.files) {
    if (e.kind == jpeqlite::EntryKind::kDictionary)
      dictionaries.push_back(&e);
    else
      firmware = &e;
  }
  if (!firmware && dictionaries.empty()) {
    ota_set_status("manifest has no entries");
    return;
  }
  // Dictionary OTA (2026-12-17): place/warning/fixed-text
  // dictionaries (dcr_dict.dict + jpeq_dict.dict) download into
  // RAM and commit through the same two-generation flip as the
  // serial route; the running dictionaries stay until reboot.
  // Mixed manifests apply dictionaries first; a dictionary
  // failure stops the whole manifest (firmware not staged).
  for (const auto* e : dictionaries) {
    int kind = -1;
    if (e->path == "dcr_dict.dict" ||
        (e->path.size() > 13 &&
         e->path.compare(e->path.size() - 13, 13,
                         "/dcr_dict.dict") == 0))
      kind = 0;
    else if (e->path == "jpeq_dict.dict" ||
             (e->path.size() > 14 &&
              e->path.compare(e->path.size() - 14, 14,
                              "/jpeq_dict.dict") == 0))
      kind = 1;
    if (kind < 0) {
      ota_set_status("dictionary entry path not recognised: %s",
                     e->path.c_str());
      return;
    }
    if (eew_active_now()) {
      ota_set_status("dictionary download deferred: EEW active");
      return;
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(static_cast<size_t>(e->size));
    bool got = ota_http_get(
        e->url.c_str(),
        [&bytes](const uint8_t* data, size_t len) {
          bytes.insert(bytes.end(), data, data + len);
          return true;
        },
        static_cast<size_t>(e->size), 300000);
    if (!got || bytes.size() != e->size) {
      ++g_ota_download_fail;
      ota_set_status("dictionary download failed: %s",
                     e->path.c_str());
      return;
    }
    std::string reply;
    if (!dict_glue::ota_commit_dictionary(kind, bytes, e->sha256,
                                          reply)) {
      ota_set_status("dictionary commit failed: %s", reply.c_str());
      return;
    }
    Serial.printf("[ota] %s\n", reply.c_str());
    persist_logf(LogLvl::kInfo, "[ota] %s", reply.c_str());
  }
  if (!dictionaries.empty() && !firmware) {
    ota_set_status(
        "dictionary updated; reboot to load (dict reboot)");
    return;
  }
  std::string version = ota_canonical_version(manifest.version);
  {
    jpeqlite::OtaState state;
    if (g_ota_mutex &&
        xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
      state = g_ota_state;
      xSemaphoreGive(g_ota_mutex);
    }
    if (state.staged_version == version) {
      ota_set_status("version %s already staged", version.c_str());
      return;
    }
    if (!force && jpeqlite::ota_version_suppressed(
                      state, version, now_epoch_sec())) {
      ota_set_status(
          "version %s suppressed (rolled back before; "
          "ota check force overrides)",
          version.c_str());
      return;
    }
  }
  const esp_partition_t* target =
      esp_ota_get_next_update_partition(nullptr);
  if (!target) {
    ota_set_status("no inactive OTA partition");
    return;
  }
  // Do not start erasing/writing flash during EEW handling.
  uint32_t waited_ms = 0;
  while (eew_active_now() && waited_ms < 120000) {
    vTaskDelay(pdMS_TO_TICKS(200));
    waited_ms += 200;
  }
  if (eew_active_now()) {
    ota_set_status("download deferred: EEW active");
    return;
  }
  esp_ota_handle_t handle = 0;
  esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES,
                                &handle);
  if (err != ESP_OK) {
    ota_set_status("esp_ota_begin failed err=%d", (int)err);
    return;
  }
  ota_set_status("downloading %s (%llu bytes) to %s", version.c_str(),
                 (unsigned long long)firmware->size, target->label);
  jpeqlite::Sha256 hasher;
  uint64_t written = 0;
  uint64_t next_progress = 262144;
  bool write_failed = false;
  bool downloaded = ota_http_get(
      firmware->url.c_str(),
      [&](const uint8_t* data, size_t len) {
        // Pause between chunks while EEW handling is active.
        uint32_t pause_ms = 0;
        while (eew_active_now() && pause_ms < 120000) {
          vTaskDelay(pdMS_TO_TICKS(100));
          pause_ms += 100;
        }
        if (eew_active_now()) return false;
        hasher.update(data, len);
        if (esp_ota_write(handle, data, len) != ESP_OK) {
          write_failed = true;
          return false;
        }
        written += len;
        if (written >= next_progress) {
          Serial.printf("[ota] download %llu/%llu\n",
                        (unsigned long long)written,
                        (unsigned long long)firmware->size);
          next_progress += 262144;
        }
        return true;
      },
      static_cast<size_t>(firmware->size), 600000);
  if (!downloaded || write_failed || written != firmware->size) {
    esp_ota_abort(handle);
    ++g_ota_download_fail;
    ota_set_status("download failed written=%llu expected=%llu",
                   (unsigned long long)written,
                   (unsigned long long)firmware->size);
    return;
  }
  uint8_t digest[32];
  hasher.finish(digest);
  static const char* kHex = "0123456789abcdef";
  std::string hex;
  for (uint8_t b : digest) {
    hex.push_back(kHex[b >> 4]);
    hex.push_back(kHex[b & 0xF]);
  }
  if (!jpeqlite::hex_equal_ct(hex, firmware->sha256)) {
    esp_ota_abort(handle);
    ++g_ota_download_fail;
    ota_set_status("SHA-256 mismatch; staged image discarded");
    return;
  }
  err = esp_ota_end(handle);  // validates the image itself
  if (err != ESP_OK) {
    ++g_ota_download_fail;
    ota_set_status("esp_ota_end failed err=%d", (int)err);
    return;
  }
  ++g_ota_downloads;
  if (g_ota_mutex &&
      xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
    g_ota_state.staged_version = version;
    xSemaphoreGive(g_ota_mutex);
  }
  ota_state_save();
  ota_set_status("staged %s on %s (SHA-256 ok); apply %s",
                 version.c_str(), target->label,
                 cfg.ota_auto_apply ? "automatic when quiet"
                                    : "manual: ota apply");
}

// Apply the staged image if the quiet condition holds.  Returns
// false (and logs the blockers) when not quiet yet; on success it
// reboots and does not return.
static bool ota_apply_if_quiet() {
  std::string staged;
  if (g_ota_mutex &&
      xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
    staged = g_ota_state.staged_version;
    xSemaphoreGive(g_ota_mutex);
  }
  if (staged.empty()) {
    ota_set_status("apply: nothing staged");
    return false;
  }
  uint32_t blockers = quiet_blockers_now();
  if (blockers != 0) {
    ota_set_status("apply waiting for quiet (blockers=0x%lx)",
                   (unsigned long)blockers);
    return false;
  }
  const esp_partition_t* target =
      esp_ota_get_next_update_partition(nullptr);
  const esp_partition_t* running = esp_ota_get_running_partition();
  if (!target || !running || target == running) {
    ota_set_status("apply: no inactive partition to switch to");
    return false;
  }
  ota_set_status("applying %s: boot %s -> %s, rebooting",
                 staged.c_str(), running->label, target->label);
  log_flush_now();
  vTaskDelay(pdMS_TO_TICKS(300));
  if (esp_ota_set_boot_partition(target) != ESP_OK) {
    ota_set_status("esp_ota_set_boot_partition failed");
    return false;
  }
  esp_restart();
  return true;  // unreachable
}

// OTA check deferral (0.2.20): a non-forced check does not start
// while Discord copies are queued or posting, under heap
// pressure, or during EEW handling -- it is rescheduled minutes
// later instead of competing for the non-emergency TLS slot.
// A forced check (operator request) proceeds as before.
static bool ota_check_deferred() {
  // Safe mode: Discord copies wait in queue by design, so the
  // deferral would postpone the repair check forever.
  if (g_safe_mode) return false;
  jpeqlite_ops::TlsInputs in;
  in.heap_tight = heap_tight_now();
  in.discord_active = g_discord_tls_active;
  in.discord_queue_depth =
      g_discord_queue
          ? static_cast<int>(uxQueueMessagesWaiting(g_discord_queue))
          : 0;
  in.eew_active = eew_active_now();
  return jpeqlite_ops::tls_decision(
             jpeqlite_ops::TlsJob::kOtaCheck, in) ==
         jpeqlite_ops::TlsDecision::kDeferNextCycle;
}

static void ota_task(void*) {
  // Internal stack (created without PSRAM caps): this task writes
  // flash, and a PSRAM-stack task writing flash asserts when the
  // cache is disabled.
  // Safe mode checks early (boot + 20 s, deep + 10 s): the
  // whole point is that OTA can still repair a looping unit.
  uint64_t next_periodic_ms =
      millis() + (g_deep_safe_mode ? 10000
                  : g_safe_mode    ? 20000
                                   : 180000);  // else boot + 3 min
  bool apply_armed = false;
  uint64_t last_blocker_log_ms = 0;
  for (;;) {
    int request = g_ota_request;
    if (request != 0) {
      g_ota_request = 0;
      g_ota_busy = true;
      if (request == 1 || request == 2) {
        note_processing(kProcOta);
        if (request == 1 && ota_check_deferred()) {
          ota_set_status(
              "check deferred: discord queue/heap/EEW");
          persist_log(LogLvl::kInfo,
                      "[ota] check deferred: discord "
                      "queue/heap/EEW");
        } else {
          run_contained("ota-check",
                        [&] { ota_check(request == 2); });
        }
      } else if (request == 3) {
        apply_armed = true;
        ota_set_status("apply armed (quiet condition applies)");
      } else if (request == 4) {
        if (g_ota_mutex &&
            xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
          g_ota_state.staged_version.clear();
          xSemaphoreGive(g_ota_mutex);
        }
        ota_state_save();
        apply_armed = false;
        ota_set_status("staged image cancelled (boot unchanged)");
      }
      g_ota_busy = false;
    }
    auto cfg = cfg_snapshot();
    if (!cfg.ota_manifest_url[0]) {
      apply_armed = false;
    } else {
      if (millis() >= next_periodic_ms) {
        note_processing(kProcOta);
        if (ota_check_deferred()) {
          // Retry in 5 min, not at the 6 h cadence.
          next_periodic_ms = millis() + 300000;
          ota_set_status(
              "check deferred: discord queue/heap/EEW");
          persist_log(LogLvl::kInfo,
                      "[ota] periodic check deferred: discord "
                      "queue/heap/EEW; retry in 5 min");
        } else {
          next_periodic_ms = millis() + 6ull * 3600 * 1000;
          g_ota_busy = true;
          run_contained("ota-check", [&] { ota_check(false); });
          g_ota_busy = false;
        }
      }
      std::string staged;
      if (g_ota_mutex &&
          xSemaphoreTake(g_ota_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        staged = g_ota_state.staged_version;
        xSemaphoreGive(g_ota_mutex);
      }
      if (cfg.ota_auto_apply && !staged.empty()) apply_armed = true;
      if (apply_armed && !staged.empty()) {
        if (quiet_blockers_now() == 0) {
          ota_apply_if_quiet();  // reboots on success
          apply_armed = false;
        } else if (millis() - last_blocker_log_ms > 30000) {
          last_blocker_log_ms = millis();
          ota_apply_if_quiet();  // logs the blockers
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// ---- persistent log + config file work (housekeep only) -------------
// Flash writes run here (internal stack, lowest priority, skipped
// while EEW handling is active), never in producer tasks.
static void log_flush_now() {
  if (!g_fs_ready) return;
  std::vector<std::string> lines;
  uint32_t dropped = 0;
  if (xSemaphoreTake(g_log_mutex, portMAX_DELAY) == pdTRUE) {
    lines = g_log_queue.drain(64);
    dropped = g_log_queue.takeDropped();
    xSemaphoreGive(g_log_mutex);
  }
  if (g_log_write_dropped > 0) {
    dropped += g_log_write_dropped;
    g_log_write_dropped = 0;
  }
  if (dropped > 0) {
    char marker[96];
    std::snprintf(marker, sizeof(marker),
                  "[log] %lu lines dropped (queue/write full)",
                  (unsigned long)dropped);
    lines.insert(lines.begin(),
                 jpeq_lite::log_store::formatLine(
                     now_epoch_sec(), millis(), LogLvl::kWarn,
                     marker));
  }
  if (lines.empty()) return;
  std::size_t cap =
      static_cast<std::size_t>(cfg_snapshot().log_max_file_size);
  std::size_t written =
      jpeq_lite::log_store::appendLines(lines, cap);
  if (written < lines.size()) {
    g_log_write_dropped +=
        static_cast<uint32_t>(lines.size() - written);
    Serial.printf("[log] write failed: %lu/%lu lines\n",
                  (unsigned long)written,
                  (unsigned long)lines.size());
  }
}

static void log_dump_now(int max_lines) {
  log_flush_now();
  std::size_t cap =
      static_cast<std::size_t>(cfg_snapshot().log_max_file_size);
  std::string all = jpeq_lite::log_store::readAll(cap);
  auto tail = jpeq_lite::log_store::tailLinesCategory(
      all, static_cast<std::size_t>(max_lines),
      g_log_dump_category);
  Serial.printf(
      "LOGSTAT cur=%lu prev=%lu cap=%lu queue=%lu fs_used=%lu "
      "fs_total=%lu pending=%lu export=%lu\n",
      (unsigned long)jpeq_lite::log_store::fileSize(
          jpeq_lite::log_store::kLogPath),
      (unsigned long)jpeq_lite::log_store::fileSize(
          jpeq_lite::log_store::kLogPrevPath),
      (unsigned long)cap,
      (unsigned long)g_log_queue.size(),
      (unsigned long)LittleFS.usedBytes(),
      (unsigned long)LittleFS.totalBytes(),
      (unsigned long)jpeq_lite::log_store::fileSize(
          jpeq_lite::log_store::kLogMailPendingPath),
      (unsigned long)jpeq_lite::log_store::fileSize(
          jpeq_lite::log_store::kLogExportPendingPath));
  std::size_t dumped = 0;
  for (const auto& line : tail) {
    Serial.printf("LOG| %s\n", line.c_str());
    // A 2000-line dump runs in housekeep; feed its watchdog so
    // the operator-requested dump cannot reboot the unit.
    if (++dumped % 200 == 0) esp_task_wdt_reset();
  }
  Serial.printf("LOGEND lines=%lu\n", (unsigned long)tail.size());
}

// ==== BEGIN dict serial update (2026-12-14) =========================
// Targeted dictionary replacement without rewriting the LittleFS
// image (which would wipe config/state/log/node DB).  Core logic
// and protocol: src/dict/dict_upload.hpp.  Serial: dict stat /
// dict begin dcr|jpeq <size> <sha256> / dict data <seq> <crc32>
// <base64> / dict end / dict abort / dict rollback /
// dict reboot [force].  Upload bytes stay in RAM (PSRAM); every
// flash touch (stat hashes, commit, rollback, reboot flush) is
// deferred to housekeep like cfg/log work, so it runs on the
// internal stack and never while EEW handling is active.  The new
// dictionary lands in the inactive generation and /dict/active.txt
// flips only after read-back verification; reboot then loads it.
// Nothing outside /dict/ is written by the update itself.
#include <atomic>
#include "src/dict/dict_upload.hpp"

namespace dict_glue {
namespace du = jpeq_lite::dict_upload;

struct LittleFsAdapter : du::Fs {
  bool exists(const std::string& path) override {
    return LittleFS.exists(path.c_str());
  }
  bool file_size(const std::string& path, uint32_t& out) override {
    File f = LittleFS.open(path.c_str(), "r");
    if (!f) return false;
    out = static_cast<uint32_t>(f.size());
    f.close();
    return true;
  }
  bool read(const std::string& path, std::vector<uint8_t>& out) override {
    File f = LittleFS.open(path.c_str(), "r");
    if (!f) return false;
    out.resize(f.size());
    size_t got = 0;
    while (got < out.size()) {
      size_t n = f.read(out.data() + got, out.size() - got);
      if (n == 0) break;
      got += n;
    }
    f.close();
    return got == out.size();
  }
  bool write(const std::string& path, const uint8_t* data,
             size_t size) override {
    File f = LittleFS.open(path.c_str(), "w");
    if (!f) return false;
    size_t written = 0;
    while (written < size) {
      size_t n = f.write(data + written, size - written);
      if (n == 0) break;
      written += n;
    }
    f.flush();
    f.close();
    return written == size;
  }
  bool rename(const std::string& from, const std::string& to) override {
    return LittleFS.rename(from.c_str(), to.c_str());
  }
  bool remove(const std::string& path) override {
    return LittleFS.remove(path.c_str());
  }
  bool mkdir(const std::string& path) override {
    return LittleFS.exists(path.c_str()) ||
           LittleFS.mkdir(path.c_str());
  }
  bool copy(const std::string& from, const std::string& to) override {
    File src = LittleFS.open(from.c_str(), "r");
    if (!src) return false;
    File dst = LittleFS.open(to.c_str(), "w");
    if (!dst) { src.close(); return false; }
    std::vector<uint8_t> buf(4096);  // PSRAM (extmem threshold)
    size_t total = src.size(), done = 0;
    bool ok = true;
    while (done < total) {
      size_t want = std::min(buf.size(), total - done);
      size_t got = src.read(buf.data(), want);
      if (got == 0 || dst.write(buf.data(), got) != got) {
        ok = false;
        break;
      }
      done += got;
    }
    dst.flush();
    dst.close();
    src.close();
    return ok && done == total;
  }
};

static du::Uploader g_uploader;
// Housekeep request slot: 0 none, 1 stat, 2 commit, 3 rollback,
// 4 reboot, 5 reboot force.  While occupied, loop-side dict
// commands are refused so the uploader has a single owner.
static std::atomic<int> g_request{0};

static bool file_sha256(const std::string& path, uint32_t& size_out,
                        std::string& sha_out) {
  File f = LittleFS.open(path.c_str(), "r");
  if (!f) return false;
  size_out = static_cast<uint32_t>(f.size());
  jpeqlite::Sha256 sha;
  std::vector<uint8_t> buf(4096);
  size_t done = 0;
  while (done < size_out) {
    size_t got = f.read(buf.data(), std::min(buf.size(),
                                             size_t(size_out - done)));
    if (got == 0) break;
    sha.update(buf.data(), got);
    done += got;
  }
  f.close();
  if (done != size_out) return false;
  uint8_t digest[32];
  sha.finish(digest);
  static const char* kHex = "0123456789abcdef";
  sha_out.clear();
  for (uint8_t b : digest) {
    sha_out += kHex[b >> 4];
    sha_out += kHex[b & 15];
  }
  return true;
}

static void print_stat() {
  LittleFsAdapter fs;
  char gen = du::active_gen(fs);
  uint32_t dcr_size = 0, jpeq_size = 0;
  std::string dcr_sha, jpeq_sha;
  bool have_dcr = file_sha256(du::gen_path(gen, du::Kind::kDcr),
                              dcr_size, dcr_sha);
  bool have_jpeq = file_sha256(du::gen_path(gen, du::Kind::kJpeq),
                               jpeq_size, jpeq_sha);
  const char* upload_state =
      g_uploader.state() == du::Uploader::State::kReceiving
          ? "receiving"
          : g_uploader.state() == du::Uploader::State::kReady
                ? "ready"
                : "idle";
  Serial.printf(
      "DICTSTAT active=%c dcr_size=%lu dcr_sha256=%s "
      "jpeq_size=%lu jpeq_sha256=%s fs_used=%lu fs_total=%lu "
      "upload=%s received=%lu/%lu\n",
      gen, (unsigned long)(have_dcr ? dcr_size : 0),
      have_dcr ? dcr_sha.c_str() : "-",
      (unsigned long)(have_jpeq ? jpeq_size : 0),
      have_jpeq ? jpeq_sha.c_str() : "-",
      (unsigned long)LittleFS.usedBytes(),
      (unsigned long)LittleFS.totalBytes(), upload_state,
      (unsigned long)g_uploader.received(),
      (unsigned long)g_uploader.declared_size());
  // Survival evidence for the files an image rewrite would wipe.
  // Logs are size-only: they grow by appending during normal work.
  struct Watched { const char* path; bool hash; };
  static const Watched kWatched[] = {
      {"/config.json", true},
      {"/state/state_store.txt", true},
      {"/state/dm_history.txt", true},
      {"/state/nodes.txt", true},
      {"/ota_state.json", true},
      {"/log/jpeqlite.log", false},
      {"/log/jpeqlite.1.log", false},
  };
  for (const Watched& w : kWatched) {
    uint32_t size = 0;
    std::string sha;
    if (w.hash && file_sha256(w.path, size, sha)) {
      Serial.printf("DICTFILE path=%s size=%lu sha256=%s\n", w.path,
                    (unsigned long)size, sha.c_str());
    } else if (!w.hash && fs.file_size(w.path, size)) {
      Serial.printf("DICTFILE path=%s size=%lu sha256=-\n", w.path,
                    (unsigned long)size);
    } else {
      Serial.printf("DICTFILE path=%s absent=1\n", w.path);
    }
  }
  Serial.println("DICTSTATEND");
}

// Dictionary OTA commit (OTA task, internal stack).  Refused
// while a serial dictionary operation owns the uploader, so the
// two routes can never race a generation flip.
bool ota_commit_dictionary(int kind,
                           const std::vector<uint8_t>& bytes,
                           const std::string& sha256_hex,
                           std::string& reply) {
  if (g_request.load() != 0 ||
      g_uploader.state() != du::Uploader::State::kIdle) {
    reply = "DICTERR ota_busy serial dictionary operation active";
    return false;
  }
  if (!mount_littlefs()) {
    reply = "DICTERR ota_fs LittleFS unavailable";
    return false;
  }
  du::Uploader up;
  if (!up.load_bytes(kind == 0 ? du::Kind::kDcr : du::Kind::kJpeq,
                     bytes, sha256_hex, millis(), reply))
    return false;
  LittleFsAdapter fs;
  return up.commit(fs, reply);
}

static void housekeep() {
  int request = g_request.load();
  if (request == 0) {
    if (g_uploader.tick(millis()))
      Serial.println("DICTERR timeout upload abandoned, active "
                     "dictionary untouched");
    return;
  }
  if (!mount_littlefs()) {
    Serial.println("DICTERR fs LittleFS unavailable");
    g_request.store(0);
    return;
  }
  if (request == 1) {
    print_stat();
  } else if (request == 2) {
    LittleFsAdapter fs;
    std::string reply;
    bool ok = g_uploader.commit(fs, reply);
    Serial.println(reply.c_str());
    persist_logf(ok ? LogLvl::kInfo : LogLvl::kError, "[dict] %s",
                 reply.c_str());
  } else if (request == 3) {
    LittleFsAdapter fs;
    std::string reply;
    bool ok = du::rollback(fs, reply);
    Serial.println(reply.c_str());
    persist_logf(ok ? LogLvl::kInfo : LogLvl::kError, "[dict] %s",
                 reply.c_str());
  } else if (request == 4 || request == 5) {
    size_t queue = g_pipeline ? pipeline_queue_size() : 0;
    if (queue > 0 && request == 4) {
      Serial.printf("DICTERR reboot_busy queue=%lu (dict reboot "
                    "force overrides)\n", (unsigned long)queue);
      g_request.store(0);
      return;
    }
    // Flush everything a reboot would otherwise lose, then restart
    // so load_dictionary() picks up the flipped generation.
    persist_logf(LogLvl::kInfo, "[dict] reboot by serial command");
    if (g_cfg_save_dirty) {
      g_cfg_save_dirty = false;
      jpeq_lite::runtime_config::saveToLittleFs(cfg_snapshot());
    }
    dm_save_state();
    persist_save_now();
    log_flush_now();
    Serial.println("DICTREBOOT");
    Serial.flush();
    delay(200);
    ESP.restart();  // no return
  }
  g_request.store(0);
}

static bool queue_request(int request, const char* what) {
  if (g_request.load() != 0) {
    Serial.println("DICTERR busy housekeep request pending");
    return false;
  }
  g_request.store(request);
  Serial.printf("DICTQUEUED what=%s\n", what);
  return true;
}

// Returns true when the line was a dict command.
static bool serial_command(const char* line) {
  if (std::strcmp(line, "dict") != 0 &&
      std::strncmp(line, "dict ", 5) != 0)
    return false;
  if (g_request.load() == 0 && g_uploader.tick(millis()))
    Serial.println("DICTERR timeout upload abandoned, active "
                   "dictionary untouched");
  std::vector<std::string> tok;
  std::string cur;
  for (const char* p = line;; ++p) {
    if (*p == ' ' || *p == '\0') {
      if (!cur.empty()) tok.push_back(cur);
      cur.clear();
      if (*p == '\0') break;
    } else {
      cur += *p;
    }
  }
  std::string sub = tok.size() > 1 ? tok[1] : "stat";
  std::string reply;
  if (sub == "help") {
    Serial.println("DICTHELP dict stat | dict begin dcr|jpeq <size> "
                   "<sha256> | dict data <seq> <crc32> <base64> | "
                   "dict end | dict abort | dict rollback | "
                   "dict reboot [force]");
  } else if (sub == "stat" && tok.size() == 2) {
    queue_request(1, "stat");
  } else if (sub == "begin" && tok.size() == 5) {
    if (g_request.load() != 0) {
      Serial.println("DICTERR busy housekeep request pending");
    } else {
      du::Kind kind;
      char* endp = nullptr;
      unsigned long size = std::strtoul(tok[3].c_str(), &endp, 10);
      if (!du::parse_kind(tok[2], kind) || endp == tok[3].c_str() ||
          *endp != '\0' || size > 0xFFFFFFFFul) {
        Serial.println("DICTERR begin_args usage: dict begin "
                       "dcr|jpeq <size> <sha256>");
      } else {
        // Data lines exceed the 256-byte default USB CDC RX queue;
        // enlarge it once, while the host waits for DICTREADY and
        // nothing is in flight.  (Host chunks also fit 256 bytes
        // on their own, so this is margin, not a requirement.)
        static bool rx_enlarged = false;
        if (!rx_enlarged) {
          rx_enlarged = Serial.setRxBufferSize(1024) == 1024;
        }
        g_uploader.begin(kind, static_cast<uint32_t>(size), tok[4],
                         millis(), reply);
        Serial.println(reply.c_str());
      }
    }
  } else if (sub == "data" && tok.size() == 5) {
    if (g_request.load() != 0) {
      Serial.println("DICTERR busy housekeep request pending");
    } else {
      char* endp = nullptr;
      unsigned long seq = std::strtoul(tok[2].c_str(), &endp, 10);
      if (endp == tok[2].c_str() || *endp != '\0') {
        Serial.println("DICTERR data_args usage: dict data <seq> "
                       "<crc32> <base64>");
      } else {
        g_uploader.data(static_cast<uint32_t>(seq), tok[3], tok[4],
                        millis(), reply);
        Serial.println(reply.c_str());
      }
    }
  } else if (sub == "end" && tok.size() == 2) {
    if (g_uploader.ready()) {
      queue_request(2, "commit");
    } else if (g_uploader.state() ==
               du::Uploader::State::kReceiving) {
      Serial.printf("DICTERR end_incomplete received=%lu/%lu\n",
                    (unsigned long)g_uploader.received(),
                    (unsigned long)g_uploader.declared_size());
    } else {
      Serial.println("DICTERR end_state no upload in progress");
    }
  } else if (sub == "abort" && tok.size() == 2) {
    if (g_request.load() != 0) {
      Serial.println("DICTERR busy housekeep request pending");
    } else {
      g_uploader.abort();
      Serial.println("DICTABORTED");
    }
  } else if (sub == "rollback" && tok.size() == 2) {
    if (g_uploader.state() != du::Uploader::State::kIdle) {
      Serial.println("DICTERR rollback_state upload in progress");
    } else {
      queue_request(3, "rollback");
    }
  } else if (sub == "reboot" &&
             (tok.size() == 2 ||
              (tok.size() == 3 && tok[2] == "force"))) {
    queue_request(tok.size() == 3 ? 5 : 4, "reboot");
  } else {
    Serial.println("DICTERR usage dict stat|begin|data|end|abort|"
                   "rollback|reboot|help");
  }
  return true;
}
}  // namespace dict_glue
// ==== END dict serial update ========================================

__attribute__((noinline))
static void log_export_housekeep() {
  // Log export: discarded generation -> HTTP POST to the old
  // JPEQ PC (primary), mail attachment (unconfigured HTTP, or
  // long-outage fallback).  Housekeep snapshots the parked
  // generation and builds the RAM payload (internal stack reads
  // flash); mail_task sends; the snapshot is trimmed only by
  // the bytes a successful send covered, so an unreachable PC
  // loses nothing and lines parked during a send survive it.
  if (g_fs_ready && g_log_export_sent) {
    g_log_export_sent = false;
    std::size_t bytes = g_log_export_sent_bytes;
    g_log_export_sent_bytes = 0;
    bool ok =
        jpeq_lite::log_store::trimExportPending(bytes);
    persist_logf(ok ? LogLvl::kInfo : LogLvl::kWarn,
                 "[log] exported chunk %s bytes=%lu",
                 ok ? "trimmed"
                    : "TRIM FAILED (chunk will re-export)",
                 (unsigned long)bytes);
  }
  // Timely export: park both generations every interval so
  // the PC record lags by at most one interval, instead of
  // waiting for a 64 KiB rotation (2026-12-22; a quiet period
  // was indistinguishable from a stopped transfer).  Skipped
  // while an export is pending/queued or WiFi is down.
  {
    static uint64_t last_park_ms = 0;
    static bool park_armed = false;
    namespace ls = jpeq_lite::log_store;
    if (!park_armed) {
      // First housekeep after boot: park promptly so a
      // pre-reboot current generation reaches the PC too.
      park_armed = true;
      last_park_ms = millis() - ls::kLogExportIntervalMs;
    }
    if (g_fs_ready && WiFi.status() == WL_CONNECTED &&
        ls::shouldParkForExport(
            millis() - last_park_ms, ls::fileSize(ls::kLogPath),
            ls::fileSize(ls::kLogPrevPath),
            ls::fileSize(ls::kLogMailPendingPath) +
                ls::fileSize(ls::kLogExportPendingPath),
            g_log_export_queued)) {
      last_park_ms = millis();
      std::size_t parked = ls::parkGenerationsForExport();
      persist_logf(LogLvl::kInfo,
                   "[log] periodic park bytes=%lu",
                   (unsigned long)parked);
    }
  }
  if (g_fs_ready && !g_log_export_queued && g_mail_queue &&
      WiFi.status() == WL_CONNECTED &&
      millis() >= g_log_export_retry_ms) {
    namespace ls = jpeq_lite::log_store;
    namespace lh = jpeq_lite::log_http;
    if (!ls::beginExportSnapshot()) {
      // Nothing pending: the export backlog has drained.
      g_log_http_fail_since_ms = 0;
      g_log_http_fail_count = 0;
    } else {
      std::size_t snap = ls::fileSize(ls::kLogExportPendingPath);
      std::size_t parked = ls::fileSize(ls::kLogMailPendingPath);
      if (snap == 0) {
        LittleFS.remove(ls::kLogExportPendingPath);
      } else {
        bool http_ok = lh::configured(log_http_config());
        bool mail_ok =
            jpeq_smtp::configured(alert_mail_config());
        if (JPEQLITE_LOG_HTTP_HOST[0] != '\0' && !http_ok)
          persist_log(LogLvl::kWarn,
                      "[log] http export config invalid; "
                      "check JPEQLITE_LOG_HTTP_*");
        uint64_t fail_age =
            g_log_http_fail_since_ms != 0
                ? millis() - g_log_http_fail_since_ms
                : 0;
        lh::Transport transport = lh::chooseTransport(
            http_ok, mail_ok, fail_age, snap + parked);
        if (transport == lh::Transport::kHttp) {
          std::string text =
              ls::readExportPending(lh::kHttpChunkMaxBytes);
          std::size_t n =
              lh::chunkBytes(text, lh::kHttpChunkMaxBytes);
          text.resize(n);
          if (n == 0) {
            persist_log(LogLvl::kWarn,
                        "[log] export snapshot unreadable; "
                        "retry in 60 s");
            g_log_export_retry_ms = millis() + 60000;
          } else {
            MailJob job;
            job.kind = 2;
            job.log_body = new std::string(std::move(text));
            job.exported_bytes = n;
            job.log_epoch = now_epoch_sec();
            job.log_uptime_ms = millis();
            job.subject[0] = '\0';
            job.body[0] = '\0';
            job.hist[0] = '\0';
            if (xQueueSend(g_mail_queue, &job, 0) == pdTRUE) {
              g_log_export_queued = true;
              persist_logf(LogLvl::kInfo,
                           "[log] http export queued bytes=%lu "
                           "pending=%lu",
                           (unsigned long)n,
                           (unsigned long)(snap + parked));
            } else {
              delete job.log_body;
              g_log_export_retry_ms = millis() + 60000;
            }
          }
        } else if (transport == lh::Transport::kMail) {
          if (http_ok)
            persist_logf(LogLvl::kWarn,
                         "[log] http export failing %llus "
                         "pending=%lu; mail fallback",
                         (unsigned long long)(fail_age / 1000),
                         (unsigned long)(snap + parked));
          std::string text =
              ls::readExportPending(lh::kMailChunkMaxBytes);
          std::size_t n =
              lh::chunkBytes(text, lh::kMailChunkMaxBytes);
          text.resize(n);
          auto* attachments = new std::vector<std::string>(
              ls::categorizedLogAttachments(
                  text, ls::kLogMailMaxAttachment));
          if (attachments->empty()) {
            // Blank bytes only: nothing to mail, drop exactly
            // the chunk read so the backlog can move on.
            delete attachments;
            if (n > 0) ls::trimExportPending(n);
          } else {
            MailJob job;
            job.kind = 1;
            job.log_attachments = attachments;
            job.exported_bytes = n;
            job.log_epoch = now_epoch_sec();
            job.log_uptime_ms = millis();
            job.subject[0] = '\0';
            job.body[0] = '\0';
            job.hist[0] = '\0';
            if (xQueueSend(g_mail_queue, &job, 0) == pdTRUE) {
              g_log_export_queued = true;
              persist_logf(LogLvl::kInfo,
                           "[log] rotation mail queued "
                           "attachments=%u bytes=%lu",
                           (unsigned)attachments->size(),
                           (unsigned long)n);
            } else {
              delete attachments;
              g_log_export_retry_ms = millis() + 60000;
            }
          }
        }
        // kNone: neither route configured; the snapshot stays
        // pending on flash, exactly as before this change.
      }
    }
  }
}

static void housekeep_file_work() {
  dict_glue::housekeep();
  // Sent-state snapshot: housekeep (internal stack) only, at
  // most every 5 s and only when the pipeline state changed.
  {
    static uint32_t saved_version = 0;
    static uint64_t last_save_ms = 0;
    if (!g_safe_mode && g_fs_ready && g_pipeline &&
        g_pipeline_mutex &&
        g_pipeline->state_version() != saved_version &&
        millis() - last_save_ms >= 5000) {
      std::string text;
      uint32_t ver = 0;
      if (xSemaphoreTake(g_pipeline_mutex, pdMS_TO_TICKS(200)) ==
          pdTRUE) {
        text = g_pipeline->serialize_state();
        ver = g_pipeline->state_version();
        xSemaphoreGive(g_pipeline_mutex);
      }
      if (!text.empty()) {
        File sf = LittleFS.open("/sent_state.tmp", "w");
        bool ok = sf && sf.write(
            reinterpret_cast<const uint8_t*>(text.data()),
            text.size()) == text.size();
        if (sf) sf.close();
        if (ok) {
          LittleFS.remove("/sent_state.txt");
          ok = LittleFS.rename("/sent_state.tmp",
                               "/sent_state.txt");
        }
        if (ok) { saved_version = ver; last_save_ms = millis(); }
        else Serial.println("[state] save FAILED");
      }
    }
  }
  if (g_cfg_load_requested) {
    g_cfg_load_requested = false;
    load_runtime_config();
    apply_config();
  }
  if (g_cfg_save_dirty) {
    g_cfg_save_dirty = false;
    bool ok = g_fs_ready &&
              jpeq_lite::runtime_config::saveToLittleFs(
                  cfg_snapshot());
    Serial.printf("[cfg] save %s\n", ok ? "ok" : "FAILED");
    persist_logf(ok ? LogLvl::kInfo : LogLvl::kError,
                 "[cfg] saved /config.json %s", ok ? "ok" : "FAILED");
  }
#if JPEQLITE_TFT_DISPLAY
  if (g_touch_cal_save_dirty) {
    g_touch_cal_save_dirty = false;
    bool ok = false;
    if (g_fs_ready) {
      File f = LittleFS.open("/touchcal.bin", "w");
      if (f) {
        float v[4] = {g_touch_cal.ry_left, g_touch_cal.ry_right,
                      g_touch_cal.rx_top, g_touch_cal.rx_bottom};
        ok = f.write(reinterpret_cast<const uint8_t*>(v),
                     sizeof(v)) == sizeof(v);
        f.close();
      }
    }
    Serial.printf("[display] touch cal save %s\n",
                  ok ? "ok" : "FAILED");
  }
#endif
  if (g_log_clear_requested) {
    g_log_clear_requested = false;
    if (xSemaphoreTake(g_log_mutex, portMAX_DELAY) == pdTRUE) {
      g_log_queue.drain(g_log_queue.size());
      g_log_queue.takeDropped();
      xSemaphoreGive(g_log_mutex);
    }
    bool removed = g_fs_ready && jpeq_lite::log_store::clearLogs();
    Serial.printf("[log] cleared (removed=%d)\n", removed ? 1 : 0);
    persist_log(LogLvl::kInfo, "[log] cleared by serial command");
  }
  if (!g_deep_safe_mode) {
    log_flush_now();
    log_export_housekeep();
  }
  if (g_log_dump_lines > 0) {
    int n = g_log_dump_lines;
    g_log_dump_lines = 0;
    log_dump_now(n);
  }
  if (g_log_stat_requested) {
    g_log_stat_requested = false;
    log_dump_now(0);
  }
}

static void housekeep_task(void*) {
  // Watchdog: this task subscribes itself and feeds only while the
  // worker tasks' alive counters keep moving.  (The skeleton fed
  // from here for a subscription taken in setup() and only on
  // progress events, which would have panicked an idle device;
  // fixed with the send-path work.)
  esp_task_wdt_add(nullptr);
  // Per-task liveness (2026-12-22 audit): the watchdog is fed
  // only while EVERY worker task advances within its grace
  // period.  The old OR rule let one wedged task hide behind
  // the others forever.  Grace is 180 s: Discord/MQTT/TX can
  // legitimately block on TLS connects, response waits and
  // pacing for tens of seconds; this catches a permanently
  // wedged task, it does not police latency.
  jpeqlite_alive::AliveWatch alive;
  const int slot_tx = alive.add("tx", 180000, millis());
  const int slot_mqtt = alive.add("mqtt", 180000, millis());
  const int slot_discord = alive.add("discord", 180000, millis());
  const int slot_sat = alive.add("sat", 180000, millis());
  uint32_t last_stale_log_ms = 0;
  uint32_t last_heap_log_ms = 0;
  bool reset_reason_logged = false;
  for (;;) {
    if (g_health_gate) {
      // Pending-verify image only (gate is created only then):
      // confirm when boot/dictionary/radio/WiFi/time/heap have
      // all been observed, roll back at the deadline.
#if !JPEQLITE_OTA_TEST_BAD_HEALTH
      if (WiFi.status() == WL_CONNECTED)
        g_health_gate->observe(jpeqlite::kHealthWifiOk);
      if (now_epoch_sec() > 1577836800)
        g_health_gate->observe(jpeqlite::kHealthTimeOk);
      if (g_radio.ready())
        g_health_gate->observe(jpeqlite::kHealthRadioOk);
      if (ESP.getFreeHeap() > 16384)
        g_health_gate->observe(jpeqlite::kHealthHeapOk);
#endif
      auto decision = g_health_gate->tick(millis());
      if (decision == jpeqlite::HealthDecision::kConfirm) {
        esp_ota_mark_app_valid_cancel_rollback();
        g_ota_pending_verify = false;
        if (g_ota_mutex &&
            xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
          g_ota_state.applied_version = kFwVersionText;
          if (g_ota_state.staged_version == kFwVersionText)
            g_ota_state.staged_version.clear();
          xSemaphoreGive(g_ota_mutex);
        }
        ota_state_save();
        log_line(jpeqlite::LogLevel::kInfo, 30, "OTA image confirmed");
        ota_set_status("health gate confirmed %s on %s",
                       kFwVersionText, g_ota_running_slot);
        delete g_health_gate;
        g_health_gate = nullptr;
      } else if (decision == jpeqlite::HealthDecision::kRollback) {
        if (g_ota_mutex &&
            xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
          g_ota_state.failed_version = kFwVersionText;
          g_ota_state.failed_epoch = now_epoch_sec();
          g_ota_state.staged_version.clear();
          xSemaphoreGive(g_ota_mutex);
        }
        ota_state_save();
        log_line(jpeqlite::LogLevel::kError, 31,
                 "health gate failed, rolling back");
        ota_set_status("health gate FAILED for %s; rolling back",
                       kFwVersionText);
        log_flush_now();
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_ota_mark_app_invalid_rollback_and_reboot();  // no return
      }
    }

    note_processing(kProcHousekeep);
    if (!g_boot_streak_cleared && millis() >= 180000) {
      // 180 s of continuous uptime: this boot is not young, so
      // the next restart starts a fresh streak.
      g_boot_streak_cleared = true;
      g_rtc_boot_streak = 0;
      if (g_safe_mode)
        persist_log(LogLvl::kWarn,
                    "[boot] safe mode survived 180 s; streak "
                    "cleared, next restart is normal operation");
    }
    if (!eew_active_now() && !g_safe_mode && g_dm_save_dirty) {
      g_dm_save_dirty = false;
      run_contained("housekeep-dm-save",
                    [] { dm_save_state(); });
    }
    if (!eew_active_now() && g_persist_dirty) {
      g_persist_dirty = false;
      // On allocation failure the dirty flag is re-armed so the
      // state write retries next second instead of being lost.
      if (!run_contained("housekeep-persist-save",
                         [] { persist_save_now(); }))
        g_persist_dirty = true;
    }
    if (!eew_active_now() && !g_safe_mode && g_hist_queue &&
        g_fs_ready) {
      HistLine hl;
      bool any = false;
      File f;
      while (xQueueReceive(g_hist_queue, &hl, 0) == pdTRUE) {
        if (!any) { f = LittleFS.open("/unknown_words.log", "a"); any = true; }
        if (f) f.println(hl.text);
      }
      if (f) f.close();
    }
    if (!eew_active_now())
      run_contained("housekeep-file-work",
                    [] { housekeep_file_work(); });
    if (!eew_active_now()) {
      note_processing(kProcSchedule);
      run_contained("schedule", [] { schedule_cycle(); });
    }
    if (!reset_reason_logged) {
      reset_reason_logged = true;
      persist_logf(LogLvl::kInfo, "[boot] reset_reason=%d %s fw=%s",
                   static_cast<int>(esp_reset_reason()),
                   reset_reason_name(esp_reset_reason()),
                   kFwVersionText);
    }
    // Heap/fetch/satellite state every 10 minutes: the record
    // that was missing through the 41-hour fetch outage.
    if (millis() - last_heap_log_ms >= 600000) {
      last_heap_log_ms = millis();
      uint32_t worst_host_failures = 0;
      uint32_t backoff_suppressed = 0;
      for (const auto& h : g_fetch_hosts) {
        if (h.host[0] &&
            h.backoff.failures() > worst_host_failures)
          worst_host_failures = h.backoff.failures();
        backoff_suppressed += h.suppressed;
      }
      persist_logf(
          LogLvl::kInfo,
          "[health] heap=%lu max=%lu reserve=%u fetch_ok=%lu "
          "fetch_ng=%lu fetch_consec=%lu host_fail=%lu "
          "backoff_suppressed=%lu sat_state=%s sat_frame_age=%lus "
          "sat43=%lu sat44=%lu sat63=%lu sat_null44=%lu "
          "sat_dup=%lu sat_buffered=%lu sat_drop=%lu "
          "mqtt_pub=%lu mqtt_drop=%lu mqtt_up=%d "
          "discord_ok=%lu discord_fail=%lu discord_drop=%lu",
          (unsigned long)ESP.getFreeHeap(),
          (unsigned long)ESP.getMaxAllocHeap(),
          (unsigned)g_tls_reserve_size,
          (unsigned long)g_net_fetch_ok,
          (unsigned long)g_net_fetch_ng,
          (unsigned long)g_fetch_consecutive_failures,
          (unsigned long)worst_host_failures,
          (unsigned long)backoff_suppressed,
          jpeqlite_sat::receiver_state_name(receiver_state_now()),
          (unsigned long)(g_sat_watch.have_frame()
                              ? g_sat_watch.frame_age_ms(millis()) /
                                    1000
                              : 999999),
          (unsigned long)jpeqlite_sat::load_relaxed(
              g_sat_stats.rx_mt43),
          (unsigned long)jpeqlite_sat::load_relaxed(
              g_sat_stats.rx_mt44),
          (unsigned long)jpeqlite_sat::load_relaxed(
              g_sat_stats.rx_mt63_null),
          (unsigned long)jpeqlite_sat::load_relaxed(
              g_sat_stats.null_mt44),
          (unsigned long)jpeqlite_sat::load_relaxed(
              g_sat_stats.offer_duplicate),
          (unsigned long)jpeqlite_sat::load_relaxed(
              g_sat_stats.offer_buffered),
          (unsigned long)(jpeqlite_sat::load_relaxed(
                              g_sat_stats.drop_normal_full) +
                          jpeqlite_sat::load_relaxed(
                              g_sat_stats.offer_nothing)),
          (unsigned long)g_send.mqtt_pub,
          (unsigned long)g_send.mqtt_drop,
          g_send.mqtt_up ? 1 : 0,
          (unsigned long)g_send.discord_ok,
          (unsigned long)g_send.discord_fail,
          (unsigned long)g_send.discord_drop);
      // Panic material (0.2.20), second line so each stays
      // inside the 240-byte persist buffer: heap minimum, task
      // stack high-water marks (raw FreeRTOS units), TLS context
      // count, last processing kind, copy-health state, and the
      // contained-allocation count.  Fixed-format, no allocation
      // beyond the log queue's bounded line.
      auto hwm = [](TaskHandle_t h) -> unsigned long {
        return h ? (unsigned long)uxTaskGetStackHighWaterMark(h)
                 : 0ul;
      };
      int tls_count = (g_ws_p2p_up ? 1 : 0) +
                      (g_ws_wolfx_up ? 1 : 0) +
                      fetch_sessions_open() +
                      (g_discord_tls_active ? 1 : 0) +
                      (g_mail_tls_active ? 1 : 0) +
                      (g_ota_tls_active ? 1 : 0) +
                      ((g_send.mqtt_up && JPEQ_MQTT_TLS) ? 1 : 0);
      auto dh = copy_health_snapshot(g_discord_health);
      auto mh = copy_health_snapshot(g_mqtt_health);
      persist_logf(
          LogLvl::kInfo,
          "[health2] heap_min=%lu psram_free=%lu tls=%d "
          "safe=%d streak=%lu mirror_to=%lu "
          "proc=%s proc_age=%lus alloc_contained=%lu "
          "stack housekeep=%lu router=%lu net=%lu ws=%lu "
          "ws_wolfx=%lu eew=%lu sat=%lu tx=%lu",
          (unsigned long)ESP.getMinFreeHeap(),
          (unsigned long)ESP.getFreePsram(), tls_count,
          g_deep_safe_mode ? 2 : g_safe_mode ? 1 : 0,
          (unsigned long)g_boot_streak,
          (unsigned long)g_mirror_lock_timeouts,
          processing_name(g_last_processing),
          (unsigned long)((millis() - g_last_processing_ms) /
                          1000),
          (unsigned long)g_alloc_contained,
          hwm(g_housekeep_task_handle), hwm(g_router_task_handle),
          hwm(g_net_task_handle), hwm(g_ws_task_handle),
          hwm(g_ws_wolfx_task_handle), hwm(g_eew_task_handle),
          hwm(g_sat_task_handle), hwm(g_tx_task_handle));
      persist_logf(
          LogLvl::kInfo,
          "[health2] stack mqtt=%lu discord=%lu mail=%lu "
          "ota=%lu dm=%lu display=%lu "
          "dc_h ok=%lu fail=%lu drop=%lu consec=%d emerg=%d "
          "pend=%d ok_age=%lus mq_h ok=%lu fail=%lu "
          "drop=%lu consec=%d emerg=%d pend=%d ok_age=%lus",
          hwm(g_mqtt_task_handle), hwm(g_discord_task_handle),
          hwm(g_mail_task_handle), hwm(g_ota_task_handle),
          hwm(g_dm_task_handle), hwm(g_display_task_handle),
          (unsigned long)dh.success(), (unsigned long)dh.failure(),
          (unsigned long)dh.drop(), dh.consecutive_failures(),
          dh.emergency_unrecovered() ? 1 : 0, dh.pending(),
          (unsigned long)(dh.have_success()
                              ? dh.last_success_age_ms(millis()) /
                                    1000
                              : 999999),
          (unsigned long)mh.success(), (unsigned long)mh.failure(),
          (unsigned long)mh.drop(), mh.consecutive_failures(),
          mh.emergency_unrecovered() ? 1 : 0, mh.pending(),
          (unsigned long)(mh.have_success()
                              ? mh.last_success_age_ms(millis()) /
                                    1000
                              : 999999));
      // SPRESENSE v1.9 signal breakdown (alive11/alive12).
      persist_logf(
          LogLvl::kInfo,
          "[health2] sat gps=%d l1ca=%d l1s=%d oth=%d used=%d "
          "cnmax=%d cnmean=%d alive11_age=%lus alive12_age=%lus "
          "l1s_el=%.32s l1ca_cn=%.48s",
          g_receiver_fields.gps_count,
          g_receiver_fields.l1ca_count,
          g_receiver_fields.l1s_tracked,
          g_receiver_fields.oth_count,
          g_receiver_fields.used_count,
          g_receiver_fields.cn_max_dbhz,
          g_receiver_fields.cn_mean_dbhz,
          (unsigned long)(g_alive11_ms
                              ? (millis() - g_alive11_ms) / 1000
                              : 999999),
          (unsigned long)(g_alive12_ms
                              ? (millis() - g_alive12_ms) / 1000
                              : 999999),
          g_receiver_fields.l1s_el[0] ? g_receiver_fields.l1s_el
                                      : "-",
          g_receiver_fields.l1ca_cn[0]
              ? g_receiver_fields.l1ca_cn
              : "-");
    }
    // Satellite receiver state transitions (0.2.20): one line
    // per change, blank start/end included, so installation
    // conditions and receiver state can be separated afterwards.
    {
      static int last_sat_state = -1;
      static uint32_t sat_state_since_ms = 0;
      auto state = receiver_state_now();
      if (static_cast<int>(state) != last_sat_state) {
        uint32_t now_ms = millis();
        persist_logf(
            LogLvl::kInfo,
            "[sat] state %s -> %s after=%lus frame_age=%lus "
            "hk_age=%lus gnss=%d l1s=%d sat=%d selm=%d",
            last_sat_state < 0
                ? "boot"
                : jpeqlite_sat::receiver_state_name(
                      static_cast<jpeqlite_sat::ReceiverState>(
                          last_sat_state)),
            jpeqlite_sat::receiver_state_name(state),
            (unsigned long)(last_sat_state < 0
                                ? 0
                                : (now_ms - sat_state_since_ms) /
                                      1000),
            (unsigned long)(g_sat_watch.have_frame()
                                ? g_sat_watch.frame_age_ms(now_ms) /
                                      1000
                                : 999999),
            (unsigned long)(
                g_sat_watch.have_housekeeping()
                    ? g_sat_watch.housekeeping_age_ms(now_ms) /
                          1000
                    : 999999),
            g_receiver_fields.gnss_started,
            g_receiver_fields.l1s_tracked,
            g_receiver_fields.sat_tracked,
            g_receiver_fields.sel_mask);
        last_sat_state = static_cast<int>(state);
        sat_state_since_ms = now_ms;
      }
    }
    alive.observe(slot_tx, g_alive_tx, millis());
    alive.observe(slot_mqtt, g_alive_mqtt, millis());
    alive.observe(slot_discord, g_alive_discord, millis());
    alive.observe(slot_sat, g_alive_sat, millis());
    if (alive.all_alive(millis())) {
      esp_task_wdt_reset();
    } else if (millis() - last_stale_log_ms >= 60000) {
      last_stale_log_ms = millis();
      // Record the stale task where it can be read after the
      // watchdog reboot: RTC memory (immediate) plus the
      // persisted state (housekeep writes it this same second,
      // well inside the 30 s watchdog window).
      const char* stale = alive.stale_name(millis());
      uint32_t stale_age_sec = alive.stale_age_ms(millis()) / 1000;
      if (stale) {
        std::snprintf(g_rtc_wdt_task, sizeof(g_rtc_wdt_task),
                      "%s", stale);
        g_rtc_wdt_age_sec = stale_age_sec;
        g_rtc_wdt_magic = kRtcWdtMagic;
        g_persist.wdt_stale_task = stale;
        g_persist.wdt_stale_age_sec = stale_age_sec;
        g_persist.wdt_stale_epoch = now_epoch_sec();
        mark_persist_dirty();
      }
      persist_logf(LogLvl::kError,
                   "[wdt] task %s stale age=%lus; watchdog "
                   "not fed",
                   alive.stale_name(millis()),
                   (unsigned long)(alive.stale_age_ms(millis()) /
                                   1000));
      Serial.printf("[wdt] task %s stale age=%lus\n",
                    alive.stale_name(millis()),
                    (unsigned long)(alive.stale_age_ms(millis()) /
                                    1000));
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// ---- serial commands -----------------------------------------------------
static void txstat_dump() {
  Serial.printf(
      "TXSTAT node=!%08x hop=%d/%d lora_ok=%lu lora_fail=%lu lora_disabled=%lu "
      "mqtt_pub=%lu mqtt_drop=%lu mqtt_up=%d discord_ok=%lu "
      "discord_fail=%lu discord_drop=%lu cad_busy=%lu cad_cap=%lu "
      "queue=%lu held=%lu heap=%u psram_free=%u\n",
      (unsigned)g_send.mesh.from_node, g_send.mesh.hop_limit,
      g_send.mesh.hop_limit,
      (unsigned long)g_send.lora_ok, (unsigned long)g_send.lora_fail,
      (unsigned long)g_send.lora_disabled,
      (unsigned long)g_send.mqtt_pub, (unsigned long)g_send.mqtt_drop,
      g_send.mqtt_up ? 1 : 0, (unsigned long)g_send.discord_ok,
      (unsigned long)g_send.discord_fail,
      (unsigned long)g_send.discord_drop,
      (unsigned long)g_send.cad_busy_events,
      (unsigned long)g_send.cad_cap_events,
      (unsigned long)(g_pipeline ? pipeline_queue_size() : 0),
      (unsigned long)g_held_chunks, (unsigned)ESP.getFreeHeap(),
      (unsigned)ESP.getFreePsram());
  Serial.printf(
      "DMSTAT rx=%lu accepted=%lu replies=%lu lora_rx=%lu "
      "lora_rx_bad=%lu undecryptable=%lu nak=%lu nodes=%lu "
      "keyfix=%lu pending_ack=%lu\n",
      (unsigned long)g_dm_rx, (unsigned long)g_dm_accepted,
      (unsigned long)g_dm_replies, (unsigned long)g_lora_rx,
      (unsigned long)g_lora_rx_bad,
      (unsigned long)g_dm_undecryptable, (unsigned long)g_dm_nak_sent,
      (unsigned long)g_node_db.size(),
      (unsigned long)g_node_db.keyfix_count(),
      (unsigned long)g_pending_ack.size());
}

static void satstat_dump() {
  using jpeqlite_sat::load_relaxed;
  const auto& st = g_sat_stats;
  uint32_t now = millis();
  Serial.printf(
      "SATSTAT state=%s frame_age=%lus hk_age=%lus "
      "gnss=%d l1s=%d sat=%d selm=%d last_svid=%ld last_mt=%ld\n",
      jpeqlite_sat::receiver_state_name(receiver_state_now()),
      (unsigned long)(g_sat_watch.have_frame()
                          ? g_sat_watch.frame_age_ms(now) / 1000
                          : 999999),
      (unsigned long)(g_sat_watch.have_housekeeping()
                          ? g_sat_watch.housekeeping_age_ms(now) /
                                1000
                          : 999999),
      g_receiver_fields.gnss_started, g_receiver_fields.l1s_tracked,
      g_receiver_fields.sat_tracked, g_receiver_fields.sel_mask,
      (long)st.last_svid.load(std::memory_order_relaxed),
      (long)st.last_mt.load(std::memory_order_relaxed));
  Serial.printf(
      "SATSTAT alive11_age=%lus gps=%d l1ca=%d l1s=%d oth=%d "
      "used=%d cnmax=%d cnmean=%d alive12_age=%lus "
      "l1s_el=%s l1ca_cn=%s\n",
      (unsigned long)(g_alive11_ms
                          ? (now - g_alive11_ms) / 1000
                          : 999999),
      g_receiver_fields.gps_count, g_receiver_fields.l1ca_count,
      g_receiver_fields.l1s_tracked, g_receiver_fields.oth_count,
      g_receiver_fields.used_count, g_receiver_fields.cn_max_dbhz,
      g_receiver_fields.cn_mean_dbhz,
      (unsigned long)(g_alive12_ms
                          ? (now - g_alive12_ms) / 1000
                          : 999999),
      g_receiver_fields.l1s_el[0] ? g_receiver_fields.l1s_el
                                  : "-",
      g_receiver_fields.l1ca_cn[0] ? g_receiver_fields.l1ca_cn
                                   : "-");
  Serial.printf(
      "SATSTAT rx43=%lu rx44=%lu rx63=%lu rx_other=%lu "
      "null44=%lu rejected=%lu housekeeping=%lu "
      "training=%lu anomaly=%lu\n",
      (unsigned long)load_relaxed(st.rx_mt43),
      (unsigned long)load_relaxed(st.rx_mt44),
      (unsigned long)load_relaxed(st.rx_mt63_null),
      (unsigned long)load_relaxed(st.rx_other_mt),
      (unsigned long)load_relaxed(st.null_mt44),
      (unsigned long)load_relaxed(st.rejected_line),
      (unsigned long)load_relaxed(st.housekeeping),
      (unsigned long)load_relaxed(st.training_test),
      (unsigned long)load_relaxed(st.classification_anomaly));
  Serial.printf(
      "SATSTAT queued_urgent=%lu queued_normal=%lu "
      "overflow=%lu evict_normal=%lu evict_urgent=%lu "
      "drop_normal_full=%lu\n",
      (unsigned long)load_relaxed(st.queued_urgent),
      (unsigned long)load_relaxed(st.queued_normal),
      (unsigned long)load_relaxed(st.overflow_urgent),
      (unsigned long)load_relaxed(st.evict_normal),
      (unsigned long)load_relaxed(st.evict_urgent),
      (unsigned long)load_relaxed(st.drop_normal_full));
  Serial.printf(
      "SATSTAT offer_queued=%lu duplicate=%lu suppressed=%lu "
      "buffered_marine=%lu marine_flush_chunks=%lu "
      "nothing_queued=%lu unknown=%lu below_threshold=%lu "
      "disabled=%lu alloc_fail=%lu\n",
      (unsigned long)load_relaxed(st.offer_queued),
      (unsigned long)load_relaxed(st.offer_duplicate),
      (unsigned long)load_relaxed(st.offer_suppressed),
      (unsigned long)load_relaxed(st.offer_buffered),
      (unsigned long)load_relaxed(st.marine_flush_queued),
      (unsigned long)load_relaxed(st.offer_nothing),
      (unsigned long)load_relaxed(st.offer_unknown),
      (unsigned long)load_relaxed(st.offer_below_threshold),
      (unsigned long)load_relaxed(st.offer_disabled),
      (unsigned long)load_relaxed(st.alloc_fail));
}

static void ota_status_dump() {
  auto cfg = cfg_snapshot();
  jpeqlite::OtaState state;
  char status[192];
  if (g_ota_mutex &&
      xSemaphoreTake(g_ota_mutex, portMAX_DELAY) == pdTRUE) {
    state = g_ota_state;
    std::snprintf(status, sizeof(status), "%s", g_ota_status);
    xSemaphoreGive(g_ota_mutex);
  } else {
    std::snprintf(status, sizeof(status), "%s", g_ota_status);
  }
  Serial.printf(
      "OTASTAT version=%s slot=%s pending_verify=%d staged=%s "
      "failed=%s applied=%s auto_apply=%d url=%s busy=%d "
      "checks=%lu downloads=%lu download_fail=%lu quiet_blockers=0x%lx\n",
      kFwVersionText, g_ota_running_slot,
      g_ota_pending_verify ? 1 : 0,
      state.staged_version.empty() ? "-"
                                   : state.staged_version.c_str(),
      state.failed_version.empty() ? "-"
                                   : state.failed_version.c_str(),
      state.applied_version.empty() ? "-"
                                    : state.applied_version.c_str(),
      cfg.ota_auto_apply ? 1 : 0,
      cfg.ota_manifest_url[0] ? cfg.ota_manifest_url : "(disabled)",
      g_ota_busy ? 1 : 0, (unsigned long)g_ota_checks,
      (unsigned long)g_ota_downloads,
      (unsigned long)g_ota_download_fail,
      (unsigned long)quiet_blockers_now());
  Serial.printf("OTASTAT status=%s\n", status);
}

static void relay_status_dump() {
  jpeq_send::RelayCounters c;
  if (g_relay_mutex &&
      xSemaphoreTake(g_relay_mutex, portMAX_DELAY) == pdTRUE) {
    c = g_relay_snapshot;
    xSemaphoreGive(g_relay_mutex);
  }
  auto cfg = cfg_snapshot();
  Serial.printf(
      "RELAYSTAT enabled=%d cfg_enable_relay=%d use_lora=%d "
      "queue=%lu rx_seen=%lu queued=%lu tx_ok=%lu tx_fail=%lu "
      "duplicates=%lu cancelled=%lu own=%lu dm_to_us=%lu "
      "hop_exhausted=%lu next_hop_other=%lu malformed=%lu "
      "disabled=%lu queue_full=%lu stale_dropped=%lu\n",
      g_relay_enabled_snapshot ? 1 : 0, cfg.enable_relay ? 1 : 0,
      cfg.use_lora ? 1 : 0, (unsigned long)g_relay_queue_depth,
      (unsigned long)c.rx_seen, (unsigned long)c.queued,
      (unsigned long)c.tx_ok, (unsigned long)c.tx_fail,
      (unsigned long)c.duplicates, (unsigned long)c.cancelled,
      (unsigned long)c.own, (unsigned long)c.dm_to_us,
      (unsigned long)c.hop_exhausted,
      (unsigned long)c.next_hop_other, (unsigned long)c.malformed,
      (unsigned long)c.disabled, (unsigned long)c.queue_full,
      (unsigned long)c.stale_dropped);
}

static void cfg_dump() {
  auto cfg = cfg_snapshot();
  std::size_t n = 0;
  const auto* specs =
      jpeq_lite::runtime_config::keySpecs(n);
  Serial.println("CFG source=/config.json (secrets: wifi_config.h/"
                 "send_config.h only)");
  for (std::size_t i = 0; i < n; ++i)
    Serial.printf("CFG %s=%s\n", specs[i].name,
                  jpeq_lite::runtime_config::valueString(
                      cfg, specs[i].name)
                      .c_str());
  Serial.println("CFGEND");
}

static void cfg_set_command(const char* args) {
  // args: "KEY value"
  char key[64] = {};
  char value[256] = {};
  if (std::sscanf(args, "%63s %255s", key, value) != 2) {
    Serial.println("[cfg] usage: cfg set KEY value");
    return;
  }
  namespace rc = jpeq_lite::runtime_config;
  rc::Value v;
  std::string error;
  if (!rc::parseSerialValue(key, value, v, &error)) {
    Serial.printf("[cfg] rejected: %s\n", error.c_str());
    persist_logf(LogLvl::kWarn, "[cfg] rejected: %s", error.c_str());
    return;
  }
  bool ok = false;
  if (xSemaphoreTake(g_cfg_mutex, portMAX_DELAY) == pdTRUE) {
    ok = rc::applyValue(g_cfg, key, v, &error);
    xSemaphoreGive(g_cfg_mutex);
  }
  if (!ok) {
    Serial.printf("[cfg] rejected: %s\n", error.c_str());
    persist_logf(LogLvl::kWarn, "[cfg] rejected: %s", error.c_str());
    return;
  }
  apply_config();
  g_cfg_save_dirty = true;  // housekeep writes flash
  Serial.printf("[cfg] %s=%s (applied, saving)\n", key,
                rc::valueString(cfg_snapshot(), key).c_str());
  persist_logf(LogLvl::kInfo, "[cfg] set %s=%s", key,
               rc::valueString(cfg_snapshot(), key).c_str());
}

// testall: queue example sentences of ALL patterns (MT43 x17,
// MT44 x3, network x5; src/test_all.hpp) as [[TEST]]-prefixed
// LoRa sends below all real traffic (priority 95, kind
// normal), so normal pacing applies, real traffic overtakes,
// and urgent traffic preempts (and aborts the run, TX task).  LoRa
// only, like pacetest.  `testall stop` drops the remainder.
//
// Rendering + queueing run on a dedicated one-shot task with a
// 32 KiB PSRAM stack, NOT on the Arduino loop task: on
// 2026-12-14 `testall` reset the spare unit (rst:0xc
// RTC_SW_CPU_RST, no "[testall] start" log, because the start
// line printed only after building).  The loop task stack is
// 8192 B (CONFIG_ARDUINO_LOOP_STACK_SIZE) and the call chain
// loop(96) -> serial_command(1664) -> testall_command(480) ->
// build_test_all_patterns(2160) -> Renderer::render(1200) ->
// dictionary/snprintf helpers already sums to ~7 KiB of frames
// in the shipped ELF, before leaf library calls -- stack
// overflow on the loop task.  The builder never writes flash
// (persist_log only queues to RAM; housekeep flushes), so a
// PSRAM stack is safe, as for the other rendering tasks.
static void testall_build_task(void* arg) {
  const uint32_t run =
      static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
  auto patterns = jpeq_lite_integration::build_test_all_patterns(
      g_pipeline->renderer(), g_pipeline->net_renderer(),
      build_test_message("[[SCH_TX]]", false), now_epoch_sec());
  Serial.printf("[testall] built patterns=%lu heap=%u "
                "psram_free=%u\n",
                (unsigned long)patterns.size(),
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getFreePsram());
  if (xSemaphoreTake(g_testall_mutex, portMAX_DELAY) == pdTRUE) {
    if (g_testall.run == run) {
      for (const auto& pattern : patterns)
        g_testall.names.push_back(pattern.name);
      size_t n = patterns.size();
      g_testall.total.assign(n, 0);
      g_testall.sent.assign(n, 0);
      g_testall.ok.assign(n, 0);
      g_testall.logged.assign(n, 0);
    }
    xSemaphoreGive(g_testall_mutex);
  }
  int total = 0;
  bool stopped = false;
  for (size_t i = 0; i < patterns.size(); ++i) {
    // Aborted (EEW) or stop requested while building/queueing:
    // the TX task drops whatever is already queued/held.
    if (!g_testall_active || g_testall_stop_requested) {
      Serial.printf("[testall] queueing stopped at pattern %lu/%lu"
                    "\n",
                    (unsigned long)(i + 1),
                    (unsigned long)patterns.size());
      stopped = true;
      break;
    }
    int queued = 0;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      // Re-check inside the pipeline mutex (see testall_abort):
      // an abort that closed the run first must not be followed
      // by an orphan offer it can no longer remove.
      if (g_testall_active && !g_testall_stop_requested)
        queued = g_pipeline->offer_test_pattern(
            patterns[i].lines, patterns[i].source_tag, run,
            static_cast<int>(i), now_epoch_sec());
      xSemaphoreGive(g_pipeline_mutex);
    }
    if (xSemaphoreTake(g_testall_mutex, portMAX_DELAY) == pdTRUE) {
      if (g_testall.run == run && i < g_testall.total.size()) {
        g_testall.total[i] = queued;
        g_testall.total_chunks += queued;
      }
      xSemaphoreGive(g_testall_mutex);
    }
    total += queued;
    Serial.printf("[testall] queue %lu/%lu %s chunks=%d\n",
                  (unsigned long)(i + 1),
                  (unsigned long)patterns.size(),
                  patterns[i].name.c_str(), queued);
    if (queued == 0)
      persist_logf(LogLvl::kWarn,
                   "[testall] pattern %s queued 0 chunks",
                   patterns[i].name.c_str());
  }
  if (!stopped) {
    if (xSemaphoreTake(g_testall_mutex, portMAX_DELAY) == pdTRUE) {
      if (g_testall.run == run) g_testall.queued_all = true;
      xSemaphoreGive(g_testall_mutex);
    }
    Serial.printf("[testall] queued patterns=%lu chunks=%d queue=%lu"
                  " heap=%u psram_free=%u stack_hwm=%lu\n",
                  (unsigned long)patterns.size(), total,
                  (unsigned long)pipeline_queue_size(),
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getFreePsram(),
                  (unsigned long)uxTaskGetStackHighWaterMark(nullptr));
    persist_logf(LogLvl::kInfo, "[testall] queued chunks=%d", total);
  }
  g_testall_building = false;
  vTaskDelete(nullptr);
}

static void testall_command(bool stop) {
  if (stop) {
    if (!g_testall_active) {
      Serial.println("[testall] not running");
      return;
    }
    g_testall_stop_requested = true;
    Serial.println("[testall] stop requested");
    return;
  }
  if (g_testall_active || g_testall_building) {
    Serial.println("[testall] already running (testall stop to "
                   "cancel)");
    return;
  }
  if (!g_pipeline || !g_pipeline_mutex || !g_testall_mutex) {
    Serial.println("[testall] pipeline not ready, not starting");
    return;
  }
  if (!cfg_snapshot().use_lora) {
    Serial.println("[testall] USE_LORA is off, not starting");
    return;
  }
  uint32_t run = ++g_testall_run_counter;
  if (run == 0) run = ++g_testall_run_counter;
  if (xSemaphoreTake(g_testall_mutex, portMAX_DELAY) == pdTRUE) {
    g_testall = TestAllState{};
    g_testall.run = run;
    xSemaphoreGive(g_testall_mutex);
  }
  g_testall_stop_requested = false;
  g_testall_active = true;
  g_testall_building = true;
  auto cfg = cfg_snapshot();
  // Start line BEFORE building, so a build failure is visible
  // as start-without-queued instead of silence + reset.
  Serial.printf("[testall] start run=%lu patterns=25 pacing=normal"
                "(tail_ms=%d split_gap_ms=5000) route=LoRa-only "
                "heap=%u psram_free=%u\n",
                (unsigned long)run, cfg.tx_pacing_normal_ms,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getFreePsram());
  persist_logf(LogLvl::kInfo, "[testall] start run=%lu patterns=25",
               (unsigned long)run);
  // Low priority (kPrioNet): rendering examples must never delay
  // EEW/satellite/TX work.  Core 1, like the other send-side
  // tasks.
  if (xTaskCreatePinnedToCoreWithCaps(
          testall_build_task, "testall", 32768,
          reinterpret_cast<void*>(static_cast<uintptr_t>(run)),
          kPrioNet, nullptr, 1,
          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    g_testall_building = false;
    g_testall_active = false;
    Serial.println("[testall] builder task create FAILED "
                   "(PSRAM?), not starting");
    persist_logf(LogLvl::kWarn,
                 "[testall] builder task create FAILED run=%lu",
                 (unsigned long)run);
  }
}

static void serial_command(const char* line) {
  if (dict_glue::serial_command(line)) return;
  if (std::strcmp(line, "lat") == 0) {
    latency_dump();
  } else if (std::strcmp(line, "txstat") == 0) {
    txstat_dump();
  } else if (std::strcmp(line, "satstat") == 0) {
    satstat_dump();
  } else if (std::strcmp(line, "testtx") == 0) {
    // One [[TEST]] chunk through guard+split+queue at urgent
    // priority, with latency record.  Transmits on the real
    // JPEQLITE channel / MQTT / Discord if configured.
    uint64_t t0 = now_us();
    int queued = 0;
    uint32_t tg_id = 0;
    tg_fetch_log("TEST", "testtx", "serial");
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      queued = g_pipeline->offer_network_text(
          "[[TEST]] JPEQLITE send path test",
          jpeq_lite::priority::kNormalOther, now_epoch_sec());
      tg_id = g_pipeline->last_tg_id();
      xSemaphoreGive(g_pipeline_mutex);
    }
    tg_queue_log(tg_id, 0, 1, queued ? "QUEUED" : "NOTHING",
                 "[[TEST]] JPEQLITE send path test");
    if (queued > 0) {
      jpeq_send::LatencyRecord rec;
      rec.kind = jpeq_send::LatencyKind::kTest;
      rec.t0 = t0;
      rec.t1 = rec.t2 = rec.tq = now_us();
      latency_push_pending(rec);
      Serial.println("[testtx] queued");
    } else {
      Serial.println("[testtx] not queued (duplicate guard?)");
    }
  } else if (std::strcmp(line, "mailtest") == 0) {
    // One [[TEST]] anomaly-mail through the real SMTP path, so the
    // ALERT_* settings can be verified without waiting for a real
    // R8 outage.  Prints configured/not only, never any value.
    if (!jpeq_smtp::configured(alert_mail_config())) {
      Serial.println("[mailtest] not configured (send_config.h "
                     "ALERT_SMTP_HOST/ALERT_MAIL_TO empty)");
    } else {
      alert_mail_enqueue(
          "[JPEQ] [[TEST]] anomaly mail test",
          "[[TEST]] JPEQLITE anomaly notification mail test.\n"
          "If this arrived, the ALERT_* SMTP settings work.\n");
      Serial.println("[mailtest] queued; watch for [mail] sent");
    }
  } else if (std::strncmp(line, "qtest", 5) == 0) {
    // qtest [n] [priority]: flood the send queue with unique
    // [[TEST]] chunks (default 2300 at normal priority 4, i.e.
    // past the 2200 cap) to prove cap/drop behaviour on device.
    // Follow with qclear so the flood is not paced out for hours.
    int n = 2300, prio = 4;
    std::sscanf(line + 5, "%d %d", &n, &prio);
    if (n < 1) n = 1;
    if (n > 5000) n = 5000;
    std::pair<int, int> res{0, 0};
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      res = g_pipeline->offer_test_chunks(n, prio, now_epoch_sec());
      xSemaphoreGive(g_pipeline_mutex);
    }
    PipelineQueueStats qst = pipeline_queue_stats();
    Serial.printf(
        "[qtest] n=%d prio=%d queued=%d dropped=%d queue=%lu "
        "cap=%lu qdrop_total=%lu urgent_overflow=%lu hw=%lu "
        "text_bytes=%lu heap=%u heap_max=%u psram_free=%u\n",
        n, prio, res.first, res.second,
        (unsigned long)qst.size,
        (unsigned long)qst.capacity,
        (unsigned long)qst.dropped,
        (unsigned long)qst.urgent_overflow,
        (unsigned long)qst.high_water,
        (unsigned long)qst.text_bytes,
        (unsigned)ESP.getFreeHeap(),
        (unsigned)ESP.getMaxAllocHeap(),
        (unsigned)ESP.getFreePsram());
    persist_logf(LogLvl::kInfo,
                 "[qtest] n=%d queued=%d dropped=%d queue=%lu", n,
                 res.first, res.second,
                 (unsigned long)pipeline_queue_size());
  } else if (std::strcmp(line, "qclear") == 0) {
    if (g_testall_active) g_testall_stop_requested = true;
    if (xSemaphoreTake(g_pipeline_mutex, portMAX_DELAY) == pdTRUE) {
      g_pipeline->clear_queue();
      xSemaphoreGive(g_pipeline_mutex);
    }
    Serial.printf("[qclear] queue=%lu heap=%u psram_free=%u\n",
                  (unsigned long)pipeline_queue_size(),
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getFreePsram());
  } else if (std::strcmp(line, "heapstat") == 0) {
    PipelineQueueStats qst = pipeline_queue_stats();
    Serial.printf(
        "HEAPSTAT free=%u max_alloc=%u min_free=%u psram_free=%u "
        "psram_max_alloc=%u queue=%lu cap=%lu qdrop=%lu hw=%lu "
        "text_bytes=%lu\n",
        (unsigned)ESP.getFreeHeap(),
        (unsigned)ESP.getMaxAllocHeap(),
        (unsigned)ESP.getMinFreeHeap(),
        (unsigned)ESP.getFreePsram(),
        (unsigned)heap_caps_get_largest_free_block(
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
        (unsigned long)qst.size,
        (unsigned long)qst.capacity,
        (unsigned long)qst.dropped,
        (unsigned long)qst.high_water,
        (unsigned long)qst.text_bytes);
  } else if (std::strcmp(line, "shot") == 0) {
#if JPEQLITE_TFT_DISPLAY
    g_shot_requested = true;  // display task dumps when EEW idle
    Serial.println("[shot] queued");
#else
    Serial.println("[shot] display disabled");
#endif
  } else if (std::strcmp(line, "netstat") == 0) {
    int64_t now = now_epoch_sec();
    auto health_line = [&](const char* name,
                           const jpeq_lite::SourceHealth& h) {
      Serial.printf("NETSTAT %s state=%d fail=%d age=%lld\n", name,
                    static_cast<int>(h.state()),
                    h.consecutiveFailures(),
                    (long long)h.successAgeSec(now));
    };
    Serial.printf(
        "NETSTAT started=%d suppressed=%d ws_p2p=%d ws_wolfx=%d "
        "rx_frames=%lu fetch_ok=%lu fetch_ng=%lu queue=%lu "
        "heap=%u psram_free=%u\n",
        g_net_started ? 1 : 0, startup_suppressed() ? 1 : 0,
        g_ws_p2p_up ? 1 : 0, g_ws_wolfx_up ? 1 : 0,
        (unsigned long)g_net_rx_frames,
        (unsigned long)g_net_fetch_ok,
        (unsigned long)g_net_fetch_ng,
        (unsigned long)(g_pipeline ? pipeline_queue_size() : 0),
        (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
    Serial.printf("NETSTAT heap_max_alloc=%u reserve=%u "
                  "sessions_open=%d wifi_rssi=%d ip=%s\n",
                  (unsigned)ESP.getMaxAllocHeap(),
                  (unsigned)g_tls_reserve_size, fetch_sessions_open(),
                  (int)WiFi.RSSI(),
                  WiFi.localIP().toString().c_str());
    for (auto& slot : g_fetch_sessions) {
      if (!slot.host.empty())
        Serial.printf("NETSTAT session host=%s open=%d handshakes=%lu "
                      "reuses=%lu\n",
                      slot.host.c_str(), slot.session.isOpen() ? 1 : 0,
                      (unsigned long)slot.session.handshakes(),
                      (unsigned long)slot.session.reuses());
    }
    Serial.printf("NETSTAT stack_free ws=%u ws_wolfx=%u net=%u "
                  "eew_active=%d\n",
                  g_ws_task_handle
                      ? (unsigned)uxTaskGetStackHighWaterMark(
                            g_ws_task_handle)
                      : 0,
                  g_ws_wolfx_task_handle
                      ? (unsigned)uxTaskGetStackHighWaterMark(
                            g_ws_wolfx_task_handle)
                      : 0,
                  g_net_task_handle
                      ? (unsigned)uxTaskGetStackHighWaterMark(
                            g_net_task_handle)
                      : 0,
                  eew_active_now() ? 1 : 0);
    health_line("p2pquake", g_health_p2pquake);
    health_line("wolfx", g_health_wolfx);
    health_line("r8", g_health_r8);
    health_line("r8xml", g_health_r8xml);
    health_line("river", g_health_river);
    health_line("volcano", g_health_volcano);
    health_line("megaquake", g_health_megaquake);
    health_line("typhoon", g_health_typhoon);
    if (xSemaphoreTake(g_dm_mutex, portMAX_DELAY) == pdTRUE) {
      Serial.printf(
          "NETSTAT state weather_areas=%lu volcano=%lu river=%lu "
          "typhoon=%lu tsunami_areas=%lu eq_history=%lu "
          "tsu_history=%lu processed=%lu xml_snapshots=%lu\n",
          (unsigned long)g_weather.allAreas().size(),
          (unsigned long)g_volcano_tracker.tracked(),
          (unsigned long)g_river_tracker.tracked(),
          (unsigned long)g_typhoon_tracker.tracked(),
          (unsigned long)g_tsunami_tracker.grades().size(),
          (unsigned long)g_dm_history.eq().size(),
          (unsigned long)g_dm_history.tsu().size(),
          (unsigned long)g_processed_ids.size(),
          (unsigned long)g_xml_warnings.snapshots());
      xSemaphoreGive(g_dm_mutex);
    }
  } else if (std::strcmp(line, "netdiag") == 0) {
    // DNS / TCP / TLS diagnosis for the fetch inputs.  The
    // insecure attempt is diagnostic only, never used for data.
    // Each TLS attempt takes the same budget as a real fetch
    // (mutex, fetch sessions closed, reserve released): an
    // unserialised diagnostic handshake both starves itself
    // next to held sessions (PSA -141) and can starve a real
    // fetch running at the same time.
    const char* hosts[] = {"api.p2pquake.net", "ws-api.wolfx.jp",
                           "www.jma.go.jp", "www.data.jma.go.jp",
                           "example.com"};
    static const char* kDiagAlpn[] = {"http/1.1", nullptr};
    // MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256
    static const int kDiagRsaGcm[] = {0xC02F, 0};
    auto diag_tls = [&](const char* host, const char* label,
                        int form) {
      WiFiClientSecure tls;
      if (form == 2) {
        tls.setInsecure();
      } else {
        tls.useBuiltinCACertBundle();
      }
      tls.setAlpnProtocols(kDiagAlpn);
      if (form == 1) tls.setCiphers(kDiagRsaGcm);
      tls.setHandshakeTimeout(10);
      xSemaphoreTake(g_tls_mutex, portMAX_DELAY);
      close_all_fetch_sessions_locked();
      tls_reserve_release();
      bool ok = tls.connect(host, 443, 10000);
      char err[128] = "";
      int err_code = tls.lastError(err, sizeof(err));
      tls.stop();
      tls_reserve_acquire();
      xSemaphoreGive(g_tls_mutex);
      Serial.printf("[netdiag] %s %s=%d err_code=%d "
                    "err=%s heap=%u max=%u\n",
                    host, label, ok ? 1 : 0, err_code, err,
                    (unsigned)ESP.getFreeHeap(),
                    (unsigned)ESP.getMaxAllocHeap());
    };
    for (const char* host : hosts) {
      IPAddress ip;
      bool dns = WiFi.hostByName(host, ip);
      Serial.printf("[netdiag] %s dns=%d ip=%s heap=%u max=%u\n",
                    host, dns ? 1 : 0,
                    dns ? ip.toString().c_str() : "-",
                    (unsigned)ESP.getFreeHeap(),
                    (unsigned)ESP.getMaxAllocHeap());
      if (!dns) continue;
      WiFiClient plain;
      bool tcp = plain.connect(ip, 443, 5000);
      Serial.printf("[netdiag] %s tcp443=%d\n", host, tcp ? 1 : 0);
      plain.stop();
      diag_tls(host, "tls_bundle_alpn", 0);
      if (std::strstr(host, "jma.go.jp") != nullptr)
        diag_tls(host, "tls_bundle_alpn_rsa_gcm", 1);
      diag_tls(host, "tls_insecure_alpn_diag", 2);
    }
  } else if (std::strcmp(line, "eewtest") == 0) {
    // Synthetic EEW through gate/render/queue with latency record.
    // Rendered with [[TEST]] on every chunk.
    uint64_t t0 = now_us();
    jpeq_lite::EewEvent ev;
    ev.code = 562;
    ev.eventId = "eewtest-serial";
    ev.serial = 1;
    ev.hypocenterName = "千葉県北西部";
    ev.magnitude = 5.0;
    ev.depthKm = 50.0;
    ev.latitude = 35.7;
    ev.longitude = 139.9;
    ev.originTimeDisplay = jst_now_display();
    ev.originTimeKey = ev.originTimeDisplay;
    ev.areas.push_back({"千葉県", 40, 45});
    ev.maxScale = 45;
    handle_network_eew(ev, t0, true);
    Serial.println("[eewtest] injected; see lat after TX attempt");
  } else if (std::strncmp(line, "dmtest ", 7) == 0) {
    // Simulated DM from a fake sender for spare-unit verification
    // without a second node: same parse/gate/reply path, reply is
    // queued as a real DM to !00000001 (nobody hears it).
    dm_handle_text(line + 7, 0x00000001, next_packet_id(), {},
                   "serial-test");
  } else if (std::strcmp(line, "nodes") == 0) {
    Serial.printf("[dm] nodes=%lu keyfix=%lu history eq=%lu tsu=%lu\n",
                  (unsigned long)g_node_db.size(),
                  (unsigned long)g_node_db.keyfix_count(),
                  (unsigned long)g_dm_history.eq().size(),
                  (unsigned long)g_dm_history.tsu().size());
  } else if (std::strcmp(line, "radio") == 0) {
    Serial.printf("[lora] ready=%d rx_active=%d status=0x%02x "
                  "dio1=%d busy=%d\n",
                  g_radio.ready() ? 1 : 0, g_radio.rx_active() ? 1 : 0,
                  g_radio.status(), digitalRead(kPinDio1),
                  digitalRead(kPinBusy));
  } else if (std::strcmp(line, "cfg") == 0) {
    cfg_dump();
  } else if (std::strncmp(line, "cfg set ", 8) == 0) {
    cfg_set_command(line + 8);
  } else if (std::strcmp(line, "cfg save") == 0) {
    g_cfg_save_dirty = true;
    Serial.println("[cfg] save queued");
  } else if (std::strcmp(line, "cfg load") == 0) {
    g_cfg_load_requested = true;
    Serial.println("[cfg] load queued");
  } else if (std::strcmp(line, "cfg reset") == 0) {
    if (xSemaphoreTake(g_cfg_mutex, portMAX_DELAY) == pdTRUE) {
      g_cfg = jpeq_lite::runtime_config::defaults();
      xSemaphoreGive(g_cfg_mutex);
    }
    apply_config();
    g_cfg_save_dirty = true;
    Serial.println("[cfg] reset to defaults (applied, saving)");
    persist_log(LogLvl::kInfo, "[cfg] reset to defaults");
  } else if (std::strcmp(line, "log") == 0 ||
             std::strncmp(line, "log tail", 8) == 0) {
    int n = 40;
    char cat[32] = "";
    g_log_dump_category[0] = '\0';
    if (std::sscanf(line, "log tail %d %31s", &n, cat) >= 1 ||
        std::sscanf(line, "log tail %31s", cat) == 1) {
      std::snprintf(g_log_dump_category,
                    sizeof(g_log_dump_category), "%s", cat);
      if (n < 1) n = 1;
      // 2000 covers both 64 KiB generations (~1100 lines);
      // the old 200 cap made same-day send comparison
      // impossible (2026-12-14).  Dump runs in housekeep,
      // never in the EEW/TX path.
      if (n > 2000) n = 2000;
    }
    g_log_dump_lines = n;
    Serial.printf("[log] tail %d queued\n", n);
  } else if (std::strcmp(line, "log clear") == 0) {
    g_log_clear_requested = true;
    Serial.println("[log] clear queued");
  } else if (std::strcmp(line, "log stat") == 0) {
    g_log_stat_requested = true;
    Serial.println("[log] stat queued");
  } else if (std::strcmp(line, "ota") == 0) {
    ota_status_dump();
  } else if (std::strcmp(line, "ota check") == 0) {
    g_ota_request = 1;
    Serial.println("[ota] check queued");
  } else if (std::strcmp(line, "ota check force") == 0) {
    g_ota_request = 2;
    Serial.println("[ota] forced check queued (suppression bypass)");
  } else if (std::strcmp(line, "ota apply") == 0) {
    g_ota_request = 3;
    Serial.println("[ota] apply queued (quiet condition applies)");
  } else if (std::strcmp(line, "ota cancel") == 0) {
    g_ota_request = 4;
    Serial.println("[ota] cancel queued");
  } else if (std::strcmp(line, "nodeinfo") == 0) {
    // Broadcast own NodeInfo+key now (instead of waiting for the
    // 300 s / 6 h schedule) so a nearby node can learn our key
    // and DM us.  Goes through the direct queue (TX task radio).
    g_nodeinfo_request = true;  // TX task: channel + primary copy
    Serial.println("[dm] NodeInfo broadcast queued");
  } else if (std::strcmp(line, "pacetest") == 0 ||
             std::strncmp(line, "pacetest ", 9) == 0) {
    // pacetest [n] [interval_ms] | pacetest stop
    // N numbered [[TEST]] chunks on JPEQLITE at a fixed interval
    // for reception-rate counting on the receiving node.  Aborts
    // on EEW (pace_test.hpp).
    const char* args = line[8] == ' ' ? line + 9 : "";
    if (std::strcmp(args, "stop") == 0) {
      PaceRequest req{0, 0, 1};
      if (xQueueSend(g_pace_queue, &req, 0) != pdTRUE)
        Serial.println("[pace] queue full");
    } else {
      jpeq_send::PacePlan plan;
      if (!jpeq_send::parse_pace_args(args, plan)) {
        Serial.println("[pace] usage: pacetest [n=1..100] "
                       "[interval_ms=1000..60000] | pacetest stop");
      } else if (!cfg_snapshot().use_lora) {
        Serial.println("[pace] USE_LORA is off, not starting");
      } else {
        PaceRequest req{plan.total, plan.interval_ms, 0};
        if (xQueueSend(g_pace_queue, &req, 0) == pdTRUE)
          Serial.printf("[pace] queued n=%d interval_ms=%lu\n",
                        plan.total, (unsigned long)plan.interval_ms);
        else
          Serial.println("[pace] queue full");
      }
    }
  } else if (std::strcmp(line, "testall") == 0) {
    testall_command(false);
  } else if (std::strcmp(line, "testall stop") == 0) {
    testall_command(true);
  } else if (std::strcmp(line, "relay") == 0) {
    relay_status_dump();
  } else if (std::strcmp(line, "relaytest") == 0 ||
             std::strncmp(line, "relaytest ", 10) == 0) {
    // Synthetic received packet(s) through the relay engine:
    // fake sender, broadcast, our channel, [[TEST]] text, so a
    // real node in earshot sees the rebroadcasts that pass.
    //   relaytest [id]  one packet, hop 2 (fixed id by default,
    //                   so a second run exercises dedup /
    //                   implicit-ACK cancellation)
    //   relaytest all   the full decision sequence in one drain:
    //                   queued -> cancelled-ours (implicit ACK)
    //                   -> duplicate -> hop-exhausted ->
    //                   next-hop-other -> queued (next_hop=us,
    //                   cleared on TX) -> dm-to-us -> own ->
    //                   queued (broadcast hop3, TX hop2).
    //                   Every decision is logged ([relay] ...).
    bool all = line[9] == ' ' && std::strcmp(line + 10, "all") == 0;
    uint32_t base_id = 0x52454C59;  // "RELY"
    if (line[9] == ' ' && !all)
      base_id = static_cast<uint32_t>(
          std::strtoul(line + 10, nullptr, 0));
    if (all) base_id = esp_random() & 0xFFFFFF00u;  // fresh ids
    auto make_packet = [&](uint32_t to, uint32_t from, uint32_t id,
                           int hop, uint8_t next_hop) {
      jpeq_send::MeshConfig fake = g_send.mesh;
      fake.from_node = from;
      fake.hop_limit = hop;
      auto data =
          jpeq_send::build_data_text("[[TEST]] JPEQLITE relay test");
      auto packet = jpeq_send::build_air_packet(fake, g_send.aes, to,
                                               id, false, data);
      if (packet.size() >= 16) packet[14] = next_hop;
      return packet;
    };
    auto inject = [&](const std::vector<uint8_t>& packet,
                      const char* label) {
      if (packet.empty() || packet.size() > 255) {
        Serial.printf("[relay] relaytest %s build failed\n", label);
        return;
      }
      RxRaw raw;
      raw.len = static_cast<uint16_t>(packet.size());
      raw.rssi = -90;
      raw.snr_x4 = -40;  // -10 dB: short contention delay
      std::memcpy(raw.data, packet.data(), packet.size());
      if (xQueueSend(g_relay_inject_queue, &raw, 0) == pdTRUE)
        Serial.printf("[relay] relaytest injected %s\n", label);
      else
        Serial.printf("[relay] relaytest queue full at %s\n", label);
    };
    const uint32_t kFake = 0x0000FEED;
    const uint32_t kUs = g_send.mesh.from_node;
    uint8_t our_low = static_cast<uint8_t>(kUs & 0xFF);
    uint8_t other_low = our_low == 0x99 ? 0x98 : 0x99;
    if (!all) {
      inject(make_packet(0xFFFFFFFFu, kFake, base_id, 2, 0), "single");
    } else {
      auto base = make_packet(0xFFFFFFFFu, kFake, base_id, 2, 0);
      inject(base, "1/9 base hop2 (expect queued)");
      inject(base, "2/9 same packet (expect cancelled-ours)");
      inject(base, "3/9 same packet (expect duplicate)");
      inject(make_packet(0xFFFFFFFFu, kFake, base_id + 1, 0, 0),
             "4/9 hop0 (expect hop-exhausted)");
      inject(make_packet(0x99887766u, kFake, base_id + 2, 2,
                         other_low),
             "5/9 next_hop=other (expect next-hop-other)");
      inject(make_packet(0x99887766u, kFake, base_id + 3, 2,
                         our_low),
             "6/9 next_hop=us (expect queued, TX hop=1 "
             "next_hop cleared)");
      inject(make_packet(kUs, kFake, base_id + 4, 3, 0),
             "7/9 DM to us (expect dm-to-us)");
      inject(make_packet(0xFFFFFFFFu, kUs, base_id + 5, 3, 0),
             "8/9 from us (expect own)");
      inject(make_packet(0xFFFFFFFFu, kFake, base_id + 6, 3, 0),
             "9/9 broadcast hop3 (expect queued, TX hop=2, "
             "visible on a real node)");
      Serial.println("[relay] relaytest all injected; queued "
                     "relays TX after contention delay, then "
                     "'relay' for counters");
    }
  } else if (line[0]) {
    Serial.println("commands: lat / txstat / satstat / testtx / mailtest / qtest [n] [prio] / qclear / heapstat / shot / "
                   "dmtest <text> / nodes / radio / netstat / netdiag / eewtest / "
                   "cfg / cfg set KEY value / cfg save|load|reset / "
                   "log tail [n] / log clear / log stat / "
                   "ota / ota check [force] / ota apply / ota cancel / "
                   "relay / relaytest [id|all] / nodeinfo / "
                   "pacetest [n] [interval_ms] / pacetest stop / "
                   "testall / testall stop");
  }
}

// Integer fixed-point formatting (0.2.21): float printf pulls
// _dtoa_r, which mallocs; the router coredump of 2026-12-27
// died inside that malloc on a corrupted heap.  These produce
// the same strings for the magnitudes/coordinates/SNR values
// this firmware prints, with no allocation.
static void fmt_tenths(char* buf, size_t n, double v) {
  long long t = llround(v * 10.0);
  long long a = t < 0 ? -t : t;
  std::snprintf(buf, n, "%s%lld.%lld", t < 0 ? "-" : "",
                a / 10, a % 10);
}
static void fmt_snr_x4(char* buf, size_t n, int snr_x4) {
  int a = snr_x4 < 0 ? -snr_x4 : snr_x4;
  std::snprintf(buf, n, "%s%d.%02d", snr_x4 < 0 ? "-" : "",
                a / 4, (a % 4) * 25);
}

static const char* reset_reason_name(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int-wdt";
    case ESP_RST_TASK_WDT: return "task-wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    default: return "unknown";
  }
}

// Panic material: if a coredump from a previous crash sits in
// its flash partition, put its summary (task, PC, cause,
// backtrace head) into the persistent log at boot, so the
// transferred log carries it without a USB extraction.  The
// dump itself is left in place (the next panic overwrites it);
// reset_reason in the boot line says whether this boot is the
// crash's own restart or a later one re-reading the same dump.
static void log_coredump_summary() {
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
  esp_err_t check = esp_core_dump_image_check();
  if (check != ESP_OK) {
    Serial.printf("[boot] coredump none/invalid check=%d\n",
                  static_cast<int>(check));
    persist_logf(LogLvl::kInfo,
                 "[boot] coredump none/invalid check=%d",
                 static_cast<int>(check));
    return;
  }
  esp_core_dump_summary_t summary;
  esp_err_t err = esp_core_dump_get_summary(&summary);
  if (err != ESP_OK) {
    persist_logf(LogLvl::kWarn,
                 "[boot] coredump present, summary FAILED err=%d",
                 static_cast<int>(err));
    return;
  }
  char task[17] = "";
  std::memcpy(task, summary.exc_task, 16);
  char bt[288] = "";
  size_t used = 0;
  uint32_t depth = summary.exc_bt_info.depth;
  if (depth > 16) depth = 16;
  for (uint32_t i = 0; i < depth; ++i) {  // depth capped at 16
    int n = std::snprintf(bt + used, sizeof(bt) - used,
                          "%s%08lx", i ? "," : "",
                          (unsigned long)summary.exc_bt_info.bt[i]);
    if (n < 0) break;
    used += static_cast<size_t>(n);
    if (used >= sizeof(bt)) break;
  }
  Serial.printf("[boot] coredump task=%s pc=%08lx cause=%lu "
                "vaddr=%08lx bt_depth=%lu corrupted=%d bt=%s\n",
                task, (unsigned long)summary.exc_pc,
                (unsigned long)summary.ex_info.exc_cause,
                (unsigned long)summary.ex_info.exc_vaddr,
                (unsigned long)summary.exc_bt_info.depth,
                summary.exc_bt_info.corrupted ? 1 : 0, bt);
  persist_logf(LogLvl::kWarn,
               "[boot] coredump task=%s pc=%08lx cause=%lu "
               "vaddr=%08lx bt_depth=%lu corrupted=%d bt=%s",
               task, (unsigned long)summary.exc_pc,
               (unsigned long)summary.ex_info.exc_cause,
               (unsigned long)summary.ex_info.exc_vaddr,
               (unsigned long)summary.exc_bt_info.depth,
               summary.exc_bt_info.corrupted ? 1 : 0, bt);
#else
  persist_log(LogLvl::kInfo,
              "[boot] coredump disabled in this build");
#endif
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("\nJPEQLITE %s boot (send paths: LoRa/MQTT/Discord, "
                "relay, OTA unsigned/local)\n", kFwVersionText);
  // One line, every boot: panic vs watchdog vs brownout vs a
  // plain restart must be distinguishable from the log alone
  // (2026-12-22 audit).  Housekeep persists the same line.
  Serial.printf("[boot] reset_reason=%d %s\n",
                static_cast<int>(esp_reset_reason()),
                reset_reason_name(esp_reset_reason()));
  {
    // Boot-loop streak (see g_safe_mode): panic/watchdog/
    // software restarts accumulate, power-on/external resets
    // clear.  A streak value outside a sane range means the
    // RTC record is not ours (first boot after flashing).
    esp_reset_reason_t reason = esp_reset_reason();
    if (g_rtc_boot_magic != kRtcBootMagic ||
        g_rtc_boot_streak > 100000) {
      g_rtc_boot_magic = kRtcBootMagic;
      g_rtc_boot_streak = 0;
    }
    if (reason == ESP_RST_POWERON || reason == ESP_RST_EXT ||
        reason == ESP_RST_DEEPSLEEP || reason == ESP_RST_SDIO)
      g_rtc_boot_streak = 0;
    ++g_rtc_boot_streak;
    g_boot_streak = g_rtc_boot_streak;
    g_safe_mode = g_boot_streak >= 4;
    g_deep_safe_mode = g_boot_streak >= 12;
    Serial.printf("[boot] young-boot streak=%lu safe=%d "
                  "deep_safe=%d\n",
                  (unsigned long)g_boot_streak,
                  g_safe_mode ? 1 : 0, g_deep_safe_mode ? 1 : 0);
  }
  if (g_rtc_wdt_magic == kRtcWdtMagic && g_rtc_wdt_task[0]) {
    Serial.printf("[wdt] previous stale task=%s age=%lus "
                  "(RTC record)\n",
                  g_rtc_wdt_task,
                  (unsigned long)g_rtc_wdt_age_sec);
    // Keep the record until a later stale event replaces it;
    // the persisted-state copy is logged in persist_restore().
  }
#if JPEQLITE_OTA_TEST_BAD_HEALTH
  Serial.println("[ota] TEST bad-health build: health gate will "
                 "not observe WiFi/time/radio");
#endif
  Serial.printf("chip=%s flash=%u psram=%u heap=%u\n", ESP.getChipModel(),
                (unsigned)ESP.getFlashChipSize(),
                (unsigned)ESP.getPsramSize(),
                (unsigned)ESP.getFreeHeap());

  // Allocations >= 32 B go to PSRAM (state tables, snapshots,
  // histories, feed-entry vectors, parse churn, send-queue chunk
  // texts); mbedTLS buffers stay internal
  // (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC) and the handshake reserve
  // below protects their contiguous block. Without this, per-cycle
  // parse churn fragments internal RAM until TLS handshakes fail
  // (measured 2026-12-13). Threshold was 64 B until the 2200-chunk
  // queue flood showed ~46 B chunk-text allocations draining
  // internal heap to 652 B free (measured 2026-12-14).
  heap_caps_malloc_extmem_enable(32);
  {
    void* mem = heap_caps_malloc(sizeof(jpeqlite::LogRing<512>),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem) g_log = new (mem) jpeqlite::LogRing<512>();
    void* lmem = heap_caps_malloc(
        sizeof(jpeq_send::LatencyRing<64>),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (lmem) g_lat_ring = new (lmem) jpeq_send::LatencyRing<64>();
    Serial.printf("psram rings: log=%p lat=%p\n", (void*)g_log,
                  (void*)g_lat_ring);
  }
  tls_reserve_acquire();
  Serial.printf("tls reserve=%u heap=%u max=%u\n",
                (unsigned)g_tls_reserve_size,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap());
  // Large non-urgent queues live in PSRAM (2026-12-23 heap
  // work): their storage was ~20 KiB of internal RAM (Discord
  // 2x2 KiB, mail 4x~1.9 KiB, hist 8x640 B, MQTT 8x~420 B,
  // direct/rx/relay-inject ~10 KiB more), the same order as
  // the whole free heap measured on device (25 KiB).  The EEW
  // and router queues stay internal: satellite urgent path,
  // no PSRAM latency or cache-disable interaction.  Fall back
  // to internal allocation if PSRAM creation ever fails.
  auto queue_psram = [](UBaseType_t len, UBaseType_t item) {
    QueueHandle_t q = xQueueCreateWithCaps(
        len, item, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return q ? q : xQueueCreate(len, item);
  };
  g_pipeline_mutex = xSemaphoreCreateMutex();
  g_spi_mutex = xSemaphoreCreateMutex();
  g_lat_mutex = xSemaphoreCreateMutex();
  g_disp_mutex = xSemaphoreCreateMutex();
  // Urgent depth 24 (was 8): +16 x 176 B = 2,816 B internal RAM
  // plus queue bookkeeping, accepted so a burst of EEW/J-L
  // frames is held, not dropped (sat_frame_route.hpp).
  g_eew_queue = xQueueCreate(jpeqlite_sat::kSatUrgentQueueDepth,
                             sizeof(SatLine));
  g_router_queue = xQueueCreate(
      jpeqlite_sat::kSatNormalQueueDepth, sizeof(SatLine));
  g_mqtt_queue = queue_psram(8, sizeof(MqttJob));
  g_rx_queue = queue_psram(8, sizeof(RxRaw));
  // 16: NAK/NodeInfo-request jobs now queue a primary + own copy.
  g_direct_queue = queue_psram(16, sizeof(TxDirect));
  g_dm_mutex = xSemaphoreCreateMutex();
  g_state_mutex = xSemaphoreCreateMutex();
  g_tls_mutex = xSemaphoreCreateMutex();
  g_eew_mutex = xSemaphoreCreateMutex();
  g_ack_mutex = xSemaphoreCreateMutex();
  g_cfg_mutex = xSemaphoreCreateMutex();
  g_log_mutex = xSemaphoreCreateMutex();
  g_ota_mutex = xSemaphoreCreateMutex();
  g_copy_mirror_mutex = xSemaphoreCreateMutex();
  g_copy_health_mutex = xSemaphoreCreateMutex();
  g_held_mutex = xSemaphoreCreateMutex();
  g_relay_mutex = xSemaphoreCreateMutex();
  g_testall_mutex = xSemaphoreCreateMutex();
  g_relay_inject_queue = queue_psram(16, sizeof(RxRaw));
  g_pace_queue = queue_psram(2, sizeof(PaceRequest));
  // 2 x 2 KiB jobs in PSRAM (above); depth stays 2 so a burst
  // of non-urgent copies cannot build a long stale backlog.
  g_discord_queue = queue_psram(2, sizeof(DiscordJob));
  g_mail_queue = queue_psram(4, sizeof(MailJob));
  g_hist_queue = queue_psram(8, sizeof(HistLine));

  mount_littlefs();
  load_runtime_config();
  ota_state_load();
  persist_log(LogLvl::kInfo, "[log] JPEQLITE boot");
  log_coredump_summary();
  bool dict_ok = load_dictionary();
  g_pipeline = new jpeq_lite_integration::Pipeline(
      dict_ok ? &g_dcr_dict : nullptr,
      g_jpeq_dict_ok ? &g_jpeq_dict : nullptr);
  apply_config();
  // Persistent sent-state (2026-12-17): restore dedup/marine/
  // weather state before tasks start so unchanged warnings do
  // not burst-resend after reboot.
  if (g_deep_safe_mode)
    persist_log(LogLvl::kWarn,
                "[boot] deep safe mode: sent-state/DM/state "
                "restore skipped, OTA check early");
  if (!g_deep_safe_mode && g_fs_ready &&
      LittleFS.exists("/sent_state.txt")) {
    File sf = LittleFS.open("/sent_state.txt", "r");
    if (sf) {
      std::string text;
      text.resize(sf.size());
      size_t got = sf.read(
          reinterpret_cast<uint8_t*>(text.data()), text.size());
      text.resize(got); sf.close();
      int n = g_pipeline->restore_state(text);
      Serial.printf("[state] restored %d sent-state entries\n", n);
      persist_logf(LogLvl::kInfo,
                   "[state] restored %d sent-state entries", n);
    }
  }
  if (!dict_ok)
    log_line(jpeqlite::LogLevel::kError, 12,
             "degraded rendering: visible code markers only");

  init_send_config();
  g_node_db.set_our_node(g_send.mesh.from_node);
  g_relay.set_our_node(g_send.mesh.from_node);
  {
    auto cfg = cfg_snapshot();
    g_relay.set_enabled(cfg.enable_relay && cfg.use_lora);
    relay_snapshot_update();
    Serial.printf("[relay] enabled=%d (ENABLE_RELAY=%d USE_LORA=%d)\n",
                  g_relay.enabled() ? 1 : 0, cfg.enable_relay ? 1 : 0,
                  cfg.use_lora ? 1 : 0);
    Serial.printf("[ota] version=%s manifest_url=%s auto_apply=%d\n",
                  kFwVersionText,
                  cfg.ota_manifest_url[0] ? cfg.ota_manifest_url
                                          : "(disabled)",
                  cfg.ota_auto_apply ? 1 : 0);
  }
  if (!jpeq_send::pki_init())
    Serial.println("[dm] PKI key init failed: plain DM only");
  if (!g_deep_safe_mode) {
    dm_load_state();
    persist_restore();
  }
  SPI.begin(kPinSck, kPinMiso, kPinMosi, kPinNss);

  // Health gate only for a pending-verify OTA image.  On an
  // ordinary boot there is nothing to confirm or roll back, and
  // a WiFi outage must not roll back a confirmed image.
  {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (running) {
      std::snprintf(g_ota_running_slot, sizeof(g_ota_running_slot),
                    "%s", running->label);
      esp_ota_get_state_partition(running, &ota_state);
    }
    g_ota_pending_verify =
        ota_state == ESP_OTA_IMG_PENDING_VERIFY;
    Serial.printf("[ota] running slot=%s state=%d pending_verify=%d\n",
                  g_ota_running_slot, (int)ota_state,
                  g_ota_pending_verify ? 1 : 0);
    if (g_ota_pending_verify) {
      g_health_gate = new jpeqlite::HealthGate(
          jpeqlite::kHealthBootOk | jpeqlite::kHealthDictionaryOk |
              jpeqlite::kHealthRadioOk | jpeqlite::kHealthWifiOk |
              jpeqlite::kHealthTimeOk | jpeqlite::kHealthHeapOk,
          millis(),
          JPEQLITE_OTA_TEST_BAD_HEALTH ? 30000 : 300000);
      g_health_gate->observe(jpeqlite::kHealthBootOk);
      if (dict_ok)
        g_health_gate->observe(jpeqlite::kHealthDictionaryOk);
    }
  }

  // WiFi station, power save OFF (EEW latency over battery).
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("WiFi connecting (ps=none) ...\n");

  esp_task_wdt_config_t wdt_cfg = {};
  wdt_cfg.timeout_ms = 30000;
  wdt_cfg.idle_core_mask = (1u << portNUM_PROCESSORS) - 1;
  wdt_cfg.trigger_panic = true;
  if (esp_task_wdt_init(&wdt_cfg) == ESP_ERR_INVALID_STATE)
    esp_task_wdt_reconfigure(&wdt_cfg);

  xTaskCreatePinnedToCoreWithCaps(
      eew_task, "eew", 12288, nullptr, kPrioEew, &g_eew_task_handle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      sat_rx_task, "sat_rx", 8192, nullptr, kPrioSatRx, &g_sat_task_handle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  // Stack sizes raised 2026-12-27 (0.2.21): the last health
  // record before the panic loop showed tx=708, discord=1264,
  // net=1984, sat=2124 free (FreeRTOS units); a PSRAM stack
  // overflow corrupts the neighbouring PSRAM heap and surfaces
  // later as a malloc/lock abort in another task.  PSRAM has
  // room; internal-stack tasks (housekeep/ota) are unchanged.
  // Stacks in PSRAM for tasks that never write flash themselves
  // (a PSRAM-stack task writing flash asserts when the cache is
  // disabled): eew/sat/router/tx/dm/mqtt/discord/display.  This
  // frees ~58 KiB of internal heap for mbedTLS buffers, which
  // need 16 KiB contiguous blocks.  ws/net also use PSRAM stacks
  // (their flash writes are deferred to housekeep via dirty
  // flags); only housekeep keeps an internal stack.
  xTaskCreatePinnedToCoreWithCaps(
      router_task, "router", 12288, nullptr, kPrioRouter, &g_router_task_handle, 1,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      tx_task, "tx", 16384, nullptr, kPrioTx, &g_tx_task_handle, 1,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      dm_task, "dm", 12288, nullptr, kPrioDm, &g_dm_task_handle, 1,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  // One task per EEW WebSocket (simultaneous hold): a blocking
  // reconnect on one route must not delay the other's frames.
  xTaskCreatePinnedToCoreWithCaps(
      ws_p2p_task, "ws_p2p", 12288, nullptr, kPrioWs,
      &g_ws_task_handle, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      ws_wolfx_task, "ws_wolfx", 12288, nullptr, kPrioWs,
      &g_ws_wolfx_task_handle, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      net_task, "net", 16384, nullptr, kPrioNet, &g_net_task_handle,
      1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      mqtt_task, "mqtt", 8192, nullptr, kPrioMqtt, &g_mqtt_task_handle, 1,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      discord_task, "discord", 16384, nullptr, kPrioDiscord, &g_discord_task_handle,
      1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  xTaskCreatePinnedToCoreWithCaps(
      mail_task, "mail", 12288, nullptr, kPrioNet, &g_mail_task_handle, 1,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  // 16 KiB internal stack: at 6144 the log-export batch
  // (MailJob locals, 1776-byte housekeep_file_work frame)
  // plus LittleFS open depth tripped the stack canary at
  // every boot (build-20261217-185046, 2026-12-17).
  xTaskCreatePinnedToCore(housekeep_task, "housekeep", 16384, nullptr,
                          kPrioHousekeep, &g_housekeep_task_handle,
                          1);
  // OTA: internal stack (flash writes), low priority, core 1.
  // 16 KiB: HttpSession::get holds a 2 KiB chunk buffer and the
  // manifest parser recurses; 6 KiB tripped the stack canary on
  // the spare unit at first manifest fetch (2026-12-13).
  if (xTaskCreatePinnedToCore(ota_task, "ota", 16384, nullptr,
                              kPrioNet, &g_ota_task_handle,
                              1) != pdPASS)
    Serial.println("[ota] task create FAILED (internal heap?)");
#if JPEQLITE_TFT_DISPLAY
  touch_cal_load();  // setup stack is internal; display stack is PSRAM
  // 16 KiB PSRAM stack: at 6144 the settings build's 4336-byte
  // display_task frame left too little below it for
  // Serial.printf/draw callees and tripped the stack canary on
  // every boot (2026-12-17; budget in settings_ui.hpp).
  if (xTaskCreatePinnedToCoreWithCaps(
          display_task, "display",
          jpeq_settings::kDisplayTaskStackBytes, nullptr,
          kPrioDisplay, &g_display_task_handle, 1,
          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
    Serial.println("[display] task create FAILED (PSRAM?)");
#endif
  Serial.println("commands: lat / txstat / satstat / testtx / mailtest / qtest [n] [prio] / qclear / heapstat / shot / "
                 "dmtest <text> / nodes / radio / netstat / netdiag / eewtest / "
                 "cfg / cfg set KEY value / cfg save|load|reset / "
                 "log tail [n] / log clear / log stat / "
                 "ota / ota check [force] / ota apply / ota cancel / "
                 "relay / relaytest [id|all] / nodeinfo / "
                   "pacetest [n] [interval_ms] / pacetest stop / "
                   "testall / testall stop");
}

void loop() {
  static bool announced = false;
  if (!announced && WiFi.status() == WL_CONNECTED) {
    announced = true;
    Serial.printf("WiFi connected ip=%s rssi=%d heap=%u psram_free=%u\n",
                  WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(),
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getFreePsram());
    persist_logf(LogLvl::kInfo, "[net] WiFi connected rssi=%d",
                 (int)WiFi.RSSI());
    configTime(9 * 3600, 0, "ntp.nict.jp", "pool.ntp.org");  // JST
  }
  static char line[320];
  static size_t line_len = 0;
  while (Serial.available() > 0) {
    int c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (line_len > 0) {
        line[line_len] = '\0';
        run_contained("serial-command",
                      [&] { serial_command(line); });
        line_len = 0;
      }
    } else if (line_len < sizeof(line) - 1) {
      line[line_len++] = static_cast<char>(c);
    }
  }
  delay(50);
}
