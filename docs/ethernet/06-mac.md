# 06 STM32H563ZI の Ethernet MAC をレジスタから読む

転送したいのは 1 バイトの UDP データ。ところがケーブルに送り出すには、宛先から FCS まで少なくとも 64 バイトが必要だ。どこが残りを作るのだろう。まずチップができることを確かめ、次に Zephyr がどこまで任せているか、最後に何を観測すれば動いたと言えるかを考えよう。

## 品番と資料の選び方

[STM32H563ZI データシート DS14258 Rev 6 §3.44](https://www.st.com/resource/en/datasheet/stm32h563zi.pdf#page=62) で搭載機能を確認し、端子表でパッケージの制約を調べる。次に [RM0481 Rev 6（2026 年 11 月）p.3045 §63](https://www.st.com/resource/en/reference_manual/rm0481-stm32h52333xx-stm32h56263xx-and-stm32h573xx-armbased-32bit-mcus-stmicroelectronics.pdf#page=3045) を開く。ここは STM32H562/63/73xx 用である。直後に同じ題名の第 64 章があるが、冒頭に STM32H543/553xx 用と明記されている。PDF が改訂された場合も品番とレジスタ名を照合しよう。ボードで実際にどの端子を外付け PHY に配線したかは第 5 章の回路図で初めて決まる。

## 周辺回路 ETH を四つに分ける

広い意味で「内蔵 MAC」と呼ばれる周辺回路 ETH には、媒体へのアクセス以外の仕事もある。RM0481 §63.2、§63.4 のブロック図をメモリアクセスの向きで整理すると次のようになる。

```text
 CPU ── レジスタの設定・読出し ───────────────────┐
 CPU ←─ 割り込み要求（IRQ）                        │
                                                  ↓
 SRAM → Tx DMA → MTL 送信 FIFO → MAC → RMII → LAN8742A
 SRAM ← Rx DMA ← MTL 受信 FIFO ← MAC ← RMII ← LAN8742A
                                  │
                                  └→ MMC 統計カウンタ
```

1. DMA（Direct Memory Access）は CPU がバイトごとに転記する手間を省く転送回路。ETH 自身の DMA が第 7 章の記述子を読み、内蔵メモリ SRAM とデータをやり取りする。
2. MTL（MAC Transaction Layer）は DMA のまとまった転送と規則的に進む MAC の間で速度差を吸収する。FIFO は先に入れたデータから先に取り出す記憶領域で、送信と受信に各 2048 バイトある。CPU が確保するパケット用メモリとは独立だ。
3. 狭義の MAC はフレームの開始、終了、フレーム間の間隔を扱う。10/100 Mb/s、全二重と半二重、MII と RMII に対応する。1000 Mb/s 対応のスイッチにつないでも、この組み合わせの上限は 100 Mb/s である。
4. MMC（MAC Management Counters）は通過したフレームや誤りをハードウェアで数える。割り込みを受けた回数やアプリケーションの受信回数とは別の観測点になる。

FIFO に全部そろうまで待つのが store-and-forward、しきい値を超えたら次へ流し始めるのが threshold 方式だ。後者は待ち時間を短くできる一方、送信中にメモリ供給が追い付かないと途切れる。100 Mb/s では 64 バイト分は 5.12 µs、2048 バイト分でも 163.84 µs。これはデータ量を速度で割った比較で、割り込みをそこまで禁止できるという保証には使えない。開始時点の空きと DMA の進み方が変わるからだ。

## 1 バイトが 64 バイトになる場所

タグなし Ethernet II、IPv4 オプションなしで、Zephyr が宛先と送信元を決め、各層のヘッダを付けたとする。ドライバへの引き渡し時点でまだパディングがない例を追う。

```text
 オフセット     0          14          34      42   43       60    64
               | Ethernet | IPv4      | UDP   | X  | 詰め物 | FCS |
 長さ               14         20         8      1     17       4
```

UDP 長は 9、IPv4 の全長は 29。Ethernet のデータ領域は最低 46 なので 17 バイト補う。宛先からこの詰め物までに対する巡回冗長検査（CRC-32）の結果が 4 バイトの FCS になる。上位層は自身の長さ欄を見て詰め物を除外できる。線上にはさらに同期と開始印の 8 バイト、次までの間隔が標準で 12 バイト時間ある。100 Mb/s で最小フレームの送信開始から次の開始まで最短で (8 + 64 + 12) × 8 / 100 = 6.72 µs。アプリの 1 バイトだけで速度を見積もると大きく外れる。

[eth_stm32_hal_v2.c の送信設定](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L612-L616) で `CRCPadCtrl = ETH_CRC_PAD_INSERT` を確認できる。同じ箇所の `ChecksumCtrl` は構成項目 `CONFIG_ETH_STM32_HW_CHECKSUM` に依存する。後者が選ぶのは IPv4 ヘッダや UDP/TCP などの検査値の計算をハードウェアに代行させること（オフロード）。IP アドレスなどを含む疑似ヘッダも計算に使える。MAC の FCS の有無を切り替える項目ではない。RM0481 §63.2 に送信チェックサム挿入の store-and-forward 条件がある。Wireshark で FCS が見えなくても、受信機が取り除いた可能性を残す。

## 宛先を選別する仕組み

毎秒多数のフレームをすべて CPU に渡すと、無関係な宛先だけでメモリを使い切り得る。受信側にはどれを通すかを選ぶフィルタがある。`MACPFR` はその方針、`MACA0HR` と `MACA0LR` は 48 ビットのアドレスの格納先の一組だ。例えば `02:11:22:33:44:55` は低位レジスタが `0x33221102`、高位レジスタの下位 16 ビットが `0x5544`。配列の先頭をレジスタの最下位バイトに置くので、デバッガで逆に見えてもネットワーク上の表記順は変わらない。

- 完全一致方式はアドレスを直接比較する。H563 の宛先比較は 48 ビット 4 組でバイト単位のマスクもある。
- ハッシュ方式は宛先を短い番号に変換し、64 ビットの表の該当ビットを見る。多数のグループ宛てを少量の記憶で選べるが、異なるアドレスが同じ番号になれば両方通る。
- 無差別受信（promiscuous）では宛先による絞り込みを緩める。スイッチがそのポートに転送しなかったフレームはここにも来ない。

[eth_stm32_setup_mac_filter](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L655-L675) ではマルチキャスト（グループ宛て）に対し `HashMulticast` と `PassAllMulticast` を切り替える。さらに本機には仮想 LAN を識別する VLAN タグの処理や、時刻同期用 PTP（IEEE 1588）の送受信時刻記録機能がある。時刻をハードウェアで採るとスレッド起床時間の揺れを避けられる。いずれもハードウェア仕様であり、今回の Echo 試験では VLAN と時刻同期を検証していない。

## 三つのクロックと起動の順序

1. RCC はリセットと時計を管理する回路。バス側を含む ETH のクロック許可は `RCC_AHB1ENR` の bit 19 ETHEN、20 ETHTXEN、21 ETHRXEN。別途 GPIO の機能を ETH に割り当てる。許可ビットが 1 でも端子の波形は証明できない。
2. RMII 用 50 MHz は外付け PHY が PA1 に供給する。ST の周辺回路操作ライブラリ HAL の [HAL_ETH_Init](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L339-L370) は RMII 選択後に `DMAMR.SWR` で内部をリセットし、ハードウェアがビットを下げるのを待つ。ここで時間切れなら外部時計、端子設定、PHY 電源を優先して確認する。IP 設定はまだ使っていない。
3. 管理用 MDC はバス側から分周する。PHY が交渉を終えたら [phy_link_state_changed](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L276-L296) がいったん HAL を止め、リンクが有効なら [速度・二重方式の設定](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L638-L652)、割り込み付き再開、`net_eth_carrier_on` と進む。この最後の通知で Zephyr は回線が利用可能と知る。

[STM32H563 用ヘッダ](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/soc/stm32h563xx.h#L5664) と RM0481 §63.11 で確認できる `MACCR` の主要ビットを読む。ビット分解の計算例として仮の値 `0x3830e003` を用いる。

|bit|フィールド|この値での意味|
|---|---|---|
|27|IPC|受信チェックサムのハードウェア処理有効|
|14|FES|1 で 100 Mb/s、0 で 10 Mb/s|
|13|DM|1 で全二重|
|1、0|TE、RE|送信機、受信機とも許可|

## 割り込みが届くまで

受信 DMA が転送を終え、完了通知の条件を満たすと、チャネル状態 `DMACSR` に RI（bit 6）が立つ。TI（bit 0）は送信、RBU（bit 7）は受信バッファを利用できなかった状態。`DMACIER` は個別要因とまとめた通知の許可を制御する。CPU 側の割り込み制御器 NVIC が ETH の要求を受け、Zephyr の入口から [HAL_ETH_IRQHandler](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L1879) に進む。状態には 1 を書くと消える項目がある。デバッガで値を書き戻すとドライバからイベントを奪うので、観察だけにする。

[実機記録](../../hil/h563/02-driver.md) では `HAL_ETH_RxCpltCallback` で例外番号が `0x7a`。十進の 122 からシステム用 16 を引くと IRQ 106 になる。[共通ドライバ](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L58-L108) はセマフォという起床通知を介して受信スレッドに処理を渡す。`net_recv_data` では例外番号 0 だった。割り込み内の長い処理を避けられる一方、スレッドが遅れれば未処理データはたまる。二つの停止点が同じパケットだったかは未確定だ。

## 実習と解答

Python で次の値を分解し、送信側カウンタだけで何が言えるか考える。実機へのアクセスは不要だ。

```python
print([(0x3830e003 >> i) & 1 for i in (27, 14, 13, 1, 0)])
print(hex(0xd0380100 & (7 << 19)))
print(int("12", 16))
```

**解答**　順に `[1, 1, 1, 1, 1]`、`0x380000`、18。[キャッシュ試験](../../hil/h563/04-cache.md) の RCC 値では ETH の三つの許可がそろっている。JP6 調査時の良好送信カウンタ `MMCTPCGR` は 18。累計値一つから特定の返信の成否は決まらず、MAC の先にある TXD1 断線も検出できない。受信側の記録と照合する理由がここにある。

---

[← 前章](05-phy.md)　｜　[目次](README.md)　｜　[次章 →](07-dma.md)
