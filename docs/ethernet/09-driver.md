# 09 割り込みから受信スレッドへ、DMA バッファの寿命を追う

Pi の `192.168.100.25:49152` から NUCLEO の `192.168.100.4:4242` に UDP で `ABCD` が届くとする。これは説明用の仮定だ。DMA は受信データを SRAM に書き終えた。ここで MCU がすぐ同じ領域を次の受信に使うと、アプリが A を読んだ直後に BCD が別のデータに変わり得る。かといってアプリが読み終わるまで回路を待たせると、次のフレームを受け損なう。

この両立のために、Zephyr の STM32 ドライバは割り込みから重い処理を切り離し、受信データをネットワーク専用の記憶領域へコピーする。誰がどの時点で再使用を許すかを、Zephyr v4.3.0 とその STM32H5 HAL の両方から追う。

## 9.1 通知の経路とデータの経路

```text
ハードウェア       MAC → DMA → SRAM 内の受信バッファ
                          │              │
                          │ IRQ 106      │ データはここに残る
割り込み処理         eth_isr             │
                          ↓              │
                   HAL_ETH_IRQHandler    │
                          ↓              │
                 RxCplt → k_sem_give     │
                             ⋮           │
ドライバスレッド      k_sem_take         │
                          ↓              │
                   eth_stm32_rx ← HAL_ETH_ReadData
                          ↓ net_pkt_write でコピー
ネットワーク層       net_recv_data(iface, pkt)
```

ISR は割り込み要求に応じて CPU が実行する短い処理だ。スレッドはカーネルが実行順を調整できる処理単位で、待ち時間に CPU を別の処理へ譲れる。ISR が「受信メモリが空くまで待つ」と、そのメモリを返すはずのスレッドを動かせなくなる。そこで ISR は処理すべき事実だけを通知する。

[Zephyr 共通部](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L58-L109) の `eth_isr` から [H5 HAL 割り込み処理](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L1875-L1915) へ下りる。受信割り込み条件を調べて要因をクリアし、`HAL_ETH_RxCpltCallback` を呼ぶ。HAL には [既定の弱い定義](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L2042-L2053) がある。弱い定義とは、リンク時に同名の通常の定義で置き換えられる関数だ。今回は Zephyr 側の関数に到達したことを [デバッガ GDB を使った実習](12-debug.md)でも確認している。

この関数の引数は HAL 用の `heth_handle` だけだ。`CONTAINER_OF` は構造体中でのメンバーの位置をポインタから引き、そのメンバーを含む構造体の先頭を得る。例えば今回の停止時には `0x2000151c <eth0_data+12>` と表示された。先頭は `0x2000151c − 0x0c = 0x20001510` だ。別のビルドでも常に 12 を引くとは限らない。構造体の型とメンバー名から計算するマクロが役立つ理由だ。

## 9.2 セマフォは何を数えるか

セマフォは通知を整数カウンタとして扱うカーネル機能だ。受信側は [初期値 0、上限 K_SEM_MAX_LIMIT](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L603-L610)。`k_sem_give` が待機者を起こすか、未消費の通知を増やす。`k_sem_take(..., K_FOREVER)` は通知がなければ期限を設けずにスレッドを休ませる。起床可能になった瞬間と、実際に CPU を割り当てられる瞬間には差がある。

`rx_thread` のループは二重になっている。次は正常時を中心にした擬似コードだ。

```text
繰り返す
    受信通知を一つ取るまで待つ
    繰り返す
        pkt = eth_stm32_rx(dev)
        pkt が NULL なら内側のループを出る
        net_recv_data が負値なら net_pkt_unref(pkt)
```

スレッドが動き始めるまでに 3 フレームと 2 通知がたまったと仮定する。最初の通知で 3 回受信に成功し、4 回目で空を検出できる。次の通知では最初から空かもしれない。通知は受信処理を試す契機であり、フレーム数の測定には使えない。また、後述する割り当て失敗でも `NULL` が返るため、ループを抜けた事実だけでは空と断定できない。

## 9.3 三種類の「使用中」を区別する

|管理対象|印|誰が何を判断するか|
|---|---|---|
|DMA デスクリプタ|`DESC3` の bit 31、OWN|1 なら DMA に渡してあり、CPU はその記述を勝手に書き換えない|
|ドライバの DMA 用配列|`dma_rx_buffer_header[i].used`|割り当て担当が同じ領域を二重に貸し出さないための印|
|ネットワークのパケット|`net_pkt` の参照数|最後の利用者が参照を手放せば記憶領域を再利用できる|

[H5 HAL の読み出し](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L1040-L1151) では OWN が 0 の記述から進む。通常の受信書き戻し形式では FD が先頭、LD が末尾を示す。一つで完結すれば両方が立つ。どちらのビットも同じ 32 bit 語にあり、FD は bit 29、LD は bit 28 なので、`DESC3 & 0xb0000000` が `0x30000000` ならこの三条件を満たす。実データの正しさには別途エラー情報の確認も必要だ。

HAL は先頭で累積長をクリアし、長さフィールドから既に処理した長さを引いてその部分の長さを求める。[Zephyr の RxLink コールバック](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L35-L81) は渡されたバッファのアドレスから配列添字を逆算し、長さと `next` を持つ管理情報を連結する。この連結は一つのフレームを構成する部分のリストで、回路が循環利用する記述子リングとは役割が違う。

例えば要素が 1,528 バイトなら、先頭から 3,056 バイト先は添字 2。`RxBufferPtr` は「1,528 バイトの配列へのポインタ」に相当し、この型で引き算すれば差は 2 になる。GDB では実際の `sizeof(dma_rx_buffer[0])` で要素幅を確かめる。配列全体のサイズと要素幅を混同しない。

[HAL の記述子補充](https://github.com/zephyrproject-rtos/hal_stm32/blob/286dd285b5bb4fddafdfff27b5405264e5a61bfe/stm32cube/stm32h5xx/drivers/src/stm32h5xx_hal_eth.c#L1160-L1236) は空き領域を要求し、取得できれば DMA に渡す形へ記述を整える。`HAL_ETH_RxAllocateCallback` が選べるのは `used == false` の領域だけで、見つからなければ NULL を返す。HAL が読み出し中に補充を試みても、今からコピーするデータを上書きさせない仕掛けだ。

## 9.4 コピーの先にある二種類のプール

[eth_stm32_rx](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L391-L470) は連結分の長さを合計し、`net_pkt_rx_alloc_with_buffer` でパケットを確保する。待ち時間の引数は `K_MSEC(100)`。毎回 100 ms 眠るわけではなく、空きがあれば先へ進める。プールとは固定数の領域を用意して貸し借りする仕組みだ。ここでは管理情報 `net_pkt` と、中身を収める断片 `net_buf` が別々に必要になる。

[初回 Echo の記録](../../hil/h563/02-driver.md)では RX 側に管理情報 16 個、断片 64 個、データ部は各 128 バイト。[第 7 章](07-dma.md)の計算を短い UDP で試そう。コピー対象がヘッダ 42 バイトとデータ 86 バイトなら 128 で 1 断片、データが 87 バイトになると 129 で 2 断片が必要になる。したがってアプリから 127、128、129 バイトを送った試験はいずれも 2 断片に収まり得る。これは予約領域や FCS を含まない計算例だ。断片の境界を調べるなら、実際にドライバが計算した長さも記録したい。

`net_pkt_write` は DMA 領域から断片へデータを写す。失敗すれば確保済みの参照を返す。成功時も失敗時も `release_desc` 以下で各 `used` を下げる。この時点でアプリが未読でも元の領域を再利用できる。上位へ引き渡しに成功した後のパケットをドライバがさらに解放すると、受信者が無効な領域を見る危険がある。

## 9.5 返信を送るときの待ち合わせ

初回 Echo は `CONFIG_ETH_STM32_HAL_TX_ASYNC` が無効なので [同期側の eth_stm32_tx](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L249-L388) を読む。複数の送信元が同じ送信設定を同時に操作しないように、所有者を一つのスレッドに限るミューテックスを取る。`net_pkt_read` で送信バッファへコピーし、長さと先頭を設定する。

送信済みの古い通知を消してから `HAL_ETH_Transmit_IT` を呼ぶ。順番を逆にすると非常に速く完了した今回の通知まで消しかねない。開始成功後は HAL が送信管理情報を保持し、呼び出し側は期限付きで通知を待つ。[TxCplt](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L472-L484) が通知を渡し、正常経路では `HAL_ETH_ReleaseTxPacket` で回収する。割り込みを利用しながら呼び出し側が待つ設計がここに見える。送信完了だけで Pi のプロセスが受け取ったことまでは分からない。

## 9.6 実習と解答

同じビルドのデバッグ情報付き実行ファイル（ELF） を GDB で開き、次を試す。型情報が残っていればターゲットを停止せずに計算できる。

```gdb
p sizeof(dma_rx_buffer)
p sizeof(dma_rx_buffer[0])
p sizeof(dma_rx_buffer) / sizeof(dma_rx_buffer[0])
```

**問**　全体が 6,112、要素が 1,528 のときバッファは何個か。また実機で受信コールバックの `xPSR & 0x1ff` は `0x7a`、`net_recv_data` では 0 だった。何が分かるか。

**解答**　4 個ある。これは DMA 用データ領域の数だ。例外番号は 122 で、Cortex-M の外部割り込み番号に直すと 122 − 16 = 106。後者はスレッドモードで、呼び出し元も `rx_thread` だった。二つの停止で処理場所の違いを確認できる。両方が同じ UDP データを処理したと示すには別途フレーム内容の照合が必要だ。停止中に到着するデータもあるため、この観測と性能測定は分ける。

---

[← 前章](08-device.md)　｜　[目次](README.md)　｜　[次章 →](10-stack.md)
