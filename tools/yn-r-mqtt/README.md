# YN_R MQTT 仮想ノードクライアント（yn_r_mqtt.py）

MeshtastiQuest の仮想ノード YN_R（YN_Retro）を、LoRa ノードを持ち歩いていない
ときでも Muse／PC から使えるようにするための、依存なし Python クライアントです。
Meshtastic 公開 MQTT ブローカーへ接続し、JPEQ Lite 宛てに DM（`#EQ` 等の照会
コマンド、`#msg` 維持中継）を送り、返信を受け取ります。

実送信はまだ行っていません。オフライン検証（自己テスト、疑似ブローカーでの
送受信、Lite ファームウェアの C++ 実装とのバイト列一致）までが済んだ状態です。
実メッシュで届くかどうかは下記「未検証・要決定」を参照してください。

## ファイル

- `yn_r_mqtt.py` — 本体（Python 3.9+ 標準ライブラリのみ。AES-CTR と
  MQTT 3.1.1 を自前実装）
- `test_yn_r_mqtt.py` — オフラインテスト（疑似ブローカー含む）
- `config.example.json` — 設定例（秘密値は空欄。コピーして埋める）

## ワイヤ形式の根拠（既存の実証済み実装）

- `firmware/JPEQLITE/src/send/mesh_packet.hpp`
  Data protobuf（portnum=1、payload、bitfield 第9フィールド=OK_TO_MQTT）、
  AES-CTR nonce＝packetId(u64 LE)‖from(u32 LE)‖0（カウンタは末尾4バイト）、
  チャンネルハッシュ＝xor(名前) ^ xor(展開後PSK)、MeshPacket／
  ServiceEnvelope のフィールド番号、via_mqtt（第14）、hop_start（第15）。
  本スクリプトの envelope は、合成キー・同一入力でこのヘッダをホスト
  コンパイルした出力とバイト列が一致することを確認済みです
  （`test_yn_r_mqtt.py` の固定ベクトル）。
- `firmware/JPEQLITE/src/send/mqtt_wire.hpp`
  MQTT CONNECT（clean session、keepalive 60秒）、QoS 0 PUBLISH、
  トピック `<prefix>2/e/<チャンネル>/<ゲートウェイノードID>`。
- `miyoo-meshchat/src/meshsend.{h,cpp}`（MeshtastiQuest の YN_R 送信側）
  DM uplink の形：MeshPacket.to＝宛先、チャンネルPSK暗号（PKIではない）。
- `miyoo-meshchat/src/mqtt.{h,cpp}`
  SUBSCRIBE（QoS 0）、受信 PUBLISH QoS 0/1（QoS 1 には PUBACK）。

NodeInfo には公開鍵を載せません。そのため JPEQ Lite は YN_R の PKI 鍵を
保持せず、返信は平文チャンネル DM（MQTT コピー付き）で返る想定です。
Lite が別経路で YN_R の鍵を覚えていた場合、返信が PKI 暗号になり
本クライアントでは復号できません（その旨を表示します）。

## 設定

秘密値（ブローカーのユーザー名／パスワード、チャンネルPSK）はコードにも
この README にも書きません。実行時に設定ファイルから読みます。

### 方法1：専用 JSON（推奨）

`config.example.json` をコピーし、次を埋めてください。

- `mqtt.host` / `port` / `tls` / `username` / `password` /
  `topic_prefix`（通常 `msh/JP/`）
- `node.id` — YN_R のノード番号（`!xxxxxxxx`）。Flip の meshchat.cfg の
  `node_id`（または状態として保存された ID）と同じ値にしてください。
  ワークスペースのソースには実値が無いため、ここでは未設定です。
- `lite_node` — JPEQ Lite のノード番号。例の値は予備機の記録値です。
  実機の `txstat` 等で現在値を確認してから使ってください。
- `channels[].psk_b64` — 使うチャンネルの PSK（base64）。
  空欄のチャンネルは無効として扱われます。
- `default_key_b64` — PSK が1バイト略記の場合に必要な、展開後の
  16バイト既定鍵（base64）。値は `mesh_packet.hpp` の `default_psk()` /
  `miyoo-meshchat/src/meshtastic.h` の `DEFAULT_KEY` に記載されています。
  本スクリプトには埋め込んでいないため、略記 PSK を使う場合は
  この欄を1回埋める必要があります。16/32バイトの PSK を直接書く場合は不要です。
- `send_channel` — DM を送るチャンネル名（下記「未検証」参照）。
- `state_path` — packet ID カーソルの保存先（空欄なら
  `~/.local/state/yn-r-mqtt/packet_id.txt`）。

設定ファイルには秘密値が入るため、リポジトリへ入れないでください。

### 方法2：既存設定ファイルの取り込み

- `--from-meshchat-cfg <path>` — MeshtastiQuest の meshchat.cfg から
  host/port/username/password/region/node_id と
  `channel<N>=名前|PSK` を読みます。
- `--from-send-config-h <path>` — Lite の send_config.h から
  `JPEQ_MQTT_*` と `JPEQ_MESH_CHANNEL_NAME/KEY` を読みます。

取り込んだ値より専用 JSON の値が優先されます。略記 PSK の展開には
どちらでも `default_key_b64` が必要です。

## 使い方

```sh
cd ~/workspace/jpeq/lite-esp32s3/tools/yn-r-mqtt

# オフライン自己テスト
python3 yn_r_mqtt.py --selftest
python3 -m unittest test_yn_r_mqtt -v

# 送信せず、envelope の形だけ確認（ネットワーク接続なし）
python3 yn_r_mqtt.py --config yn_r_mqtt.json --dry-run --send '#EQ'

# NodeInfo を名乗ってから DM 照会を送り、返信を待つ
python3 yn_r_mqtt.py --config yn_r_mqtt.json --announce --send '#WX' --wait 180

# 維持中継（Lite 側 allowlist 登録が前提。下記参照）
python3 yn_r_mqtt.py --config yn_r_mqtt.json --msg '[[JPEQ]] test' --wait 60

# 受信だけ
python3 yn_r_mqtt.py --config yn_r_mqtt.json --listen --wait 300
```

主なオプション：`--to !xxxxxxxx`（宛先上書き）、`--channel 名前`（送信
チャンネル上書き）、`--nodeinfo-request`（Lite へ NodeInfo 要求）、
`--want-ack`（既定は無効。MeshtastiQuest／Python JPEQ の MQTT 形式に合わせた）、
`--all`（YN_R 宛て以外も表示）、`--wait 秒`（送信後の受信待ち。0で待たない）。

packet ID は保存カーソルから単調増加で払い出します（重複すると受信側の
重複排除で消えるため）。Flip アプリと同じ YN_R 番号を使う場合、両者の
カーソルは独立しているので、同時送信は避けてください。

## 返信の経路（コード確認済みの範囲）

- JPEQ Lite の DM 返信（平文チャンネル DM）は、自チャンネル
  （JPEQLITE）の MQTT envelope コピー付きで送られます
  （`JPEQLITE.ino` の `send_packet`）。本クライアントは
  `<prefix>2/e/JPEQLITE/+` と `<prefix>2/e/PKI/+`、および設定した
  全チャンネルのトピックを購読するので、返信が MQTT に出れば受け取れます。
- Routing ACK／NodeInfo 返信も、自チャンネル分は MQTT コピー付きです。
  プライマリ（LongFast）分は LoRa のみです。

## 未検証・要決定（実送信前に必要な確認）

1. **Lite への到達経路**：JPEQ Lite 自身は MQTT 購読をしておらず
   （publish のみ）、DM 受信は LoRa 経由だけです。したがって本クライアントが
   ブローカーへ publish した DM は、そのチャンネルを downlink 有効で保持する
   ゲートウェイノードが LoRa へ流して初めて Lite に届きます。
   - JPEQLITE チャンネルで送る場合：そのチャンネルを保持し downlink する
     ノードが実在するか未確認です（Lite 自身は該当しません）。
   - LongFast チャンネルで送る場合：JP の公開ゲートウェイが downlink する
     可能性はありますが、他ノード宛て DM を stock ファームウェアが
     downlink するかは未検証です。Lite はプライマリ LongFast も復号するので、
     届けば処理されます。返信は自チャンネルの MQTT コピーで受け取れます。
   - どちらが成立するかは、YNGMT の許可を得た実送信テスト
     （例：`#EQ` を1回送り、Lite のシリアルログ `[dm] command ... via=lora-plain`
     と返信受信を確認）で判定する必要があります。本作業では実送信していません。
2. **`#msg` の allowlist**：Lite の `msg_allowed_nodes`（`/config.json` の
   `MSG_ALLOWED_NODES`、シリアルでは `cfg set MSG_ALLOWED_NODES ...`）に
   YN_R のノード番号が無いと、`#msg` は拒否されます。既存の登録値を消さず、
   カンマ区切りで追加してください。照会コマンド（`#EQ` 等）には allowlist は
   不要です。
3. **YN_R のノード番号**：実値がワークスペースに無いため未設定です。
   Flip の meshchat.cfg から転記するか、新規に決めて上記 allowlist へ
   登録してください（推測で決めないこと）。
4. **略記 PSK の展開鍵**：上記 `default_key_b64` を1回埋める必要があります
   （コードへの埋め込みを避けたため）。
