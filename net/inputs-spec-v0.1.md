# JPEQ Lite（ESP32S3）Stage C 入力仕様 v0.1

- 作成: 2026-12-13
- 正本: `~/workspace/jpeq/logic-completeness-2026-12-13/jpeq_tx_yakitama_40.py`（9,680行）および同ディレクトリ `implementation-report-v40.md`
- 本書の行番号はすべて上記 Python ファイルの行番号である。
- エンドポイント等の値は、コード内の Config 既定値または関数内ハードコードから抽出した。Python では Config 既定値は `data/config.json` で上書きされ得る（`Config.load_defaults`、行294付近）ため、ESP32 側でも「既定値」として扱い、上書き可能にすること。`config.json` の実値は読んでいないし、本書にも書いていない。
- 認証情報はコードに書かない。Wi-Fi は `wifi_config.h` 方式（`WIFI_SSID` / `WIFI_PASS`）。Discord webhook URL、MQTT の認証情報、チャネル鍵はファームウェア側の設定ヘッダのプレースホルダで注入する。

## 1. 情報源の一覧

| 情報源 | 接続先（既定値） | 方式 | 周期 | 主な内容 | 出典 |
|---|---|---|---|---|---|
| P2PQuake | `wss://api.p2pquake.net/v2/ws` | WebSocket 常時接続、ping 30秒 | イベント駆動 | code 561/562 EEW、551 地震、552 津波、554 速報 | 行197、7414 |
| Wolfx | `wss://ws-api.wolfx.jp/jma_eew` | WebSocket 常時接続、ping 30秒 | イベント駆動 | `jma_eew` EEW、`jma_eq` 地震（副）、`heartbeat` | 行198、7459 |
| P2PQuake 履歴 | `https://api.p2pquake.net/v2/history?codes=<551\|554\|552>&limit=<100>` | HTTPS GET | 起動時取得（履歴投入のみ、送信しない） | 地震・津波履歴 | 行7365 |
| JMA 警報 R8 JSON | `https://www.jma.go.jp/bosai/warning/data/r8/<官署コード>.json` | HTTPS GET、官署ごとに1本 | 60秒 | 一次細分区域ごとの警報・注意報 | 行4040、3973、7591 |
| JMA XML 高頻度フィード | `https://www.data.jma.go.jp/developer/xml/feed/extra.xml` | HTTPS GET（Atom）＋個別電文 GET | 60秒 | 警報電文 VPWW55〜61/53（副経路）、河川 VXKO、巨大地震 VXSE61/62 | 行226、3601、4897、5328 |
| JMA XML 長期フィード | `https://www.data.jma.go.jp/developer/xml/feed/extra_l.xml` | 同上 | 警報副経路は600秒間隔または R8 障害時。台風は3時間ごと（0,3,…,21時） | 警報電文の後追い、台風 VPTW60〜65 | 行227、3601、5385、7591 |
| JMA XML 地震火山フィード | `https://www.data.jma.go.jp/developer/xml/feed/eqvol.xml` | 同上 | 火山60秒 | 火山 VFVO50。地震 VXSE51/52 の取得関数はあるが定期ループでは呼ばれていない（後述） | 行228、4465、6011、7591 |
| JMA 津波 JSON | `https://www.data.jma.go.jp/multi/data/VTSE41/warning.json` | HTTPS GET | 津波発令中のみ120秒間隔の照合＋解除時の照合 | 津波警報等の有無（コード51〜55） | 行1699、7835 |
| J-ALERT（Yahoo） | `https://emergency-weather.yahoo.co.jp/weather/jp/jalert/` | HTTPS GET（HTML） | 10秒、失敗時は倍増して最大60秒 | J-ALERT 本文 | 行243、7820 |

HTTP 共通: `request_with_retry`（行54）は接続例外のみ再試行し、HTTP エラー応答は再試行しない。待ち時間は `backoff × 2^試行回数`（backoff 既定1.0秒）。タイムアウトは大半が接続5秒・読み15秒（台風は読み20秒、J-ALERT は接続5秒・読み15秒）。

## 2. P2PQuake WebSocket

- 接続: `websockets.connect(WS_URL, ping_interval=30)`（行7421）。切断時は3秒から倍増、最大30秒で再接続（`WS_BACKOFF_INIT=3`、`WS_BACKOFF_MAX=30`、行199-200）。接続成功で backoff は初期値に戻るが、切断カウンタはリセットしない（連続切断判定のため）。60秒以上空いた切断はカウンタを数え直す（行7440付近）。
- 受信フレームは JSON。`code` で振り分ける（`_dispatch_payload`、行7543）。
  - 561 / 562: EEW。562 が警報、561 が予報（Wolfx 変換でも同じ対応、行1745）。
  - 552: 津波。
  - 554: 地震速報。状態に取り込むだけで送信しない（行7586）。
  - 551: 地震（確定）。既知の `_id` は重複として捨てる。ただし既存が 554 の場合は 551 で置き換える（行7514）。
  - それ以外の code は無視される。
- EEW ペイロードで読む欄（`handle_eew`、行1853）:
  - `_id`（無ければ `id`）、`serial`、`isCancel`（無ければ `cancel`、行7547）、`areas[]`（`name`、`pref`、`scaleFrom`、`scaleTo`）、`earthquake.hypocenter`（`name`、`magnitude`、`latitude`、`longitude`、`depth`）、`earthquake.origin_time`。
  - `origin_time` は Wolfx 変換が入れる欄であり、P2PQuake の素のペイロードにこのキーが無い場合、初報でも発生時刻は文面に入らない（行1933）。ESP32 側で P2PQuake の別欄から時刻を補うかどうかは未決事項（§11）。
  - 震度スケールは内部値（10=1、20=2、30=3、40=4、45=5弱、50=5強、55=6弱、60=6強、70=7）。最大予測震度は全 area の `max(scaleFrom, scaleTo)` の最大（行1772）。
  - M 不明は `M:?`、M>10.0 は `M:>10.0`、深さ不明は `D:?`、深さ0は `D:Very shallow`、500km超は `D:>500km`（行1947-1972）。座標は `-200` 等の無効値を除き、緯度±90・経度±180の範囲内のみ使う。
- EEW の送信判定（`handle_eew`）:
  - 無効データ（serial 無し、最大震度0、areas 空、取消でない）は捨てる。
  - 重複は `(eventId, serialを4桁ゼロ埋め)` で判定する。取消報は重複判定も震度フィルタも通らず、常に送る。前回文が無くても `[EEW] <CANCELLED>` を送る（v4.0）。
  - 震度フィルタ: 最大予測震度が `EEW_MIN_SCALE`（既定30）未満は送らない。ただし重複キーはフィルタ判定より前に記録されるため、同じ serial が後から震度を上げて再送されても重複として捨てられる。これは Python の現行挙動であり、本実装も合わせた。
  - `EEW_SEND_MODE`（既定 `all`）。`first_cancel` の場合は初報と取消のみ送る。
  - スロットル: serial 4以上は同一イベントで3.0秒に1回まで。間隔内の報はタイマーで遅延し、最新の報だけを送る（行2002）。
  - 地域フィルタ（`USE_LOCAL_FILTER`、既定 False）が有効な場合は area 名と対象県の照合も行う（行1308）。Lite では既定無効として扱い、必要なら辞書層で実装する。
- 地震 551 で読む欄（`handle_event` / `handle_eq`、行2064・2167）: `_id`、`earthquake.maxScale`、`earthquake.hypocenter`（`name`、`magnitude`、`depth`、`latitude`、`longitude`）、`earthquake.domesticTsunami`、`points[]`（`pref`、`addr`、`scale`）。送信下限は `MIN_SENDO_SCALE`（既定10）。確定報で `domesticTsunami == "None"` の場合は津波の心配なしの文を送る。
- 津波 552 で読む欄（`handle_tsunami`、行1552）: `_id`、`cancelled`、`areas[]`（`name`、`grade`、任意で `height`/`maxHeight`、`arrival`/`arrivalTime`、`immediate`）、`earthquake.hypocenter`（`name`、`magnitude`）。
  - grade は `MajorWarning` / `Warning` / `Advisory` / `Watch`。ランクは 3/2/1/1（行1109）。
  - 状態は「区域名 → grade」の表。初回は見出し＋grade 別区域一覧、以降は区域ごとの格上げ（`[U/G: ...]`）・格下げ（`[D/G: ...]`）・解除（`[TSUNAMI WR] <LIFTED> 区域`）と現在の一覧を送る。
  - 重複は `(eventId, 区域と grade の組のハッシュ)` で判定する（行1587）。
  - 解除（`cancelled`）は、発令から90秒未満では抑制し、JMA 照合（§7）で警報継続中なら送らず、照合不能なら発令から300秒未満は抑制する（行1566-1581、`TSUNAMI_CANCEL_SUPPRESS_SEC=90`、`TSUNAMI_CANCEL_UNKNOWN_SUPPRESS_SEC=300`）。

## 3. Wolfx WebSocket

- 接続・再接続は P2PQuake と同じ（ping 30秒、backoff 3→30秒）。
- フレームは JSON、`type` で振り分ける（行7473）。
  - `heartbeat`: 捨てる。
  - `jma_eew`: EEW として内部形式へ変換する（`wolfx_to_internal_eew`、行1728）。
  - `jma_eq`: 地震。ただし P2PQuake が接続中かつ直近60秒以内に受信がある場合は捨てる（P2PQuake 優先、行7481）。
- `jma_eew` で読む欄: `isWarn`（真なら code 562、偽なら 561）、`isCancel`、`Hypocenter`、`Magunitude`（上流の綴りのまま。-1 は不明）、`MaxIntensity`（`"1"`〜`"7"`、`"5-"` 等。未知の値は震度不明0として扱い、震度1にはしない。行1732）、`Latitude`、`Longitude`、`Depth`、`EventID`、`Serial`（既定1）、`OriginTime`（`"YYYY/MM/DD HH:MM:SS"` を `"YYYY/MM/DD HH:MM"` に切り詰める）。
- 変換後の areas は震央名1件（`scaleTo` に最大震度、`scaleFrom` は0）。したがって Wolfx 経由の EEW は区域別震度を持たない。
- 両経路の EEW はどちらも受け付け、`(eventId, serial)` の重複判定で二重送信を防ぐ。ただし P2PQuake と Wolfx で eventId の形式が一致するかどうかはコードからは確認できない（§11）。

## 4. JMA 警報 R8 JSON（気象警報の主経路）

- 監視区域は一次細分区域142件（`MONITORED_AREAS`、行330付近）。区域→官署の対応表はコード内蔵（`_build_r8_class10_office_map`、行3887）で、官署は58件。ESP32 側ではこの対応表を定数表として持つ（区域コード6桁→官署コード6桁、142件）。
- 取得: 官署ごとに `r8/<官署コード>.json` を取得する。Python はスレッド10並列、再試行3回（行3973、4039）。ESP32 では逐次取得とし、1官署あたりの応答サイズ上限を設けてストリーム解析する（§10）。58官署を60秒周期で回すため、1件あたり平均1秒以内が目安になる。接続の使い回し（keep-alive）が要るかどうかは実機で測る。
- 応答 JSON で読む欄: 配列の各要素の `reportDatetime`、`warning.class10Items[]`（`areaCode`、`kinds[]` の `code` と `status`）。`status` が「解除」または「発表警報・注意報はなし」の種別は有効でない（行4023）。同一区域・同一種別は `reportDatetime` の新しい要素の状態が残る（要素を時刻順に処理して上書き）。
- 種別コード→レベル（`_get_warning_level_from_code`、行4054）: 特別警報（32,33,35,36,37,38,39）=5、危険警報（43,48,49）=4、警報（02〜09）=3、注意報（10,12〜26,29）=2、その他=1。種別コード→日本語名の表は行440付近（35件）。未知コードはレベルに応じた固定形（`UNK WARNING (code:xx)` 等）で送り、未知として記録する（行3946）。
- 部分失敗: 官署の取得に失敗した場合、その官署の区域は状態を更新しない（前回状態を保持）。XML 副経路でカバーできる区域は XML の状態で補う（行3496-3520）。全官署失敗（応答が1件も無い）は全件失敗として数える（行3998）。
- 合流: 区域ごとに R8 と XML の `reportDatetime` が新しい方を採用する（行3504）。

## 5. JMA XML フィード（副経路と個別電文）

Atom フィードの entry から `id` と `link href` を読み、電文コードで選別して個別 XML を取得する。共通の作法:

- entry は `updated` の古い順に処理し、最新の状態が残るようにする（河川・警報副経路）。
- 24時間以上前の entry は処理しない（警報副経路・河川・台風）。
- 処理済み entry id は保持し、再処理しない。上限は `PROCESSED_WEATHER_IDS_MAX=5000` 件で、古いものから捨てる。ESP32 では件数を大幅に減らし、id のハッシュだけを保持する（§10）。
- 個別電文は名前空間を除いたタグ名で探す（`_find_local_first` 等、行3124）。DOM 全体を保持する Python 方式は ESP32 では使わず、必要な要素だけを拾うストリーム解析にする（§10）。
- 訓練・試験電文（Control/Status が「通常」以外）は警報副経路では状態に取り込まない（行3692）。

個別の電文:

| 電文 | フィード | 周期 | 読む内容と状態 |
|---|---|---|---|
| VPWW55〜61（主）・VPWW53（補助） | extra.xml（毎周期）＋extra_l.xml（600秒または R8 障害時） | 60秒 | 警報・注意報（一次細分区域等）の Item ごとに区域コードと Kind（Code、Status）。「解除」「発表警報・注意報はなし」は有効でない。地域ごとに新体系（55〜61）がある場合はそちらを正とし、無い地域だけ VPWW53 で補う。VPWW54 は使わない（行487-488、3687、3753） |
| VFVO50 | eqvol.xml | 60秒 | 噴火警報・予報。対象火山の VolcanoInfo から火山コード・名前、Kind の Code/Condition/LastKind。コード→噴火警戒レベル表（行556）。解除・引下げ・継続等で状態遷移し、レベル2以上を送信対象とする。状態と処理済み id はファイルに保存される（行4427） |
| VXKOii | extra.xml | 60秒 | 指定河川洪水予報。コード→レベル表（行578、令和8年度出水期以降の体系）。初回パスは状態再構築のみで送信しない（行4983）。状態はファイル保存 |
| VXSE61 / VXSE62 | extra.xml | 60秒 | 巨大地震関連。見出しで警戒・注意・終了／取消・調査中を判定する（行6295） |
| VPTW60〜65 | extra_l.xml | 3時間ごと | 台風。台風ごとに最新の電文を採用し、要約文のハッシュ変化で送信判定。発生・再発生・消滅（6時間見失いで消滅扱い）等の遷移文を出す（行5385、5717、5832） |
| VXSE51 / VXSE52 | eqvol.xml | （定期ループでは未使用） | 震源・震度／津波。取得・解析・ペアリング（VXSE52 を最大30秒待つ）の関数はある（行6011、6210）が、定期ループは「地震情報は P2PQuake (551) を使用するため、気象庁フィードのチェックは行わない」と明記して呼んでいない（行7765付近）。Lite でも通常は使わず、P2PQuake 障害時の代替として残すかどうかは未決事項 |

## 6. 気象警報の状態と差分

状態は区域ごとに「種別コードの集合（注意報含む）」＋種別ごとの発令時刻（初出時の `reportDatetime`、無ければ観測時刻）＋最終確認時刻を持つ（`_apply_weather_state`、行3521）。

- 観測に含まれない区域は更新しない（部分失敗時の状態保持）。
- 解除判定を行ってよい区域（`lifted_ok_areas`）でのみ、消えた警報種別（レベル3以上）について解除／降格を記録する。注意報の解除は記録しない。
  - 格上げ先の種別が新状態にある場合（例: 大雨警報03→大雨危険警報43／大雨特別警報33）は解除として扱わない。格上げ表は行2900。
  - 降格は、対応する注意報（例: 03→10）が新状態にある場合、または下位の警報（例: 33→43／03）がある場合（行2887、2913）。
  - Python には「同一コードが新状態にある場合に降格とする」分岐があるが、解除判定は消えた種別についてのみ行うため到達しない（行3580付近）。本実装ではこの分岐を持たない。
- 送信判定（`_send_all_unsent`、行4069）:
  - 送るのは警報種別（レベル3以上）のみ。注意報だけの区域は送らない。
  - 発令から6時間以上経った種別は古いとして送信対象から外す（`WARNING_STALE_HOURS=6`）。
  - 前回送信した警報種別の組（スナップショット）と同一なら再送しない。警報種別が全て消えた区域はスナップショットを消すため、再発令時は改めて送る。
  - 起動直後は抑制する。定期ループ開始時に現在の状態をスナップショットへ同期し（行7607）、送信経路は起動完了から120秒間送らない（`TxSystem._STARTUP_SUPPRESS_SEC=120`、行2883）。Config の `STARTUP_SUPPRESS_SEC=60`（行232）は送信経路では使われていない。Lite では「起動時に現状態を種付けして送らない＋120秒抑制」を採る。
- 解除・降格文は、最後の警報送信から30秒経ってから送る（`_LIFTED_SEND_DELAY_SEC=30`、行4299）。送信前に種別が再出現したら、その解除記録は取り消される（行3561）。
- 文面の形（辞書層の担当、本書では形のみ）: 見出し `[[WEATHER WARNING]] <日時>`、本文 `[WX] <LEVEL n ...> <区域英名> (L:<旧->新> <種別英名> since <HH:MM>|...)`、格上げは `<U/G LEVEL n>`、解除は `[WX] <LIFTED> ...`／降格は `<D/G LEVEL n>`／`<LIFTED D/G>`、URL 行 `[WX] Warning Info URL https://www.jma.go.jp/bosai/warning/#area_type=offices&area_code=<官署コード>`（行4118、4301）。

火山・河川も同じ型（状態表＋送信済みスナップショット＋解除の遅延送信）で、起動時は履歴からスナップショットを復元して再送を防ぐ（行7619付近）。台風は要約ハッシュの変化で判定する。津波は §2 のとおり。

## 7. 津波の JMA 照合

`_check_tsunami_active_jma`（行1647）: extra.xml から VTSE41 の entry を探し、個別電文の Item/Status に「解除」でないものがあれば警報継続中（真）。フィード取得に失敗した場合は津波 JSON（コード51〜55の有無）で判定する。どちらも取れなければ不明（None）。発令中の定期照合（120秒）で「警報なし」が確定したら全解除文を送って状態を消す（行7835）。照合不能の場合は強制解除しない。

## 8. J-ALERT

- Yahoo の J-ALERT ページを10秒間隔で取得する（行7820）。失敗時は間隔を倍増し最大60秒。取得は再試行2回、backoff 1.0秒、タイムアウト接続5秒・読み15秒（行245-248）。ブラウザ風の User-Agent 等のヘッダを付ける（行3236）。
- 本文のハッシュ（SHA-256）を24時間保持し、同じ本文は再送しない（行3416）。「72時間以内に発表されている情報はありません」を含む本文は送らない。
- 英訳は辞書と固定文型22件のみで、実行時機械翻訳は使わない（行3185、implementation-report-v40.md §1）。定型に当てはまらない本文は固定枠＋日本語原文を保持する。テスト電文は全行に `[[TEST]]` を前置する。
- 送信優先度は最上位（0）で、送信間隔は緊急情報と同じ3秒（行3440、`JALERT_MSG_INTERVAL_SEC=3`）。
- ESP32 では HTML 全文の保持が重い。必要な本文部分だけをストリームで切り出すか、取得サイズに上限を設けて超過時は失敗として扱う（§10）。ページ構造への依存は Python 側の解析（`_fetch_jalert_raw_all`、`_parse_jalert_text`、行3274・3348）に合わせる必要があり、実ページでの確認は未実施（§11）。

## 9. 送信キュー、優先度、送信形式

統合送信キュー（`UnifiedSendQueue`、行2838）: 優先度（小さいほど先）＋投入順のヒープ。上限は Python で2200件（`MAX_SEND_QUEUE_SIZE`）。超過時は優先度の最も低い要素を1件捨てる。

優先度の割り当て（実測した全投入箇所）:

| 優先度 | 対象 | 出典 |
|---|---|---|
| 0 | J-ALERT | 行3440 |
| 1 | 緊急（EEW・地震確定・津波。`send_text(urgent=True)`）、通常の地震文 | 行6540、6571 |
| 2 | 通常の気象・河川文（`[WX]` 等） | 行6571 |
| 3 | 通常の台風文 | 行6571 |
| 4 | その他通常文 | 行6571 |
| 5 | 気象警報の見出し行 | 行4267 |
| 11 / 12 / 13 | 気象警報の本文・URL 行（レベル5 / 4 / 3） | 行4279 |
| 80 | 記念日文（バッチ） | 行6553 |
| 90 | DM 返信 | 行6547 |

注意: 気象警報の見出し（5）と本文（11〜13）は通常文（最大4）より後になる。つまり警報本文は、既にキューにある通常文の後ろに回る。これは Python の現行割り当てであり、本実装もそのまま写した。Lite で変えるかどうかは判断事項（§11）。

送信ワーカー（行6583）: キューから1件ずつ取り出し、200バイト上限で分割（`MAX_CHUNK_CHARS=200`、`split_message` 行1330）して送る。間隔は、緊急・J-ALERT は分割間5秒・末尾後3秒（`SPLIT_WAIT_SEC=5`、`URGENT_MSG_INTERVAL_SEC=3`）、通常は分割間5秒・末尾後12秒（`MSG_INTERVAL_SEC=12`）。さらにワーカーは通常・緊急・J-ALERT の処理後に12秒待つ。EEW の「割り込み」はキュー内での追い越しまでで、送信中の文は中断されない。

重複抑制: 同一文面は15秒以内は再送しない（`DUPLICATE_SUPPRESS_SEC=15`、行6513）。最終段にも1秒の重複ガードがある（行6800付近）。送信直前には日本語最終ガードが全経路に掛かる（`guard_english_text`、行734）。日本語が残った部分は `(untranslated)` に置き換えて即時に送り、遮断・遅延はしない。

LoRa / MQTT 送信（`_send_text_internal`、行6776、`MeshtasticMqtt.send_text`、行2447）:

- LoRa を先に送り、実際に使われた packet_id を MQTT 直送にも使う（二重表示防止）。
- MQTT は Meshtastic の ServiceEnvelope（protobuf）をチャネル鍵で暗号化し、トピック `<MQTT_TOPIC_TX>2/e/<チャネル名>/<自ノードID>` へ QoS 0 で publish する。受信は `<MQTT_TOPIC_RX>+/+/<チャネル名>/#` を購読する。ブローカー・ポート・認証情報・チャネル名・鍵は設定値であり、本書には書かない。Lite（ESP32S3 単体）で MQTT 直送を持つかどうかは構成判断であり、本 Stage では送信先インターフェースの向こう側とする。
- DM は優先度90。PKI 暗号化 DM は wantAck 付きで送り、ACK が来なければ1回だけ再送する（行6640、6698）。Lite の範囲外として記録のみする。

Discord 送信（`_send_discord` / `_discord_worker`、行6722）: webhook へ JSON `{"content": <文面>}` を POST する。1950文字で分割し、緊急文は失敗時に1回再試行する。重複抑制は LoRa と別系統で同じ15秒。EEW の地図 URL 行は本文と改行で結合して1件で送る（行7559）。地震文は複数行を結合して1件で送る。webhook URL は設定値であり、本書には書かない。

## 10. ESP32S3 への適応

### 常時接続（EEW）

- P2PQuake と Wolfx の2本の TLS WebSocket を常時保持する。TLS セッション2本＋HTTP 取得用1本が同時に要る場面（R8 取得中に EEW 受信）を前提に、ヒープ予算を実機で測ること。証明書検証は行う（検証なしの常時接続は採らない）。
- ping 30秒、再接続 backoff 3→30秒は Python と同じ。切断検知は ping 応答と読み取りタイムアウトの両方で見る。
- フレーム上限: 本実装のパーサは入力64KB、ネスト16段、ノード2048個、文字列4KB、areas 64件で打ち切り、超過・不正は全体を捨てて状態を変えない。実フレームがこの範囲に収まるかは実測で確認する（§11）。

### XML / JSON のストリーム解析

- Python は `ET.fromstring` で DOM を作る（行3111）。ESP32 では DOM を作らず、タグ名（名前空間除去後）と必要な子要素だけを拾うプル型解析にする。対象要素は電文ごとに §5 の表のとおり限定できる。
- Atom フィードは entry ごとに `id`・`link href`・`updated` だけを拾い、対象電文コードに一致した entry の個別 XML だけを取得する。フィード全文の保持はしない。
- R8 JSON は官署ごとに `reportDatetime` と `class10Items` の `areaCode`・`kinds[].code/status` だけを拾う。応答サイズ上限を設け、超過した官署は取得失敗として扱う（その官署の区域は状態保持、§4 の部分失敗と同じ扱い）。
- 処理済み entry id は、文字列そのものではなく64ビットハッシュのリングバッファ（例: 512件）で保持する。Python の5000件保持は、フィードの滞留期間に対して過大である可能性が高いが、滞留の実測なしに件数を決めないこと。

### メモリ上限（本実装の構造体、ホスト x86-64 実測）

| 対象 | 上限の考え方 | 概算 |
|---|---|---|
| EEW イベント1件 | `EewEvent` 232バイト＋areas 最大64件×40バイト＋文字列 | 約3KB |
| EEW 重複表 | 既定256件（Python は5000件）。キー文字列込み | 約16KB |
| 気象状態表 | 区域最大160件、種別は区域あたり最大16件。`KindState` 24バイト。区域あたり種別・スナップショット・解除記録で最大約1KB | 通常時（種別数件）で約20〜40KB、最悪で約160KB |
| 送信キュー | 既定128件（Python は2200件）、文面は1件1024バイト上限で超過は拒否 | 最悪約140KB。通常の文面（200バイト前後）では約35KB |
| 重複抑制表 | 直近128件の文面 | 約26KB（200バイト文面の場合） |
| 健全性 | 情報源ごとに `SourceHealth` 40バイト | 無視できる |

最悪値の合計は ESP32S3 の内蔵 SRAM に対して大きい。キュー件数・文面上限・重複表件数は、実機の空きヒープ（TLS 2本保持時）を測ってから決めること。PSRAM の有無は基板構成の確認事項である。

### 健全性と切替のヒステリシス

Python の健全性は「最終成功時刻＋連続失敗回数」のみで、R8 は全件失敗3回連続で障害宣言・1回だけ通知、成功1回で回復（行3796）。部分失敗は成功として数える。Lite ではこれに加えて、次を実装した（`health.h`）。

- 情報源ごとに Healthy / Degraded（失敗1〜2回）/ Down（3回連続失敗）。Down からの回復は連続成功2回を要する（ヒステリシス）。
- 主経路が Down になったら副経路へ切り替え、副経路に最低120秒滞留し、かつ主経路が Healthy に戻ってから主経路へ戻す（ホールドダウン）。R8 主・XML 副の合流そのものは Python 方式（区域ごとに新しい方、失敗区域は保持）を維持し、切替は「どちらを正とするか」の宣言と通知の判定に使う。
- 障害・回復の通知は各1回だけ（Python のメール通知に相当する出口は Lite の構成判断）。

## 11. 未確認・判断事項

1. P2PQuake の EEW ペイロードに発生時刻の欄があるか、ある場合のキー名。Python コードは `earthquake.origin_time` しか読んでおらず、素のペイロードでそのキーが来るかは未確認。実フレームの採取で確認すること。
2. P2PQuake と Wolfx の eventId が同一形式か。異なる場合、両経路の同一 EEW は重複判定をすり抜けて二重送信になる。Python でも同じ状態であり、実フレームで確認すること。
3. 各フィード・R8 JSON・J-ALERT ページの実サイズと、Atom フィードの entry 滞留期間。メモリ上限と処理済み id 件数はこの実測で決める。
4. TLS WebSocket 2本＋HTTPS 取得を同時に保持したときの空きヒープ。PSRAM の有無を含む基板構成の確認。
5. 気象警報の見出し・本文の優先度（5、11〜13）が通常文より後になる現行割り当てを、Lite でも維持するか。
6. VXSE51/52（JMA 地震・津波電文）を P2PQuake 障害時の代替として持つか。Python では取得関数だけあって定期実行されていない。
7. MQTT 直送と Discord 送信を Lite 本体に持つか、別段（既存 JPEQ 等）に任せるか。
8. 状態の永続化（火山・河川・台風・津波履歴は Python ではファイル保存）。Lite で再起動をまたいで保持するか、起動時種付け（再送しない）で足りるか。

## 12. 本 Stage の実装物

`net/` 配下。解析・状態のロジックは Arduino 非依存の C++17 で、通信はインターフェース（`transport.h`）の向こう側。

| ファイル | 内容 |
|---|---|
| `include/jpeq_lite/net_config.h` | 公開エンドポイント既定値と周期の定数 |
| `include/jpeq_lite/transport.h` | 時計・フレーム受信・HTTP GET のインターフェース |
| `include/jpeq_lite/eew.h` / `src/eew.cpp` | P2PQuake / Wolfx EEW 解析、`EewGate`（重複・フィルタ・取消・スロットル） |
| `src/json_min.h` / `src/json_min.cpp` | 上限付き JSON パーサ（内部用） |
| `include/jpeq_lite/weather_state.h` / `src/weather_state.cpp` | 気象警報状態表（格上げ・降格・解除・部分失敗保持・再送抑制） |
| `include/jpeq_lite/send_queue.h` / `src/send_queue.cpp` | 優先度送信キュー（溢れ時は最低優先度を破棄、重複抑制） |
| `include/jpeq_lite/health.h` / `src/health.cpp` | 健全性トラッカ、切替ホールドダウン、backoff |
| `tests/test_main.cpp` / `run_tests.sh` | ホストテスト（g++、ASan/UBSan 付き） |
| `audit-v0.1.md` | バグ探し監査ノート |
