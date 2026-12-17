// Public endpoint defaults extracted from the Python JPEQ Config class
// (jpeq_tx_yakitama_40.py, Config defaults; in Python these can be
// overridden by data/config.json via Config.load_defaults, so on the ESP32
// they are defaults only and may be overridden by the firmware config).
// No credentials here. Wi-Fi: wifi_config.h scheme (WIFI_SSID/WIFI_PASS).
// Discord webhook URL / MQTT credentials: firmware-side placeholders only.
#pragma once

namespace jpeq_lite {
namespace endpoints {

// P2PQuake WebSocket (Config.WS_URL, line 197)
inline constexpr const char* kP2pQuakeWs = "wss://api.p2pquake.net/v2/ws";
// Wolfx JMA EEW WebSocket (Config.WOLFX_WS_URL, line 198)
inline constexpr const char* kWolfxWs = "wss://ws-api.wolfx.jp/jma_eew";
// Wolfx earthquake list (redundancy; the API has no jma_eq
// WebSocket type).  HTTP poll: Lite cannot hold a third TLS
// socket for wss://ws-api.wolfx.jp/jma_eqlist.
inline constexpr const char* kWolfxEqList =
    "https://api.wolfx.jp/jma_eqlist.json";
// P2PQuake history REST (hard-coded in _fetch_history, line 7372)
inline constexpr const char* kP2pQuakeHistory = "https://api.p2pquake.net/v2/history";

// JMA developer XML feeds (Config lines 226-228)
inline constexpr const char* kJmaExtraXml =
    "https://www.data.jma.go.jp/developer/xml/feed/extra.xml";
inline constexpr const char* kJmaExtraLongXml =
    "https://www.data.jma.go.jp/developer/xml/feed/extra_l.xml";
inline constexpr const char* kJmaEqvolXml =
    "https://www.data.jma.go.jp/developer/xml/feed/eqvol.xml";
// In-force volcano warning list for startup seeding (Lite only;
// Python does not fetch it).
inline constexpr const char* kJmaVolcanoWarningJson =
    "https://www.jma.go.jp/bosai/volcano/data/warning.json";

// JMA warning R8 JSON, per office code (hard-coded in _fetch_r8_json, line 4040)
inline constexpr const char* kJmaR8Format =
    "https://www.jma.go.jp/bosai/warning/data/r8/%s.json";
// Tsunami multi-language JSON fallback (hard-coded, line 1699)
inline constexpr const char* kJmaTsunamiJson =
    "https://www.data.jma.go.jp/multi/data/VTSE41/warning.json";
// J-ALERT Yahoo page (Config.JALERT_YAHOO_URL, line 243)
inline constexpr const char* kJalertYahoo =
    "https://emergency-weather.yahoo.co.jp/weather/jp/jalert/";

}  // namespace endpoints

namespace intervals {
// Seconds. Sources: Config defaults and _periodic_loop (line 7591).
inline constexpr int kWsBackoffInitSec = 3;    // WS_BACKOFF_INIT
inline constexpr int kWsBackoffMaxSec = 30;    // WS_BACKOFF_MAX
inline constexpr int kWsPingSec = 30;          // websockets.connect ping_interval
inline constexpr int kWeatherPollSec = 60;     // _periodic_loop last_diff_fetch
inline constexpr int kXmlExtraLongSec = 600;   // extra_l.xml catch-up cadence
inline constexpr int kVolcanoPollSec = 60;
inline constexpr int kRiverPollSec = 60;
inline constexpr int kMegaquakePollSec = 60;
inline constexpr int kTsunamiFallbackSec = 120;  // TSUNAMI_FALLBACK_INTERVAL_SEC
inline constexpr int kJalertPollSec = 10;        // JALERT_POLL_INTERVAL_SEC
inline constexpr int kJalertBackoffMaxSec = 60;  // _jalert_polling_loop
inline constexpr int kTyphoonScheduleHours = 3;  // 0,3,6,...,21 JST in _periodic_loop
}  // namespace intervals
}  // namespace jpeq_lite
