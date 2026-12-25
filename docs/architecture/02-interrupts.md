# 第2章 割込み・例外

## ゴール

CPUが実行中のスレッドを中断し、ISR (Interrupt Service Routine: 割込み処理関数) に移り、必要なら別スレッドに復帰する理由を理解します。ここではタイマ割込みを観察しますが、同じ概念がUART受信・GPIO割込みにも適用できます。

## 1. 用語と責務

- IRQ (Interrupt Request): 周辺機器等からCPUへ通知する割込み要求。割込みコントローラが優先度や許可状態を管理する場合があります。
- 例外 (exception): CPUの通常命令列から定められたハンドラへ移る現象。Armでは割込みも例外番号を持ちます。RISC-Vでいうtrapは割込みと同期例外を含みます。
- 同期例外: 実行した命令に関連する異常（不正命令等）や意図的なECALL。外部割込みは命令列とは独立して到来します。
- 割込みマスク: CPUがある種の割込みを受理しないようにする設定。要求源のpendingフラグを消すこととは別です。
- コンテキスト: 中断した命令位置とレジスタ・スタックなど再開に必要な状態。

## 2. RV64 QEMU（M-mode）

```text
timer compare → CPU machine timer interrupt
   → mtvec の入口 → _isr_wrapper (isr.S)
   → CSR/レジスタをソフトウェアで退避
   → ISR dispatch → timer_isr → sys_clock_announce
   → 外側の割込み終了時に再スケジュール判定
   → 復元 → mret
```

Machine mode (M-mode) はRISC-Vの最高特権実行モード。CSRはControl and Status Registerです。RV64ならCSR幅は基本64bitです。

| CSR・ビット | 役割 |
|---|---|
| `mtvec` bits[1:0] MODE | 0=Direct（同一入口）、1=Vectored（非同期割込みのときBASE+4×原因番号）。BASEは上位ビット |
| `mcause` bit63 | 1=割込み、0=同期例外。残りが原因番号。machine timer interruptは7 |
| `mepc` | 中断時の復帰PC（例外の種類によっては故障命令のPC） |
| `mstatus.MIE` bit3 | M-mode実行中の大域割込み許可 |
| `mstatus.MPIE` bit7 | trap前のMIEを保持 |
| `mstatus.MPP` bits[12:11] | trap前の特権モード |
| `mie.MTIE` bit7 / `mip.MTIP` bit7 | machine timer割込みの個別許可 / pending状態 |
| `mscratch` | M-modeソフトウェア用作業CSR。Zephyrの用途は構成依存 |

例えば停止時 `mcause=0x8000000000000007` なら、最上位bitが1、下位原因番号7なのでmachine timer interruptです。外部割込みを集約するPLIC (Platform-Level Interrupt Controller) とCPUローカルなmachine timerを混同しないでください。QEMU virtのDTSではUARTはPLIC配下、timerはCPU interrupt controllerのIRQ 7です。

`_isr_wrapper` の代表的な読み方: `csrr t0, mcause` はCSRからt0へ読み出し、`and a0, a0, t0` は必要な原因ビットのみ残す、`jal ra, __soc_handle_irq` は戻り先をraに保存してSoC割込み処理へ、`jalr ra, t1, 0` はt1に入った関数アドレスへ間接呼出し。 `sr`/`lr` はこのASMソースのXLEN依存マクロ（RV64では64bitのstore/load）。最後に `csrw mepc, t0`、`csrw mstatus, t2` で復帰情報を復元し、`mret` が特権・割込み状態とPCを例外前の状態へ戻す処理を行います。

## 3. Cortex-M33

NVIC (Nested Vectored Interrupt Controller) は外部IRQの許可、pending、優先度・入れ子実行を管理します。内部例外のSysTickやPendSVはSCB (System Control Block) 等のCPUシステム制御レジスタで管理します。

```text
SysTick例外 → vector table の該当ハンドラ
   → CPUが基本例外フレームを中断前のスタックへ自動保存
   → sys_clock_isr → sys_clock_announce
   → z_arm_int_exit: 必要ならPendSVをpending
   → PendSVでソフトウェアの残りのレジスタを保存/復元
   → EXC_RETURNによりCPUが例外フレームから復帰
```

| 項目 | 意味 |
|---|---|
| VTOR (Vector Table Offset Register) | 例外ベクタ表のベースアドレス。SCBのレジスタ |
| IPSR (Interrupt Program Status Register) | xPSRの一部。0がThread mode、例外中は例外番号 |
| MSP/PSP | Handler modeはMSP、Thread modeではCONTROL.SPSELにより選択（Security stateごとのバンクに注意） |
| PRIMASK bit0 | 設定すると構成可能な優先度の例外をマスク。NMI/HardFaultを一律禁止するものではない |
| BASEPRI | 指定優先度以下（数値が大きい側）をマスク。0ならこのマスクは無効 |
| LR/EXC_RETURN | HandlerのLRに入る特殊値。復帰先モード・スタック・フレーム種別などを符号化 |
| PendSV | OSが遅延コンテキスト切替に使うシステム例外（番号14） |
| SysTick | システムタイマ例外（番号15） |

基本例外フレームはR0–R3、R12、LR、PC、xPSRの8ワードです。FPU利用やTrustZone遷移、スタック整列により追加保存があり得ます。M33でのFPUは実装/構成依存。RISC-Vとは対照的に、CPU自身が基本フレームを積みます。

通常の外部IRQは `arch/arm/core/cortex_m/isr_wrapper.c` を追えます。SysTickは `vector_table.S` の条件付き直接ベクタを使う構成で、`sys_clock_isr` 自身が最後に `z_arm_int_exit()` を呼びます。すべてが同じwrapperを通るわけではありません。

## 4. GDB実習

RV64でmainに到達した後:

```gdb
break _isr_wrapper
continue
info registers
p/x $mcause
p/x $mepc
p/x $mstatus
p/x $mtvec
p/x $mie
p/x $mip
x/8i $pc
```

CSRがGDBに公開されない場合は `info all-registers` やISR中の保存済みフレームのC構造を確認します。ここで停止した原因がタイマとは限りません。mcauseを読み、IRQ7であることを確認してください。

M33でmainに到達した後:

```gdb
break sys_clock_isr
continue
info registers
p/x $xpsr
p/x $lr
p/x $psp
p/x $msp
x/wx 0xe000ed08
x/wx 0xe000ed04
```

0xE000ED08はVTOR、0xE000ED04はICSR (Interrupt Control and State Register)。メモリ読み出しはターゲットの有効セキュリティ状態/デバッガ権限に依存します。ICSRのVECTACTIVE bits[8:0] が15ならSysTick実行中です。Cのプロローグ後はLRが別用途になり得るため、EXC_RETURNを確実に見るなら関数入口の命令アドレスに停止してください。GDBが特殊SPを公開しない場合は `info all-registers` で確認します。

## 5. 判断問題

Q: IRQを許可してもISRに入らない。調査順は？  
A: 周辺割込み発生条件とフラグ、コントローラのルーティング/許可、CPUマスク、ISR登録、ベクタ配置を順に確認。pendingを消す条件も周辺の仕様で確認します。

Q: ISR内でk_sleep(K_MSEC(10))を使えるか？  
A: 使えません。これはスレッドを待機状態にするAPIで、ISRはスレッドスケジューリングの待機主体ではありません。

**出典:** [arch/riscv/core/isr.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S#L637-L728), [arch/riscv/core/isr.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S#L750-L818), [dts/riscv/qemu/virt-riscv.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/riscv/qemu/virt-riscv.dtsi), [arch/arm/core/cortex_m/vector_table.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/vector_table.S), [arch/arm/core/cortex_m/isr_wrapper.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/isr_wrapper.c), [arch/arm/core/cortex_m/exc_exit.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/exc_exit.c), [drivers/timer/cortex_m_systick.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/cortex_m_systick.c#L290-L305), [RISC-V Privileged Architecture: Machine-Level ISA](https://docs.riscv.org/reference/isa/priv/machine.html), [Arm例外スタックの資料](https://developer.arm.com/community/arm-community-blogs/b/embedded-and-microcontrollers-blog/posts/how-much-stack-memory-do-i-need-for-my-arm-cortex--m-applications)。今回の実習値は未測定。
