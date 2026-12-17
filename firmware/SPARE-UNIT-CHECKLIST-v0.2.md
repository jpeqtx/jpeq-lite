# JPEQLITE 予備機確認チェックリスト v0.2

対象: 予備XIAO ESP32S3 + Wio-SX1262 + MSP2807 TFT。本番受信機には
触らない。書き込みはYNGMTの操作。チャンネル名は JPEQLITE、キー
AQ== は公開キーのためスケッチにハードコード済み（YNGMT指示
2026-12-13、キーは2026-12-14にEQ==から変更。JPEQLITE+EQ==は
LongFast+AQ==と同じハッシュ0x08に衝突するため。AQ==では0x18）。WiFiは wifi_config.h、MQTT/Discordの認証情報は
send_config.h にのみ書く（どちらもリポジトリに入れない）。

v0.1からの変更: LoRa/MQTT/Discord実送信、EEW遅延計測（LAT行）、
TFT表示、シリアルコマンド（lat / txstat / testtx）を追加。

## ピン配線（予備機）

| 機能 | ピン |
|---|---|
| SX1262 SCK / MISO / MOSI | GPIO7(D8) / GPIO8(D9) / GPIO9(D10) |
| SX1262 NSS(CS) / DIO1 / RESET / BUSY | GPIO41 / GPIO39 / GPIO42 / GPIO40 |
| SX1262 アンテナスイッチ | GPIO38（HIGH=受信、LOW=送信） |
| TFT CS / DC | GPIO5(D4) / GPIO6(D5) |
| TFT RESET / バックライトLED | 3V3固定（ソフトウェアリセット） |
| TFT SDI / SCK / SDO | D10 / D8 / D9（SX1262とSPI共有、CS別） |
| TFT VCC / GND | 受信機の実証配線どおり（Msp2807Test.ino: VCC=5V） |
| タッチ T_CS | GPIO2(D1) HIGH固定（Liteでは未使用、T_IRQ未接続） |
| 予約（未使用） | D0(GPIO1)・D2(GPIO3)・D3(GPIO4) は受信機のLED位置。D6/D7はUART分岐用に空ける |

## 書き込み前の準備

1. `wifi_config.example.h` を `wifi_config.h` に複写し、
   `WIFI_SSID` / `WIFI_PASS` を実値にする（スケッチと同じフォルダ）。
2. MQTT/Discordを使う場合のみ、`send_config.example.h` を
   `send_config.h` に複写し、ブローカー・認証情報・webhook URLを
   実値にする。空のままならその送信先は無効になり、起動ログと
   TFTに OFF と出る。チャンネル名/キーは既定で入っている。
3. Arduino IDEのボード設定: XIAO ESP32S3、PSRAM = OPI PSRAM。
   パーティション表はスケッチフォルダの `partitions.csv` が
   自動で使われる（app 2.125MiB×2、LittleFS 3.625MiB）。
   外部ライブラリは不要（RadioLibも使わない自前ドライバ）。
4. 辞書入りLittleFSは、配布の merged イメージを esptoolで 0x0 に
   書くのが最短。IDEからスケッチだけ書いた場合は辞書が無いため
   縮退運転（可視コード表示）になる。
5. TFTなしで使う場合は send_config.h で `JPEQLITE_TFT_DISPLAY 0`。
   色が反転して見える場合は `TFT_INVERT 1`。

## 起動確認（シリアル115200）

期待される出力の順序:

1. `JPEQLITE boot (send paths: LoRa/MQTT/Discord)`
2. `chip=ESP32-S3 flash=8388608 psram=8388608 heap=...`
   （PSRAMが8388608でなければPSRAM設定が違う）
3. `dictionary gen a: 5104 entries, 421927 bytes`
   （出なければLittleFS/辞書未投入）
4. `[send] node=!xxxxxxxx channel=JPEQLITE hash=0x18 freq=923.375 MHz key=set mqtt=... discord=...`
   （hashはキーAQ==での値。mqtt/discordは設定しなければ disabled）
5. `WiFi connecting (ps=none) ...` の後
   `WiFi connected ip=... rssi=... heap=... psram_free=...`
6. `[lora] SX1262 ready freq=923375000 Hz SF11 BW250000 sync=0x2b power=13 dBm`
   （出ずに `[lora] SX1262 init failed at ...` の場合はWio-SX1262の
   B2B接続を確認。60秒ごとに再試行する。LoRaが無くても
   MQTT/Discordは動く）
7. `[display] MSP2807 ready (320x240 landscape)`（TFT有効時）
8. `joined $DCR1 multicast 239.0.0.43:49343`
   （受信機パッチ未適用の間は衛星フレームはまだ来ない）
9. `commands: lat / txstat / testtx`
10. 起動約20秒後、キューが空なら NodeInfo 送信:
    `[tx] NodeInfo OK id=...`（以後3時間ごと）

## TFT画面（320x240横向き）

- 起動直後: タイトル帯 `JPEQLITE` と時刻（NTP前は `U+分:秒`）、
  状態行 `WiFi:OK <IP> LoRa:OK MQTT:OFF Discord:OFF`（設定次第）、
  チャンネル行 `ch=JPEQLITE hash=0x18 923.375MHz !xxxxxxxx`、
  RX欄 `RX -` / `(waiting)`、TX欄 `TX -` / `(waiting)`、
  下段に送信カウンタ。
- 受信時: RX欄に `RX 時刻 SAT MT43 Dc1 QUEUED` のような見出しと
  受信要約（衛星フレーム／EEW・地震の出典とID。DMは受信文そのもの）
  が出る。送信電文はRX欄に出さない（TX欄のみ）。重複・抑止は DUP /
  SUPPRESSED と表示される。EEW受信でタイトル帯が黄色、
  J-ALERTで赤になる。
- 送信時: TX欄に `TX 時刻 prio1 LoRa:OK MQTT:Q Discord:Q id=...`
  と送信した英語文が出る。MQTT/Discord未設定なら OFF。
- 表示は送信完了後に最低優先度タスクで描く。EEW処理中は描画を
  止めるため、表示がEEW送信を遅らせることはない。

## 動作確認

1. シリアルで `testtx` と打つ: `[[TEST]] JPEQLITE send path test`
   が緊急優先度で送信される。期待:
   - `[tx 時刻 prio=1 kind=1 id=... lora=OK mqtt=... discord=... cad_ms=...] [[TEST]] JPEQLITE send path test`
   - `LAT seq=1 kind=TEST t0_t1_us=... tq_t3_us=... t3_t4_us=... cad_us=... t0_t4_us=... t0_t4_nocad_us=... t4_t5_us=... id=...`
   - TFTのTX欄に同じ文、タイトル帯が黄色になる。
   - JPEQLITEチャンネルを設定したMeshtastic機で受信できること。
     MQTT設定時は同じ文が同じpacket_idで届き、二重表示しないこと。
     Discord設定時はwebhook先に同じ文が届くこと。
2. `lat` で遅延記録の一覧と `LATSTATS ...`（中央値・p95）が出る。
   EEW/J-ALERT受信時はLAT行がその場で1行出るので、その行を
   貼って報告できる。
3. `txstat` で送信カウンタ・キュー深さ・ヒープが出る。
4. 訓練・試験電文: 受信機側が試験電文を出せる状態になったら、
   `[[TEST]]` 付きで全行に印が付くことを確認する。RX欄の見出しと
   TX欄の英語文、LAT行（kind=EEW/JALERT）を突き合わせる。
5. 通常文の送信中にEEWが来た場合: 送信中の1パケットが終わり
   次第EEWが先に送られ、通常文の待ち時間（12秒）を待たないこと。
6. 再起動: 電源を入れ直し、辞書読み込み・WiFi再接続・SX1262
   初期化・TFT表示が同じ順序で出ること。OTA健康判定が巻き戻しを
   起こさないこと。

## まだ確認できないもの（未実装・未検証）

- TLS WebSocket（P2PQuake/Wolfx）と気象庁取得（ネットワークEEWの
  入口 `offer_network_eew_timed()` と遅延計測は用意済み）
- LoRa受信（DMのACK追跡、チャンネル受信）。DM送信は宛先付きで
  送るが、到達確認と再送はまだ無い
- MQTT/Discordの実接続（YNGMTの認証情報・webhookを入れてから）
- EEW遅延の実機値とPython版との比較（LAT行がその材料になる）
- 受信機パッチ（$DCR1出口、既定OFF）の適用は
  2026-12-17 DCX試験後・予備機確認・YNGMT承認後

## TFTスクリーンショット（2026-12-13追加）

シリアルで `shot` と送ると、表示タスクがEEW処理中でないときに
影フレームバッファ（PSRAM 320x240 RGB565）を
`SHOT-BEGIN w=320 h=240 fmt=rgb565-rle bytes=... crc32=...` から
`SHOT-END` まで、RLE圧縮＋base64で出力する。変換は
`firmware/shot_to_png.py <キャプチャ.txt> <出力.png>`。
期待出力: `[shot] queued` の後に SHOT-BEGIN〜SHOT-END。

## DMクエリ確認（2026-12-13追加）

シリアルコマンド追加: `dmtest <text>`（疑似DMで解析→返信キュー
投入を確認。例 `dmtest #VOL` → `[[VOLCANO WR]] No active volcano
warnings`）、`nodes`（鍵保持数・履歴件数）、`radio`（SX1262状態。
RX中は status=0x52）。`txstat` に DMSTAT 行が追加。
実ノードからのDM確認はLoRa送信（CAD/DIO1）解消後。
詳細は DM-QUERY-REPORT-v0.1.md。
