# state_store — 状態永続化と起動時種付け

JPEQ Lite stage task C。根拠は `PARITY-GAPS-v0.1.md` の未達
2（DM返信材料の充填）と 6（起動時抑制・状態種付け）、および
`net/inputs-spec-v0.1.md` §6（気象警報の状態と差分）。

- `state_store.hpp` — ヘッダのみ。核は Arduino 非依存で
  文字列入出力。LittleFS グルーは `#ifdef ARDUINO` の中だけ。
- ホストテスト: `firmware/state_test.cpp` +
  `firmware/run_state_test.sh`（g++ -std=c++17、ASan/UBSan、
  実トラッカーと結合して種付け意味論まで検証）。
- スケッチ・既存ファイルは変更していない。配線は未了。

名前空間は `jpeq_lite::state_store`。

## 何を保存するか

再起動をまたいで再送を防ぐための状態だけを保存する。
現在状態そのものは起動後の初回取得で再構築する。

| 節 | 内容 | 対応する既存構造 |
|---|---|---|
| 気象 | 送信済みスナップショット（区域コード→警報種別コード集合） | `WeatherStateTable::Area::lastSentSnapshot` |
| 火山 | 火山コード・名前→現在レベル＋送信済みレベル・条件・警報種別・発令時刻 | `VolcanoTracker::State` |
| 河川 | 名前＋河川コード→現在レベル＋送信済みレベル・県・発令時刻 | `RiverTracker::State` |
| 台風 | 番号・名前・階級・要約ハッシュ・最終確認時刻・消滅状態 | `TyphoonTracker::State`（指紋文字列の FNV-1a64 ハッシュ） |
| 津波 | 発令中区域（名前・grade・地域コード）・イベントID・発令時刻 | `TsunamiTracker::grades_` ほか |
| 処理済み | フィード entry id の FNV-1a64 ハッシュ、リング512件 | `ProcessedIds`（上限512、ハッシュ方式は同一） |
| 記念日 | 送信済みキー（年を含む、例 `2026:<event-id>`）、上限256件 | 新規。Python 記念日放送の再送防止 |
| 定時テスト | 最後に送ったスロット（例 `2026-12-13T15`）と時刻 | 新規。`[[SCH_TX]]` 9/12/15/18/21時 |

DM履歴・ノード鍵の永続化はスケッチ側に既にある
（`/state/dm_history.txt`、`/state/nodes.txt`）ので含めない。

## 形式

版付き行テキスト。タブ区切り、文字列欄はパーセント
エスケープ（`%`・タブ・CR・LF・制御文字。空文字列は `%00`。
UTF-8 はそのまま）。末尾に CRC32 とバイト長の行を持つ。

```
JPEQLITE-STATE<TAB>1
saved<TAB><epoch>
W<TAB><区域コード><TAB><種別コード,種別コード,...>
V<TAB><コード><TAB><レベル><TAB><送信レベル><TAB><送信有効0/1><TAB><更新epoch><TAB><名前><TAB><条件><TAB><送信条件><TAB><警報種別><TAB><送信警報種別><TAB><発令時刻>
R<TAB><レベル><TAB><送信レベル><TAB><送信有効0/1><TAB><更新epoch><TAB><名前><TAB><河川コード><TAB><県><TAB><発令時刻>
T<TAB><要約ハッシュ16桁hex><TAB><最終確認epoch><TAB><消滅0/1><TAB><消滅epoch><TAB><番号><TAB><名前><TAB><階級>
S<TAB><発令epoch><TAB><イベントID>
A<TAB><地域コード><TAB><grade><TAB><区域名>
P<TAB><ハッシュ16桁hex>            （古い順、1行1件）
M<TAB><記念日キー>
X<TAB><スロット><TAB><epoch>
end
crc32<TAB><8桁hex><TAB><この行より前のバイト長>
```

破損時の扱い: 版違い・CRC不一致・長さ不一致・切り捨て・
未知タグ・範囲外の値・上限超過・キー重複のいずれでも、
`deserialize` は空状態＋`error=true` を返す。部分状態は
返さない。呼び出し側は初回取得の種付けに落ちる。種付けは
送信を抑制する方向なので、破損が再放送にはならない。
CRLF へ変換されたファイルは CRC 不一致で弾く（推測で
読まない）。

`serialize` 側も同じ検証を行い、範囲外・上限超過・キー
重複では失敗を返す（既存ファイルを上書きしない判断が
できる）。例外はリング2節で、処理済みは新しい512件、
記念日は新しい256件を残す。種別コードが空の気象区域は
書かない。種別コードは整列・重複除去する。

## 上限（バウンド）

| 対象 | 上限 | 根拠 |
|---|---|---|
| 気象区域 | 160 | `WeatherStateTable::Config::maxAreas` |
| 区域あたり種別 | 16 | 同 `maxKindsPerArea` |
| 火山 | 128 | `VolcanoTracker::seed` の上限 |
| 河川 | 512 | `RiverTracker::seed` の上限 |
| 台風 | 32 | `TyphoonTracker::seed` の上限 |
| 津波区域 | 128 | `TsunamiTracker::noteExternal` の上限 |
| 処理済みハッシュ | 512 | inputs-spec §10（Python 5000件の縮小） |
| 記念日キー | 256 | 新規 |
| 名前・警報種別 | 64バイト | 新規 |
| 条件・県・階級・スロット | 32バイト | 新規 |
| 河川コード・台風番号 | 16バイト | 新規 |
| イベントID | 128バイト | 新規 |
| シリアライズ全体 | 192KiB | 上記上限での最悪約155KiBに余裕を持たせた値。入出力とも超過は拒否 |

通常時（気象数区域、火山数件、処理済み512件）は数KiB程度。

## 起動時種付けと120秒抑制

Python の挙動（inputs-spec §6）: 起動時に現行警報を
送信済み基準として種付けし、送信経路は120秒間送らない。

- `StartupSuppression` — 単調ミリ秒（Arduino `millis()`）の
  120秒窓。`begin(now_ms)` 前も抑制中として扱う（種付け前に
  送らない）。32ビット `millis()` の巻き戻しに対応。
- トラッカー種付けラッパー（テンプレート。net ヘッダを
  含まないので vendor 配置でもそのまま使える）:
  - `seedWeatherFirstFetch(table, observations, now)` →
    `WeatherStateTable::seedWithoutSend`
  - `seedVolcanoFirstFetch(tracker, parsed_list, now)` →
    `VolcanoTracker::seed` を各件に。レベル2以上で保持した
    件数を返す。保持された火山は `tracker.snapshots()` に
    残るので DM 返信材料になるが、放送はしない。同じ電文の
    `apply()` は無送信、格上げは送信になる（テスト済み）。
  - `seedRiverFirstFetch` / `seedTyphoonFirstFetch` /
    `seedTsunamiFirstFetch` — 同型。
- `PersistedState` 側の同等物: `primeAsSent(state)` /
  `seedFromFirstFetch(state)` が送信済みスナップショットを
  現在値に合わせる（火山はレベル2以上、河川はレベル3以上
  のときだけ送信有効。トラッカーの `seed` と同じ条件）。
  差分判定は `weatherChangedAreas` / `volcanoWouldSend` /
  `riverWouldSend`。解除・降格も送信対象として判定する。
  気象区域が全解除した場合は変更一覧に入れない（解除文は
  lifted 経路の担当、Python と同じ）。

### 復元と種付けの順序（配線時の判断）

永続化と種付けは役割が違う。推奨する順序:

1. 起動直後: `loadFromLittleFs()` で復元する。記念日・
   定時テスト・処理済みハッシュはここでしか得られない。
   火山・津波・台風の復元値は初回取得が終わるまでの
   DM 返信材料と、台風の消滅判定時刻に使う。
2. 初回取得: 各トラッカーへ種付けする（放送しない）。
   停止中に起きた格上げも放送しないのが Python の起動時
   挙動であり、同等化の基準はこちら。
3. 120秒抑制が明けてから通常の `apply()` 判定に移る。
4. 状態が変わるたび（送信判定の後）に `saveToLittleFs()`。
   書き込みは一時ファイル＋rename。rename が既存ファイルを
   置き換えない LittleFS の仕様のため、旧ファイル削除と
   rename の間で電源が落ちると状態を失う。その場合は
   種付けに落ちる（再放送はしない）。

停止中の変化を放送したい場合は、種付けの代わりに復元値と
初回取得の差分（`weatherChangedAreas` 等）で判定する。
ただしそれは Python と違う挙動になるので、要判断事項。

## トラッカー側に不足しているアクセサ（net/ は未変更）

配線時に必要になるが現行 API に無いもの。いずれも
`net/` 側の追加が要る。本モジュールはそれなしで動く形に
してある（呼び出し側が値を保持して渡す）。

1. `WeatherStateTable`: 送信済みスナップショットの読み出し
   （`allAreas()` は現在種別のみ）と、スナップショットだけの
   復元。現状は `seedWithoutSend(観測)` で現在種別ごと
   種付けるしかなく、注意報を含む現在状態は初回取得で
   再構築する前提になる。保存がスナップショットのみなのは
   そのため。
2. `VolcanoTracker`: `Snapshot` に火山コード・送信済み
   レベル・送信条件・送信警報種別が無い。`State` 自体も
   コードを保持していない（キーは名前）。復元用の
   `seed` 相当はあるが、送信済みスナップショットを現在値と
   別に復元する口が無い。永続化側は両方持っている。
3. `RiverTracker`: `Snapshot` に送信済みレベルが無い。
   復元は `seed` のみ（送信済み＝現在値になる）。
4. `TyphoonTracker`: 要約指紋文字列が private で、
   `Snapshot` にも無い。保存する要約ハッシュは、呼び出し側が
   描画した要約文（または指紋が公開されたらその文字列）を
   `summaryHash()` でハッシュ化して渡す。復元して
   `apply()` の再送抑制に効かせる口も無い（`seed(batch)` は
   電文そのものが要る）。現状、台風の永続化は消滅判定時刻と
   DM 材料の保持が主用途。
5. `TsunamiTracker`: `grades()` は読めるが、発令 epoch と
   イベントID・指紋は読めない。`seed(parsed, now)` は発令
   epoch を現在時刻に置くため、解除抑制（90秒・300秒）の
   起点が起動時刻にずれる。永続化側は発令 epoch を持って
   いるので、復元口ができればそのまま渡せる。
6. `ProcessedIds`: ハッシュ列の書き出し・読み込みが無い。
   本モジュールの `ProcessedHashRing` が同じ FNV-1a64・同じ
   リング意味論で書き出し／読み込みを持つ。`ProcessedIds`
   を使い続ける場合は、id 文字列を再投入する以外に復元
   できない（ハッシュからは id に戻らない）。

## テスト

`firmware/run_state_test.sh`（233項目）:

- 全節の往復（日本語・エスケープ・空文字列含む）、
  再シリアライズのバイト一致、空状態の往復。
- 破損: バイト反転（本文・CRC行）、切り捨て、版違い、
  未知タグ、重複キー、範囲外、上限超過、NUL 混入。
  CRC を正しく付け直した上での意味的破損も含む。
  いずれも空状態＋エラー旗になること。
- 上限: シリアライズ側の拒否、リングの新しい側保持。
- 種付け意味論（実トラッカー）: 気象・火山・河川・台風・
  津波とも、種付け後に同じ取得では送信差分が出ず、
  格上げでは出ること。火山レベル2が DM 材料として保持
  され放送されないこと。
- 120秒抑制（開始前・境界・`millis()` 巻き戻し）。
- LittleFS グルーはモックヘッダでのコンパイル確認のみ。
  実機確認は未実施。
