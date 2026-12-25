# 第4章 スレッドとスケジューラ

## ゴール

main、worker、idleの3つの実行主体が、1個のCPUを分け合う仕組みを理解します。実行権の決定と、CPUレジスタの切り替えは別の責務です。

## 1. スレッドの定義

アプリの [main.c](../../app/src/main.c) の定義:

```c
K_THREAD_DEFINE(worker_id, WORKER_STACK_SIZE, worker, NULL, NULL, NULL,
                WORKER_PRIORITY, 0, 0);
```

| 引数 | 今回の意味 |
|---|---|
| worker_id | 静的スレッドのID（k_tid_tで扱う） |
| WORKER_STACK_SIZE | 要求スタックサイズ1024 bytes。アラインメント、ガード等による追加領域は構成依存 |
| worker | 実行開始関数（3個のvoid*を受け取る） |
| NULL ×3 | worker関数に渡す3個の引数。ここでは不要 |
| WORKER_PRIORITY | 5。数値が小さいほど高い優先度 |
| 0 (options) | K_USER等の特別なスレッドオプション指定なし |
| 0 (delay) | 起動遅延なし。カーネルによる静的生成から実行可能になる |

公開マクロはスタック・TCB・静的初期化用データを生成します。TCB (Thread Control Block) はスレッドの状態情報を保存する `struct k_thread`。CPUメモリ上のスレッド専用スタックとは別です。

静的初期化時の流れは `z_init_static_threads`（init.c）→ `z_setup_new_thread`（thread.c）→ `arch_new_thread`（各arch実装）。最後の関数が「まだ一度も動いていないスレッド」用の初期レジスタ/スタックを作ります。 `z_thread_entry`（lib/os/thread_entry.c）は開始関数を呼び、関数から戻った場合は現在スレッドを終了します。

## 2. データ構造と状態の意味

| フィールド（代表） | 説明 |
|---|---|
| `thread->base.prio` | スケジューリング優先度 |
| `thread->base.thread_state` | 状態ビット集合。複数の条件を表現することがある |
| `thread->base.pended_on` | 待機先キュー（待っていなければNULL） |
| `thread->base.timeout` | スレッドに結び付くtimeout |
| `thread->callee_saved` | アーキテクチャ固有の保存レジスタ |
| `_kernel.cpus[0].current` | CPU0で動作中のスレッド |
| `_kernel.ready_q.cache` | 非SMP構成でスケジューラが選んだ次候補 |

v4.3.0の `thread_state` 例: PENDING=bit1 (0x02)、SLEEPING=bit2 (0x04)、DEAD=bit3 (0x08)、SUSPENDED=bit4 (0x10)、QUEUED=bit7 (0x80)。READYは各阻害状態の有無等で決まるため「readyの値は必ず0」という理解は不正確です。RUNNINGはCPUのcurrentとの関係で判断します。

```text
          create/start
               ↓
待機解除 → READY ── scheduler選択 ──→ RUNNING
   ↑          ↑                         |
   |          └──── preempt/yield ──────┤
 timeout/give                           ↓
   └──────────── SLEEPING / PENDING ← block
                                        ↓
                                       DEAD (return/abort)
```

Ready queueは実行可能スレッドの集合。Wait queueは特定のカーネルオブジェクトを待つスレッドの集合です。Zephyrでは複数のキュー実装が選択できるため、単純なFIFOとは限りません。優先度の数値が小さい方が高く、同優先度の場合は待ち時間順など、設定・操作による規則が適用されます。負の優先度は通常cooperative（自発的に待機やyieldするまで通常の他スレッドにプリエンプトされない）、0以上は通常preemptive（より高い優先度のreadyスレッドが実行できる）。例外的なmeta-IRQ等は今回の範囲外。

```bash
grep -E 'CONFIG_(MAIN_THREAD_PRIORITY|NUM_COOP_PRIORITIES|NUM_PREEMPT_PRIORITIES|SCHED_SIMPLE|SCHED_SCALABLE|SCHED_MULTIQ|TIMESLICING|SMP)=' build/rv64/zephyr/.config
```

## 3. 実行を紙の上で追う

mainの優先度0、workerの優先度5を仮定（実際はmainの.configを確認）。

| 場面 | main | worker | CPU |
|---|---|---|---|
| main開始 | running | ready | main |
| mainのsleep | sleeping | ready→running | worker |
| workerが空のsemをtake | sleeping | pending | idle |
| 1秒のtimeout満了 | ready→running | pending | main |
| mainがsem give | running | ready | main（優先度0） |
| mainが次のsleep | sleeping | ready→running | worker |
| workerがtakeから復帰しprint | sleeping | running→pending | worker→idle |

mainがgiveした瞬間に必ずworkerへ切り替わるわけではありません。 `z_ready_thread` は実行可能化、 `z_reschedule` は切替を要求するかの判断、アーキテクチャ層は実際の保存・復元担当。idleは他に実行できるスレッドがない時に動くスレッドです。

## 4. GDB実習

mainで停止した後（構造体のデバッグ型が見える場合）:

```gdb
p worker_id
p worker_id->base.prio
p/x worker_id->base.thread_state
p _kernel.cpus[0].current
p _kernel.ready_q.cache
break worker
continue
p _kernel.cpus[0].current
p/x worker_id->base.thread_state
```

workerが最初に開始した直後はまだsemのtakeに入っていないかもしれません。第6章で待ち状態を観察します。シンボルが解決できない場合は `info variables worker` で生成TCBの名前を確認してください。

## 5. 実習問題

1. workerを優先度-1に変えるとmainに何が起きる？  
2. workerがセマフォ待ちをせず、無限ループを回り続けると？  
3. 同一優先度でも必ず一定時間で交替するか？

答え: 1. workerはcooperativeで初期実行・切替順が変化し得ますが、takeでブロックすればmainに実行権が戻ります。2. workerが高優先度やcooperativeならmainを飢餓させる可能性があり、低優先度preemptiveならmainがreadyになれば通常プリエンプトされます。3. time slicingの設定と実行可能スレッド/優先度等に依存し、必ずとは限りません。変更実験はQEMUで別ブランチにて行い、実機へ勝手に書き込まないこと。

**出典:** [include/zephyr/kernel.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h#L905-L914), [include/zephyr/kernel_structs.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel_structs.h#L49-L86), [kernel/init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c#L66-L113), [kernel/thread.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/thread.c#L573-L633), [lib/os/thread_entry.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/thread_entry.c), [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c#L327-L353), [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c#L724-L746), [kernel/idle.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/idle.c)。実習状態表は既定優先度を仮定した予測。
