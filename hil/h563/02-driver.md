# 02　STM32H563 の Ethernet を割り込みから追う

**問い**　PHY がリンクしたのに DHCP が進まないとき、どこまで正常と言えるだろうか。最初に信号の方向を区別し、次に CPU の実行コンテキストを確かめる。所要 35〜45 分。資料中の行番号は Zephyr v4.3.0。

## 1　基板上の境界を描く

```text
LAN ─ CN14 ─ LAN8742A（外付け PHY、U15） ─ RMII ─ STM32H563 の MAC ─ DMA ─ SRAM
                    ↑                         │
                    └── MDC / MDIO ───────────┘ 管理レジスタ
```

PHY はケーブル側の信号処理と速度・全二重の交渉を担う。MAC は Ethernet フレームを処理し、DMA はディスクリプタが指定するメモリと MAC の間でデータを移す。MDIO の応答だけではデータ線の導通を判定できない。

|MCU から見た方向|端子|何を確認するか|
|---|---|---|
|入力|PA1 REF_CLK|PHY が供給する 50 MHz。100 Mb/s 時は 2 bit × 50 MHz|
|出力／双方向|PC1 MDC、PA2 MDIO|PHY アドレス 0。ID 読み出しとリンク状態|
|入力|PA7 CRS_DV、PC4 RXD0、PC5 RXD1|受信有効と 2 bit の受信データ|
|出力|PG11 TX_EN、PG13 TXD0、PB15 TXD1|送信有効と 2 bit の送信データ。PB15 は JP6 経由|

[ST UM3115 §13.3](https://www.st.com/resource/en/user_manual/dm00936683.pdf#page=30) と [MB1404 C01 回路図](https://www.st.com/resource/en/schematic_pack/mb1404-h563zi-c01-schematic.pdf#page=7) を照合する。ジャンパを扱うときは基板の給電を切る。実機の基板リビジョンも確認する。

## 2　DTS からドライバへ

Pi で以下を実行する。元の DTS と最終的な設定を一往復する。

```bash
cd ~/h563-lab
sed -n '40,62p' zephyr/boards/st/nucleo_h563zi/nucleo_h563zi.dts
grep -nE 'phy-handle|phy-connection-type|ethernet-phy@0|eth_txd1_pb15' netbuild/zephyr/zephyr.dts
grep -E '^CONFIG_(ETH_STM32|PHY_GENERIC|MDIO_ST|NET_TC_|NET_BUF_|NET_PKT_RX)' netbuild/zephyr/.config
```

mac の phy-handle が mdio 配下の ethernet-phy@0 を参照する。reg=0 は MDIO バス上のアドレス。実測 ID は 0x0007C131。汎用 PHY ドライバ phy_mii.c の get_id() は 16 bit の ID を二つ結合する。phy_link_state_changed() が速度・全二重を MAC に設定して carrier を通知する。ここが IP アドレス設定より先に起きる。

## 3　IRQ と RX スレッドの境界を証明する

Pi の ~/h563-lab で他の GDB を閉じてから `bash trace-net.sh`。LAN にフレームが来ない場合は別端末からボードへ Ping を送る。停止中も外部からフレームは届くため、調査中の取りこぼしを性能評価に使わない。

|停止点|実測 PC|xPSR 下位 9 bit|呼出元|
|---|---|---|---|
|HAL_ETH_RxCpltCallback|0x0802afd0|0x7a|HAL_ETH_IRQHandler ← eth_isr ← _isr_wrapper|
|net_recv_data|0x08025d60|0|rx_thread ← z_thread_entry|

GDB の `p/x $xpsr & 511` で IPSR を読む。0x7a は例外番号 122、外部 IRQ 番号は 122 − 16 = 106。0 は Thread mode。連続する停止点が同一フレームかはこの観測だけでは確定しない。

[eth_stm32_hal_common.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L58-L109) を開く。IRQ 側は rx_int_sem を give し、stm_eth スレッドが take して eth_stm32_rx() が NULL を返すまで繰り返す。通知回数とフレーム数が一致しなくても処理できる理由をこの while で説明しよう。

## 4　メモリの所有権

[eth_stm32_hal_v2.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L391-L454) の受信経路を読む。

1. HAL_ETH_ReadData が DMA から受信済みデータを取り出す。RxLinkCallback がバッファをつなぐ。
2. ヘッダ列から総長を求め、net_pkt_rx_alloc_with_buffer で最大 100 ms 待って確保する。この処理を IRQ 内へ移せない理由を考える。
3. net_pkt_write でコピーし、ドライバ側の used を解除する。DMA ディスクリプタの OWN とこの used は別の管理情報。
4. net_recv_data に成功すれば上位へ渡る。失敗時は rx_thread が net_pkt_unref する。今回の RX traffic class は 1。net_core.c の受信処理から Ethernet L2 に進む。

GDB で `p sizeof(dma_rx_buffer)` は 6112、`p sizeof(dma_rx_buffer[0])` は 1528。従って 4 スロット。対して net_pkt は RX 16 個、net_buf は 128 B × 64 個。データとメタデータの枯渇は別々に起きる。例として 1200 B の UDP データに Ethernet 14、IPv4 20、UDP 8 を足すと 1242 B。128 B 単位なら最低 10 個が必要になる。ヘッドルームや並行トラフィックで実際の残数は変わる。

## 5　送信障害を切り分ける

今回の TX_ASYNC は無効。v2.c の 249 行以降で net_pkt_read → HAL_ETH_Transmit_IT → tx_int_sem 待機を追う。非同期 API を使っても呼出側が完了を待つ構造が分かる。

実測では PG11/PG13 と PB15 は AF11。MAC の MMCTPCGR は 0x12 だった。MAC の良好送信カウンタが増えても PHY から対向へ届いた証明にはならない。Pi の ARP 要求を NUCLEO が学習し、Pi が返信を得られない場合は、逆方向の TX_EN、TXD0、TXD1、JP6、スイッチを順に調べる。片方向の不具合と断定する前に、両端で同じ試験を観測する。

**復習**　なぜリンクだけは上がるのか。PHY と対向ポートの交渉は MCU から PHY へ渡すフレームデータの経路に依存しないため。なぜ DMA があってもコピーするのか。この実装では DMA バッファの再利用時期と上位スタックのパケット寿命を分離しているため。
