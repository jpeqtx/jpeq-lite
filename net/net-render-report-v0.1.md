# JPEQ Lite ネットワーク側英語レンダリング報告 v0.1

- 作成: 2026-12-13
- 正本: `~/workspace/jpeq/logic-completeness-2026-12-13/jpeq_tx_yakitama_40.py`（v4.0候補）。行番号は同ファイル。
- 実装: `net/include/jpeq_lite/net_render.h`、`net/src/net_render.cpp`（C++17、Arduino非依存）
- テスト: `net/tests/test_net_render.cpp`、`net/run_render_tests.sh`

## 対応カテゴリ

| カテゴリ | 入力 | 文面の出典 | 状態 |
|---|---|---|---|
| EEW（取消含む） | 既存 `EewEvent` | handle_eew 1853、取消 1891 | 実装・テスト済 |
| 地震情報 | `EqReport`（新規の描画入力構造体） | handle_eq 2167 | 描画済。551パーサは未実装 |
| 津波（格上げ・格下げ・解除・全解除） | `TsunamiReport` | handle_tsunami 1552 | 描画済。552パーサと前回grade状態保持は未実装 |
| 気象警報の変化・解除・降格 | 既存 `AreaSendChange` / `LiftedKind` | _send_weather_messages 4118、_send_lifted_messages_if_ready 4301 | 実装・テスト済 |
| 火山（引上げ・引下げ・継続・切替・解除） | `VolcanoReport` / `VolcanoLifted` | _send_volcano_messages 4762、解除 4843 | 描画済。VFVO50パーサ・状態は未実装 |
| 台風（発生・再発生・温帯/熱帯低気圧化・消滅、要約、地図URL） | `TyphoonReport` | _fetch_typhoon_info 5385、_check_typhoon_changes 5832 | 描画済。VPTWパーサ・状態は未実装 |
| 河川洪水（格上げ・格下げ・解除） | `RiverReport` / `RiverLifted` | _send_river_flood_messages 5216、解除 5262 | 描画済。VXKOパーサ・状態は未実装 |

描画入力構造体の欄は Python ハンドラが読む欄と一致させた。パーサができれば描画は変更不要。
J-ALERT（Yahoo経路）と巨大地震（VXSE61/62）は本作業の範囲外で未対応。
TLSクライアントも範囲外。

## 辞書と固定表

- 英語名は jpeq辞書（5,481件、`core/data/jpeq_dict.bin`）のみ。震源名の解決順（normalization→local→epicenter→sea_area→pref→接尾辞規則）は epicenter_en（955行）どおり。
- 気象の一次細分区域142件（区域コード→英名・URLコード）は MONITORED_AREAS（308-462行）から機械抽出して固定表として内蔵。日本語名は描画に不要なため持たない。
- 警報種別コード→英名は WARNING_CODE_TO_NAME（440行）と _WARNING_TYPE_EN（492行）の結合。未知コードは `UNK WARNING (code:xx)`（4170行）。
- 未知名は `(untranslated)`。日本語をそのまま出さず、黙って落とさない。辞書が無い縮退時も固定形は描画される。
- 試験電文は全行に `[[TEST]] ` を前置し、`NetMessage::is_test` を立てるので分割後の全チャンクにも付く。

## 内容キー・主題キー

`dcr::contentKey/subjectKey` と同じ文字列形を生成するビルダをカテゴリごとに用意した。
ただしネットワーク側ペイロードは名前と浮動小数点値しか持たず、衛星側キーの材料
（震央コード、マグニチュードコード、区域コード、火山コード等）を持たない。
そのため通常は空キーを返し、理由を `KeyResult::missing` に明示する。推測では作らない。
コード表との結合で材料が得られた場合は `KeyHints` で渡せば正確なキーが得られる。
空キーは調停で抑制されない（既存仕様）。

追記（2026-12-13）: 経路間の重複抑制は、衛星形式キーの文字列一致ではなく、
両経路が計算できる「主題＋面」の同一性（`cross_key.h`）で解決した。
551/552/VXSE51〜53/VTSE41/VFVO50/VPTW/VXKO のパーサと前状態保持
（`net_parse.h`）も実装済み。カテゴリ別の材料・衝突方法・取得できない
項目と固定フォールバックは `dedup-gap-resolution-v0.1.md` に記す。
Dc10 気象警報だけは Ww 表が未検証のため経路間抑制が未解決である。

## Python形式の曖昧点・癖（コードどおりに写し、テストで固定したもの）

1. 津波の区域一覧は、初回は `[TSUNAMI WARNING]区域`（空白なし、1616行）、
   2回目以降は `[TSUNAMI WARNING] 区域`（空白あり、1638行）。不統一だが現行形式として維持。
2. 気象警報 03（大雨警報）→43（大雨危険警報）は英名が "Heavy Rain"→"Heavy Rain (Urgent)"
   と変わるため、旧レベル照合（コード一致・英名一致のどちらでもない）が外れ、
   `<U/G ...>` も `L:3->4` も出ず `<LEVEL 4 URGENT> ... (L:4 ...)` になる（4187-4221行）。
   03→33（大雨特別警報、英名不変）では `<U/G LEVEL 5 EMERGENCY> ... (L:3->5 ...)` が出る。
3. 地震情報の `[EEW ACTIVE]` タグは、状態を消してから読むため常に出ない（2183、2188行）。写さなかった。
4. EEWで serial が無い場合、Python はイベントごとのカウンタで報数を付ける（1923行）。
   カウンタはゲート側の状態であり描画器は持たないため、serial 無しでは `[EEW]` とする。
   呼び出し側が報数を与える場合は serial に入れること。
5. 気象警報の解除文で種別英名が引けない場合、Python は日本語名をそのまま出す（4333行）。
   硬い規則（日本語素通し禁止）により `UNK WARNING (code:xx)` に置き換えた。
   同様に、監視区域外の区域コードは Python では黙って飛ばすが（4243行）、
   ここでは `(untranslated)` として出し、URLにはそのコードを使う。
   台風の発生・消滅文の台風名も、Python は原文（日本語なら日本語）を出すが、ここではマーカーにする。
6. 河川の同名河川の判別は、Python は辞書候補を列挙して一意なら採用する（844行）。
   コンパイル済み辞書に列挙APIが無いため、完全一致と県名付きキー（例: 荒川（福島県））のみ。
   県が分からない同名河川は推測せずマーカーになる。
7. 地震情報の見出しは時刻が空だと空白が2つになる（2233行の f-string どおり）。

## 配線

- `Pipeline::offer_network_message(NetMessage, now)`: 調停→行ごとの優先度で
  ガード・分割・キュー投入。既存の `offer_network_text/offer_network_report` は不変。
- `Pipeline::offer_network_eew(ev, opt, now, previous_summary)`: 描画＋投入の入口。
- `Pipeline` コンストラクタに jpeq辞書引数を追加（既定 nullptr、既存呼び出しは不変）。
  スケッチ側で jpeq辞書を読み込んで渡す配線は未実施（親担当のコンパイル範囲）。
- `firmware/sync_modules.sh` に net_render のコピーを追加し、実行して vendor を更新済み。
  vendorレイアウトのみでのホストコンパイル・実行も確認した。
- `firmware/run_host_test.sh` / `run_requirements_test.sh` に net_render.cpp
  （要件テストには eew.cpp/json_min.cpp も）を追加。

## テスト結果（2026-12-13、ASan/UBSan付き）

- `net/run_render_tests.sh`: 60 checks, 0 failures（正確な文字列一致、格上げ・格下げ・取消・未知マーカー・試験表示・キー生成を含む）
- `net/run_tests.sh`: 152 checks, 0 failures
- `firmware/run_host_test.sh`: 60 passed, 0 failed
- `firmware/run_requirements_test.sh`: 37 passed, 0 failed（実行権限が無いため `sh` で実行。従来からの状態）
- EEW描画速度（ホスト、-O2、辞書引き込み）: 約1.85 µs/件（10万件平均）。実機測定は未実施。

## 残るもの

1. ~~551/552/VFVO50/VPTW/VXKO のパーサと状態保持~~ 実装済み（2026-12-13、`net_parse.h`）。
2. ~~内容キーの材料（コード表結合）~~ 主題＋面の同一性で解決（2026-12-13、
   `dedup-gap-resolution-v0.1.md`）。Dc10 の Ww 表確認だけが残る。
3. スケッチ側で jpeq辞書を Pipeline に渡す配線と、ESP32実機コンパイル・速度測定。
4. J-ALERT Yahoo経路と巨大地震の描画。
