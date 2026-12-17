# JPEQ Lite 送信文例・決定稿（ネット由来・衛星由来、全パターン）

2026-12-17作成。タイトル行規則（2026-12-17決定）: すべての電文は[[]]のタイトル行で始まる。購読者はタイトル行で報の区切りを判断する。例外は緊急地震速報（速報のためJPEQのまま[EEW]／[EEW #n]で始まる）と、Jアラート・Lアラート（<<J-ALERT>>／<<L-ALERT>>が区切り）である。Lv.表記、海上警報[MW]形式、気象U/G・D/G・解除を含む決定稿。構文はPython版JPEQ（v3.9系）にできるだけ揃えた（2026-12-17）。レベル表示は初報・変化なしでは<Lv.n>／<N/C Lv.n>のみで、括弧内のL:nは付けない（2026-12-17決定）。L:旧->新はアップグレード・ダウングレード・解除のときのみ付く。各行末尾の [n B] はUTF-8バイト数。200バイトを超える行は送信時に分割される。

## 衛星由来（[DCR]は最初の行の末尾のみ）

### 緊急地震速報 DC1
- `[EEW] 2026/12/13 05:35|Off the west Coast of Sakhalin|M:6.5|I:5+|D:40km|HOKKAIDO|TOHOKU Region [DCR]` [100 B]
- 合計 100 B / 1行
### 緊急地震速報・取消 DC1
- `[EEW] <CANCELLED> Off the west Coast of Sakhalin | M:6.5 | I:5+ [DCR]` [69 B]

- 合計 69 B / 1行
### 震源 DC2
- `[[EARTHQUAKE]] 2026/12/13 05:35 Off the west Coast of Sakhalin [FINAL] [DCR]` [76 B]
- `[EQ] Off the west Coast of Sakhalin|M:6.5|D:40km|(50.0N, 142.0E)` [64 B]

- 合計 140 B / 2行
### 震度 DC3
- `[[EARTHQUAKE]] 2026/12/13 05:35 HOKKAIDO [FINAL] [DCR]` [54 B]
- `[EQ] Max:HOKKAIDO I:5+` [22 B]

- 合計 76 B / 2行
### 南海トラフ DC4
- `[[MEGAQUAKE INFO]] 2026/12/13 05:35 [DCR]` [41 B]
- `[NANKAI TROUGH] <SURVEYING> Surveying for possible great earthquake along the Nankai Trough. (Under investigation A)` [116 B]
- `[NANKAI TROUGH] https://www.jma.go.jp/bosai/nteq/` [49 B]
- `[NANKAI TROUGH] Headline (Japanese original, page 1/1): 南海トラフ地震臨時情報（調査中）` [104 B]

- 合計 310 B / 4行
### 津波 DC5
- `[[TSUNAMI WR]] 2026/12/13 05:35 [DCR]` [37 B]
- `[MAJOR TSUNAMI WARNING] Central part of Pacific Coast of Hokkaido|Height 3 m|Arrival 06:05` [90 B]
- `[TSUNAMI WR] <Major Tsunami Warning> A large tsunami will strike and cause severe damage. People on the coast or along rivers should evacuate immediately to a safe place such as high ground or an evacuation building. Tsunamis will strike repeatedly. Do not leave the safe place until the warning is lifted.` [306 B]

- 合計 433 B / 3行
### 津波・解除 DC5
- `[[TSUNAMI WR]] <ALL LIFTED> [DCR]` [33 B]

- 合計 33 B / 1行
### 北西太平洋津波 DC6
- `[[NW PACIFIC TSUNAMI]] 2026/12/13 05:35 [DCR]` [45 B]
- `[NW PACIFIC TSUNAMI] THERE IS A POSSIBILITY OF A DESTRUCTIVE REGIONAL TSUNAMI | Petropavlovsk-Kamchatsky (East Coasts of Kamchatka Peninsula) | Height 1-3 m | Already arrived, or arrival time unknown` [199 B]

- 合計 244 B / 2行
### 火山 DC8
- `[[VOLCANO WR]] 2026/12/08 14:10|Mt. Aso|Eruption [DCR]` [54 B]
- `[VOLCANO] Mt. Aso (Eruption since 14:10) | Aso City, Takamori Town, Minamiaso Village, KUMAMOTO` [95 B]

- 合計 149 B / 2行
### 火山・訂正 DC8
- `[[VOLCANO WR]] <CORRECTION> 2026/12/08 14:20|Mt. Aso|Level 2 [DCR]` [66 B]
- `[VOLCANO] <Lv.2 DO NOT APPROACH CRATER> Mt. Aso (Level 2 (crater vicinity restrictions) since 14:20) | Aso City, Takamori Town, Minamiaso Village, KUMAMOTO` [155 B]

- 合計 221 B / 2行
### 降灰 DC9
- `[[ASH FALL]] 2026/12/08 14:10|Mt. Aso [DCR]` [43 B]
- `[ASH FALL] Preliminary | Small amount of ashfall expected within 1 hour | Aso City, KUMAMOTO` [92 B]

- 合計 135 B / 2行
### 気象・特別警報 DC10
- `[[WEATHER WARNING]] 2026/12/13 05:35 [DCR]` [42 B]
- `[WX] <Lv.5 EMERGENCY> KUMAMOTO (Heavy Rain since 05:35)` [55 B]

- 合計 97 B / 2行
### 気象・アップグレード DC10（記録的短時間大雨Lv.4→大雨特別警報Lv.5）
- `[[WEATHER WARNING]] 2026/12/13 05:35 [DCR]` [42 B]
- `[WX] <U/G Lv.5 EMERGENCY> KUMAMOTO (L:4->5 Heavy Rain since 05:35)` [66 B]

- 合計 108 B / 2行
### 気象・ダウングレード DC10（特別警報Lv.5→記録的短時間大雨Lv.4）
- `[[WEATHER WARNING]] 2026/12/13 06:35 [DCR]` [42 B]
- `[WX] <D/G Lv.4> KUMAMOTO (L:5->4 Record-breaking heavy rain since 06:35)` [72 B]

- 合計 114 B / 2行
### 気象・解除 DC10
- `[[WEATHER WARNING]] 2026/12/13 07:35 [DCR]` [42 B]
- `[WX] <LIFTED> KUMAMOTO (L:5->1 Heavy Rain)` [42 B]

- 合計 84 B / 2行
### 気象・大雪特別警報 DC10
- `[[WEATHER WARNING]] 2026/12/17 06:00 [DCR]` [42 B]
- `[WX] <Lv.5 EMERGENCY> HOKKAIDO (Heavy Snow since 06:00)` [55 B]

- 合計 97 B / 2行
### 洪水 DC11
- `[[RIVER FLOOD]] 2026/12/13 05:35 [DCR]` [38 B]
- `[WX] <Lv.5 EMERGENCY> Shira River, KUMAMOTO (Flood occurrence information (flooding occurring) since 05:30)` [107 B]

- 合計 145 B / 2行
### 台風 DC12
- `[[TYPHOON INFO]] 2026/12/13 05:35 (Q.3h) [DCR]` [46 B]
- `[TY No.12] EXAMPLE|Central Pressure:950hPa|Max Sustained Winds:45m/s|Position:(25.0N, 130.0E)|Movement:NNE 20km/h|Analysis|Large|Very strong` [140 B]

- 合計 186 B / 2行
### 海上警報 DC14（初報は種別ごとにエリアをまとめる。2026-12-17決定）
- `[[MARINE WARNING]] 2026/12/16 23:35 [DCR]` [41 B]
- `[MW] <Lv.3> Storm: Off Kushiro | Off Sanriku, Eastern Part | Off Sanriku, Western Part` [86 B]
- `[MW] <Lv.2> Gale: Off Shikoku, Northern Part | Northwestern Sea of Japan` [72 B]
- `[MW] <Lv.1> Wind: Off Hidaka` [28 B]
- `[MW] Dense fog: Off Abashiri | Soya Strait, HOKKAIDO` [52 B]
- `[MW] Icing: Waters West of Hokkaido` [35 B]

- 合計 314 B / 6行（エリアが多く200バイトを超える場合は、同じ種別の行を分けて続ける。以後は変化したエリアだけを個別に送る）
### 海上警報・アップグレード DC14
- `[[MARINE WARNING]] 2026/12/17 01:35 [DCR]` [41 B]
- `[MW] <U/G Lv.3> Storm | Off Sanriku, Eastern Part` [49 B]

- 合計 90 B / 2行
### 海上警報・ダウングレード DC14
- `[[MARINE WARNING]] 2026/12/17 03:35 [DCR]` [41 B]
- `[MW] <D/G Lv.2> Gale | Off Sanriku, Eastern Part` [48 B]

- 合計 89 B / 2行
### 海上警報・解除 DC14
- `[[MARINE WARNING]] 2026/12/17 05:35 [DCR]` [41 B]
- `[MW] <LIFTED> | Off Sanriku, Eastern Part` [41 B]

- 合計 82 B / 2行
### 海上警報・取消 DC14
- `[[MARINE WARNING]] <CANCELLED> 2026/12/16 23:35 [DCR]` [53 B]
- `[MW] <Lv.2> Gale | Off Sanriku, Eastern Part` [44 B]

- 合計 97 B / 2行
### 試験通報 MT43
- `[[TEST]] [[VOLCANO WR]] 2026/12/13 12:00|Mt. Aso|Eruption [DCR]` [63 B]
- `[[TEST]] [VOLCANO] Mt. Aso (Eruption since 12:00) | Aso City, KUMAMOTO` [70 B]

- 合計 133 B / 2行
### Jアラート MT44
- `<<J-ALERT>> MISSILE LAUNCHED, MISSILE LAUNCHED.  MISSILE LAUNCHED, MISSILE LAUNCHED. [DCR]` [90 B]
- `<<J-ALERT>> It is believed that a missile was launched. Please take shelter inside buildings or underground.` [108 B]
- `<<J-ALERT>> MISSILE LAUNCHED, MISSILE LAUNCHED.` [47 B]
- `<<J-ALERT>> HOKKAIDO` [20 B]
- `<<J-ALERT>> Fire and Disaster Management Agency (FDMA) 2026/12/13 05:35` [71 B]

- 合計 336 B / 5行
### Lアラート MT44
- `<<L-ALERT>> Flood | Severe - Significant threat to life or property [DCR]` [73 B]
- `<<L-ALERT>> Move to/toward Under/inside a solid structure.` [58 B]
- `<<L-ALERT>> Aso City, Kumamoto` [30 B]
- `<<L-ALERT>> Local Government 2026/12/13 05:35` [45 B]

- 合計 206 B / 4行
### Jアラート試験 MT44
- `[[TEST]] <<J-ALERT>> This is a test message for J-Alert. [DCR]` [62 B]
- `[[TEST]] <<J-ALERT>> HOKKAIDO` [29 B]
- `[[TEST]] <<J-ALERT>> Fire and Disaster Management Agency (FDMA) 2026/12/17 12:00` [80 B]

- 合計 171 B / 3行
### 未知カテゴリ（捨てずに送り、辞書修正メール対象）
- `[[UNKNOWN INFO]] dc=(code 99) | rc=3 [DCR]` [42 B]

- 合計 42 B / 1行
## ネット由来（[JMA]／[P2P]は最初の行の末尾のみ）

### 緊急地震速報
- `[EEW #1] 2026/12/13 05:35 | Northwestern CHIBA | M:5 | I:5- | D:50km | (35.7N, 139.9E) [P2P]` [92 B]

- 合計 82 B / 1行
### 地震
- `[[EARTHQUAKE]] 2026/12/13 05:35 Northwestern CHIBA [FINAL] [P2P]` [64 B]
- `[EQ] Northwestern CHIBA | M:5 | I:5- | D:50km | (35.7N, 139.9E)` [63 B]
- `[EQ] Max:CHIBA I:5-` [19 B]

- 合計 138 B / 3行
### 気象・警報
- `[[WEATHER WARNING]] 2026/12/13 05:35 [JMA]` [42 B]
- `[WX] <Lv.3> Tokyo Region, TOKYO (Heavy Rain since 04:10)` [56 B]
- `[WX] Warning Info URL https://www.jma.go.jp/bosai/warning/#area_type=offices&area_code=130000` [93 B]

- 合計 191 B / 3行
### 気象・大雪警報
- `[[WEATHER WARNING]] 2026/12/17 06:00 [JMA]` [42 B]
- `[WX] <Lv.3> HOKKAIDO (Heavy Snow since 06:00)` [45 B]

- 合計 87 B / 2行
### 気象・アップグレード
- `[[WEATHER WARNING]] 2026/12/13 05:35 [JMA]` [42 B]
- `[WX] <U/G Lv.5 EMERGENCY> Tokyo Region, TOKYO (L:3->5 Heavy Rain since 04:10)` [77 B]

- 合計 119 B / 2行
### 気象・ダウングレード
- `[[WEATHER WARNING]] 2026/12/13 06:35 [JMA]` [42 B]
- `[WX] <D/G Lv.3> Tokyo Region, TOKYO (L:5->3 Heavy Rain since 04:10)` [67 B]
- `[WX] <D/G Lv.4> Tokyo Region, TOKYO (L:5->4 Heavy Rain since 04:10)` [67 B]

- 合計 176 B / 3行
### 気象・解除
- `[[WEATHER WARNING]] 2026/12/13 07:35 [JMA]` [42 B]
- `[WX] <LIFTED> Tokyo Region, TOKYO (L:3->1 Heavy Rain since 04:10)` [65 B]
- `[WX] <LIFTED D/G> Tokyo Region, TOKYO (L:3->2 Heavy Rain since 04:10)` [69 B]

- 合計 176 B / 3行
### 気象・未知符号（捨てずに送り、辞書修正メール対象）
- `[[WEATHER WARNING]] 2026/12/13 05:35 [JMA]` [42 B]
- `[WX] <Lv.5 EMERGENCY> Tokyo Region, TOKYO (Heavy Rain since 04:10 | L:1 UNK ADVISORY (code:99) since 04:10)` [107 B]

- 合計 147 B / 2行
### 河川洪水・アップグレード
- `[[RIVER FLOOD]] 2026/12/13 05:52 [JMA]` [38 B]
- `[WX] <U/G Lv.4 URGENT> Ara River, FUKUSHIMA (L:3->4 Flood since 05:52)` [70 B]
- `[WX] Flood Info URL https://www.jma.go.jp/bosai/flood/` [54 B]

- 合計 162 B / 3行
### 河川洪水・ダウングレード
- `[[RIVER FLOOD]] 2026/12/13 07:52 [JMA]` [38 B]
- `[WX] <D/G Lv.3 WARNING> Ara River, FUKUSHIMA (L:4->3 Flood since 05:52)` [71 B]
- `[WX] Flood Info URL https://www.jma.go.jp/bosai/flood/` [54 B]

- 合計 163 B / 3行
### 火山・アップグレード
- `[[VOLCANO WR]] 2026/12/13 05:52 | Mt. Sakurajima | Level 3 [JMA]` [64 B]
- `[VOLCANO] <U/G Lv.3 DO NOT APPROACH VOLCANO> Mt. Sakurajima (L:2->3 Eruption Warning (Crater Vicinity) since 05:52)` [115 B]
- `[VOLCANO] Info URL https://www.jma.go.jp/bosai/volcano/` [55 B]

- 合計 230 B / 3行
### 火山・解除／ダウングレード
- `[[VOLCANO WR]] 2026/12/13 07:52 | Mt. Sakurajima [JMA]` [54 B]
- `[VOLCANO] <LIFTED> Mt. Sakurajima (L:3->1 Eruption Warning since 05:52)` [71 B]

- 合計 123 B / 2行
### 台風
- `[[TYPHOON INFO]] 2026/12/13 05:35 (Q.3h) [JMA]` [46 B]
- `[TY No.12] EXAMPLE | Central Pressure:950hPa | Max Sustained Winds:45m/s | Position:(25.0N, 130.0E) | Movement:NNE 20km/h` [121 B]

- 合計 159 B / 2行
### 定時テスト送信
- `[[SCH_TX]] <ALL WORKING>|LoRa:ACTIVE|MQTT:ACTIVE|Discord:ACTIVE|EQ Intensity:EEW ≥ 3, EQ ≥ 1|TSUNAMI WR:ACTIVE|MEGAQUAKE:ACTIVE|WEATHER WR:Lv.≥ 3|J-ALERT:ACTIVE` [166 B]

- 合計 166 B / 1行
## 海上警報コマンド（#MW）
DMで `#MW`（地名指定可）と送ると、発表中の海上警報を種別ごとにまとめて返す。
- `[[MARINE WARNING]] 2026/12/17 16:53`
- `[MW] <Lv.3> Storm: Off Kushiro | Off Sanriku, Eastern Part`
- 発表がなければ `[[MARINE WARNING]] No active marine warnings`

## メンテナンス情報（#msgコマンド）
DMで `#msg <任意文>`（大文字小文字不問、許可ノードのみ）と送ると中継送信される。形はPython版JPEQの任意文送信と同じ1行で、日時も本文側の`[JPEQ]`も付かない。任意文の頭に既に`[[...]]`または`[...]`のプレフィックスがある場合は、そのまま送られる。
- `[[JPEQ]] Maintenance 06:50-07:10. Satellite reception may stop.` [63 B]

- 合計 63 B / 1行
## 重複抑制とレベル変化
- ネット経由と衛星経由で同じ地域・同じ種類・同じレベルなら、先に届いた方だけを送る。
- レベルが上がれば <U/G Lv.n>、下がれば <D/G Lv.n> で送る。以前のレベルに戻った場合も送る。
- 解除は <LIFTED> で送り、解除後の再発表も送る。
- 気象の衛星経由は特別警報・記録的短時間大雨・竜巻注意情報・土砂災害警戒情報のみ。通常の警報・注意報はネット経由が担う。
- 海上警報はネット側に対応する取得経路が無いため、衛星経由のみ。
- 注意報（Lv.2）単独は現在送信されない。警報（Lv.3以上）のみ送信し、注意報はダウングレード先としてのみ現れる。注意報単独送信は未決。
- タイトル行は電文ごとに1つ。同じタイトル行の繰り返しは重複抑制で止まるため、海上警報の海域行が続く間タイトル行が連発することはない。
