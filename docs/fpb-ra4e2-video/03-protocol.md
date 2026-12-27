# 03 UART通信仕様と差分圧縮

## ピクセル表現

24-bit RGB888の原画像をホストでグレースケール化し、輝度128以上を白、未満を黒として2値化します。変換後の1bit映像に対して差分圧縮は可逆です。元のカラー映像や元の高解像度に対しては、2値化・240×320へのリサイズが非可逆です。

1 byteに8画素を左からMSB（bit 7）優先で格納します。例えば `0b10100001` = `0xA1` は白・黒・白・黒・黒・黒・黒・白です。RGB565では白=0xFFFF、黒=0x0000と展開します。

## ZMONとZDELの考え方

`ZMON` と `ZDEL` はこのサンプルで定義した4文字の識別子（magic）であり、一般的な動画規格やUART規格の名称ではありません。ZMONは毎回の白黒映像そのものを、ZDELは直前に表示した映像から変更された領域だけを転送する方式です。どちらも動画をデコードするのはホストで、MCUでは1bit画像をRGB565に展開してLCDのGRAM（Graphic RAM、画素を保持するメモリ）へ書き込みます。

```text
                        UART                     SPI
ホスト（Pi）     ──────────────────> MCU ──────────────────> LCD
 ZMON: 全画面           9,600B                 全画面更新
 ZDEL: 変更矩形列       可変長                 矩形だけ更新
                    <── FRAME seq PASS ──
```

- **ZMON**：過去のフレームに依存せず、毎回同じサイズのデータを受信します。全画面転送のため実装が単純で、性能比較や通信のデバッグに向いています。
- **ZDEL**：表示済みの画面をLCD側に残しておき、差分がある領域の新しい画素で上書きします。差分とは変更領域の選択を指し、画素自体をXORで符号化する方式ではありません。変化が少なければUARTとSPIの両方の転送量が減ります。

ZDELで差分を作るのはホストの `delta_stream.py` です。MCUに直前フレーム全体を保存する必要はなく、受信した矩形をLCDの対応する位置だけへ転送します。両者が同じ過去の画面を参照していることが前提なので、初回は必ず全画面を送信します。

## 旧方式 ZMON（全画面比較用）

| オフセット | 長さ | フィールド |
|---:|---:|---|
| 0 | 4 | ASCII `ZMON` |
| 4 | 4 | sequence、uint32 little-endian |
| 8 | 9600 | 240×320の1bit全画面 |
| 9608 | 4 | payloadのFNV-1a 32bit、little-endian |

全体9,612 bytes。sequenceは0始まりで連番となり、基本のホスト実装は1フレーム完了のACKを待って次を送ります。

### 送信から描画まで

1. ホストは240×320画素を8画素ずつ1byteにまとめます。1行30bytes、1画面は30×320=9,600bytesです。
2. `stream_mono.py` は `b"ZMON" + struct.pack("<I", seq) + frame + struct.pack("<I", checksum(frame))` でパケットを作ります。`<I` は符号なし32bit整数をlittle-endianで格納する指定です。
3. MCUは固定長9,612bytesを受信し、magic、期待するsequence、末尾のハッシュ値を検査します。
4. 画面全体を描画範囲として設定し、1bitをRGB565へ変換しながら16行単位でLCDへ書き込みます。
5. 描画が成功するとACKが返ります。

例えば、初回に全黒（9,600個の `00`）を送信する場合のパケットは以下です。`...` は省略表記であり、実際には9,600bytesすべてを送ります。

```text
5a 4d 4f 4e | 00 00 00 00 | 00 00 ... 00 (9,600 bytes) | c5 bb 5d 0e
  "ZMON"         seq=0          全黒フレーム                 FNV-1a
```

UART 3Mbaud/8N1では1byteあたりスタート1bit・データ8bit・ストップ1bitを送るため、理論上のUART転送時間だけでも9,612×10/3,000,000≒32.04msです。画面に1画素しか変化がない場合も同じ時間が必要になります。

参照実装：[`spi_video_profile/stream_mono.py`](../../examples/fpb_ra4e2/spi_video_profile/stream_mono.py)、[`spi_video_opt/src/main.c`](../../examples/fpb_ra4e2/spi_video_opt/src/main.c)。

## 採用方式 ZDEL（可変長）

| オフセット | 長さ | フィールド |
|---:|---:|---|
| 0 | 4 | ASCII `ZDEL` |
| 4 | 4 | sequence（uint32 LE） |
| 8 | 4 | payload length（uint32 LE、0～9,800） |
| 12 | N | 変更矩形レコード列 |
| 12+N | 4 | payloadのFNV-1a（uint32 LE） |

固定オーバーヘッドは16 bytes。整数はすべてlittle-endian（下位バイト先）です。ただし画素を1byteに詰めるビット順はMSB先です。エンディアンとは別の概念です。

### 変更矩形レコード（ヘッダ9 bytes）

| オフセット | 長さ | 名前 | 単位 |
|---:|---:|---|---|
| 0 | 1 | x | 8画素単位の左端（0～29） |
| 1 | 2 | y | 行単位の上端 |
| 3 | 1 | w | 8画素単位の幅 |
| 4 | 2 | h | 行単位の高さ |
| 6 | 1 | codec | 0=raw、1=PackBits風RLE |
| 7 | 2 | n | 符号化データ長 |
| 9 | n | data | 行優先の1bitデータ |

MCUは `x+w<=30`、`y+h<=320`、`w,h>0`、codec=0/1、長さがpayload内に収まることを検査します。rawの場合は `n==w*h` が必要です。RLE展開後も必要量との一致を確認します。

例：x=2, y=10, w=3, h=4なら、LCDの上の座標はx=16～39（24画素）、y=10～13（4行）です。rawは12 bytes、RGB565では192 bytesに展開します。

変更なしのフレームはpayload長0です。LCDにはデータを送らず、sequenceとチェックサムを検証してACKを返します。

### 具体例：直前フレームの1byteだけを更新する

seq=0で全黒を表示した後、seq=1で行10・byte列2（画素x=16～23）だけを `0xA1` に変更する場合を考えます。

```text
                           byte列 0   1   2   3 ... 29
変更前の行10 (seq=0)              00  00  00  00 ... 00
変更後の行10 (seq=1)              00  00  A1  00 ... 00
                                         ^^
                          x=2, y=10, w=1, h=1
```

変更矩形は8画素×1行なので、rawデータ1byteを選択します。矩形ヘッダ9bytesを足したpayloadは10bytesです。実際のパケットは次の26bytesになります。

```text
5a 44 45 4c | 01 00 00 00 | 0a 00 00 00
  "ZDEL"         seq=1          len=10
02 | 0a 00 | 01 | 01 00 | 00 | 01 00 | a1
 x      y     w      h    codec   n      data
23 fd 4b 68
FNV-1a(payload)=0x684bfd23
```

MCUはこの矩形だけをILI9341の画素x=16～23、y=10へ書き込みます。SPIの描画データは8画素×2bytes=16bytesで、全画面の153,600bytesは不要です。UARTは26bytes×10/3,000,000≒86.7us（ACK・処理時間を除く）となります。

次のseq=2で画像が変化しなければ、payloadは空の16bytesパケットになり、画素を書き込みません。

```text
5a 44 45 4c | 02 00 00 00 | 00 00 00 00 | c5 9d 1c 81
  "ZDEL"         seq=2          len=0         FNV-1a(empty)
```

逆に、全画素が乱雑に変化したフレームでは差分の矩形が全画面に近くなり、raw全画面1矩形ならpayloadは9,609bytes、パケットは9,625bytesです。ZMONより13bytes多く、必ず小さくなるわけではありません。

| 比較 | ZMON | ZDEL |
|---|---|---|
| 変更なし | 9,612bytes | 16bytes |
| 1byte変更の例 | 9,612bytes | 26bytes |
| raw全画面1矩形 | 9,612bytes | 9,625bytes |
| 過去フレームへの依存 | なし | あり（seq=0を除く） |
| LCD書き込み領域 | 常に全画面 | 矩形に限定 |

参照実装：[`spi_video_delta/player.py`](../../examples/fpb_ra4e2/spi_video_delta/player.py)（`packets`）、[`delta_stream.py`](../../examples/fpb_ra4e2/spi_video_delta/delta_stream.py)（`choose`, `rectangle`, `validate`）、[`src/main.c`](../../examples/fpb_ra4e2/spi_video_delta/src/main.c)（`checksum`, `draw_rect`, `main`）。

### 可逆RLE（PackBits風、標準PackBitsとは制御バイトの意味が異なる）

| 制御byte | 後続 | 展開 |
|---|---|---|
| 0x00..0x7F | N+1 bytes | そのままN+1 bytesコピー |
| 0x80..0xFF | 値1 byte | 同じ値を (N & 0x7f)+1回連続出力 |

最大連続長は128 bytesです。同一byteが3回以上連続する場合はrunとして圧縮し、それ以外はliteralにまとめます。圧縮がrawより小さくなった場合だけcodec=1を選択します。

例：入力 `00 00 00 FF FF FF 81 42` は、`82 00 82 FF 01 81 42` で表現できます。先頭の0x82は次の0x00を3回、次の0x82は0xFFを3回、0x01は次の2byteをそのまま展開する指定です。

## 変更領域の選択

前フレームと次フレームの各行30 bytesを比較します。違いのある行について最左・最右の異なるbyteを求め、16/32/64/320行のまとまりごとに矩形候補を作ります。各候補は矩形データをraw/RLEの短い方で符号化します。

候補の概算コスト：

```text
cost [us] ≈ payload bytes × 3.333
          + 更新画素数 × 0.39
          + 矩形数 × 350
```

第1項は3Mbaudの8N1で1byteに3.333us、第2項はSPI等の実測を基にした画素あたりの概算時間、第3項はアドレスウィンドウ設定等の概算オーバーヘッドです。後者2つは固定のハードウェア仕様値ではなく、選択に使う経験的重みです。最小の候補を採用することで、細かい矩形を増やし過ぎることと、大きな矩形で不要な画素も送ることのバランスを取っています。

最初のフレームは全画面であり、以後のフレームはACK済みの前の映像を前提とします。ホストは毎フレームの送信前に、元の前フレームへ矩形を適用して、得られた9,600bytesが今回の2値フレームと完全一致することを確認します。

## FNV-1aとACK

```text
hash = 2166136261
for each payload byte:
    hash = ((hash XOR byte) × 16777619) mod 2^32
```

### FNV-1aとは

FNVはFowler–Noll–Voの略で、入力の任意長のbyte列を固定長の整数（ハッシュ値）へ変換する非暗号学的ハッシュ関数です。1aは各byteをXORしてから乗算する変種を意味します（FNV-1は乗算してからXOR）。このサンプルは32bit版を、UART通信で受け取ったデータの簡易な破損検出値として使います。

- 初期値（offset basis）：2166136261 = 0x811C9DC5。
- 乗数（FNV prime）：16777619 = 0x01000193。
- XOR（排他的論理和）：同じbitは0、異なるbitは1になります。1byteを現在のハッシュへ混ぜます。
- mod 2^32：積の下位32bitだけを残し、それより上のbitを捨てます。Cでは符号なし32bitの乗算でこの性質を利用し、Pythonでは整数が任意長なので `& 0xffffffff` で明示的に切り詰めます。

例えばASCII文字列 `abc`（0x61, 0x62, 0x63）の計算は次のようになります。

| 入力 | XOR後 | 乗算して下位32bitを残した値 |
|---|---|---|
| 初期値 | — | 0x811C9DC5 |
| 0x61（a） | 0x811C9DA4 | 0xE40C292C |
| 0x62（b） | 0xE40C294E | 0x4D2505CA |
| 0x63（c） | 0x4D2505A9 | 0x1A47E90B |

最後の値0x1A47E90Bをlittle-endianで送るため、UART上の4bytesは `0b e9 47 1a` です。入力が空ならループを1回も実行せず初期値0x811C9DC5が残るため、ZDELの変更なしフレームでは `c5 9d 1c 81` を送ります。

実装を使った確認は、リポジトリのルートから以下を実行します。

```bash
cd examples/fpb_ra4e2/spi_video_delta
python3 -c 'from stream import checksum; print(hex(checksum(bytes([97, 98, 99]))))'
python3 -m unittest -v test_codec
```

checksum確認コマンドの期待値は `0x1a47e90b` です。テストではZMONの全黒データ、ZDELの矩形payload、変更なしの空payloadも検証します。

FNV-1aは暗号的な完全性・認証を保証するものではありません。異なる入力が同じハッシュ値になる衝突があり、悪意ある変更を防ぐMAC（Message Authentication Code）ではありません。現在はpayloadのみをハッシュの対象とし、ヘッダはmagic、sequence、lengthを個別に検査します。ZDELでは圧縮されたpayload（矩形ヘッダを含む）に対するハッシュであり、展開後のRGB565やLCDの状態に対するハッシュではありません。ホスト・MCUは同じ計算を実装します。

成功時にMCUは次のASCII行を返します。

```text
FRAME 0 PASS rx_us=... verify_us=... expand_us=... draw_us=... pixels=... bytes=...
```

ホストは期待するsequenceのPASSを受け取ってから、次のパケットを送信します。FAILまたは5秒のACKタイムアウト時は中断します。自動再送や途中からの復旧は実装していません。画面の参照状態が不明になった場合はボードをリセットし、seq=0の全画面から再開してください。壊れたRLEを展開中に検知する場合、LCDの一部が更新済みになる可能性があるため、続行はしません。

## LCDへ送るコマンド

- 0x2A CASET: xの始点/終点、各16bitの上位byteを先に送る。
- 0x2B PASET: yの始点/終点、同様に上位byte先。
- 0x2C RAMWR: 設定した領域にRGB565を書き込む。

矩形を16行以下に分けてRAMを節約し、アドレスウィンドウは矩形ごとに1回設定します。書き込み継続中のSPI CSの振る舞いは実験対象のILI9341モジュールで確認が必要です。他のLCDコントローラにそのまま流用できる保証はありません。
