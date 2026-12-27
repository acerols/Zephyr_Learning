# 04 UDP の一通と TCP のバイト列

## 同じ IP、同じポートで二つのサービス

Pi から 192.168.100.4 の 4242 番へ `ABCD` を送る。IP の Protocol 欄が 17 なら UDP、6 なら TCP の処理へ進むため、両方が同じ番号で待ち受けられる。アプリが OS に通信を依頼するための窓口をソケットと呼ぶ。`bind` は自分側のアドレスやポートを割り当てる操作だ。

たとえば TCP の接続はプロトコル、送信元 IP・ポート、宛先 IP・ポートの五つを組み合わせると区別できる。同じサーバの 4242 番へ同時に接続しても、Pi の二つのアプリが別の送信元ポートを使えば、返信を正しい相手に渡せる。以下の 49152 は例示用。実際には OS が空いた番号を選べる。

## UDP はメッセージの境界を残す

UDP（User Datagram Protocol）が運ぶ一通をデータグラムと呼ぶ。ヘッダは固定 8 バイトで、[第1章](01-frame.md)のオフセット 34（35 バイト目）から始まる。

```text
      0                  15 16                 31  ビット
     +---------------------+---------------------+
 0   | 送信元 c0 00 =49152 | 宛先   10 92 =4242  |
 4   | 長さ   00 0c =12    | 検査値 61 4e        |
 8   | 41 42 43 44                               |
     +-------------------------------------------+
```

長さは UDP ヘッダ込みで 8 + 4。別々に 2 回送れば、両方届いたときに二つのメッセージとして読める。順番の入れ替わり、重複や消失を UDP は修復しない。受信バッファが小さいと一通の後半が捨てられ、次の受信で続きを取れない。MTU 1500、IPv4 オプションなしで IP 分割を避けるなら一通の中身は 1500 − 20 − 8 = 1472 バイトまで。途中に小さい MTU の区間があればさらに小さくなる。

## 検査値を手計算する

IPv4、UDP、TCP で使うインターネットチェックサムは、16 ビットずつ足して桁あふれを下位へ戻し、最後にビットを反転する。計算時に検査値自身の欄はゼロ。奇数バイトなら計算のときだけ末尾にゼロを補う。

IPv4 が検査するのは IP ヘッダだけ。UDP と TCP は自身のヘッダとデータに、IP の情報から作った**疑似ヘッダ**も足す。誤った IP 宛先やプロトコルに渡されたことも検出しやすくなる。追加の 12 バイトが回線に載るわけではない。

```text
IPv4 用の疑似ヘッダ（今回は UDP）
c0a8 6419  c0a8 6404  0011  000c
送信元     宛先       0と17 UDP 長
UDP 本体
c000 1092  000c 0000  4142 4344
送信 宛先  長さ 検査  データ
```

合計 0x39eae の上位 3 を下位 0x9eae に足すと 0x9eb1。その 16 ビットを反転して 0x614e を得る。受信側では実際の検査値込みで足し戻した結果が 0xffff になる。IPv4 の UDP では検査値欄ゼロは検査省略を表すため、計算結果がゼロの場合は 0xffff を送る。TCP の検査は必須だ。

```python
def checksum(b):
    b += bytes(len(b) % 2)
    s = sum(int.from_bytes(b[i:i+2], "big") for i in range(0, len(b), 2))
    while s >> 16:
        s = (s & 65535) + (s >> 16)
    return s ^ 65535

ip = bytes.fromhex("4500 0020 1234 4000 4011 0000 c0a8 6419 c0a8 6404")
udp = bytes.fromhex("c000 1092 000c 0000 4142 4344")
pseudo = ip[12:20] + bytes.fromhex("0011 000c")
assert checksum(ip) == 0xdf2a
assert checksum(pseudo + udp) == 0x614e
assert checksum(pseudo + udp[:6] + bytes.fromhex("614e") + udp[8:]) == 0
```

Ethernet FCS はリンクごとに付け直す。UDP の検査は通信の両端で行う。送信処理の一部を回路に任せるオフロードが働くと、送信側で採取した値が回路の計算前である場合がある。解析ソフトの警告一つで配線不良と判断せず受信側の結果も確認しよう。

## TCP はどこまで届いたかを覚える

TCP（Transmission Control Protocol）は順序のあるバイト列を双方向に運ぶ。通信の進行状況を両端が記憶する単位が接続で、TCP ヘッダを付けた配送単位をセグメントと呼ぶ。

```text
位置  1 行 32 ビット（括弧内は幅）
 0    送信元ポート(16)                 宛先ポート(16)
 4    Sequence Number(32)
 8    Acknowledgment Number(32)
12    Data Offset(4) 予約(4) Flags(8)   Window(16)
16    Checksum(16)                     Urgent Pointer(16)
20    オプションがあれば続く
```

Data Offset は 32 ビット単位のヘッダ長で最小 5。フラグは RFC 9293 の図で上から CWR・ECE（混雑通知用）、URG（緊急位置が有効）、ACK（確認番号が有効）、PSH（速やかな引渡しを促す）、RST（接続をリセット）、SYN（番号を同期）、FIN（この方向の送信終了）。オプションなしの SYN なら位置 12〜13 は `50 02`。PSH にアプリのメッセージ境界を任せられない。

次は分かりやすく初期番号を固定した例。Seq は自分側で送る位置、Ack は相手から**次に欲しい位置**だ。両方向の番号は独立している。図の LISTEN は接続待ち、SYN-SENT は開始要求を送って返答待ち、SYN-RECEIVED は要求に応答して確認待ち、ESTABLISHED は接続成立の状態だ。

```text
Pi                                      NUCLEO（LISTEN）
SYN-SENT    -- SYN Seq=1000 ----------> SYN-RECEIVED
            <- SYN,ACK Seq=7000 Ack=1001 --
ESTABLISHED -- ACK Seq=1001 Ack=7001 -> ESTABLISHED
            -- ACK Seq=1001 Ack=7001 ABCD -->
            <- ACK Seq=7001 Ack=1005 ABCD --
            -- ACK Seq=1005 Ack=7005 -->
```

最初の 3 通が接続を確立するハンドシェイク。SYN は番号を一つ使い、4 バイトは 1001〜1004 を使う。データのない通常の ACK は番号を消費しない。返信に ACK を同乗させることも、先に ACK を単独で返すこともできる。Ack=1005 が保証するのは相手 TCP がそこまで連続して受け取ったこと。アプリで保存が完了したと判断するにはアプリの応答が要る。

先に Pi が FIN を送る典型例では Pi は FIN-WAIT-1（自分の FIN の確認待ち）、確認後 FIN-WAIT-2（相手の FIN 待ち） へ進む。NUCLEO は FIN を受け CLOSE-WAIT になり、残りを送り終えて自分も FIN を送ると LAST-ACK へ進む。FIN も番号を一つ使う。Pi は最後の ACK を返して TIME-WAIT に留まり、再送された FIN に再応答できる。NUCLEO は ACK を受け終了する。

## 再送と流量の制御

先頭 1001〜1004 が欠けて 1005〜1008 が先着しても、連続受信を示す累積 ACK は 1001 のまま。送信側は確認が進まなければ往復時間の推定に基づくタイマー満了などで再送する。後半が保存されていれば欠けた部分の到着で ACK は一気に 1009 に進む。回線が復旧しなければ接続は失敗し得る。

受信側は Window 欄で今後受けられる量を伝える。倍率を使わない例で Ack=1005、Window=4096 なら 1005〜5100 が範囲。送信側にも網の混雑を避けるための輻輳ウィンドウがある。受信側 4096、輻輳側 3000、ACK 待ち 1200 バイトなら単純化した送信余地は `min(4096,3000) − 1200 = 1800` バイト。往復 10 ms、制約が 3000 バイトのままなら 3000 × 8 / 0.010 = 2.4 Mbit/s が目安で、リンク速度だけでは性能は決まらない。

## 実コードで受信の違いを探す

[Pi の echo.py](../../hil/h563/echo.py) は UDP でも `connect` を使って通信相手を設定する。TCP のような接続確立は起きない。TCP では `sendall` の後に予定長まで受信を繰り返す。`ABCD` を送っても `A` と `BCD` に分かれて読めるためだ。正の長さを要求した TCP 受信で空なら相手の送信終了を示す。UDP では空の一通も有効だ。

Zephyr v4.3.0 のサーバ側は [udp.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/udp.c#L119) の `recvfrom` と `sendto`、[tcp.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/tcp.c#L150) の `listen`、`accept`、`recv`、`sendall` を比較する。その下の [UDP 入力](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/udp.c#L150) の `net_udp_input`、[TCP 実装](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/tcp.c#L2903) の `tcp_in` と区別しよう。

## 演習と解答

[既存の実測](../../hil/h563/README.md)は UDP・TCP とも 1、127、128、129、512、1200 バイトの 6 ケースが成功した。片方向のアプリデータ総量と TCP セグメント数を答えよう。

**解答**　各方式 2097 バイト。TCP の分割・結合や ACK のタイミングはこの結果だけでは分からない。6 回の成功は 6 セグメントを意味しない。

**規格**　[UDP RFC 768](https://www.rfc-editor.org/rfc/rfc768.html)、[検査値 RFC 1071 §1](https://www.rfc-editor.org/rfc/rfc1071.html)、[TCP RFC 9293 §§3.1–3.8](https://www.rfc-editor.org/rfc/rfc9293.html)、[再送 RFC 6298 §§2,5](https://www.rfc-editor.org/rfc/rfc6298.html)、[輻輳制御 RFC 5681 §3](https://www.rfc-editor.org/rfc/rfc5681.html)。

---

[← 前章](03-services.md)　｜　[目次](README.md)　｜　[次章 →](05-phy.md)
