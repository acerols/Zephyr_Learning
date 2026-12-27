# 04　キャッシュの設定と実際の動作を照合する

対象は STM32H563ZI、Zephyr v4.3.0。ソースは [SoC 初期化](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/soc/st/stm32/stm32h5x/soc.c)、[キャッシュドライバ](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/cache/cache_stm32.c)、[ST AN5872 §2.3](https://www.st.com/resource/en/application_note/an5872-introduction-to-the-system-architecture-and-performance-in-the-stm32h5-mcus-stmicroelectronics.pdf#page=4) を参照する。

## 予測してから実測する

1. Pi の ~/h563-lab で `grep -E '^CONFIG_(ICACHE|DCACHE|CACHE_STM32|CACHE_MANAGEMENT)=' zbuild/zephyr/.config` を実行する。いずれも y。
2. soc_early_init_hook が呼ぶ関数を探す。sys_cache_instr_enable() があり、データ側の呼び出しはない。ドライバを利用できる設定と、実際に有効化された状態は区別する。
3. GDB から下記の非セキュア側レジスタを読む。Pi の `bash readcache.sh` も同じ順で SWD 読み取りを行う。GDB サーバーとは同時に使用しない。

```gdb
x/wx 0x44020c88
x/wx 0x40030400
x/wx 0x40031400
p/x &dma_rx_buffer
p/x &dma_tx_buffer
```

RCC_AHB1ENR の bit 30 は DCACHE1 のクロック、ICACHE_CR と DCACHE1_CR の bit 0 は各 EN。変更前は順に 0xd0380100、0x1、0x0。D-Cache のクロックは既に入っていた。

## 変更と観測

Pi で `bash Zephyr_Learning/hil/h563/build-cache.sh` を実行する。追加モジュール h563_cache の SYS_INIT が PRE_KERNEL_2、優先度 50 でクロックを確保し、sys_cache_data_enable() を呼ぶ。Zephyr 本体の変更は不要。ビルドだけでは実機の状態は変わらない。

H563 の ICACHE は 8 KiB、DCACHE は 4 KiB。DCACHE は FMC・OCTOSPI の外部メモリアクセス向け。今回の DMA 配列は内蔵 SRAM にあり、この配列で D-Cache のヒット率は測れない。外部 RAM に DMA バッファを移す場合は必要なキャッシュ保守、アラインメント、所有権を別途検討する。

## 再起動後の実測

RCC_AHB1ENR = 0xd0380100、ICACHE_CR = 0x1、DCACHE1_CR = 0x1。両 EN は 1。この章の測定時の ELF は zbuild/zephyr/zephyr.elf。dma_rx_buffer は 0x20009178、dma_tx_buffer は 0x20007998。FLASH 272252 B、RAM 166048 B。フラッシュ 2 MiB の読み戻し、DHCP、Echo 12 件の照合に成功。

|受信側の値、各 5 秒|D-Cache 無効|D-Cache 有効|
|---|---:|---:|
|TCP Pi → NUCLEO|56.43 Mbps|55.41 Mbps|
|TCP NUCLEO → Pi|36.5 Mbps|36.3 Mbps|
|UDP Pi → NUCLEO（60M）|62.82 Mbps、45/32724 損失|62.82 Mbps、46/32724 損失|
|UDP NUCLEO → Pi（80M）|47.92 Mbps、0/25003 損失|47.90 Mbps、0/24992 損失|

今回の実験で速度向上は観測できなかった。各 1 回の計測から低下の有無や原因までは判定できない。外部メモリのヒット率は未測定。
