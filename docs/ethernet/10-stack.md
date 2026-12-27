# 10 Ethernet フレームからソケットの 4 バイトへ

Echo サーバーの仕事は受け取ったデータを相手に送り返すことだ。Pi から `ABCD` を渡すと、LAN 上では最低 64 バイトのフレームが流れる。それでもアプリの受信関数が返す長さは 4 になる。どのコードが 4 と決めるのだろう。

本章では Zephyr v4.3.0 付属の [echo_server](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/udp.c#L111-L168) を使う。IPv4、暗号化なし、VLAN タグなし、IP オプションなし、断片化なしを仮定する。以下の数値は読解用に組んだ例で、実機で採取したフレームを転記したものではない。

## 10.1 一つの通信を二方向から読む

ネットワークスタックは、複数のプロトコル処理を重ねて通信機能を提供するソフトウェアだ。ソケットはアプリがその機能を利用するための通信の端点で、C の API では整数のファイル記述子を渡して操作する。データが届く前に、どの条件のデータをその端点へ届けるか登録しておく必要がある。

```text
       アプリが先に登録                     回線から到着
socket(AF_INET, SOCK_DGRAM, ...)        Ethernet Type 0x0800
           ↓                                    ↓
 bind(0.0.0.0:4242)                     IPv4 Protocol 17
           ↓                                    ↓
 受信条件と通知先を登録   ←── 照合 ── UDP 宛先 4242
           ↓                                    ↓
 recvfrom で待機      ←──── 受信キューへ入れる ──┘
           ↓
 sendto(4 バイト、送り主のアドレス)
```

[ポート定義](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/common.h#L8-L20) は `MY_PORT` を 4242 とする。[process_udp4](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/udp.c#L153-L168) は IPv4 用のアドレス構造体をゼロクリアし、アドレスの種類に `AF_INET`、ポートに `htons(MY_PORT)` を入れる。アドレス欄は 0 のままなので、この機器の特定の IPv4 アドレスに限定せず待ち受ける。送信先に 0.0.0.0 を指定する意味ではない。

`htons` はホストの 16 bit 整数をネットワークバイト順にする。4242 は `0x1092`。小さい番地に下位バイトを置く STM32 で整数をそのまま置くと `92 10` になる。変換後にメモリを 1 バイトずつ読むと `10 92` になる。GDB の整数表示で `0x9210` と見えても、バイト列を確認せずに誤りと判断しない。

[start_udp_proto](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/udp.c#L36-L106) はデータグラム型 `SOCK_DGRAM` でソケットを作り、`bind` でローカルの受信先を指定する。Zephyr 内部の [zsock_bind_ctx](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/lib/sockets/sockets_inet.c#L328-L355) は UDP の場合に `net_context_recv` で受信関数も設定する。`net_context` は通信条件とコールバックなどを保持する内部構造体だ。[登録処理](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/net_context.c#L3078-L3115) ではプロトコル、アドレス、ポートと配送用の関数を結び付ける。ここまで終わると、アプリがまだ `recvfrom` に入っていなくても到着したデータをキューに置ける。

## 10.2 受信を続けるか、ここで処理を終えるか

ドライバの `rx_thread` は `net_recv_data` へ `net_if` と `net_pkt` を渡した。次の処理を誰が実行するかは [net_queue_rx](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/net_core.c#L504-L542) の分岐で決まる。TC は Traffic Class、優先度に応じて通信処理を分ける単位だ。初回 Echo は `CONFIG_NET_TC_RX_COUNT=1`。通常のキュー経路では [tc_rx_handler](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/net_tc.c#L256-L282) がパケットを取り出して `net_process_rx_packet` を呼ぶ。即時処理の条件を満たす場合は直接同じ関数へ進む。STM32 固有の受信スレッドとこの汎用処理を、名前に RX があるだけで同じものと考えると、停止したスレッドの解釈を誤る。

[ネットワーク共通部](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/net_core.c#L84-L124) は `net_if_recv_data` を通じてインターフェースに結び付いた L2 処理へ渡す。[Ethernet の受信部](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/l2/ethernet/ethernet.c#L350-L457) は宛先を確認し、先頭断片の読み出し開始位置をヘッダ分だけ進める。`net_buf_pull` はここで残りの全データを先頭にコピーし直す必要をなくす。続いて EtherType に対応する登録済み処理を探す。

|戻り値|受け取った側の判断|
|---|---|
|`NET_OK`|処理先が引き取った。共通部は同じパケットを IP へ重ねて渡さない|
|`NET_DROP`|この経路では破棄する。宛先や形式などの判定を調べる|
|`NET_CONTINUE`|次の層の処理が残る。通常の IPv4 受信でこの値を返す|

EtherType が `08 00` なら IPv4 用の処理が `AF_INET` を記録する。共通部は新しい先頭に読み書き位置を戻し、先頭オクテットの上位 4 bit を調べる。`0x45 & 0xf0 = 0x40` なので `net_ipv4_input` に入る。ここで二度種類を読む理由は、外側のフレームの宣言と内側に置かれた IP ヘッダが別の情報を持つためだ。

## 10.3 長さを検算する

次の位置は宛先 MAC の最初を 0 として数えたものだ。受信処理が進んだ後の `pkt` の先頭とは一致しない。

|開始位置|バイト列|読み方|
|---:|---|---|
|12|`08 00`|IPv4|
|14|`45`|Version 4、ヘッダ長 5 × 4 = 20 バイト|
|16|`00 20`|IP 全長 32 バイト|
|23|`11`|十進数 17、UDP|
|26|`c0 a8 64 19 c0 a8 64 04`|192.168.100.25 から 192.168.100.4|
|34|`c0 00 10 92`|49152 から 4242|
|38|`00 0c`|UDP ヘッダ込み 12 バイト|
|40|2 バイト|UDP チェックサム欄|
|42|`41 42 43 44`|ASCII の ABCD|

Ethernet のヘッダ 14 と IP 全長 32 で 46。最小フレームに合わせるための詰め物 14 と FCS 4 を合わせると 64。ハードウェアや取得位置によって FCS や詰め物が既に除かれている可能性がある。受信バッファの長さから常に固定の 18 を引いてはいけない。

[IPv4 の長さ検査](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/ipv4.c#L243-L307) は手元のデータが申告長に足りなければ破棄し、余分なら申告長までに制限する。[プロトコル分岐](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/ipv4.c#L394-L455) で 17 なら [net_udp_input](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/udp.c#L150-L192) へ進む。UDP 長は `32 − 20 = 12` と一致する必要がある。チェックサムのソフトウェア検証には設定、インターフェースの能力、IP 再構成の有無が関わる。IPv4 で運ぶ UDP のチェックサム欄がゼロの場合、その受信を許すかも設定次第だ。検証コードが存在することだけで今回 CPU が計算したとは言えない。

## 10.4 送り主はどうやって分かるか

[net_conn_input](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/connection.c#L847-L1053) は登録済みの候補を調べる。このユニキャスト例では最適な一致先のコールバックを呼び、[net_context_packet_received](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/net_context.c#L2989-L3029) が登録された受信関数へ渡す。[ソケット側](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/lib/sockets/sockets_inet.c#L219-L285) は `ctx->recv_q` にパケットを置く。これは先に入れた項目を先に取り出す FIFO キューだ。受信待ちのアプリはここから処理を再開できる。

[取り出す側](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/lib/sockets/sockets_inet.c#L1190-L1286) は送信元をアドレス構造体へ返し、残りのデータと渡されたバッファ容量の小さい方をコピーする。今回は `12 − 8 = 4` バイト残り、容量も足りるので `received == 4`。受信した末尾に C 文字列の終端は付かない。[Echo のループ](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/udp.c#L114-L149) が `strlen` を使わず `received` をそのまま `sendto` へ渡すため、途中にゼロを含むデータも返せる。

返信先の `client_addr` は `192.168.100.25:49152`。`client_addr_len` は呼び出し前には格納可能な大きさ、戻った後には実際のアドレス長なので毎回初期化する。送信では宛先に合わせてヘッダを新しく組み立て、同じサブネットなら必要に応じて [ARP で相手 MAC を解決](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/l2/ethernet/ethernet.c#L484-L520) する。[Ethernet の送信部](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/l2/ethernet/ethernet.c#L688-L790) から [関数表の send](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L399-L410) を通じて前章の `eth_stm32_tx` に戻る。応答が同じなのはアプリのデータ部分だ。

## 10.5 TCP に替えると何が変わるか

ポート 4242 を TCP と UDP で同時に使えるのは受信条件にプロトコルも含まれるからだ。TCP は [ヘッダの検査](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/tcp.c#L4227-L4250) に加え、[tcp_in の状態処理](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/ip/tcp.c#L2903-L2980) で接続状態やシーケンス番号を扱う。アプリでは `listen` で接続を待ち、[accept](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/tcp.c#L228-L253) が返した接続ごとのソケットで読み書きする。

[受信ループ](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/tcp.c#L147-L195) は読み取った長さを累積する。平文の経路で使う `MSG_PEEK` は消費せずにのぞく指定、`MSG_DONTWAIT` は待たない指定だ。今すぐ読めるデータがないか、バッファが満杯になったところで送り返す。これは区切りを推定する便宜的な処理だ。相手が次の瞬間に送る可能性があるので、この区切りをメッセージ境界として頼れない。[sendall](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/tcp.c#L52-L66) では 4 バイトのうち 2 バイトだけ送れれば、ポインタを 2 進めて残り 2 を送る。

## 10.6 実習と解答

**問**　上表を紙上で変更する。① UDP 長だけを `00 0d` にする。② 正しい長さのままデータを `41 00 43 44` にして必要なチェックサムを再計算する。各場合に `recvfrom` は何バイト返すか。

**解答**　① は UDP 長 13 と IP 側から求めた 12 が矛盾し、そのデータグラムはアプリへ届かない。待ち続ける場合があり、0 が返るという意味ではない。② は 4。Echo はゼロを含む 4 バイトを返す。確認時には文字列表示を避け、送受信したデータを 16 進で比較しよう。Ping が成功しても UDP の配送や Echo の返信までは確認できない理由も、[第 2 章](02-ip.md)の Protocol の値と本章 10.3 の分岐から説明できる。

---

[← 前章](09-driver.md)　｜　[目次](README.md)　｜　[次章 →](11-capture.md)
