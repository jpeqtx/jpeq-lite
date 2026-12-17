# JPEQ Lite core（描画・辞書）

ESP32-S3向けJPEQ Liteのうち、ArduinoにもESP-IDFにも依存しないC++17コア。
みちびき災危通報（MT43/MT44）の英語描画と、コンパクト辞書（JPD1）の読み込みを担う。
設計全体は `../design/architecture-v0.1.md` を参照。

## 構成

- `include/jpeq_lite/dictionary.hpp` / `src/dictionary.cpp`
  JPD1辞書の検証・二分探索。索引は起動時にPSRAMへ複写する想定で、
  引き当ては割り当てなし・フラッシュ書き込みなし。
- `include/jpeq_lite/render.hpp` / `src/render.cpp`
  MT43全カテゴリとMT44の英語描画、訂正・取消、訓練・試験の `[[TEST]]`、
  未知・未英訳・予約コードの可視保持、送信直前の日本語最終ガード、
  分割チャンクへの `[[TEST]]` 維持。英語は辞書と固定テンプレートのみで、
  実行時の翻訳はしない。
- `tools/compile_dict.py`
  JSON辞書をJPD1バイナリへ変換する。出典・状態・補助欄を保持し、
  未英訳・予約・範囲項目を落とさない。日本語名と注記は端末に載せない。
  重複JSONキーは中止し、書き出したバイナリの往復検証まで行う。
- `tools/gen_regression_cases.py`
  回帰文例（`../../dcr-dict-build/regression-examples.md`）から
  テスト用ヘッダを生成する。
- `data/dcr_dict.bin` / `data/jpeq_dict.bin` / `data/manifest.json`
  変換済み辞書と、その件数・サイズ・ハッシュの記録。
- `tests/test_render.cpp` 回帰文例19件の文字列一致を含むホストテスト。
- `tests/test_compile_dict.py` 辞書変換器のテスト。
- `tests/differential_fuzz.py` Python参照実装との差分ファズ。
- `tests/bench_eew.cpp` EEW描画経路のホスト側マイクロベンチマーク。

## 使い方

```
make test    # 辞書生成 + C++テスト + 変換器テスト
make bench   # EEW描画+ガードの実測（ホスト）
python3 tests/differential_fuzz.py 20261213 600   # Python参照実装と差分比較
```

辞書の元JSONは `../../logic-completeness-2026-12-13/` のコピーを既定とし、
`make data DCR_JSON=... JPEQ_JSON=...` で差し替えられる。
本番辞書・本番受信機・稼働中のPython版JPEQには触れない。

## 状態

ホスト（g++、ASan/UBSan含む）で検証済み。ESP32-S3実機でのビルド・遅延・
PSRAM挙動は未確認。数値と監査記録は設計書に記した。
