# 07 DMA と CPU が同じメモリを安全に使うには

割り込みの時点で受信データはどこにあるか。なぜ受信処理が終わる前に次のフレームが来てもよいのか。逆にどこまで遅れると取りこぼすのか。この章では Ethernet 専用 DMA と CPU が SRAM を交互に使う規則を読む。

## データと作業指示を分ける

DMA に「次のフレームをこの番地に置いてほしい」と伝える小さな構造体がディスクリプタ（記述子）だ。転送するバイト列を置くバッファとは別に用意する。記述子には転送の前にアドレスなどを書き、転送後には DMA が結果を書き戻す。以下は [RM0481 Rev 6 §63.10](https://www.st.com/resource/en/reference_manual/rm0481-stm32h52333xx-stm32h56263xx-and-stm32h573xx-armbased-32bit-mcus-stmicroelectronics.pdf#page=3176) の通常形式を扱う。時刻情報などを補う特殊な形式（コンテキスト記述子）は計算例から除く。

```text
           記述子のリング                       バッファ群
    ┌──────→ [0] → [1] → [2] → [3] ─────┐
    └───────────────────────────────────┘
              │     │     │     │
              ↓     ↓     ↓     ↓
             [A]   [B]   [C]   [D]       ← この対応は一例
```

リングとは末尾の次に先頭を再利用する配列だ。4 個なら番号は 0、1、2、3、0… と進む。送信と受信で別々に用意する。バッファも同数とは限らず、記述子を再装填するときに前回と同じアドレスを選ぶ必要もない。

|DMA に教える情報|送信用レジスタ|受信用レジスタ|
|---|---|---|
|記述子配列の先頭アドレス|DMACTDLAR|DMACRDLAR|
|リング内の記述子数 − 1|DMACTDRLR|DMACRDRLR|
|処理範囲を更新する末尾ポインタ|DMACTDTPR|DMACRDTPR|

[STM32H5 HAL の初期化](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L2990-L3044) で、4 個なら長さ欄に 3 を入れることが分かる。末尾ポインタはデータの最後のバイトを指す値ではない。送信は初期状態で先頭、受信は配列の最終要素を設定する。送信要求を積んだときと、受信の空き領域を補充したときに、それぞれ HAL がハードウェアに進める範囲を知らせる。どの要素が操作可能かはさらに個々の所有権で決まる。

### 配列の要素はなぜ 16 バイトではないか

ハードウェアが使う 1 要素は 32 ビット × 4 ワード。ところが [ETH_DMADescTypeDef](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/include/stm32h5xx_hal_eth.h#L68-L78) の末尾には `BackupAddr0` と `BackupAddr1` がある。受信で先頭ワードが状態情報に上書きされても、HAL が転送先アドレスを追えるようにする退避欄だ。

```text
 仮のアドレス  +00    +04    +08    +0c    +10        +14
 0x20001000   DESC0  DESC1  DESC2  DESC3  Backup0    Backup1
 0x20001018   DESC0  DESC1  DESC2  DESC3  Backup0    Backup1
              └── DMA が扱う 16 B ─────┘  └─ 追加 8 B ────┘
```

HAL が `DMACCR.DSL`（Descriptor Skip Length）に 64 ビット分の飛び越しを設定するので、次は +0x18（十進で 24）バイト。4 要素で 96 バイトになる。[デバッガ GDB](12-debug.md) から 16 バイトずつ表示して 2 行目の先頭をアドレスと解釈すると、1 個目の退避欄を読んでしまう。

## 受信は「空き」を渡して「結果」を受け取る

**OWN** は所有者を示すビットで、1 なら DMA が操作中または使用可能、0 なら CPU 側にある。受信の 4 ワード目 RDES3 に注目する。RM0481 の表 765（DMA が読む時点）と表 769（DMA が結果を書き戻した時点）を左右に並べてほしい。

|bit|CPU が渡す設定|DMA が返す結果|
|---|---|---|
|31|OWN = 1|OWN = 0|
|30|IOC、完了時の割り込みを要求|CTXT、通常形式なら 0|
|29、28|予約|FD、LD。フレームの先頭、末尾|
|25、24|第 2、第 1 バッファのアドレス有効|別の意味の欄となる|
|15|予約|ES、何らかの受信エラーあり|
|14:0|予約|PL、末尾で確認するパケット長|

1. CPU が RDES0 に空きバッファのアドレスを入れ、第 1 バッファを有効にし、完了割り込みを要求して譲る。RDES3 は `0x80000000 | 0x40000000 | 0x01000000 = 0xc1000000`。この後、CPU は中身を変更しない。
2. DMA がフレームを格納し、通常形式で例えば `0x300004da` を返す。OWN は 0、FD と LD は両方 1 で、一つの記述子で完結した。ES は 0、PL は十進で 1242。説明用に他の状態ビットを 0 とした仮の値である。FCS が長さに含まれるかは MAC の除去設定も参照する。
3. CPU は必要なデータを取り出してから再利用する。FD だけで LD がないときは続きが別の要素にある。ビット 30 を再び IOC と読むと、設定と結果を取り違える。

[HAL_ETH_ReadData と ETH_UpdateDescriptor](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L1040-L1233) は OWN を調べ、受信部分をつなぎ、空きバッファを補充する。補充できなければ、すべての記述子がすぐに DMA へ戻るとは限らない。受信を待つだけのアプリでも、裏側には継続的に空きを返す処理が必要だ。

## Zephyr の used と DMA の OWN を混同しない

[Zephyr v4.3.0 のコールバック](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L36-L81) を開く。`dma_rx_buffer_header` は各バッファの利用状況、長さ、次の要素をソフトウェアで管理する配列で、先ほどのリングとは別物だ。

```text
 RxAllocateCallback   未使用の A を選ぶ   used=true
 DMA へ渡す           A に受信中          used=true   OWN=1
 DMA が完了           A を CPU が扱える   used=true   OWN=0
 RxLinkCallback       A の長さ・連結を記録 used=true
 net_pkt_write        別の領域へ転記
 ドライバが解放       A を再び選択可能     used=false
```

特に 3 行目が大切だ。DMA の仕事が終わっても Zephyr はまだ A を必要としている。そこで HAL が別の空きを要求しても A を渡さない。もし OWN だけで判断して再利用すると、CPU がコピー中の後半を次のフレームに書き換えられる。

[受信処理本体](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L391-L452) は連結された部分の長さを合計し、`net_pkt_rx_alloc_with_buffer` でネットワークスタック用の領域を確保する。`net_pkt` は一つのパケットを管理し、実データは一つ以上の `net_buf` に入る。`net_pkt_write` が転記するため、アプリが受信するまで A を占有する必要がない。代わりにコピー時間と別のメモリが要る。確保に渡す `K_MSEC(100)` は待ちの上限であり、通常の受信ごとに 100 ms 待つものではない。

[初期 Echo の実測](../../hil/h563/02-driver.md) では `sizeof(dma_rx_buffer)` が 6112、1 要素が 1528 バイトなのでバッファは 4 本。これだけで記述子数は決められない。ネットワーク側は受信パケット 16 個、128 バイトのデータ領域 64 個だった。1242 バイトには切り上げて 10 個必要で、同じ長さだけなら 6 パケットで 60 個使う。管理枠が 10 個残っていても次の 1242 バイトは入らない。先頭の予約領域や他通信を無視した上限である。

## 送信は「完成したデータ」を渡す

通常送信で TCP 分割支援を使わない場合、TDES0 に先頭バッファの番地を置く。TDES2 の bits 13:0 はそのバッファ長 B1L、bit 31 は IOC。TDES3 の bit 31 が OWN、29 と 28 が FD と LD、17:16 がチェックサム挿入方法 CIC、14:0 がフレーム長 FL だ。送信の IOC は受信とワード自体が違う。

一つのバッファに 1242 バイトなら B1L と FL はどちらも `0x4da`。仮に 1000 と 242 バイトに分けて二つのバッファを同じ記述子で参照すれば、B1L は 1000、第二の長さは 242、合計 FL は 1242 のままだ。分割位置はメモリの事情であり、相手には一つの Ethernet フレームとして届く。

[eth_stm32_tx](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L249-L353) で `net_pkt_read` が送信用バッファを埋め、`HAL_ETH_Transmit_IT` が割り込み付きの送信を開始する。同期的に待つ構成では `tx_int_sem` で完了を待つ。これで分かるのはローカルな転送の進行で、TCP の ACK や相手アプリの受信は別に確認する。

## メモリ順序とキャッシュは別々に確認する

CPU が最後に OWN を立てるつもりでも、他の回路から見える書き込み順序に注意が要る。HAL の `__DMB()` は前後のメモリアクセスの順序を制約し、`__DSB()` は先行する対象アクセスの完了を待つ。C の `volatile` によるアクセスの明示だけでは、バス上の順序もキャッシュの内容も同期できない。

キャッシュは低速な記憶へのアクセスを減らすためにデータの一部を手元に持つ回路だ。仮に CPU が変更した内容をキャッシュ内だけに持ち DMA は元のメモリを見る構成なら、送信前に変更をメモリへ書き戻す clean が必要になる。受信時も所有権を渡す前に古い変更の書き戻しで受信内容を壊さないようにし、完了後に古いコピーを無効にする invalidate を考える。操作単位はキャッシュラインというまとまりなので、隣接データの共有にも注意する。

ではこの実機でその処理を追加すべきか。[ST AN5872 Rev 5 §2.3.2](https://www.st.com/resource/en/application_note/an5872-introduction-to-the-system-architecture-and-performance-in-the-stm32h5-mcus-stmicroelectronics.pdf#page=17) の解説と同資料の表 1（容量）、図 2・4（接続経路）で、命令側 ICACHE（8 KiB）と、外部メモリ向け DCACHE1（4 KiB）の経路を確認する。[キャッシュ有効時の実測](../../hil/h563/04-cache.md) の受信 `0x20009178`、送信 `0x20007998` は内蔵 SRAM1 にあり、DCACHE1 を通らない。したがってこの配置を理由に DCACHE1 の保守操作を追加する必要はない。別の MCU や外部メモリに移した場合はアドレスと経路を再確認する。

## 実習と解答

実機を止めず、手元のビルドに対応するデバッグ情報付きの実行ファイル（ELF） を開いた GDB で型と配置を調べる。`sizeof` は型情報を、`&` はリンク時の配置を使う。シンボルが見つからない場合は Ethernet を含むビルドとデバッグ情報の有無を確認する。

```gdb
p sizeof(ETH_DMADescTypeDef)
p sizeof(dma_rx_buffer) / sizeof(dma_rx_buffer[0])
p/x &dma_rx_buffer[0]
p/x (0x300004da & 0x7fff)
```

**解答**　この HAL の型からは 24 バイト、初期 Echo の記録からは 4 本。配置はビルドごとに変わる。最後は `0x4da`。キャッシュ試験で Pi からの TCP が 56.43 から 55.41 Mb/s に変わったことだけで「キャッシュが遅くした」と言えるだろうか。各条件のばらつきが分からず、しかもバッファは DCACHE1 の対象外である。同条件での反復と処理時間の内訳が必要だ。

---

[← 前章](06-mac.md)　｜　[目次](README.md)　｜　[次章 →](08-device.md)
