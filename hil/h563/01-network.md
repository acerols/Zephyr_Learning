# 01　LAN ケーブルからソケットまで

**目標**　接続済みという言葉を、リンク、IPv4、近隣解決、ICMP、アプリデータの五つの観測に分ける。所要 30 分。Pi と NUCLEO を同一 LAN に置く。Pi の SSH とボードの VCP は別経路なので、Ethernet 障害中もシェルを使える。

## 0　実験を始める

現在のボードには Zephyr v4.3.0 の [echo_server](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0/samples/net/sockets/echo_server) を書き込み済み。Pi の作業場所は ~/h563-lab。再ビルドは `bash Zephyr_Learning/hil/h563/build.sh`。ビルドのみで書き込みは行わない。設定差分は net.conf。IPv4 と DHCP に絞り、IPv6 のサンプル固定アドレスは使わない。Picolibc は west.yml 指定のモジュールを使う。

Pi の端末 A で VCP を開く。SN はこの個体の ST-LINK シリアル。VCP の同時使用は避ける。終了は Ctrl+]。

```bash
cd ~/h563-lab
ls /dev/serial/by-id/*STLINK*
: "${SN:?Set SN as shown in README.md}"
probe/bin/python -m serial.tools.miniterm "/dev/serial/by-id/usb-STMicroelectronics_STLINK-V3_${SN}-if02" 115200
```

NUCLEO の RESET を押し、起動から待受開始までを記録する。端末 B は Pi の Linux シェル。以下の net コマンドは端末 A の uart プロンプトで実行する。試験用の平文 Echo サーバーは信頼できる LAN 内でのみ使い、試験後は LAN ケーブルを外す。

## 1　PHY と DHCP を分ける

```text
net iface
net ipv4
net stats
```

carrier=ON は PHY のリンクを表す。admin=UP は管理上有効、oper=UP は運用状態。IPv4 unicast とリースを別に読む。起動時の net_config は [init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/net/lib/config/init.c) から DHCP クライアントを開始する。

|段階|誰が何をするか|観測の意味|
|---|---|---|
|Discover|クライアント UDP 68 からサーバー 67 へ探索|selecting は候補待ち。線上に出た証明にはならない|
|Offer|サーバーが候補を通知|提案だけでは利用は確定しない|
|Request|クライアントが候補を選択|サーバー識別子や要求アドレスに注目|
|ACK|サーバーが貸出確定|bound、アドレス、リース時間を記録|

再試行は `net dhcpv4 client stop 1` → `net dhcpv4 client start 1`。起動時の待機タイムアウト後もクライアントは動き得る。DHCP 未取得なら古い IP 宛には送信しない。管理者が確保した同一サブネットのアドレスで切り分ける場合だけ、クライアントを止め `net ipv4 add 1 <確保したIP> <ネットマスク>`。RESET で一時設定は消える。

## 2　ARP と ICMP

端末 B でボードの最新 IP を入力する。宛先は必ず端末 A で確認した値を使う。

```bash
cd ~/h563-lab
read -rp 'NUCLEO IPv4? ' BOARD
ip route get "$BOARD"
ping -c 3 -W 1 "$BOARD"
ip neigh show "$BOARD"
```

同じサブネットなら Pi は宛先 IPv4 から MAC を ARP で求め、ICMP Echo Request を送る。Pi の近隣表の lladdr とボードの Link addr を一致させる。STALE は以前学習した状態、FAILED は近隣解決失敗。ボード側でも `net arp` を読む。一方のキャッシュだけ埋まる場合は逆方向に注目する。ARP 解決前の Ping 失敗から ICMP の実装不良とは結論できない。

## 3　UDP と TCP を同じデータで比較

端末 A の `net conn` で UDP と TCP の 4242 を確認。同じ番号が使えるのはプロトコル別に配送するため。端末 B で次を実行する。

```bash
python3 Zephyr_Learning/hil/h563/echo.py "$BOARD"
echo $?
```

合格は SOCK_DGRAM と SOCK_STREAM が各 6 件 OK で終了値 0。1、127、128、129、512、1200 B を順に比較する。128 B は今回の net_buf データサイズ。ヘッダを含むのでアプリの 128 B とパケットバッファの境界は一致しない。1200 B はサンプルの受信配列 1280 B 未満。

- UDP は一回の送信を一つのデータグラムとして扱う。サーバーは [udp.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/udp.c#L119) の recvfrom で相手を取得し sendto で返す。再送はアプリの責任。
- TCP は SYN、SYN-ACK、ACK の接続確立後に順序付きバイト列を扱う。[tcp.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/sockets/echo_server/src/tcp.c) の listen 用 FD と accept で得る通信 FD を区別する。sendall と受信ループが必要なのは一度の送受信で全長を処理する保証がないため。

**演習**　端末 A で試験前後の net stats を比較する。6 件の総アプリデータは片方向 2097 B。TCP のセグメント数と 6 が一致しない理由を説明しよう。ACK、分割・結合、再送があり、統計は他の通信も含む。

**発展**　echo.py の TCP だけ recv の上限を 17 にして再試験する。バイト列は同じまま読み出し回数だけ増えるはず。UDP に同じ変更をすると長いデータグラムの未読部分を失う。変更はコピー上で行う。

## 4　アプリから下へたどる

送信方向は POSIX socket → Zephyr socket → UDP/TCP → IPv4 → Ethernet L2 → eth_stm32_tx → HAL → DMA。受信は [ドライバ編](02-driver.md) の IRQ から逆に追う。最初の失敗点と一つ前の成功点を必ず対で書き残す。
