# Reticulumゲートウェイ（旧JPEQ PC）

JPEQ Liteの災危通報を、Meshtasticに加えてReticulumのLXMF
メッセージとしても配信する。電文フォーマットは変えない。
英語定型文をそのまま転送する。

## 形
- 旧JPEQ PCで常駐。Liteが既に発行しているMeshtastic MQTT
  チャンネルを購読し、Liteノードからの放送テキストだけを
  LXMFで購読者アドレスへ送る。ファームウェア変更なし。
- 同じパケットのLoRa/MQTT二重受信はパケットIDで止める。
- RNS/LXMF未導入時・`--dry-run` 時はJSONLキューへ溜める。

## 準備（旧JPEQ PC）
1. `pip install rns lxmf`（Reticulum本体とLXMF）。
2. `config.example.json` をコピーし、`lite_node`（Liteの
   ノードID）と `subscribers`（LXMF配送アドレスのhex一覧）を
   記入する。ブローカー/チャンネル設定は `yn_r_config` の
   YN_Rクライアント設定を共用する。秘密値は設定ファイルのみ。
3. まず確認: `python3 reticulum_gateway.py --config gateway.json --dry-run`
4. 本番: `python3 reticulum_gateway.py --config gateway.json`

## 未確認
- 実RNS網での到達は未検証（この作業環境にRNSなし）。
  dry-runキューと受信フィルタはテスト済み。
- 購読者アドレスの登録方法（自己申告・承認）は運用判断待ち。
