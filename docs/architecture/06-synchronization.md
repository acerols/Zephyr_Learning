# 第6章 セマフォ、mutex、spinlock

## ゴール

同期が必要な理由を、mainとworkerのイベント通信を例に理解します。待機するAPIとISRで実行可能なAPIを区別し、デバイスドライバ設計での手戻りを減らします。

## 1. セマフォ

セマフォは利用可能な資源数やイベント数をカウンタで表すカーネルオブジェクトです。今回の定義は `K_SEM_DEFINE(work_ready, 0, 1)`。

- work_ready: struct k_sem型のオブジェクト名とそのアドレス
- 0: 初期count。イベントはまだ発生していない
- 1: limit。蓄えられる通知は最大1個（binary semaphore）

`struct k_sem` の主なメンバはcount、limit、wait_q。wait_qはこのオブジェクトを待っているスレッドを管理します。`take` はトークンを1個取得、`give` はトークンを渡す操作です。

| take の条件 | 結果 |
|---|---|
| count>0 | count--、即座に0を返す |
| count=0 + K_NO_WAIT | ブロックせず -EBUSY |
| count=0 + 有限timeout | wait queueへ移動し、giveで0、時間切れで -EAGAIN |
| count=0 + K_FOREVER | 無期限に待つ。giveで0、resetでも待機解除され -EAGAIN |

`K_NO_WAIT` は待たない、`K_FOREVER` は無期限を意味するtimeout定数です。ISRからtakeする場合はK_NO_WAITのみ。giveはISRから呼べます。サンプルはresetしないためworkerが戻り値を捨てていますが、本番コードなら戻り値を確認するのが安全です。

## 2. countとwait_qを追う

| イベント | count | worker |
|---|---:|---|
| 初期 | 0 | ready |
| take開始 | 0 | pending |
| mainのgive | 0 | pending → ready |
| workerが再開 | 0 | running、takeの戻り値0 |
| 待機者がいない時のgive | 1 | 実行状況による |
| 続けてgive（limit=1） | 1 | 追加分は蓄積されない |

give時に待機者がいれば、単純にcountを1増やすのではなく、待機者に直接成功を渡してreadyにします。これはv4.3.0の `z_impl_k_sem_give` の分岐です。ISRで10回センサーイベントが起きても、limit=1で全10個のデータが保持されるわけではありません。すべてのデータが必要ならリングバッファやメッセージキューと適切な同期を組み合わせます。

```text
z_impl_k_sem_take
  lock → count判定
    success: count--, unlock
    cannot wait: unlock, -EBUSY
    wait: z_pend_curr(&lock, key, &sem->wait_q, timeout)
        → スケジューラのロックに引継ぎ → 待機登録 → z_swap
z_impl_k_sem_give
  lock → z_unpend_first_thread
    waiterあり: arch_thread_return_value_set(thread, 0), z_ready_thread
    waiterなし: countを上限まで増やす
  必要なら z_reschedule
```

`key` は以前の割込みマスク状態などを復元するための値。取得→判断→待機登録までを他の実行コンテキストが途中で壊さないようにしています。例えばcount==0を見た直後にISRがgiveし、その後アプリが無条件に待機登録する設計だと通知を見失うrace condition（競合）が起きます。

## 3. 他の同期手段の選び方

| 手段 | 用途 | 待機・注意点 |
|---|---|---|
| k_sem | ISR→threadのイベント通知、同時利用数制限 | ISRから待機不可。所有者はなし |
| k_mutex | thread間の排他 | 所有スレッドと再帰lock_count、priority inheritance。ISR用ではない |
| k_spinlock | 短い共有状態の保護（カーネル/ISR） | ロック中にsleepは禁止。通常の割込みをマスクし、SMP時は他CPUとの排他も行う |
| atomic | 単一値の不可分な読み書き等 | 複数値の整合性を自動保証しない |
| k_msgq | 固定サイズのメッセージの受け渡し | キュー満杯・空のポリシーを決める |

Priority inheritance（優先度継承）は、低優先度のmutex所有者を、待っている高優先度スレッドに合わせ一時的に引き上げることでpriority inversion（優先度逆転）を緩和します。例: lowがmutex取得→highが待機→mediumがlowを邪魔する問題。mutex所有者の優先度を調整するコードは `kernel/mutex.c`。複数mutexを持つ場合の制約も同ファイルにあるため、万能なデッドロック対策と考えないでください。

## 4. GDB実習

main停止後:

```gdb
break z_impl_k_sem_take
break z_impl_k_sem_give
continue
p &work_ready
p work_ready.count
p work_ready.limit
p _kernel.cpus[0].current
p worker_id->base.pended_on
continue
p work_ready.count
p worker_id->base.pended_on
```

give実装の入口ではまだworkerが待機中。処理後を確認するには `z_ready_thread` やアプリの `main.c` のセマフォgive後の行を選び、再度観察。最適化で行単位の停止位置がずれる場合は逆アセンブルを確認します。対象スレッドのpended_onが消え、readyになっても現在スレッドがmainである場合があります。

## 5. ドライバ仕様レビュー練習

UART受信完了をISRからスレッドへ通知する場合を想定。仕様を決める前のチェック:

1. 受信単位は1byte、1frame、それともDMA完了か。欠損許容はあるか。
2. ISRで実施するレジスタ読出し/フラグクリアと、threadで実施する解析を分ける。
3. データの所有者、バッファ満杯時の挙動、timeout/reset/close時の解除を決める。
4. 通常、連続割込み、遅延消費、timeout直前give、resetをテストする。

Q: binary semaphore単体で全受信byteを保存できる？  
A: できません。通知数の容量とデータ本体は別。データ用キュー/バッファを持ち、容量と欠損方針を決めます。

**出典:** [include/zephyr/kernel.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h#L3475-L3579), [kernel/sem.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sem.c#L95-L163), [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c#L609-L629), [kernel/mutex.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/mutex.c), [include/zephyr/spinlock.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/spinlock.h)。実機/エミュレータでの状態観察は未測定。
