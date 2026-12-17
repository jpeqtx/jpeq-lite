# JPEQ Lite MQTT/Discord/異常メール 設定投入と実送信確認手順 v0.1

2026-12-14 07:33 JST更新: Surface `~/Documents/Arduino/JPEQLITE/`
に `send_config.h` を作成し、MQTT公開ブローカー
（mqtt.meshtastic.org:1883、公開ユーザー、msh/JP/）を充填、
予備機で実接続・testtx実送信・独立購読到達を確認済み。
Discord/異常メールは未設定で OFF のまま。
実接続確認は下記の記入後にのみ可能。本番 Python JPEQ・本番
受信機には触れない。予備機のみ（Surface では `/dev/ttyACM1`
として見えていることがある。書き込み前に実デバイスを確認）。

## 1. 記入（YNGMT、Surface 上のみ）

```sh
cd ~/Documents/Arduino/JPEQLITE
cp send_config.example.h send_config.h
# エディタで send_config.h の下記を記入する。
# send_config.h はリポジトリへ入れない。値をチャットへ貼らない。
```

記入する項目（必須／既定でよいもの）:

1. MQTT: `JPEQ_MQTT_HOST`（必須）。`JPEQ_MQTT_PORT`（既定
   1883、TLS なら通常 8883）、`JPEQ_MQTT_TLS`（既定 0、TLS
   ブローカーなら 1）、`JPEQ_MQTT_USER` / `JPEQ_MQTT_PASS`
   （匿名可のブローカーなら空のままでよい）、
   `JPEQ_MQTT_TOPIC_PREFIX`（既定 `msh/JP/`。トピックは
   `<prefix>2/e/JPEQLITE/!<node id>` になる）。
2. Discord: `JPEQ_DISCORD_WEBHOOK`（必須。webhook URL 全体）。
3. 異常メール: `ALERT_SMTP_HOST` と `ALERT_MAIL_TO`（必須）。
   `ALERT_SMTP_PORT`（既定 587。465 は暗黙 TLS、それ以外は
   STARTTLS）、`ALERT_SMTP_USER` / `ALERT_SMTP_PASSWORD`、
   `ALERT_SMTP_FROM`（空なら SMTP ユーザーを使用。
   `ALERT_MAIL_FROM` も別名として受け付ける）。

実行時スイッチ `USE_MQTT` / `ENABLE_DISCORD`（LittleFS
`/config.json`）は既定 ON。過去に OFF へ変えていたら
シリアルで `cfg` を見て戻す。

注意: MQTT の TLS と Discord の HTTPS は現状サーバ証明書を
検証しない（`setInsecure`。コード内コメントに明記）。異常
メールの SMTP は内蔵 CA バンドルで検証する。

## 2. コンパイル・書き込み（予備機のみ）

```sh
cd ~/Documents/Arduino/JPEQLITE
~/.local/bin/arduino-cli compile \
  --fqbn esp32:esp32:XIAO_ESP32S3:PSRAM=opi \
  --output-dir /tmp/jpeqlite-build .
ls -l /dev/ttyACM*   # 予備機のデバイスを確認してから
~/.local/bin/arduino-cli upload \
  --fqbn esp32:esp32:XIAO_ESP32S3:PSRAM=opi \
  --port /dev/ttyACM1 --input-dir /tmp/jpeqlite-build .
```

LittleFS（辞書・状態・設定・ログ）は書き換えない。

## 3. 実送信確認（シリアル 115200）

1. 起動ログ: `[send] ... mqtt=<host> discord=set` と
   `[mqtt] connected ... topic=...` が出ること。MQTT が
   つながらない場合は `[mqtt] CONNACK rc=<n>`（認証・設定）
   か `[mqtt] connect failed`（到達性）で切り分ける。
2. `txstat` で `mqtt_up=1`、`mqtt_pub` / `discord_ok` の
   現在値を控える。
3. `testtx`（`[[TEST]] JPEQLITE send path test` を
   LoRa/MQTT/Discord へ送る）。同一文面の重複抑制で
   `[testtx] not queued` になる場合は少し待って再実行。
4. 数秒後に `txstat` を再実行し、`mqtt_pub` と
   `discord_ok` がそれぞれ増えていること、
   `discord_fail` が増えていないことを確認する。
   Discord 側チャンネルに `[[TEST]]` 投稿が届くこと、
   MQTT 側（購読側ノード／ブローカー）で JPEQLITE
   チャンネルのパケットが見えることも確認する。
5. `mailtest`（`[[TEST]]` 異常メールを実 SMTP 経路で
   1 通送る）。`[mailtest] queued` の後に `[mail] sent`
   が出て、`ALERT_MAIL_TO` 宛に届くことを確認する。
   未設定なら `[mailtest] not configured` と出る。
   失敗時は `[mail] connect failed` / `[mail] failed
   code=<n>` で切り分ける。
6. `log tail 30` で `[mqtt] connected`、`[discord] POST
   ok`、`[mail] sent` が永続ログにも残ることを確認する。

## 検証済み／未検証（2026-12-14）

- 検証済み: ホストテスト send 185 件・smtp 40 件（失敗 0）。
  MQTT の CONNECT/PUBLISH 符号化は公開テストブローカー
  （test.mosquitto.org、試験専用トピック、Surface から）で
  購読側までバイト一致で到達（PASS）。コンパイル成功
  （2,025,888 バイト、`mailtest` 入り）。`send_config.h`
  不在でもビルドでき全経路 OFF になる。
- 未検証: YNGMT のブローカー・webhook・SMTP への実接続
  （設定未投入のため）。Discord 実 POST、異常メール実送信、
  TLS ブローカー接続は記入後の上記手順で確認する。
