# NUCLEO-H563ZI 有線 LAN 実習 ｜ Zephyr v4.3.0

**[Ethernet を 4 バイトから学ぶ　全14章](../../docs/ethernet/README.md)**　ネットワーク未経験の方はここから。パケットの読み方、STM32 の回路と Zephyr ドライバ、実測と更新を順に扱います。

**現在の実機は [06 Ethernet 更新編](06-ethernet-ota.md) の署名付き 1.1.1（Echo + zperf + D-Cache + MCUmgr）。計測手順は [03 iPerf 2 測定編](03-iperf.md)。** 実機対応 ELF は ota/app/zephyr/zephyr.elf。以下のビルド数値と 01・02 の初期観測は Echo 単体版。

先に [ネットワーク編](01-network.md) で両端の観測点を押さえ、次に [ボードとドライバ編](02-driver.md) で実装を読む。最後に下の障害例を説明できれば実習完了。

## 章と準備

[01 ネットワーク](01-network.md) → [02 ドライバ](02-driver.md) → [03 iPerf](03-iperf.md) → [04 キャッシュ](04-cache.md) → [05 MCUboot](05-mcuboot.md) → [06 Ethernet 更新](06-ethernet-ota.md)

以下は独立した Raspberry Pi 5 の実習環境向け。既存の RA4E2 ワークスペースは変更しない。記載した IP は測定例。実機固有の値はシェルで設定する。機器を共有している場合、他のプローブや VCP を開かない。

```bash
cd ~/h563-lab
d=Zephyr_Learning/hil/h563
ls -l /dev/serial/by-id/*STLINK*
# STLINK-V3_ と -if02 の間の24桁を指定
read -rp 'ST-LINK serial? ' SN
export SN
# 以下は新規環境でのみ。既存のスクリプトは保持する
cp -n "$d"/{server.sh,readcache.sh,netuart.py,trace-net.sh} .
# ネットワーク版が起動済みなら Link addr を読み取る
probe/bin/python netuart.py 0 'net iface'
read -rp 'NUCLEO MAC? ' NUCLEO_MAC
export NUCLEO_MAC
```

ビルドスクリプトは ~/h563-lab 直下の Zephyr v4.3.0（zephyr）、west と Zephyr 依存パッケージを導入した venv（buildenv）、Arm クロス GCC（sdk/usr/bin/arm-none-eabi-gcc）、本リポジトリ（Zephyr_Learning）を前提にする。probe は pyserial 入りの venv。デバッグには OpenOCD と gdb-multiarch を使用。実験用の署名鍵、バックアップ、生成物は同梱しない。05・06 は MCUboot 導入済みの実機を使う。平文の更新操作は隔離した実習 LAN に限定する。

## 実験環境と再現

- Pi の ~/h563-lab 配下で実行する。既存の Hello World 環境に加え、Zephyr v4.3.0 の west.yml で固定した picolibc（ca8b6ebb）が必要。Zephyr を manifest とする作業場所では buildenv を有効化して west update picolibc で取得できる。
- build.sh は公式 Echo Server と net.conf を組み合わせる。FLASH 243392 B、RAM 97808 B。実機には先頭 30 セクタを使い、全 2 MiB 読み戻しでイメージとその外側の保持を照合した。デバッグの ELF は netbuild/zephyr/zephyr.elf。Hello World 用の debug.sh と混同しない。
- trace-net.sh は Pi の server.sh を通して指定した ST-LINK だけを使用する。書き込みなし。再ビルド後は、実機と ELF が一致しているか必ず確認。
- echo.py は Python 3 標準ライブラリで動く。Pi 内のループバックで UDP/TCP 各 6 件、TCP を最大 17 B ずつ返す条件で合格。これは検査プログラムの単体試験。

## ケーススタディ ｜ リンクしているのに返事がない

|観測点|実測|分かる範囲|
|---|---|---|
|VCP 起動ログ|50 ms で PHY ID、2.150 s で 100 Mb/s 全二重|MDIO とリンク交渉は成立|
|DHCP|selecting、26.151 s で初期化待機がタイムアウト|アドレス取得未完了|
|一時 IPv4|重複検査後に手動設定。net conn で TCP LISTEN、UDP 待受|アプリの初期化が進んだ|
|通常の Pi → ボード|Ping 0/3、UDP timeout、TCP No route to host|Pi の ARP 解決が FAILED|
|ボードの net arp|Pi の IP と MAC を学習|Pi のブロードキャストは届いた|
|一時的に Pi でボードの MAC を指定|ICMP recv 0→2、sent 6→8。UDP recv 0→1、sent 11→12。TCP SYN_RECEIVED|ユニキャストでも MCU への受信成立。Pi 側で返信未受信|
|GDB|IRQ 106 → stm_eth スレッドの停止点を実測|IRQ 通知と上位引き渡しを確認|

**考察**　ARP 失敗を迂回しても返信は戻らなかった。IP 設定だけでは説明しきれない。SYN_RECEIVED は SYN を受けて最後の ACK を待つ段階で、アプリの accept 完了は立証できない。送信統計は対向で受信した証明にはならない。実際に PB15 と PHY をつなぐ JP6 が外れていた。同一ファームウェアで JP6 を装着して再給電すると全試験が成功した。RMII の送信線 TXD1 の欠落が原因と判断できる。PHY がリンクしていても MAC から PHY にデータが正しく渡るとは限らない。

**再試験の記録欄**　給電を戻して DHCP に戻し、各段階の結果を追記する。

|基板リビジョン／JP6|carrier|DHCP state|ARP 双方向|Ping|UDP 6 件|TCP 6 件|
|---|---|---|---|---|---|---|
|JP6 装着前|ON|selecting|片方向|0/3|timeout|接続失敗|
|JP6 装着後|ON|bound、試行 1 回|両端で一致|5/5|6/6|6/6|

### JP6 装着後の実測

100 Mb/s 全二重、リース 72 時間。Pi からの Ping は平均 0.263 ms、損失 0%。UDP と TCP の各 6 サイズで送受信バイト列が一致した。TCP 統計の受信と送信は各 2097 B、再送 0 B。1 + 127 + 128 + 129 + 512 + 1200 = 2097 B。実際の DHCP アドレスは再試験のたびに net iface で確認する。
