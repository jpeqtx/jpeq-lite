# OTA配布（旧JPEQ PC）

旧JPEQ稼働PCの `JPEQLITE/ota/` フォルダから、ファームウェアと
辞書（地名・警報名・固定文）を配布する。JPEQフォルダとは別。

## 初回だけ
1. 鍵を作る: `python3 sign_manifest.py --genkey ota_sign_key.hex`
2. 同じ値を装置の `send_config.h` に `OTA_SIGN_KEY_HEX` として書く。
   鍵ファイルと `send_config.h` はリポジトリに入れない。
3. 装置の `/config.json` に
   `OTA_MANIFEST_URL = http://<旧PCのLANアドレス>:8766/ota/manifest.json`
   を設定する。

## 配布のたび
1. 配るファイルを `JPEQLITE/ota/` に置く
   （`JPEQLITE.ino.bin`、`dcr_dict.dict`、`jpeq_dict.dict`）。
2. マニフェストを作って署名する:
   ```
   python3 sign_manifest.py --key ota_sign_key.hex \
     --version 1.2.3 --base-url http://<旧PC>:8766/ota/ \
     --dictionary dcr_dict.dict --dictionary jpeq_dict.dict \
     --out manifest.json
   ```
   ファームウェアは `--firmware JPEQLITE.ino.bin` を足す。
   辞書のみ・ファームウェアのみ・混在いずれも可。
3. サーバを起動する（常駐可）:
   `python3 serve_ota.py --dir ~/JPEQLITE/ota --port 8766`
   マニフェスト記載ファイル以外は配らない。
4. 装置側は定期確認で取得する。辞書は世代切替後、再起動で
   読み込む。ファームウェア適用は静穏条件＋手動 `ota apply`
   （`OTA_AUTO_APPLY` 既定OFF）。

## 注意
- 平文HTTPは家庭LAN内のみ。真正性は署名とSHA-256で担保する。
- 署名検証: `python3 sign_manifest.py --key ota_sign_key.hex --verify manifest.json`
