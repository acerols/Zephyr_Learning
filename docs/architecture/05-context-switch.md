# 第5章 CPUコンテキストスイッチ

## ゴール

「実行を中断した関数にどうやって戻るか」をアセンブリ命令レベルで説明します。第4章のスケジューラが選ぶスレッドをA→Bへ切り替えると考えます。

## 1. ABIと保存範囲

ABI (Application Binary Interface) は関数呼出し時の引数レジスタ、戻り値、保存責任、スタック整列等の約束。caller-savedは呼出側が必要なら保存、callee-savedは呼ばれた側が変更する場合に保存します。割込みは任意の命令で入るため、通常の関数呼出し以上の状態保存が必要です。

| | RV64 | Cortex-M33 |
|---|---|---|
| 引数・戻り値 | a0–a7、戻りはa0等 | r0–r3、戻りはr0等 |
| 代表callee-saved | s0–s11 | r4–r11（本ポートの保存範囲） |
| スタックSP | x2/sp | PSP（thread）、MSP（handler） |
| 戻り先 | x1/ra、trap時mepc | LR/r14、例外復帰時の積まれたPC |

通常の関数呼出しでコンテキストスイッチする場合と、ISRから別スレッドへ戻る場合の保存範囲・経路が異なる点に注意。

## 2. RV64: z_riscv_switch

共通層の `kernel/include/kswap.h` はCONFIG_USE_SWITCHで切り替えます。RISC-V側の `arch_switch` は構成に応じ直接 `z_riscv_switch` を呼ぶかECALL経由にします。割込みからの経路は `_isr_wrapper` が `z_get_next_switch_handle` で次の候補を確認し、必要なら `z_riscv_switch` を呼びます。共通関数名だけを暗記せず、入口条件と `.config` を確認してください。

代表的な `switch.S` の操作:

| 操作 | 入力 | 効果 |
|---|---|---|
| `DO_CALLEE_SAVED(sr, a1)` | a1=旧TCBポインタ | 旧スレッドのra、s0–s11を構造体内へstore |
| `sr sp, _thread_offset_to_sp(a1)` | sp、旧TCB+オフセット | 旧スタック位置保存 |
| `sr a1, ___thread_t_switch_handle_OFFSET(a1)` | a1 | 保存完了を示すswitch_handle |
| `lr sp, _thread_offset_to_sp(a0)` | a0=新TCBポインタ | 新スレッドのSPをload |
| `DO_CALLEE_SAVED(lr, a0)` | 新TCB | 新スレッドのレジスタを復元 |
| `ret` | ra | 戻り先へ分岐。旧スレッドの呼出し元とは限らない |

`sr` と `lr` はZephyrのASMマクロで、RISC-V本来の命令名としてはRV64でsd/ldへ展開されます。 `ret` は概ね `jalr x0, ra, 0` の疑似命令。構造体オフセットはビルドで生成され、手書き固定値でTCBを参照しないことが重要です。FPU (Floating-Point Unit) 保存、PMP、TLSなどの条件付き処理もあります。TLS (Thread Local Storage) はスレッドごとに独立した変数領域です。

初回実行では `arch_new_thread` が用意した初期フレームを使用し、callee-saved.raは `z_riscv_thread_start`、初期mepcは通常 `z_thread_entry`。このため、一度も走っていないスレッドも例外復帰相当の流れで開始できます。

## 3. Cortex-M33: PendSV

非USE_SWITCHの共通 `z_swap` → `arch_swap` はSCB->ICSRにPENDSVSET (bit28) を書き、割込みマスクを解除します。CPUがPendSV例外に入り、 `z_arm_pendsv` が次スレッドに切り替えます。SysTick等のISR終了でスケジューリングが必要になった場合もPendSVをpendingにします。

| 手順 | 命令/仕組み | 意味 |
|---|---|---|
| 1 | CPUの例外entry | Aの基本フレームを中断前のスタックに保存 |
| 2 | `ldr r2, [r1, #_kernel_offset_to_current]` | r1=&_kernelからcurrent TCB取得 |
| 3 | `mrs ip, PSP` | ip=r12に旧PSPを取得 |
| 4 | `stmia r0, {r4-r11, ip}` | r0=callee_saved領域へ9レジスタを連続保存 |
| 5 | ready_q.cacheをロードしcurrent更新 | 次に動くTCBを選択 |
| 6 | `ldmia r0, {r4-r11, ip}` | 新たなTCBから復元 |
| 7 | `msr PSP, ip` | 新しいスレッドの例外フレーム側へSPを切り替え |
| 8 | `bx lr` | EXC_RETURNによりCPUが新スレッドのフレームを復元 |

`stmia` はStore Multiple Increment After、`ldmia` はLoad Multiple Increment After。r0を開始アドレスとし昇順にワードをアクセス、ここでは`!`が無いためr0自身は書き戻さない。BASEPRI_MAXは現在の割込み制限を弱めずに設定できる特殊レジスタ操作です。PendSVの優先度は通常低く、実行中のISRが終わってから切り替えられます。

新規スレッドの初期フレームには `arch_new_thread` がPC=z_thread_entry、xPSR.T=1(bit24)、初期引数などを準備し、callee_saved.pspをセットします。Thumb命令状態を表すTはCortex-Mで必須。EXC_RETURNや追加FP/セキュリティフレームは構成条件を読みます。

## 4. 実習：1回の切替を記録

RV64:

```gdb
break z_riscv_switch
continue
p/x $a0
p/x $a1
p/x $sp
p ((struct k_thread *)$a0)->base.prio
p ((struct k_thread *)$a1)->base.prio
disassemble /r z_riscv_switch
```

a0/a1は入口での意味です。必要なら `break *z_riscv_switch` を設定し、プロローグより前に停止。 `stepi` でSPが切り替わる直前/直後を観察し、TCBに旧SPが保管されたことを `p/x ((struct k_thread *)$a1)->callee_saved` 等で追います（a1は以降変更の可能性があるので入口で値を記録）。

M33:

```gdb
break z_arm_pendsv
continue
p/x $lr
p/x $psp
p _kernel.cpus[0].current
disassemble /r z_arm_pendsv
```

current更新とPSP復元の前後を記録。停止しただけでリアルタイム性は変わるので、所要サイクルの性能測定とは分けて考えてください。

## 5. 確認問題

Q: RISC-Vのretとmretは何が違う？  
A: retは通常関数復帰、mretはmepcとmstatusの情報を利用した特権・割込み状態を伴うtrap復帰。片方で全てを代用できません。

Q: M33のPendSVでなぜr4–r11を保存する？  
A: 基本例外フレームが自動保存しないため。別スレッドがそれらを変更しても旧スレッドを正しく再開するには保存が必要です。

**出典:** [kernel/include/kswap.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/kswap.h), [arch/riscv/include/kernel_arch_func.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/include/kernel_arch_func.h), [arch/riscv/core/switch.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/switch.S#L38-L94), [arch/riscv/core/thread.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/thread.c), [arch/riscv/core/isr.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S#L692-L725), [arch/arm/include/cortex_m/kernel_arch_func.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/include/cortex_m/kernel_arch_func.h), [arch/arm/core/cortex_m/swap_helper.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S#L56-L159), [arch/arm/core/cortex_m/swap_helper.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S#L335-L367), [arch/arm/core/cortex_m/thread.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/thread.c#L90-L147)。分岐選択はELF/.configで確認し、ここでの説明はソースから導いたもの。
