# Python JPEQ EEWレイテンシ基準値 v0.1（JPEQ Lite受け入れ比較用）

測定日: 2026-12-13。生産JPEQには触れていない（SSHなし、GUIなし、ローカルのコード写しのみ読解・実行）。
ベンチ本体: `python_eew_latency_bench.py`（同フォルダ）。再実行: `python3 python_eew_latency_bench.py 20000`

## 結論（先に判定材料）

1. **処理コアだけの比較では、Lite実機はPython（PC上）に届かない。**
   Python処理コア（JSON解析→描画→キュー投入→取り出し→分割→送信直前まで、sendText呼び出し直前で停止）は
   このVM上で median 約33〜35µs（v3.9）／約41〜43µs（v4.0ガード込み）。
   Lite実機の T0→T4（CAD除く）は 8,027µs で、桁が2つ違う。これはESP32-S3とx86サーバCPUの差であり、
   「処理コア単体でPython以上」を受け入れ条件にすると満たせない。
2. **キューが空の状態から最初のEEWを送り出すまでの実運用比較では、Liteが速い。**
   Python側は送信ワーカーが `get()` 失敗→`time.sleep(0.1)` のポーリング（v3.9 L6350-6356）であり、
   EEWがキューに入ってからワーカーが気づくまで **0〜100ms（平均約50ms）** 待つ。
   Lite実機の Tq→T3 は 3,860µs、T0→T4（CAD除く）でも 8,027µs。
   つまりPythonは処理コアの前に平均約50msの起床待ちがあり、LiteはSetTx到達まで約8ms。
   Python側で未測定の sendText（Meshtasticライブラリ）＋USB＋ノード側キューを足せば差はさらに開く。
3. したがって「EEW速度がPythonを下回らない」の判定は、**T0（受信完了）→SetTx（CAD・エアタイム除く）、
   キュー空の状態から**、と定義すればLiteは満たす見込みが強い。
   処理コア単体のµs比較で定義すると満たさない。どちらの定義で受け入れるかは要決定（下記「判定できないこと」参照）。

## Python側EEW経路（v3.9、ローカル写し `~/workspace/jpeq/dm-ack-fix/jpeq_tx_yakitama_39.py`）

| 段階 | 関数・場所 | 行 |
|---|---|---|
| P2PQuake受信 | `TxSystem._p2pquake_ws_loop` 内 `json.loads(raw)` → `_dispatch_payload` | L7176、L7192 |
| Wolfx受信 | `TxSystem._wolfx_ws_loop` 内 `json.loads(raw)` → `wolfx_to_internal_eew` → `_dispatch_payload` | L7221、L7234-7239 |
| Wolfx変換 | `wolfx_to_internal_eew`（code 562/561化、areas合成） | L1590 |
| 振り分け | `TxSystem._dispatch_payload`（code 561/562 → `handle_eew`、LoRa専用送信＋Discord合体送信のクロージャ） | L7305-7331 |
| 描画 | `handle_eew`（重複判定、フィルタ `passes_eew_filter` L1206、震源名英訳 `epicenter_en` L863、M/I/D/座標整形、地図URL行、serial≥4の3秒スロットル） | L1712-1900 |
| キュー投入 | `TxSystem.send_text(urgent=True)` → 重複ハッシュ判定 `_is_recent_duplicate` L6283 → `UnifiedSendQueue.put`（優先度1）L2664。**分割はここではしない** | L6296-6310、L2657 |
| Discord投入 | `TxSystem._send_discord`（重複判定→キューput、HTTPは別ワーカー） | L6488 |
| ワーカー起床 | `TxSystem._send_worker`: `get()` 失敗で `time.sleep(0.1)` ポーリング。送信後は `_do_send_urgent` の3秒＋ワーカー末尾 `MSG_INTERVAL_SEC`=12秒のsleep（L6395） | L6350-6395 |
| 分割 | `_do_send_urgent` → `split_message`（200バイト、キュー取り出し後に実行） | L6328、L1228 |
| 送信直前 | `TxSystem._send_text_internal`（最終重複ガードのsha1、Txカウンタ）→ `self.lora_iface.sendText(text, channelIndex=...)` → 続いてMQTT直送 | L6540、L6581 |

v4.0候補（`~/workspace/jpeq/logic-completeness-2026-12-13/jpeq_tx_yakitama_40.py`）の差分は
送信前日本語ガード `guard_english_text`（L734）が `send_text`（L6526）、`_send_discord`（L6722）、
`_send_text_internal`（L6776）の3か所に入る点。EEWでは投入時（本文＋地図行＋Discord合体文）と
送信直前の計4回ガードが走る。

Lite側との構造差で重要な点: Liteは描画→ガード→分割→キュー投入の順だが、Pythonは
描画→キュー投入（未分割）→ワーカー起床→分割→送信、の順。分割コスト自体は小さい（下表）。

## 測定方法

- 実関数をASTで抽出して実行（GUI・ネットワーク・無線・生産機への接触なし）。
  抽出対象はベンチ冒頭のdocstringに列挙。`_register_unknown` のみ、辞書書き込みと
  保存タイマーを避けるためカウンタへのスタブに置換（両震源名とも辞書にあるため未呼び出しをassert済み）。
- 辞書はローカル写し `~/workspace/jpeq/logic-completeness-2026-12-13/jpeq_dict.json`（5,486件、読み取り専用）を
  `_load_dict()` と同じマージ方法で読み込み。
- 入力はLiteと同一の合成EEW2件:
  - eewtest: code 562、千葉県北西部、M5.0、深さ50km、35.7/139.9、千葉県 scaleFrom 40 / scaleTo 45
  - latency_bench: 千葉県北東部、M6.1、深さ40km、35.6/140.1、千葉県50・茨城県45・東京都40
  - Wolfx形（eewtest相当）も測定。
- 描画結果（Python）:
  - `[EEW #1] 2026/12/13 21:22|Northwestern CHIBA|M:5|I:5-|D:50km|(35.7N, 139.9E)` ＋地図URL行
  - `[EEW #1] 2026/12/13 05:52|Northeastern, CHIBA|M:6.1|I:5+|D:40km|(35.6N, 140.1E)` ＋地図URL行
    （C++ホストsimの描画と一致）
- 各段階20,000回（warmup 2,000回）、`perf_counter_ns` で1回ずつ計時。重複判定・最終ガード・キューの
  状態リセットは計時外（生産でも「重複でない」状態でEEWが来る前提）。
  Discordはwebhook設定済み前提でキュー投入まで含む（未設定なら数µs減る）。
- 環境: このVM、AMD EPYC 9D25、Python 3.12.3、Linux x86_64。**生産FunOS機ではない。**
  生産機のCPU・Python版は未確認。仮に5倍遅いCPUでも処理コアは約170µsで、ポーリング待ち50msに対して誤差。
- ログ: NullHandler＋WARNING水準。INFO水準の整形だけを測った変種も下表に含む（ファイルI/Oは含まない）。
  生産の `_ui_log` はGUIコールバック＋ログハンドラへの整形・書き込みが加わるため、その分は過小評価。
- max値の約30ms級の外れ値はVMのスケジューリング量子（複数段階で約27〜30msに集中）であり、
  コードのコストではない。p95にもGCとVM競合が混入する。判定はmedianを主とする。
  2回目の実行でもmedianはほぼ同値（latency_bench合計v3.9のみ競合で53.8µsに膨れた回あり）。

## 結果（µs、20,000回、1回目実行）

| 段階 | eewtest median | p95 | max | latency_bench median | p95 | max |
|---|---:|---:|---:|---:|---:|---:|
| JSON解析（P2PQuake形） | 5.77 | 8.87 | 28,996 | 6.72 | 6.90 | 26,911 |
| JSON解析＋Wolfx変換 | 6.71 | 6.90 | 27,920 | — | — | — |
| 描画 `handle_eew` のみ（投入先は捕捉） | 12.82 | 20.22 | 27,969 | 13.71 | 14.47 | 37,056 |
| 描画（震源名キャッシュ冷） | 13.24 | 22.29 | 28,949 | 14.10 | 15.51 | 27,984 |
| 描画（INFOログ整形込み） | 27.32 | 44.77 | 28,012 | — | — | — |
| 日本語ガード v4.0（本文＋地図行） | 2.76 | 2.82 | 613 | 2.82 | 2.88 | 25,919 |
| 分割 `split_message`（本文＋地図行） | 0.56 | 0.61 | 77 | 0.55 | 0.60 | 13 |
| キュー投入 `send_text`×2 v3.9（重複判定込み） | 6.43 | 6.54 | 26,963 | 6.45 | 6.60 | 27,911 |
| キュー投入 `send_text`×2 v4.0（ガード込み） | 10.12 | 10.50 | 28,956 | 10.13 | 10.32 | 24,982 |
| ワーカー取り出し＋分割＋送信直前（先頭チャンク）v3.9 | 3.60 | 3.77 | 39,959 | 3.56 | 3.69 | 54 |
| 同 v4.0（ガード再実行込み） | 5.17 | 5.72 | 30,900 | 5.19 | 5.36 | 162 |
| **合計コア（解析→描画→投入×2＋Discord投入→取り出し→分割→送信直前）v3.9** | **32.58** | 45.29 | 29,990 | **34.76** | 59.58 | 28,072 |
| **合計コア v4.0** | **41.14** | 67.94 | 28,918 | **43.07** | 64.65 | 37,961 |
| 合計コア Wolfx経由 v3.9 | 33.86 | 44.23 | 29,995 | — | — | — |

計時オーバーヘッド（空計測）median 0.14µs。

## Lite側との比較

| | Python（このVM） | Lite C++ホストsim（同一VM） | Lite実機（申告値） |
|---|---:|---:|---:|
| 解析相当 | JSON 5.8〜6.7µs | （sim対象外） | T0→T1 301µs |
| 描画＋ガード＋分割＋キュー | 描画12.8＋投入6.4＋分割0.6 µs級 | median 6µs | T1→T2 2,133µs |
| キュー起床 | **0〜100msポーリング（平均約50ms）** | （sim対象外） | Tq→T3 3,860µs |
| パケット構築〜送信直前 | 取り出し＋分割＋送信直前 3.6µs、sendText以降未測定 | pop＋packet＋envelope median 1µs | T3→T4 203,289µs（CAD 201,556µs込み） |
| 合計（CAD・エアタイム除く） | コア約33µs＋起床待ち平均約50ms＋sendText以降未測定 | median 8µs | T0→T4 8,027µs |

C++ホストsimは本日同一VMで再実行して確認（`sh run_latency_bench.sh`、20,000回、
render+guard+split+queue median 6µs、pop+packet+envelope median 1µs、合計 median 8µs。
max約68msはVM競合）。同一VM同士ではC++コアはPythonコアの約4〜5倍速い。

## 判定できないこと・限界

- **sendText以降のPython側は未測定**: Meshtastic Pythonライブラリの処理、USBシリアル転送、
  ノード側ファームウェアのキュー、CAD、エアタイム。Lite実機のCAD 201,556µsはチャネル占有状況依存で、
  Python側ノードも同じ帯域でCADを行うため、CAD込み単発値同士の比較は意味を持たない。
- **ネットワーク到達時刻の差は未測定**: PythonはP2PQuake/WolfxのWebSocket常時接続、
  Lite側の取得方式・接続維持の差はT0の定義（受信完了）より前の話であり、本測定の範囲外。
  受け入れ定義はT0を両者とも受信完了に揃えることを推奨。
- **キューが空でない場合**: Pythonは直前の送信後に3秒（緊急間隔）＋12秒（ワーカー末尾sleep）、
  分割時は5秒間隔のsleepに入るため、その最中に来たEEWは秒単位で待つ。Lite側のペーシング仕様との
  対応は本測定では扱っていない。serial≥4の3秒スロットルはPython側 `handle_eew` 内にある。
- 生産FunOS機での実測値は無い（本作業では生産機に触れていない）。処理コアはCPU差で数倍動いても
  結論（起床待ち支配）は変わらないが、コア単体比較を条件にするなら生産機相当での実測が要る。
- ログファイルI/O、GUI更新、asyncioスケジューリング、TLSは含まない。いずれもPython側を遅くする方向。

## 推奨する受け入れ定義

「EEW速度がPythonを下回らない」は、**受信完了（T0）からSetTx到達まで、CADとエアタイムを除き、
送信キューが空の状態から**で判定する。この定義では Lite実機 8,027µs に対し
Pythonは起床待ち平均約50ms＋コア約33µs＋sendText以降（未測定、正の値）であり、Liteが上回る。
処理コア単体のµs比較を条件にする場合は、現状のLite実機値では満たせず、条件自体の見直しが要る。
