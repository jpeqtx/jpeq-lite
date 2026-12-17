# JPEQ Lite 辞書の単体差し替え（シリアル経由）v0.1

作成: 2026-12-14。対象: 予備機（XIAO ESP32S3 + Wio-SX1262 +
MSP2807）。本番受信機・Python JPEQには触れない。

## なぜこの経路か

- 記録的短時間大雨情報の英語短縮（"Record-breaking heavy rain"）
  を入れた dcr 辞書は再生成済みだが、LittleFSイメージの書換えは
  `/config.json`・状態・ログ・ノードDBを消すため、予備機へ反映
  できていなかった（PARITY-GAPS 追補6の5）。
- 辞書OTAはマニフェスト経由の配布・署名の判断待ちで、現行の
  マニフェスト検証は辞書エントリを含むものを拒否する。判断を
  先取りしないため、運用者が既に使っているUSBシリアルから
  1ファイルだけを送る経路にした。ネットワークも配布ホストも
  要らない。
- 配置はOTA設計どおりの2世代（`/dict/a/`、`/dict/b/`、
  `/dict/active.txt`）をそのまま使う。将来の辞書OTAは同じ
  世代切替ロジック（`src/dict/dict_upload.hpp` の commit）を
  共有できる。

## 仕組み

1. 送信バイト列は機器のRAM（PSRAM）にだけ溜まる。`dict end`
   まではフラッシュに一切触らない。途中切断・中止・破損では
   現行辞書も他ファイルも変わらない。180秒無通信で破棄される。
2. commit（housekeepで実行。EEW対応中は待つ）:
   - 全体のSHA-256照合とJPD1自己点検（内部CRC・構造・名前空間
     が `dcr`/`jpeq` と一致すること）。
   - 非現行世代へ一時ファイル経由で書き、もう一方の辞書を現行
     世代から複写して世代を対として完成させる（現行に無い
     辞書は、非現行世代に残る古い複写を消して復活させない。
     複写した jpeq が壊れていれば落として続行し、複写した
     dcr が壊れていれば切替を拒否する）。
   - 書いたファイルをフラッシュから読み戻して再検証
     （SHA-256＋自己点検）してから、`/dict/active.txt` を
     一時ファイル＋renameで差し替える。旧世代はそのまま残り、
     `dict rollback` で戻せる（戻す側も再検証してから）。
3. 稼働中の辞書は起動時にPSRAMへ読んだ複写なので、切替後は
   再起動で反映される。`dict reboot` は送信キューが空でないと
   拒否し（`force` で上書き可）、設定・DM履歴・ノードDB・状態・
   ログをフラッシュへ書き出してから再起動する。
4. 更新が書くのは `/dict/` 配下だけ。`/config.json`、
   `/state/*`、`/log/*`、`/ota_state.json` は書込みで開かない
   （ホストテストが全変更パスを監査して証明する）。

## 手順（Surfaceから）

前提: この機能を含むファームウェアが予備機に入っていること
（初回だけは通常の書き込みが要る。辞書・設定・状態は通常の
アプリ書き込みでは消えない）。

```bash
cd ~/Documents/Arduino/JPEQLITE   # スケッチ配置に合わせる
# 状態確認（現行世代・両辞書のSHA-256・設定/状態ファイルの
# SHA-256が並ぶ）
python3 push_dict.py --port /dev/ttyACM1 --stat-only

# dcr辞書を差し替え（送信→切替→再起動→起動バナーと再statで
# 照合まで自動。所要は数分。チャンクは160バイト、停止・待機方式）
python3 push_dict.py --port /dev/ttyACM1 --kind dcr \
    /path/to/dcr_dict.bin

# jpeq辞書も同様（必要なときだけ）
python3 push_dict.py --port /dev/ttyACM1 --kind jpeq \
    /path/to/jpeq_dict.bin

# 戻す（前世代へ切替＋再起動）
python3 push_dict.py --port /dev/ttyACM1 --rollback
```

- 辞書ファイルは生成物 `core/data/dcr_dict.bin` /
  `jpeq_dict.bin` の内容そのもの（機器内では `.dict` 名）。
  ツールは送信前にJPD1形式・内部CRC・名前空間を検査し、
  `--kind` と合わないファイルは送らない。
- `--no-reboot` は世代切替だけ行い、再起動を後回しにする
  （稼働中の辞書は旧いまま。後で `dict reboot`）。
- 失敗したら `--abort` で途中状態を捨てる。現行辞書は
  `DICTOK` が出るまで一切変わっていない。

## 生存の証明（ツールが自動照合する）

- 差し替え前後の `dict stat` を比較し、次を要求する:
  1. 現行世代が変わり、対象辞書のSHA-256が手元ファイルと一致。
  2. `/config.json` のSHA-256が前後で同一（無い場合は両方無い）。
  3. `/state/state_store.txt`、`/state/dm_history.txt`、
     `/state/nodes.txt`、`/ota_state.json` が消えていない
     （再起動前の状態書き出しでハッシュ自体は変わり得るため、
     同一性ではなく存在を見る。内容の復元は起動バナーの
     `[state] restored ...` と `[dm] history ... nodes=...`、
     `[cfg] loaded /config.json applied=...` で目視確認する）。
  4. 起動バナーに `dictionary gen <新世代>: ... entries` が出る。
- ログは通常運転でも追記されるためハッシュ対象にしない。
  `log tail` で再起動前後の行が連続していることを見る。

## シリアルコマンド（手動確認用）

```
dict stat
dict begin dcr <size> <sha256hex>
dict data <seq> <crc32hex8> <base64>   # 160バイト/チャンク
dict end                               # housekeepでcommit
dict abort
dict rollback
dict reboot [force]
dict help
```

応答はすべて `DICT` で始まる行（`DICTREADY` / `DICTACK <次seq>` /
`DICTQUEUED` / `DICTOK ...` / `DICTERR ...` / `DICTSTAT` /
`DICTFILE` / `DICTSTATEND` / `DICTREBOOT`）。通常のログ行と
混ざっても判別できる。ACK喪失時は同じチャンクを再送すれば
機器が再ACKする（二重追加しない）。

## 検証

- `run_dict_upload_test.sh`: 中核ロジックのホストテスト
  （フレーミング、チャンクCRC/順序/重複、SHA不一致・名前空間
  不一致の拒否、部分送信・中止・時間切れでフラッシュ無変更、
  commit途中の書込み/rename/複写失敗と読み戻し破損で現行世代
  無傷＋再試行可能、世代交互切替、rollback、`/dict/` 外への
  書込みが無いことの監査）。
- `python3 -m unittest test_push_dict`: ホストツールのテスト
  （JPD1検査、偽機器への全送信、ACK喪失・CRCエラー再送、
  前後比較の検出）。
- 実機確認は未実施（配置・書き込みは親作業）。初回実機では
  `--stat-only` → dcr送信 → バナーと `dict stat` の照合、
  `cfg` の値、`log tail` の連続性を見ること。
