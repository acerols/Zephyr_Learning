# 03　iPerf 2 と zperf で方向別に測る

この章では Echo Server に zperf を加えた版。Zephyr v4.3.0 の [zperf の説明](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/samples/net/zperf/README.rst) に合わせて Pi に iPerf 2.2.1 を展開した。iPerf 3 とはプロトコルが異なる。Pi では ~/h563-lab から実行する。

ビルドは bash Zephyr_Learning/hil/h563/build-zperf.sh。この章の比較用 ELF は zbuild-nocache/zephyr/zephyr.elf（当初の実測 ELF は Pi に z2.elf として保存）。現在の実機用は 06-ethernet-ota.md を参照。初期の Echo 版とは PC の値が異なる。今回のビルドでは net_buf は 256 B、RX/TX 各 128 個、net_pkt は各 32 個、TX traffic class は 1。CONFIG_NET_MAX_CONN=4 では DHCP と Echo の UDP/TCP と zperf 待受で枠を使い切り、TCP 接続を受け付けられなかった。12 に増やした。FLASH は 272164 B、RAM は 166048 B。

## Pi → ボード

ボードの VCP で net iface を確認する。IP は今回の例。TCP と UDP を一つずつ開始し、Pi のコマンドが終了したらそれぞれ停止する。

|VCP で開始|Pi で 5 秒送信|VCP で停止|
|---|---|---|
|zperf tcp download 5001|nettools/usr/bin/iperf -c 192.168.100.4 -p 5001 -t 5 -l 1200 -f m|zperf tcp download stop|
|zperf udp download 5001|nettools/usr/bin/iperf -c 192.168.100.4 -p 5001 -t 5 -l 1200 -f m -u -b 40M|zperf udp download stop|

## ボード → Pi

先に Pi で受信待ちにする。Pi の eth0 の IPv4 は実行時に確認する。自動終了するため、起動直後に VCP で送信を始める。

|Pi|ボードの VCP|
|---|---|
|nettools/usr/bin/iperf -s -B 192.168.100.25 -p 5001 -t 15 -1 -f m|zperf tcp upload 192.168.100.25 5001 5 1200|
|nettools/usr/bin/iperf -s -B 192.168.100.25 -p 5001 -t 15 -1 -f m -u|zperf udp upload 192.168.100.25 5001 5 1200 60M|

受信側の値を読む。TCP の 1200 は書き込み長、UDP ではデータグラム長。UDP の設定値は実際の送信速度と異なる。損失数を総数で割り、表示が 0% に丸められた場合も分子を記録する。5 秒の単方向試験であり、全二重同時の性能や持続可能な上限は別途評価が必要。

## 最終構成での実測（受信側）

|方向|TCP|UDP 送信設定|UDP 実測|損失|
|---|---:|---:|---:|---:|
|Pi → NUCLEO|56.43 Mbps|40M|41.9 Mbps|21/21825|
|Pi → NUCLEO|同上|60M|62.82 Mbps|45/32724|
|NUCLEO → Pi|36.5 Mbps|60M|47.89 Mbps|0/24990|
|NUCLEO → Pi|同上|80M|47.92 Mbps|0/25003|

追加の UDP 試験は Pi の -b 40M を 60M、ボードの末尾 60M を 80M に変更した。ボードの送信設定を上げても実測は約 48 Mbps に留まった。転送速度の制約がペーシング、CPU、ドライバのどこにあるかは未特定。UDP の損失は受信側の報告値。再現実験では送信側のデータグラム数、受信側の報告、時間を区別する。Echo も更新後に TCP と UDP 各 6 サイズの照合に成功した。
