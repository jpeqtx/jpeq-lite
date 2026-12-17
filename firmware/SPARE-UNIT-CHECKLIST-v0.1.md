# JPEQLITE 予備機確認チェックリスト v0.1

対象: 予備XIAO ESP32S3 + Wio-SX1262。本番受信機には触らない。
書き込みはYNGMTの操作。チャンネル名は JPEQLITE、キーはYNGMTが
装置/PC側でのみ設定する（ファイルには書かない）。

## 書き込み前の準備

1. `wifi_config.example.h` を `wifi_config.h` に複写し、
   `WIFI_SSID` / `WIFI_PASS` を実値にする（スケッチと同じフォルダ）。
2. Arduino IDEのボード設定: XIAO ESP32S3、PSRAM = OPI PSRAM。
   パーティション表はスケッチフォルダの `partitions.csv` が
   自動で使われる（app 2.125MiB×2、LittleFS 3.625MiB）。
3. 辞書入りLittleFSは、配布の merged イメージ
   （`JPEQLITE-merged-8mb.bin`、8,388,608バイト）を
   esptoolで 0x0 に書くのが最短。IDEからスケッチだけ書いた場合は
   辞書が無いため縮退運転（可視コード表示）になる。

## 起動確認（シリアル115200）

期待される出力の順序:

1. `JPEQLITE boot ...`
2. `chip=ESP32-S3 flash=8388608 psram=8388608 heap=...`
   （PSRAMが8388608でなければPSRAM設定が違う）
3. `dictionary gen a: 5104 entries, 421927 bytes`
   （出なければLittleFS/辞書未投入。`dictionary file missing` の
   場合は merged イメージで書き直す）
4. `WiFi connecting (ps=none) ...`
5. `WiFi connected ip=... rssi=... heap=... psram_free=...`
6. `joined $DCR1 multicast 239.0.0.43:49343`
   （受信機パッチ未適用の間は、ここまでで正常。衛星フレームは
   まだ来ない）

## 動作確認

1. 訓練・試験電文: 受信機側が試験電文を出せる状態になったら、
   `[[TEST]]` 付きで全行に印が付くことを確認する。
2. LoRa送信: SX1262送信は未実装（現スケッチはシリアル出力のみ）。
   JPEQLITEチャンネルでの実送信確認はLoRa実装後。
3. 再起動: 電源を入れ直し、辞書読み込みとWiFi再接続が
   同じ順序で出ること。OTA健康判定が巻き戻しを起こさないこと。

## まだ確認できないもの（未実装）

- TLS WebSocket（P2PQuake/Wolfx）と気象庁取得
- LoRa/MQTT/Discord実送信
- EEW遅延の実機値（Python版との比較は送信実装後）
- 受信機パッチ（$DCR1出口、既定OFF）の適用は
  2026-12-17 DCX試験後・予備機確認・YNGMT承認後
