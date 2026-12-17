# JPEQ Lite 実DM準備・中継検証・ペーシング測定 報告 v0.1（2026-12-14）

前提: LoRa TX解決済み（帯域幅コード）、実ノード受信確認済み、
チャンネルJPEQLITE（公開鍵EQ==）。本番・Surface未接触、書き込みなし。

## 1. DM受信経路の監査と修正

経路: SX1262連続RX（TXタスクが所有、ペーシング間隔でポーリング）
→ relay判定（生パケット）→ RXキュー → DMタスクで復号
（チャンネルPSK / PKI）→ NodeInfo/Routing/テキスト分岐
→ DmGate（重複・60秒クールダウン）→ 返信行生成
→ パイプライン優先度90 → TXタスク（wantAck付き、ACK追跡・再送1回）。

### 見つけた欠陥と修正

1. **鍵未知のPKI DMが無言で落ち、永久にDMが始まらない**（最重要）。
   実ノードは相手の公開鍵が無いと平文DMを送らない
   （PKI_SEND_FAIL_PUBLIC_KEY）ため、T1000-Eからの実DMは必ずPKI
   （ハッシュ0）。復号には送信者の公開鍵が要るが、相手の
   NodeInfo放送は相手のプライマリチャンネルで出るため、
   JPEQLITEがセカンダリだと鍵を学べない。従来は復号失敗を
   `kNotForUs` として無言破棄していた。
   修正: 復号不能を種別分けし（`kPkiUndecryptable` /
   `kOtherChannel`）、自局宛てwantAck付きには純正ファームウェア
   同様Routing NAKを返す。PKI形には `PKI_UNKNOWN_PUBKEY (35)`、
   未保持チャンネルには `NO_CHANNEL (6)`。35を受けた送信者は
   NAKが届いたチャンネル（＝JPEQLITE）へ自NodeInfoを送るため、
   鍵を学べて再送が復号できる。NAKは送信者あたり15秒に1回へ
   制限（ヘッダは未認証のため反射防止）。wantAck無しのPKI形には
   自User＋鍵入りのNodeInfo要求を送る（60秒制限）。
   鍵保持時の復号失敗（古い鍵）にも35を返す点は純正と違う
   （NO_CHANNELではなく）。新しいNodeInfoが届けば鍵不一致置換
   （v3.5）が働くためで、ログでは `sender_key=known(stale?)` と
   区別する。判定は `src/send/dm_rx_policy.hpp` に分離し
   ホストテスト済み。
2. **NodeInfo要求（want_response）に応答していなかった**。
   `parse_data` がData field 3を捨てていた。起動300秒＋6時間の
   放送を聞き逃した相手は我々の鍵を学べず、DM送信自体を拒否
   される。修正: want_responseを解析し、自NodeInfo＋鍵を
   要求者宛てに返す（送信者あたり60秒制限）。空ペイロードの
   要求（純正アプリ形式）も要求として扱い、空UserでノードDBを
   汚さない。あわせてシリアル `nodeinfo` で即時放送できる
   ようにした（300秒待ち回避）。
3. **NodeInfo要求が空だった**。自User＋公開鍵入り＋want_response
   に変更。相手は要求自体で我々の鍵を学び、返信で相手の鍵が
   届く。
4. **他ノード宛てパケットの扱い**。従来は自チャンネルで復号
   できる他宛てDM本文をログに出し、他宛てRoutingもACK追跡に
   触れていた。修正: 他宛てはNodeInfoだけ学習（純正同様の
   無差別学習）、他は無言破棄。Routingは自局宛てのみ処理し、
   送信者が追跡対象と一致することも確認する。
5. **Routingエラー再送が重複除外に食われていた**。返信投入時に
   記録される15秒の重複除外が、直後の再送（同一文面・同一宛先）
   を抑制していた。修正: 再送（dm_resends>0）は重複除外を
   通さない（pipeline.hpp）。
6. **ログの明確化**。受信DM（送信者・id・RSSI/SNR・本文）、
   復号不能DM（ハッシュ・want_ack・鍵有無・取った行動）、
   鍵学習、NodeInfo要求/応答、コマンド（id・経路 lora-pki /
   lora-plain）、返信投入（件数・PKI/plain・宛先）、返信送信
   （mode・宛先・id・LoRa成否）、ACK確認/再送、をシリアルに
   出す。鍵の値自体は出さない。`txstat` のDMSTATに
   undecryptable/nak件数を追加。

### 既存で正しかった点（確認のみ）

- 平文フォールバック（鍵未知の送信者へはチャンネル鍵DM）、
  未登録送信者へのNodeInfo要求（1時間1回、返信は遅らせない）、
  鍵不一致置換の制限、クールダウン60秒・(送信者,id)重複除外、
  wantAck DMへのRouting ACK（コマンドでなくても返す）、
  返信wantAck追跡とエラー/240秒で1回再送、自NodeInfo放送
  300秒＋6時間。いずれもPython同等として維持。
- DM返信は優先度90のため、通常送信のペーシング（既定12.1秒）
  の後ろに並ぶ。ACKは直接ジョブで先に返る。

## 2. 中継検証

既存ホストテスト（send_test）で hop減算・hop_start/want_ack/
via_mqtt保持・重複除外・暗黙ACK取消・next_hop（他局破棄／自局
なら解除）・自局発/自局宛て/hop0破棄・TTL・キュー上限・陳腐化・
競合遅延のSNR重み・最早期限順を網羅済み。今回追加:

- EEW優先のホストモデルテスト: 中継期限到来中でも緊急チャンク
  保持中は中継を出さず、EEWが先に選ばれ、送信後に中継が出る
  こと（`relay_may_transmit`＋`pick_next`）。
- シリアル `relaytest all`: 全判定を1回の注入列で実行し、
  各判定をログに出す（注入時は全判定、実受信時は queued/
  cancelled のみ＋カウンタ）。
  期待列: queued → cancelled-ours（暗黙ACK）→ duplicate →
  hop-exhausted → next-hop-other → queued（next_hop=自局、
  TX時に解除・hop1）→ dm-to-us → own → queued（放送hop3、
  TX hop2）。最後の放送と6番目が実際に電波に出る。
- 実ノードでの中継証拠: `relaytest`（単発、放送hop2）の
  再放送がT1000-EのJPEQLITEチャンネルに
  `[[TEST]] JPEQLITE relay test`（送信者 !0000feed）として
  表示されること。同じidの再実行は重複除外で出ないため、
  繰り返すときは `relaytest <新しいid>`。`relaytest all` の
  9番目も同様に表示される。シリアル側は `[relay] tx ...
  hop_after=1 lora=OK` と `relay` のカウンタ（queued/tx_ok/
  duplicates/cancelled）が証拠になる。なお実トラフィックの
  中継は、相手ノードの放送がLite経由で届く形では直接観測
  しにくい（重複はアプリで1つに畳まれる）ため、注入＋
  カウンタが主な証拠になる。

## 3. ペーシング測定 `pacetest`

- `pacetest [n] [interval_ms]`（既定20件・5000ms、範囲
  n=1..100、interval=1000..60000）、`pacetest stop`。
- `[[TEST]] pacetest <開始時刻HHMMSS> i/n` をJPEQLITEへ放送。
  MQTT/Discord複写なし（受信数はLoRaのみの数になる）。
  通常ペーシングは迂回する（間隔そのものが測定対象）。
  期限到来済みの通常チャンクと直接ジョブ（ACK/NodeInfo）の
  後ろ、中継の前。
- EEWでは中断する: 緊急チャンク保持またはEEW処理中を検出した
  時点で残りを取消し `[pace] ABORTED (EEW) sent=i/n` を出す。
  送信中の1パケット分だけはEEWも待つ（通常チャンクと同じ上限）。
- スケジューリングは `src/send/pace_test.hpp` に分離。
  期限は開始＋i×間隔の格子。CAD等で遅れても格子は維持し、
  1間隔以上遅れたら再同期してバーストしない。送信ごとに
  `[pace HH:MM:SS] i/n id=... lora=OK cad_ms=... late_ms=...`
  を出し、終了時に sent/failed/late_max を出す。
- ホストテスト: 引数解析、格子・遅延・再同期、EEW中断
  （初回・途中）、停止、文面形式。

## 4. 実機テスト手順（YNGMT向け）

前提: Lite予備機に新版を書き込み済み、T1000-EにJPEQLITE
チャンネル設定済み、両者が電波の届く範囲。

### DMテスト

1. シリアルで `nodeinfo` と打つ（自NodeInfo＋鍵を即放送）。
   ログに `[tx] nodeinfo -> !ffffffff OK` が出る。
   T1000-E側のノード一覧に JPEQLITE が現れることを確認する
   （現れない場合は最大で放送周期を待つか、もう一度
   `nodeinfo`）。
2. razrのアプリで JPEQLITE ノードへDMとして `#EQ` とだけ送る
   （チャンネルへの投稿ではなくDM）。
3. 期待される動き:
   - Liteが相手の鍵を未保持の場合、最初のDMは復号できず
     `[rx] undecryptable DM ... action=nak-pki-unknown-pubkey`
     が出て、T1000-Eが自NodeInfoを送り、Liteに
     `[dm] learned public key for !...` が出る。この最初の
     `#EQ` には返信が来ない（アプリ側でエラー表示になる
     ことがある）。数秒待って、もう一度 `#EQ` を送る。
     （未受理のため60秒クールダウンには掛からない。）
   - 鍵を保持済みなら初回から返信が来る。
   - 返信は最大5件のDMで、各行
     `[[EQ HISTORY]] YYYY/MM/DD HH:MM <震源地英語> | M:<値> | I:<震度>`
     形式（履歴が空なら
     `[[EQ HISTORY]] No recent earthquakes with intensity >= 3`
     の1件）。現状の履歴はネットワーク取得で種付けされた
     地震履歴（直近で震度3以上）から新しい順に最大5件。
     具体的な震源地・日時はその時点の履歴によるため固定
     できない。返信は優先度90のため、通常送信と重なると
     12秒程度遅れることがある。60秒待っても来なければ
     シリアルの `[rx DM ...]` の有無で切り分ける
     （無ければ電波/チャンネル、あれば `[dm] command` 以降）。
   - アプリ側では送信にACKが付き（チェック表示）、返信DMが
     JPEQLITEとのDMスレッドに届く。
4. 次のコマンド（例 `#VOL`、`#WX`）は60秒以上空けて送る。
   60秒以内の同一送信者からのコマンドはクールダウンで
   無言破棄される（シリアルに `[dm] dropped (cooldown)`）。

### 中継テスト

1. シリアルで `relaytest all`。期待判定列（上記2）が
   `[relay] <判定> from=!0000feed ...` で並び、続いて
   `[relay] tx ... hop_after=1` と `hop_after=2` が出る。
2. T1000-EのJPEQLITEチャンネルに
   `[[TEST]] JPEQLITE relay test` が表示されることを確認
   （9番目の再放送。送信者は実在しない !0000feed 表示）。
3. `relay` でカウンタ確認（queued/tx_ok/duplicates/
   cancelled が増えていること）。

### ペーシング測定

1. T1000-Eを置く場所を決め、アプリでJPEQLITEチャンネルを
   開いておく。
2. シリアルで `pacetest 20 5000`（20件・5秒間隔、約100秒）。
3. T1000-Eに届いた `[[TEST]] pacetest <時刻> i/20` の件数を
   数える。受信率＝届いた件数/20。欠けた番号がそのまま
   欠落位置になる。シリアル側の `lora=FAIL` は送信失敗で
   あり受信欠落とは分けて数える。
4. 間隔を変えて繰り返す場合は `pacetest 20 3000` 等。
   途中で止める場合は `pacetest stop`。EEWが来たら自動で
   中断し、その回は測定として無効。

## 5. 変更ファイル

- 新規: `src/send/dm_rx_policy.hpp`、`src/send/pace_test.hpp`、
  `firmware/dm_relay_pace_test.cpp`、
  `firmware/run_dm_relay_pace_test.sh`、本報告。
- 変更: `src/send/mesh_rx.hpp`（want_response解析、復号不能の
  種別分け、Routing NAK構築、NodeInfo要求形式）、
  `src/send/relay.hpp`（EEWゲート関数、陳腐化した注記更新）、
  `src/pipeline.hpp`（DM再送の重複除外免除）、
  `JPEQLITE.ino`（区切り明示の最小編集: include、ポリシー/
  カウンタ、pacetestキューとTXタスク組み込み、dm_task受信
  処理、シリアル nodeinfo/pacetest/relaytest all、ログ追加）、
  `firmware/dm_test.cpp`（種別期待値更新、再送テスト追加）。
- 別エージェントの辞書更新領域とは重なっていない（diff確認済み）。

## 6. テスト結果

- 新規ホストテスト `run_dm_relay_pace_test.sh`: 75件合格。
- 既存 `run_send_test.sh`: 185件合格。`run_dm_test.sh`: 99件合格
  （再送テスト1件追加）。
- Arduinoコンパイル確認: 未実施（理由は親への報告に記載。
  Surfaceでのコンパイル・書き込みは親側で実施）。
