# 第3章 時間管理と k_sleep()

## ゴール

アプリケーションが1秒スリープしている間にCPUが何をしているかを説明します。ハードウェアタイマとカーネルのtimeoutを区別することが重要です。

## 1. 時間の単位

| 用語 | 意味 |
|---|---|
| cycle | システムタイマの計数単位。CPUの命令実行クロックと同じとは限らない |
| tick | OS時間管理の単位。CONFIG_SYS_CLOCK_TICKS_PER_SECで1秒あたりのtick数を指定 |
| timeout | 何tick後・いつまで待つかを表す `k_timeout_t` |
| uptime | 起動からの経過時間 |
| tickless | 毎tickの割込みを要求せず、次の必要期限に合わせてタイマを設定する方式 |

例えば仮にタイマが10MHz、OSが1000ticks/secなら1tick=10,000 cycles=1msです。1秒は1000tickですが、実際の値は各ビルドの設定に依存します。分解能、量子化、割込み遅延、実行待ちのため、 `k_sleep(K_MSEC(1000))` は厳密な周期実行を保証しません。

```bash
grep -E 'CONFIG_(SYS_CLOCK_TICKS_PER_SEC|SYS_CLOCK_HW_CYCLES_PER_SEC|TICKLESS_KERNEL|RISCV_MACHINE_TIMER|CORTEX_M_SYSTICK)=' build/rv64/zephyr/.config
# cm33 / ra4e2 でも同様
```

## 2. 待つスレッドからタイマドライバまで

`K_MSEC(1000)` はミリ秒値からtimeoutを構成するマクロ。 `k_sleep` の戻り値は通常0、早期に起こされた場合は残り時間（ms）等です。負のエラーコードと捉えないでください。 `K_NO_WAIT` はsleepでyieldとして扱われます。

```text
app: k_sleep(K_MSEC(1000))
  z_impl_k_sleep → z_tick_sleep
    unready_thread(_current)       ready queue から除外
    z_add_thread_timeout(...)
      z_add_timeout               timeout list に挿入
      sys_clock_set_timeout(...)  必要ならタイマ期限を更新
    z_mark_thread_as_sleeping
    z_swap                        別のthreadを実行
  ...
timer ISR → sys_clock_announce(dticks)
           → expired_timeout->fn
           → z_thread_timeout
           → z_sched_wake_thread / ready_thread
           → ISR終了時の再スケジュール
  ...
main が再開 → k_sleepから戻る
```

`_current` は現在のスレッド、`z_add_thread_timeout` はthread.base.timeoutにcallback `z_thread_timeout` を関連付けます。timeoutのノードは期限順の差分tickを持つリンクリストへ入ります。 例: 先の期限が10tick、後が30tickなら内部の差分は10,20。15tick地点の期限を挿入すれば10,5,15になります。先頭の期限だけ見れば次の割込み予定を決められます。実装は相対timeoutの開始位置補正(+1 tickやelapsed)や絶対timeout分岐を行うため、単純に1000をそのまま内部フィールドへ設定するとは限りません。

`sys_clock_announce(ticks)` は経過tickを報告するタイマドライバ→カーネルのインターフェース。期限切れcallbackをロックの外で実行し、残りの時間を繰り越して次の期限を設定します。 `z_thread_timeout` は `CONTAINER_OF`（構造体メンバのアドレスから親構造体のアドレスを得るマクロ）でthreadを求め、待機/スリープ状態を解除し、実行可能キューへ戻します。readyになっても高優先度スレッドが動作中ならすぐには実行されません。

## 3. タイマ実装の違い

| | RV64 QEMU | Cortex-M33 |
|---|---|---|
| ドライバ候補 | riscv_machine_timer.c | cortex_m_systick.c |
| ハードウェア | mtime (64bit増加カウンタ), mtimecmp (比較値) | SysTick (24bit減算カウンタ) |
| 期限 | mtime >= mtimecmpでtimer IRQ pending | VALが0に到達し、設定に従って例外発生/再ロード |
| ISR | timer_isr | sys_clock_isr |
| OSへの通知 | sys_clock_announce(dticks) | sys_clock_announce(dticks) または1 |

RV64 QEMU v4.3.0のDTSはmtime 0x0200BFF8、mtimecmp hart0 0x02004000を指定します（利用前に解決済みDTSを確認）。 `timer_isr` は現在のmtimeとlast_countの差から経過tickを算出します。ticklessでなければ次の周期比較値を設定、ticklessの場合はカーネルが指定する次の期限を利用する分岐があります。
M33のSysTickレジスタは標準的にはCTRL 0xE000E010、LOAD 0xE000E014、VAL 0xE000E018。CTRL.ENABLE(bit0)、TICKINT(bit1)、CLKSOURCE(bit2)、COUNTFLAG(bit16)。LOADは再ロード値、VALは現在値です。**CTRLの読み出し自体でCOUNTFLAGをクリアするため、タイマ処理中にデバッガで不用意に読みません。** LOAD/VALもライブ値で、停止中の挙動はQEMU/実SoCに依存します。

## 4. 実習

main停止後に `break z_impl_k_sleep`、`break z_thread_timeout` を設定します。

```gdb
continue
p timeout
p _kernel.cpus[0].current
bt
# 今度はタイムアウト到達を観察
continue
bt
```

退避したmainのcontextは第5章で観察します。RV64では `break timer_isr`、M33でSysTickが選択されていれば `break sys_clock_isr`。また `break sys_clock_announce` で引数ticksを表示できる場合があります。 `p ticks` は関数内でのみ意味があります。tick ISRは頻繁に止まるので必要な1回を観察して無効化してください。

## 5. 確認問題

Q: workerがセマフォをK_FOREVERで待つ場合もタイマを1秒に設定するか？  
A: しません。無期限待機では期限切れノードを登録せず、give等のイベントで復帰します。

Q: `k_sleep(K_MSEC(1000))` と1秒間のbusy waitの違いは？  
A: sleepはスレッドがCPUを手放す。busy waitは原則として実行コンテキストが時間を消費し続けます。割込みの有無は別の問題です。

**出典:** [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c#L1096-L1154), [kernel/include/timeout_q.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/timeout_q.h#L57-L62), [kernel/timeout.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timeout.c#L99-L152), [kernel/timeout.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timeout.c#L230-L277), [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c#L570-L606), [drivers/timer/riscv_machine_timer.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/riscv_machine_timer.c#L105-L151), [drivers/timer/cortex_m_systick.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/cortex_m_systick.c), [dts/riscv/qemu/virt-riscv.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/riscv/qemu/virt-riscv.dtsi)。RA4E2で使用するタイマも `.config` を正として確認。各停止結果は予測。
