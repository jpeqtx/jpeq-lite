#pragma once
// send_config.example.h -- placeholder only.  Copy to send_config.h
// in this folder and fill in real values locally on the device/PC.
// Never commit send_config.h.  Without it the sketch builds with the
// defaults below and every outlet that needs a secret is disabled
// (and says so on serial and on the TFT).
//
// The MQTT credentials and the Discord webhook URL are YNGMT's:
// they belong in send_config.h on his machine only, never in this
// file or any repository copy.  The channel name/key below are the
// exception: YNGMT stated 2026-12-13 that the key is widely public
// and hardcoding it is fine.

// Meshtastic channel (name decided by YNGMT 2026-12-13; key
// changed EQ== -> AQ== 2026-12-14 because JPEQLITE+EQ== and
// LongFast+AQ== both hash to 0x08, while JPEQLITE+AQ== is 0x18.
// AQ== is the public default key, hardcode approved by YNGMT.
// A send_config.h copied from the old example must be updated to
// AQ== too, or it overrides the sketch default back to EQ==.)
#define JPEQ_MESH_CHANNEL_NAME "JPEQLITE"
#define JPEQ_MESH_CHANNEL_KEY "AQ=="
// Primary channel is the LiteFast preset (BW125/SF9/CR4-5,
// 923.0 MHz, TX 10 dBm within Wio-SX1262 certification); empty
// means the preset name "LiteFast".  Set this only if the
// receiving nodes' primary channel is renamed.  The JPEQLITE
// channel name/key above are unchanged.
#define JPEQ_MESH_PRIMARY_NAME "LiteFast"
// Node number override; 0 = derive from the eFuse MAC (receiver form).
#define JPEQ_NODE_ID 0
#define JPEQ_NODE_LONG_NAME "JPEQLITE"
#define JPEQ_NODE_SHORT_NAME "JPLT"

// MQTT direct uplink (ServiceEnvelope, QoS 0, keepalive 60 s).
// Empty host = disabled.  Topic becomes
//   <prefix>2/e/JPEQLITE/!<node id>
// Required to enable: HOST.  PORT/TLS/TOPIC_PREFIX have working
// defaults below (1883/plain/"msh/JP/"); USER/PASS may stay empty
// only if the broker accepts anonymous connections.  TLS=1 for a
// TLS broker port (usually 8883).  Runtime switches USE_MQTT /
// ENABLE_DISCORD in /config.json default to on.
#define JPEQ_MQTT_HOST ""
#define JPEQ_MQTT_PORT 1883
#define JPEQ_MQTT_TLS 0
#define JPEQ_MQTT_USER ""
#define JPEQ_MQTT_PASS ""
#define JPEQ_MQTT_TOPIC_PREFIX "msh/JP/"

// Discord webhook: the full https://discord.com/api/webhooks/...
// URL.  Empty = disabled.
#define JPEQ_DISCORD_WEBHOOK ""

// MSP2807 TFT on the spare unit (CS=D4, DC=D5, touch CS=D1).
// Set to 0 for a build without the display.
#define JPEQLITE_TFT_DISPLAY 1
// 1 sends ILI9341 INVON if colours come out inverted on the panel.
#define TFT_INVERT 0

// Anomaly notification e-mail (Python ALERT_* names): outage mail
// after 3 consecutive complete R8 fetch failures, one recovery
// mail.  Empty host or recipient = unconfigured (log only).
// Port 465 = implicit TLS; otherwise STARTTLS (never plaintext
// when a user is set).  Real values belong in send_config.h only.
// Required to enable: SMTP_HOST and MAIL_TO.  FROM may stay empty
// (the SMTP user is used); ALERT_MAIL_FROM is accepted as an alias
// when ALERT_SMTP_FROM is empty.  Verify after filling with the
// serial command "mailtest" (one [[TEST]] mail), and MQTT/Discord
// with "testtx" plus "txstat" before/after.
#define ALERT_SMTP_HOST ""
#define ALERT_SMTP_PORT 465  // implicit TLS; 587 STARTTLS failed on device
#define ALERT_SMTP_USER ""
#define ALERT_SMTP_PASSWORD ""
#define ALERT_SMTP_FROM ""
#define ALERT_MAIL_FROM ""
#define ALERT_MAIL_TO ""

// Rotated-log HTTP export to the old JPEQ PC: the generation
// rotation discards is POSTed to the receiver script
// (log-receiver/jpeqlite_log_receiver.py) running on that PC,
// which stores it under its JPEQLITE folder, separate from the
// Python JPEQ folder.  Set HOST to the PC's LAN address (for
// example "<old-pc-lan-address>") to enable; empty host disables HTTP
// and the discarded generation goes by mail attachment instead.
// With HTTP enabled, mail is only the fallback after a full day
// of HTTP failures or a large pending backlog; until a send
// succeeds the log stays pending on the unit.  PORT and PATH
// must match the receiver's --port/--path.  TOKEN is optional:
// when set here it must match the receiver's token; it is a
// credential and belongs in send_config.h only.  Plain HTTP:
// home LAN only, never an internet host.
#define JPEQLITE_LOG_HTTP_HOST ""
#define JPEQLITE_LOG_HTTP_PORT 8765
#define JPEQLITE_LOG_HTTP_PATH "/jpeqlite/log"
#define JPEQLITE_LOG_HTTP_TOKEN ""

// OTA manifest signing key: HMAC-SHA256, 64 lower hex chars
// (32 bytes).  Generate on the old JPEQ PC with
// tools/ota-distribution/sign_manifest.py --genkey, put the same
// value here and in the signer's key file there.  Empty =
// unsigned LAN form.  Credential: send_config.h only.
#define OTA_SIGN_KEY_HEX ""
