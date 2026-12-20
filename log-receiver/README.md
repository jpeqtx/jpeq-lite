# JPEQ Lite ログ受信（旧JPEQ PC側）

JPEQ Liteは機内にログを2世代だけ保持し、回転で捨てる世代を
旧JPEQ PCへHTTP POSTで直接送る。受信側はこのフォルダの
`jpeqlite_log_receiver.py`（Python標準ライブラリのみ）で、
受け取ったログをそのまま **JPEQLITEフォルダ** の `logs/` に
保存する。Python版JPEQのフォルダとは別であり、混ぜない。

送信が成功するまで、捨てる世代は機内のフラッシュに保留され
続ける。PCが止まっていてもログは失われず、復帰後に再送
される。再送で同じ内容が二重に保存されることはない
（内容ハッシュで重複を判定する）。メール添付は、HTTP未設定
の場合と、HTTPが丸1日失敗し続けた場合・保留が滞留上限を
超えた場合の予備経路として残る。

## 配置と起動（PC側）

`jpeqlite_log_receiver.py` を `~/Documents/python/JPEQLITE/`
に置き、次で起動する。保存先は既定で
`~/Documents/python/JPEQLITE/logs/` になる
（スクリプトの隣の `logs/`）。

```bash
python3 ~/Documents/python/JPEQLITE/jpeqlite_log_receiver.py
```

動作確認は別ターミナルで次を行う。

```bash
curl http://127.0.0.1:8765/health
```

主なオプション（`--help` で全項目）:

| オプション | 既定 | 意味 |
|---|---|---|
| `--port` | `8765` | 待ち受けポート。機体側 `JPEQLITE_LOG_HTTP_PORT` と一致させる |
| `--path` | `/jpeqlite/log` | POST先パス。機体側 `JPEQLITE_LOG_HTTP_PATH` と一致させる |
| `--log-dir` | スクリプト隣の `logs/` | 保存先フォルダ（環境変数 `JPEQLITE_LOG_DIR` でも指定可） |
| `--token` | なし | 共有トークン（環境変数 `JPEQLITE_LOG_TOKEN` でも指定可）。機体側 `JPEQLITE_LOG_HTTP_TOKEN` と一致させる |
| `--allow-ip` | 制限なし | このIPからのPOSTだけ受ける（複数指定可）。機体のIPを指定すると堅い |
| `--max-bytes` | `1048576` | 1回のPOSTの上限バイト数 |

常駐させる場合は、例えば systemd のユーザーサービスに
登録する（トークンを使う場合は `Environment=` に書くか、
環境ファイルから読ませる。トークンを公開リポジトリに
書かない）。

```ini
# ~/.config/systemd/user/jpeqlite-log-receiver.service
[Unit]
Description=JPEQ Lite log receiver
After=network-online.target

[Service]
ExecStart=/usr/bin/python3 %h/Documents/python/JPEQLITE/jpeqlite_log_receiver.py
Restart=on-failure

[Install]
WantedBy=default.target
```

```bash
systemctl --user daemon-reload
systemctl --user enable --now jpeqlite-log-receiver.service
```

## 機体側の設定

スケッチフォルダの `send_config.h`（`send_config.example.h`
をコピーして実値を入れる。リポジトリには入れない）に次を
書く。`HOST` は旧JPEQ PCのLANアドレスである。

```c
#define JPEQLITE_LOG_HTTP_HOST "192.168.10.111"
#define JPEQLITE_LOG_HTTP_PORT 8765
#define JPEQLITE_LOG_HTTP_PATH "/jpeqlite/log"
#define JPEQLITE_LOG_HTTP_TOKEN ""   // 使う場合のみ実値
```

`HOST` が空ならHTTP送信は無効で、従来どおりメール添付で
送る。平文HTTPであるため、家庭内LAN専用とし、インターネット側へ
ポート開放しない。LAN内に信頼できない機器がある
場合はトークンと `--allow-ip` を併用する。

## 保存されるファイル

ファイル名は送信時刻付きの
`jpeqlite-log-YYYYMMDD-HHMMSS-<内容ハッシュ先頭16桁>.log`
（NTP未同期時は `jpeqlite-log-uptime<秒>s-...log`）。
中身は機内のログそのまま（時系列、カテゴリは各行の中に
ある）であり、メール添付のようなカテゴリ別並べ替えは
しない。全世代がこのフォルダに集まる。

## テスト

```bash
cd log-receiver
python3 -m unittest test_jpeqlite_log_receiver -v
```
