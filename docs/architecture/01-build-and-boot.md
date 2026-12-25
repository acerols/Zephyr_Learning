# 第1章 ビルドから main() まで

## 目標

「mainの前に誰が何を初期化するか」を、ファームウェア起動に慣れている人の視点で理解します。

## 1. ビルドで決まること

`west` は複数Gitリポジトリとビルドの操作をまとめるツール。ローカルの [west.yml](../../west.yml) が依存モジュールとZephyr版を定義します。CMakeがボードごとのビルドグラフを生成し、Ninjaがコンパイル・リンクを実行します。

| 入力 | 意味 | 出力・判断材料 |
|---|---|---|
| BOARD | 対象基板/SoC/CPUの組合せ | ビルド対象、リンカ設定 |
| Kconfig / prj.conf | ソフトウェア機能を選ぶ条件式・設定 | `.config` / `include/generated/zephyr/autoconf.h` |
| DTS/DTSI + overlay | ハードウェアの構造・レジスタ範囲・割込み・ピン | `zephyr.dts` / `include/generated/zephyr/devicetree_generated.h` |
| C/ASM + リンカスクリプト | コンパイルされた機械語とデータ配置 | `zephyr.elf`, `zephyr.map` |

KconfigとDTSを区別します。DTSにUARTが存在していてもドライバを必ず組み込むわけではありません。Kconfigで適切なドライバが選択され、ノードが有効であることを確認します。ELFはシンボル・デバッグ情報付きの実行ファイルです。マップには各関数/セクションの配置先が出ます。

リポジトリのルートでビルド後:

```bash
for target in rv64 cm33 ra4e2; do
    echo "=== $target ==="
    grep -E 'CONFIG_(RISCV|ARM|SMP|XIP|USERSPACE|DEBUG_OPTIMIZATIONS|MAIN_THREAD_PRIORITY)=' "build/$target/zephyr/.config"
    grep -n 'zephyr,console\|zephyr,sram\|zephyr,flash' "build/$target/zephyr/zephyr.dts"
done
```

grepに出ない項目は、無効・未定義・別シンボルの可能性があります。 `# CONFIG_... is not set` も確認します。XIP (Execute In Place) はコードを格納先のメモリから直接実行する方式です。

## 2. 起動の責務分担

```text
RV64:    __reset (存在する構成) → __initialize → z_prep_c
M33:     vector table → z_arm_reset → z_prep_c
                                          |
                              z_cstart (共通 kernel)
                                          |
              EARLY → arch_kernel_init → PRE_KERNEL_1/2
                                          |
                             prepare_multithreading
                                          |
                              main thread (bg_thread_main)
                                          |
                  POST_KERNEL → APPLICATION → static threads
                                          |
                                     app main()
```

RISC-Vはプログラムカウンタ(PC)がプラットフォームの起動入口に設定され、`__initialize` 内でブートhart（ハードウェア実行スレッド）を識別します。Cortex-M33では例外ベクタ（ハンドラアドレス表）の先頭ワードからMSP (Main Stack Pointer)、次ワードからリセット入口を読みます。いずれもC関数のスタックとグローバル変数を安全に使えるように準備してから共通OSへ渡します。

| レジスタ/領域 | 意味 |
|---|---|
| PC | 現在の命令位置 |
| SP | スタックの位置。局所変数・退避レジスタに使用 |
| MSP / PSP | M33の主スタック / プロセス用スタック。起動中に切替 |
| .bss | デフォルト初期値0の静的オブジェクト領域 |
| .data | 初期値を持つ書き込み可能な静的オブジェクト |
| .text / .rodata | 命令 / 読み取り専用データ |

RV64の代表的な命令（実際は構成に依存）:

| 命令 | オペランドと効果 |
|---|---|
| `csrr a0, mhartid` | CSR（制御・状態レジスタ）からhart IDをa0に読む |
| `li t0, CONFIG_RV_BOOT_HART` | t0へ即値。疑似命令なので実際の命令列は値による |
| `beq a0, t0, boot_first_core` | a0とt0が等しければ指定ラベルへ分岐 |
| `la sp, z_interrupt_stacks` | spへシンボルのアドレスをロード（疑似命令） |
| `add sp, sp, t0` | スタック先頭+サイズをspに設定 |
| `call z_prep_c` | 戻り先raを設定して関数へ分岐。ここは通常戻らない |

M33の代表例: `ldr r0, =z_interrupt_stacks` はアドレスをr0へロードする疑似命令、`msr PSP, r0` は特殊レジスタPSPに書く、`mrs r0, CONTROL` はCONTROLを読む、`orrs r0, r1` は論理ORしてフラグを更新、`isb` は命令同期バリア、`bl z_prep_c` はLR（リンクレジスタ）に戻り先を保存し分岐します。CONTROL.SPSEL (bit1) でThread modeのSPを選択します。

`z_prep_c` はBSSゼロ化やdata準備（XIP等の設定に依存）をし、ARM版ではベクタ再配置・割込み初期化も経てから `z_cstart()` を呼びます。カーネル初期化関数の実行は、リンク時に作ったinit entryの配列を初期化レベル単位で巡回する仕組みです。PRE_KERNELでは一般的なスレッド待機APIを使わず、POST_KERNEL以降にスレッドが利用できる段階へ移ります。初期化優先度はスレッドの実行優先度とは別物です。

## 3. 実習

[共通GDB手順](README.md) を使い起動直後から設定。

```gdb
# RV64: __initialize / M33: z_arm_reset を先に選択
break z_prep_c
break z_cstart
break bg_thread_main
info breakpoints
continue
info registers
x/8i $pc
bt
```

各停止位置で記録してcontinue。 `bg_thread_main` に到達する時点でmainスレッドが準備されています。ユーザーのmain関数と同名の内部スレッドを混同しないでください。静的スレッドは `z_init_static_threads()` を経て準備されます。QEMUの初期PCがROMの先行コードの場合もあるため、存在しない入口を無理にブレークしないでください。

## 4. 理解度確認

Q: mainの優先度は、デバイス初期化の実行順序を決めるか？  
A: 決めません。init levelとinit priorityが先に初期化順を決め、スレッド優先度はスケジューラが実行順を判断するための値です。

Q: .bssのゼロ化前にグローバル変数を通常通り使ってよいか？  
A: 不可。Cが要求する初期値がまだ成立していない可能性があります。

**出典（v4.3.0）:** [arch/riscv/core/reset.S (L40-L96)](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/reset.S#L40-L96), [arch/riscv/core/prep_c.c (L32-L47)](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/prep_c.c#L32-L47), [arch/arm/core/cortex_m/vector_table.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/vector_table.S), [arch/arm/core/cortex_m/reset.S (L210-L233)](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/reset.S#L210-L233), [arch/arm/core/cortex_m/prep_c.c (L198-L223)](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/prep_c.c#L198-L223), [kernel/init.c (L538-L591)](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c#L538-L591), [kernel/init.c (L283-L347)](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c#L283-L347)。状態はソースからの期待値で、各停止の実測は未実施。
