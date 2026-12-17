# JPEQ Lite（ESP32S3 + SPRESENSE）

ネットワーク経由の情報（P2PQuake / Wolfx / 気象庁）と、SPRESENSE受信機からの
みちびき災危通報（MT43/MT44）を、XIAO ESP32S3 1台で受けて、事前に用意した
辞書と固定テンプレートだけで英語化し、Meshtasticへ送る装置の開発ツリーである。
実行時のAI翻訳・機械翻訳は使わない。送信構文は現行JPEQの形をそのまま使う。

統合の判断・数値・未検証事項は `INTEGRATION-REPORT-v0.1.md` にまとめた。
本書は入口であり、各段階の詳細は各フォルダの文書が正本である。

## 状態（2026-12-13、統合時点）

| 段階 | 内容 | 状態 |
|---|---|---|
| `design/` | アーキテクチャ設計 `architecture-v0.1.md` | 設計。SPRESENSE連携とパーティションは統合報告書で置き換えた |
| `core/` | 辞書バイナリ（JPD1）とMT43/MT44英語描画（C++17、Arduino非依存） | ホスト検証済み。辞書2件合計886,291バイト |
| `net/` | 入力仕様（Python v4.0から抽出）、EEW解析・判定、気象状態表、優先度キュー、健全性 | ホスト検証済み。ネットワーク側の英語文面描画は未実装 |
| `spresense-link/` | 生250ビット封筒 `$DCR1` プロトコル、Lite側パーサ・重複判定・先着判定、受信機パッチ（既定OFF） | ホスト検証済み。受信機への適用は未実施 |
| `ota/` | OTA・健康判定・静穏条件・遅延測定の設計と移植可能モジュール | ホスト検証済み。Arduino接続部は未コンパイル |
| `toolchain/` | スケルトンスケッチとパーティション案 | arduino-cli 1.6.0 + esp32コア4.0.0導入済み。実機向けコンパイル成功（2026-12-13） |
| `firmware/` | 統合スケッチ `JPEQLITE/JPEQLITE.ino`、統合用ヘッダ、結合ホストテスト、要件テスト | XIAO ESP32S3向けコンパイル成功。実機確認は予備機でこれから |
| `firmware/JPEQLITE/src/send/` | LoRa（SX1262自前ドライバ＋Meshtasticパケット構築）/ MQTT（ServiceEnvelope、QoS0）/ Discord（webhook）実送信、EEW遅延計測（LAT行） | ホスト検証済み（send_test 134件）。実送信確認は予備機でこれから。チャンネルJPEQLITE・キーEQ==は公開キーのためハードコード（YNGMT指示） |
| `firmware/JPEQLITE/src/display/` | MSP2807 TFT表示（受信・送信文、東雲14ドット） | コンパイル成功（表示込みアプリ1,466,352バイト、表示なし1,255,628バイト）。実機確認は予備機でこれから |

本番受信機・本番辞書・稼働中のPython版JPEQには触れていない。

## ホストテストの実行

いずれもこのフォルダ（`lite-esp32s3/`）を起点とする。Arduinoツールチェーンは不要。

```bash
# core: C++描画テスト81件 + 辞書変換器テスト5件
# （build/ を作り、元JSONが新しい場合は data/ の辞書も再生成する）
cd core && make test && cd ..

# core: Python参照実装との差分ファズ（600件×2シード）
cd core && python3 tests/differential_fuzz.py 20261213 600 && cd ..
cd core && python3 tests/differential_fuzz.py 20261214 600 && cd ..

# core: EEW描画+ガードのホスト実測
cd core && make bench && cd ..

# net: 152件（ASan/UBSan付き）
sh net/run_tests.sh

# net描画: 64件 / net電文パーサ・経路間キー: 64件（ASan/UBSan付き）
sh net/run_render_tests.sh
sh net/run_parse_tests.sh

# spresense-link: 78件
g++ -std=c++17 -Wall -Wextra -Ispresense-link/include \
  spresense-link/tests/test_dcr_link.cpp -o /tmp/test_dcr_link
/tmp/test_dcr_link

# ota: 119件
sh ota/run_tests.sh

# 統合: 全移植可能モジュールを1バイナリにリンクした結合テスト60件
# （合成衛星フレーム→重複判定→先着判定→描画→ガード→分割→キュー）
sh firmware/run_host_test.sh

# 要件: 上げ下げ送信・先着採用・重複禁止 37件
sh firmware/run_requirements_test.sh

# 経路間重複抑制: 衛星⇔ネット両順序・上げ下げ・取消 68件
# （方式と限界は net/dedup-gap-resolution-v0.1.md）
sh firmware/run_cross_dedup_test.sh

# 送信経路: LoRa/MQTT/Discord/SX1262/遅延/振り分け/表示フォント134件
sh firmware/run_send_test.sh

# EEW処理核のホスト模擬（描画→ガード→分割→キュー→パケット構築）
sh firmware/run_latency_bench.sh

# 実行時設定（/config.json）とログ永続化・ログHTTP送信の核: 313件
sh firmware/run_config_log_test.sh

# 旧JPEQ PC側のログ受信スクリプト（標準ライブラリのみ）: 8件
cd log-receiver && python3 -m unittest test_jpeqlite_log_receiver && cd ..
```

回転で捨てるログ世代は、旧JPEQ PCのJPEQLITEフォルダへHTTPで
直接送って全て保存する（受信側は `log-receiver/`、配置と
機体側設定はそのREADME）。メール添付は長期不達時の予備経路
である。

統合時点の再実行結果は `INTEGRATION-REPORT-v0.1.md` 第7節に記録した。

## 統合スケッチの組み立て（実機向け、未コンパイル）

```bash
# 1. 移植可能モジュールをスケッチ内へ複写する（生成物、.gitignore済み）
sh firmware/sync_modules.sh

# 2. WiFi設定を置く（実値はコミットしない）
cp firmware/JPEQLITE/wifi_config.example.h firmware/JPEQLITE/wifi_config.h
#    wifi_config.h の WIFI_SSID / WIFI_PASS を実値に書き換える

# 3. arduino-cli 導入後（toolchain/README.md の手順、承認待ち）
#    FQBN: esp32:esp32:XIAO_ESP32S3
#    パーティション表は firmware/JPEQLITE/partitions.csv
#    （統合報告書第2節の配置。ビルダが拾うかは初回コンパイルで確認する）
```

辞書はLittleFSの `/dict/a/dcr_dict.dict`（生成物 `core/data/dcr_dict.bin` の
内容を `.dict` 名で置く）と `/dict/b/` の2世代を持ち、`/dict/active.txt` の
`a` / `b` で現行世代を示す。理由は統合報告書第3節。

## ファイル地図

```
lite-esp32s3/
  README.md                        本書
  INTEGRATION-REPORT-v0.1.md       統合報告書（判断・算術・未検証・決定事項）
  design/architecture-v0.1.md      全体設計（連携方式と配置は報告書で更新）
  core/
    include/jpeq_lite/             dictionary.hpp / render.hpp
    src/                           dictionary.cpp / render.cpp
    tools/compile_dict.py          JSON辞書→JPD1バイナリ変換（往復検証付き）
    data/                          dcr_dict.bin / jpeq_dict.bin / manifest.json
    tests/                         test_render.cpp ほか
  net/
    inputs-spec-v0.1.md            入力仕様（Python v4.0の行番号付き抽出）
    audit-v0.1.md                  バグ探し監査ノート
    include/jpeq_lite/             eew.h / weather_state.h / send_queue.h /
                                   health.h / net_config.h / transport.h
    src/                           上記の実装 + json_min.cpp
    tests/test_main.cpp
  spresense-link/
    protocol-v0.1.md               $DCR1 プロトコル設計
    receiver-change-design.md      受信機側変更設計（既定OFF、承認待ち）
    patches/                       DcReportManagerTx.ino へのパッチ
    include/dcr_link.hpp           パーサ・復号・重複判定・先着判定・健全性
    tests/test_dcr_link.cpp
  ota/
    ota-design-esp32-v0.1.md       OTA・監視回復・遅延測定の設計
    partitions-8mb.csv             段階時点の配置案（統合配置は報告書）
    include/jpeqlite/              manifest.hpp / health.hpp / sha256.hpp /
                                   log_ring.hpp / latency_stats.hpp
    src/                           上記の実装
    arduino/ota_glue_arduino.hpp   Arduino接続部（未コンパイル）
    tests/test_ota_modules.cpp
  toolchain/
    README.md                      arduino-cli導入手順と未実測箇所
    JPEQLITESkeleton/              骨格スケッチ
    partitions.csv                 段階時点の配置案（統合配置は報告書）
  firmware/
    JPEQLITE/JPEQLITE.ino          統合スケッチ骨格（未コンパイル）
    JPEQLITE/partitions.csv        統合パーティション表
    JPEQLITE/wifi_config.example.h WiFi設定の雛形（プレースホルダのみ）
    JPEQLITE/src/pipeline.hpp      統合用: 受信→描画→ガード→キュー
    JPEQLITE/src/spec_from_dcr.hpp 統合用: 衛星復号結果→描画入力の写像
    JPEQLITE/src/vendor/           sync_modules.sh の生成物（複写）
    sync_modules.sh                段階モジュールをスケッチ内へ複写
    host_test.cpp                  結合ホストテスト
    run_host_test.sh               結合テストのビルドと実行
```

## 守る前提

- 英語は辞書と固定テンプレートだけで決定的に生成する。
- 未知・未英訳・予約コードは可視の固定形で保持し、落とさない。
- 送信直前の日本語最終ガードはEEWを含め遮断も遅延もしない。
- EEW経路ではフラッシュ書き込みとネットワーク待ちをしない。
- J-ALERTは衛星（MT44）を主経路とし、Yahooページの取得はLiteでは行わない。
- 認証情報はコードにも辞書にも置かない。WiFiは `wifi_config.h` 方式。

## 表示まわりの教訓（2026-12-13、実機写真で発覚）

自作表示ドライバは実機で文字化けと上下ちらつきを起こした。ASCII
フォント表は実機未確認の DcReportManagerTx.ino v1.14 から写した
もので、実機確認済み Msp2807Test.ino の FONT と41字形中18字形が
違っていた。表示コードは、配布前に必ず実機確認済みの参照と
差分を取ること。ホストでのコンパイル成功は表示の検証ではない。
現在は Adafruit ILI9341/GFX/BusIO を src/display/adafruit/ に
同梱して使う（来歴は同フォルダの README-vendored.md）。

## 謝辞

- yakitamaさん
- だて_dateさん
