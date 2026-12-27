# 第10章 同期・排他・スレッド間通信（IPC）と並行性設計

## 本章で学ぶこと

「シングルコア（`CONFIG_SMP=n`）のマイコンだから、本格的な並行性（Concurrency）のバグは起きない」という思い込みは、組み込み開発で最も危険な誤解の一つです。CPU が 1 コアであっても、**割込み（ISR）の非同期介入**と**高優先度スレッドによるプリエンプション**が存在する限り、共有データへのアクセスは任意の命令境界で分断され得ます。

本章では、共通サンプル [app/src/main.c](../../app/src/main.c) の `K_SEM_DEFINE(work_ready, 0, 1)`、`k_sem_take(&work_ready, K_FOREVER)`、`k_sem_give(&work_ready)` を具体的な足掛かりとして、Zephyr v4.3.0 における同期・排他・IPC（スレッド間通信）の全体設計を次の層ごとに解き明かします。

1. **基盤機構（共通カーネル）**: Wait Queue (`_wait_q_t`)、`k_spinlock`、および Lost Wakeup を防ぐロックハンドオフ (`z_pend_curr`)
2. **同期・排他プリミティブ**: `k_sem`、`k_mutex`（所有権・再帰・優先度継承）、`k_condvar`、`atomic_t`
3. **アーキテクチャ境界**: Cortex-M33 (`LDREX`/`STREX`, `BASEPRI`/`PRIMASK`) と RV64 (`LR`/`SC`, `AMO`, `mstatus.MIE`) のハードウェア原子命令比較
4. **IPC と非同期実行基盤**: `k_msgq`, `k_fifo`/`k_lifo`, `k_pipe`, `k_event`, `k_poll`, そしてボトムハーフ委譲の定石 `k_work` / `k_work_q`

これらを「どの API が ISR から呼べるか」「どこでロックを渡し、いつ再スケジュールが起きるか」という実務視点で整理します。

---

## 10.1 並行性と共有状態保護の基盤：Wait Queue・`k_spinlock`・ロックハンドオフ

Zephyr のほぼすべてのブロッキング同期オブジェクト（セマフォ、ミューテックス、メッセージキュー、イベント等）は、共通の2つの低レベル部品の上に構築されています。**待機キュー (`_wait_q_t`)** と **スピンロック (`struct k_spinlock`)** です。

### Wait Queue (`_wait_q_t`) と `z_pend_curr()` / `z_unpend_first_thread()`

`_wait_q_t`（`include/zephyr/kernel_structs.h`）は、あるカーネルオブジェクトの条件成立を待っているスレッド群を**優先度順**に保持するキューです。コンパイル時の Kconfig により実装が選択されます。

- `CONFIG_WAITQ_SIMPLE=y`（既定、旧 `CONFIG_WAITQ_DUMB`・小フットプリント）: 単純な双方向リンクリスト。挿入 O(N)、先頭取り出し O(1)。
- `CONFIG_WAITQ_SCALABLE=y`: 赤黒木（Red-Black Tree）。多数スレッドが同一オブジェクトで待機する場合に挿入 O(log N) を保証。

共通カーネル（`kernel/sched.c`）は待機キュー操作の統一プリミティブとして以下を提供します。

- `z_pend_curr(struct k_spinlock *lock, k_spinlock_key_t key, _wait_q_t *wait_q, k_timeout_t timeout)`: 現在のスレッドを ready queue から外し、`_THREAD_PENDING`（bit1 = `0x02`）を立てて `wait_q` へ登録（有限タイムアウトなら `timeout_list` へも登録）し、`z_swap()` で他スレッドへ切り替えます。
- `z_unpend_first_thread(_wait_q_t *wait_q)`: `wait_q` の先頭（最も優先度の高い待機スレッド、同一優先度なら FIFO 順）を取り出し、待機状態を解除してその `struct k_thread *` を返します。待機者がいなければ `NULL` を返します。

### `k_spinlock` (`include/zephyr/spinlock.h`) の二面性（UP vs SMP）

`struct k_spinlock` はカーネル内部およびドライバ/ISR 間で**極めて短いクリティカルセクション**を保護するための排他プリミティブです。`k_spin_lock(&lock)` は戻り値として `k_spinlock_key_t key`（ロック取得前の割込みマスク状態）を返し、`k_spin_unlock(&lock, key)` で元の割込み状態へ復元します。

ここで重要なのは、コンパイル時の `CONFIG_SMP` による役割の違いです。

- **UP (`CONFIG_SMP=n`, 本書の `app/prj.conf` 設定)**: 他 CPU コアが存在しないため、実体は主に**ローカル CPU の割込み禁止 (`arch_irq_lock()`)** です（デバッグ有効時はロックのネスト・所有チェック用メタデータも保持）。割込みが禁止されるため、ISR もプリエンプションも介入できません。
- **SMP (`CONFIG_SMP=y`)**: ローカル CPU の割込み禁止に加え、他 CPU コアからの同時侵入を防ぐため、ハードウェア原子命令（`atomic_cas` 等）による実際のビジーウェイト（スピン）を行います。

### Lost Wakeup（通知見失い）競合とロックハンドオフ設計

なぜオブジェクトの状態判定と `wait_q` への登録を「1つの切れ目ない保護区間」で行う必要があるのでしょうか。もし判定の直後にロックを一旦解放してからスリープに入る素朴な実装を書くと、次のような **Lost Wakeup（通知見失い）** が発生します。

```text
[失敗例: 判定と待機登録の間にロックの切れ目がある場合]

  worker スレッド                         ISR (または main スレッド)
  ----------------------------------      ----------------------------------
  1. lock(); count == 0 を確認; unlock()
     (ここで割込みが許可された隙間が発生!)
                                     ---> 2. k_sem_give():
                                             wait_q はまだ空なので count = 1 にする
                                             (誰も起こされない!)
  3. そのまま wait_q へ登録し z_swap()
     ==> count=1 なのに worker は永久に眠り続ける (Lost Wakeup / デッドロック!)

[Zephyr の正解: ロックハンドオフ (Lock Handoff)]

  worker スレッド                         ISR (割込みマスク中は遅延)
  ----------------------------------      ----------------------------------
  1. key = k_spin_lock(&lock)  <-- 割込み禁止開始
  2. count == 0 を確認
  3. z_pend_curr(&lock, key, &sem->wait_q, timeout)
       - lock を解放せずにスケジューラロックへ引き継ぎ (ハンドオフ)
       - wait_q 登録 & _THREAD_PENDING 設定
       - z_swap() で別スレッドへ遷移した後に割込みマスク復元
                                     ---> 4. ここで ISR 実行: wait_q に worker が確実に存在!
```

`z_pend_curr(&lock, key, ...)` がわざわざオブジェクト側の `lock` と `key` を引数に受け取る理由は、まさにこの**ロックハンドオフ**にあります。条件判定から `wait_q` 登録・`z_swap()` に至るまで割込みマスク（および SMP 排他）に一瞬の隙間も作らないことで、Lost Wakeup を構造的に不可能にしています。

---

## 10.2 セマフォ (`struct k_sem`, `kernel/sem.c`) の完全解剖

セマフォは「利用可能なトークン（資源やイベント通知）の個数」をカウンタで管理する同期オブジェクトです。**所有者（owner）を持たない**ため、あるスレッドや ISR が `k_sem_give()` を呼び、別のスレッドが `k_sem_take()` で受け取る「イベント通知（シグナリング）」に最適です。

### コンパイル時定義と構造体メンバ

[app/src/main.c](../../app/src/main.c) の `K_SEM_DEFINE(work_ready, 0, 1);` は、コンパイル時に `STRUCT_SECTION_ITERABLE` マクロを通じて静的変数 `struct k_sem work_ready` を専用リンカセクションへ配置します。引数は順に「オブジェクト名」「初期 `count`（`0` = 未発生）」「最大値 `limit`（`1` = バイナリセマフォ）」です。

`struct k_sem`（`include/zephyr/kernel.h`）の主要メンバは以下の通りです。

- `_wait_q_t wait_q`: セマフォを待機中のスレッドキュー
- `unsigned int count`: 現在保持されているトークン数（`0 <= count <= limit`）
- `unsigned int limit`: トークン数の上限（`limit == 1` ならバイナリセマフォ、`limit > 1` ならカウンティングセマフォ）
- `sys_dlist_t poll_events`: `CONFIG_POLL=y` 時に `k_poll()` 待機イベントを連結するリスト

### `z_impl_k_sem_take()` と `z_impl_k_sem_give()` の全分岐

`kernel/sem.c` の実行時フローを Mermaid 図で整理します。

```mermaid
flowchart TD
    TStart["z_impl_k_sem_take(sem, timeout)"] --> TLock["key = k_spin_lock(&lock)"]
    TLock --> TCnt{"sem->count > 0 ?"}
    TCnt -- "Yes" --> TDec["sem->count-- & k_spin_unlock"]
    TDec --> TRet0["return 0 (即時取得成功)"]
    TCnt -- "No (count == 0)" --> TNoWait{"K_TIMEOUT_EQ(timeout, K_NO_WAIT) ?"}
    TNoWait -- "Yes" --> TBusy["k_spin_unlock -> return -EBUSY"]
    TNoWait -- "No (有限 or K_FOREVER)" --> TPend["z_pend_curr(&lock, key, &sem->wait_q, timeout)"]
    TPend --> TOutcome{"起床要因は?"}
    TOutcome -- "k_sem_give による直接引渡し" --> TRet0b["return 0"]
    TOutcome -- "タイムアウト or k_sem_reset" --> TRetAgain["return -EAGAIN"]

    GStart["z_impl_k_sem_give(sem)"] --> GLock["key = k_spin_lock(&lock)"]
    GLock --> GUnpend["thread = z_unpend_first_thread(&sem->wait_q)"]
    GUnpend --> GWaiter{"thread != NULL ?"}
    GWaiter -- "Yes (waiter 有り)" --> GDirect["count は増やさず 0 のまま維持"]
    GDirect --> GSetRet["arch_thread_return_value_set(thread, 0)"]
    GSetRet --> GReady["z_ready_thread(thread) -> z_reschedule(&lock, key)"]
    GWaiter -- "No (waiter 無し)" --> GSat["sem->count += (count != limit) ? 1 : 0 (飽和)"]
    GSat --> GUnlock["k_spin_unlock(&lock, key)"]
```

ここで特に注目すべき設計が、`z_impl_k_sem_give()` の **waiter 有り分岐（ダイレクトハンドオフ）** です。待機スレッドがいる場合、Zephyr は `sem->count` を一度 `1` に増やして起床後に減らすのではなく、**`sem->count` を `0` のまま据え置き、`arch_thread_return_value_set(thread, 0)` で対象スレッドの復帰戻り値レジスタ（RV64 の `a0`、Cortex-M33 の `r0` 相当）へ直接 `0` を書き込み、`z_ready_thread(thread)` で実行可能状態にします**。もし一旦 `count = 1` にすると、起床した `worker` が走り出す前に別の高優先度スレッドが横取りして `count` を奪う（barging）問題が生じ得ますが、直接引き渡しならトークンの帰属が確定します。

### `app/src/main.c` の Before / After 状態遷移表

| フェーズ | `work_ready.count` | `work_ready.wait_q` | `worker` の状態 (`pended_on` / `thread_state`) | 補足 |
|---|---:|---|---|---|
| 起動直後（初期値） | `0` | 空 | `NULL` / `QUEUED` (`0x80`) | `K_SEM_DEFINE(work_ready, 0, 1)` |
| `worker` が `k_sem_take(..., K_FOREVER)` 実行 | `0` | `[worker]` | `&work_ready.wait_q` / `PENDING` (`0x02`) | `z_pend_curr()` により `main` へ切替 |
| `main` が `k_sem_give(&work_ready)` 実行直後 | **`0` のまま** | 空 | `NULL` / `QUEUED` (`0x80`) | 直接引き渡し。戻り値 `0` を設定済み |
| 再スケジュール後 `worker` 再開 | `0` | 空 | `NULL` / Running | `k_sem_take()` が `0` を返却し `printk` 実行 |
| （仮）待機者不在で `give` 1回目 | `1` | 空 | — | `count < limit` のため `0 -> 1` |
| （仮）待機者不在で `give` 2回目 | **`1` のまま** | 空 | — | `limit == 1` で飽和（2回目の通知回数は失われる） |

なお、`app/src/main.c` では `k_sem_reset()` を呼ばないため `worker` は戻り値を捨てていますが、タイムアウトやリセットを伴う本番コードでは、必ず `int ret = k_sem_take(...); if (ret != 0) { ... }` のように戻り値を検証します。

---

## 10.3 ミューテックス (`struct k_mutex`, `kernel/mutex.c`) と優先度継承

複数のスレッドが共有リソース（I2C バス、共有バッファ、デバイス構造体など）を排他的に使う場合、セマフォではなく **ミューテックス (`struct k_mutex`)** を使用します。

### 所有権・再帰ロックと構造体設計

`struct k_mutex`（`include/zephyr/kernel.h`）は以下の4つの核心フィールドを持ちます。

- `_wait_q_t wait_q`: ロック解放を待つスレッドの優先度順キュー
- `struct k_thread *owner`: 現在ミューテックスを保持している所有スレッドへのポインタ（未取得時は `NULL`）
- `uint32_t lock_count`: 同一所有スレッドによる再帰ロック回数
- `int owner_orig_prio`: 優先度継承で引き上げられる前の、所有者の元の優先度

セマフォとの決定的な違いは**所有権（Ownership）**です。ミューテックスを解放（`k_mutex_unlock()`）できるのは現在の `owner` のみであり、別スレッドが解放しようとすると `-EPERM` エラーになります。また、同一スレッドがすでに保持中のミューテックスを再度 `k_mutex_lock()` してもデッドロックせず、`lock_count` がインクリメントされる（再帰ロック）ため、同じ回数だけ `k_mutex_unlock()` して `lock_count == 0` になった時点で解放されます。

### 優先度逆転（Priority Inversion）と優先度継承による緩和

リアルタイムシステムで共有資源の排他を行うと、**無制限優先度逆転（Unbounded Priority Inversion）** が発生し得ます。低優先度スレッド `L` がミューテックスを保持している間に高優先度スレッド `H` がロックを要求してブロックされ、そこへ無関係な中優先度スレッド `M` が実行可能になると、`M` が `L` をプリエンプトし続ける結果、最高優先度の `H` がいつまでも実行できない現象です。

```text
[優先度継承なし: 無制限優先度逆転 (Unbounded Priority Inversion)]
  High   (prio 1):      +--lock(X)--> [BLOCKED on X.........................] --> [Run]
  Medium (prio 5):            +=======[Run: L を横取りし続ける!]=======+
  Low    (prio 10): [lock(X)]-+ (横取りされ実行不能)                   +-[unlock(X)]
  時間 -------------> t0      t1      t2                               t3  t4

[Zephyr の優先度継承あり (kernel/mutex.c: adjust_owner_prio)]
  High   (prio 1):      +--lock(X)--> [BLOCKED]-----> [Run!]
  Medium (prio 5):            (L が prio 1 に昇格中のため横取り不可)        [Run]
  Low    (prio 10): [lock(X)]-+==[一時 prio 1 で即実行]==[unlock(X)->prio 10復帰]
  時間 -------------> t0      t1                       t2   t3              t4
```

Zephyr の `kernel/mutex.c` は、高優先度スレッド `H` が `L` の保持するミューテックスで待機へ入る際、`adjust_owner_prio()`（内部で `z_thread_prio_set()` を呼出し）によって `L` の実行優先度を `H` と同じ水準（既定の `CONFIG_PRIORITY_CEILING=0` の範囲内）まで一時的に引き上げます。これにより `M` の割り込み（横取り）が阻止され、`L` はクリティカルセクションを最短で完了して `k_mutex_unlock()` を呼び出し、`owner_orig_prio` へ戻った瞬間に `H` へ即座に実行権が渡ります。

### 優先度継承の限界・デッドロック防止・ISR 禁止の理由

- **優先度継承は万能ではない**: 1つのスレッドが複数のミューテックスをネスト保持し、非 LIFO 順で解放するケースでは厳密な優先度再計算が複雑になり（Zephyr は実装単純化のため最後の保持元基準で復元する制約が `kernel/mutex.c` に存在します）、さらに**循環待機（AB-BA デッドロック）は優先度継承では一切解決できません**。デッドロック防止の基本は「全スレッドで複数ロックの取得順序を固定する（Lock Ordering）」と「クリティカルセクションを最小化する」ことです。
- **ISR で `k_mutex` が禁止される理由**: ISR にはスレッドとしての所有権（`owner` に記録すべき実行主体）も、ブロック待機能力も、優先度継承の対象となるスレッド優先度も存在しません。したがって `k_mutex_lock()` / `k_mutex_unlock()` はスレッドコンテキスト専用です。

---

## 10.4 条件変数 (`k_condvar`) とスピンロック・アトミック (`atomic_t`) のアーキテクチャ対比

### 条件変数 (`struct k_condvar`, `kernel/condvar.c`)

「あるミューテックスで保護された共有状態が、特定の条件（例：`ring_buf_count > 0`）を満たすまで待つ」場面では、条件変数 `k_condvar` をミューテックスと対で使います。`k_condvar_wait(&cv, &mutex, timeout)` は、**ミューテックスの解放と条件変数の待機キュー登録を原子的に実行**し、他スレッドの `k_condvar_signal()` / `k_condvar_broadcast()` で起床する際にミューテックスを再取得して戻ります。

ただし Zephyr の条件変数は Mesa セマンティクス（起床から再取得までの間に別スレッドが条件を再び偽にし得る）に従うため、呼び出し側は必ず `if` ではなく **`while (!condition)` ループ**で条件を再確認します。

```c
k_mutex_lock(&buf_mutex, K_FOREVER);
while (buf_is_empty()) {
	k_condvar_wait(&buf_not_empty, &buf_mutex, K_FOREVER);
}
/* ここで buf_mutex を保持したまま安全にデータを取り出す */
k_mutex_unlock(&buf_mutex);
```

### アトミック操作 (`atomic_t`) と Cortex-M33 vs RV64 ハードウェア比較

単一のフラグやカウンタ（`atomic_t`、`include/zephyr/sys/atomic.h`）のインクリメントやビット操作だけであれば、スピンロックの代わりに CPU のハードウェア原子命令を用いたロックレス操作が可能です。ただし、`atomic_t` は「単一変数の Read-Modify-Write（RMW）の不可分性」のみを保証し、**複数変数の不変条件（例：ヘッドポインタとカウンタの整合）は保証しません**。

Zephyr のアーキテクチャ層が下位ハードウェアで原子操作と割込みロックをどう実現しているか、Cortex-M33 と RV64 を徹底比較します。

| 比較項目 | Cortex-M33 (Armv8-M Mainline) | RV64 (`qemu_riscv64`, RV64GC / `A` 拡張) |
|---|---|---|
| LL/SC 系原子命令 | `LDREX`（Load-Exclusive）/ `STREX`（Store-Exclusive） | `LR.W`/`LR.D`（Load-Reserved）/ `SC.W`/`SC.D`（Store-Conditional） |
| 単一命令原子 RMW | なし（すべて `LDREX`/`STREX` ループで合成） | **`A` 拡張 AMO 命令**（`AMOADD`, `AMOSWAP`, `AMOAND`, `AMOOR`, `AMOXOR` 等） |
| 排他状態の破棄 | 例外発生時やコンテキストスイッチ時に `CLREX` | 例外・別ストア等で予約（Reservation）を自動無効化 |
| メモリバリア命令 | `DMB`（Data Memory Barrier）, `DSB`, `ISB` | `FENCE`（例: `fence rw, rw`）, AMO 命令の `.aq` / `.rl` 修飾子 |
| 割込みロック (`arch_irq_lock`) | `BASEPRI`（既定・優先度閾値マスク）または `PRIMASK` | `csrrci reg, mstatus, 8`（`mstatus.MIE` bit3 を原子的に読出し＋クリア） |
| 割込み解除 (`arch_irq_unlock`) | `msr BASEPRI, key` / `msr PRIMASK, key` | `csrs mstatus, 8`（`key` の bit3 が 1 だった場合のみ復元） |

なお、`include/zephyr/sys/atomic_types.h` で `typedef long atomic_t;` と定義されているため、`atomic_t` のビット幅は 32bit 環境の Cortex-M33 では **32bit**、LP64D ABI の RV64 では **64bit** となります。概念的なアセンブリ対比（`atomic_inc` のイメージ）を見ると、設計哲学の違いが一目瞭然です。

```text
[Cortex-M33 (32bit): LDREX / STREX ループ]     [RV64 (64bit, A拡張): 単一 AMO 命令]
  1: ldrex  r1, [r0]   ; 排他モニタ付き読出し      li     a2, 1
     adds   r1, #1     ; 加算                      amoadd.d.aqrl a1, a2, (a0)
     strex  r2, r1, [r0] ; 成功なら r2=0           ; 64bit 読出し・加算・書戻しを
     cmp    r2, #0     ; 割込み等で失敗なら再試行   ; 1命令で不可分に完了!
     bne    1b                                     ; (CAS 等は lr.d / sc.d ループを使用)
     dmb               ; メモリ順序保証
```

Cortex-M33 の `LDREX`/`STREX` は割込みや他バスマスタの書き込みが挟まると排他モニタがクリアされて `STREX` が失敗（非ゼロ返却）し、ループを再試行します。一方 RV64 の `A` 拡張では、単純な加算・論理演算・交換は単一の AMO 命令でフォワードプログレス良く完結し、複雑な CAS（Compare-And-Swap）のみ `LR`/`SC` ループを使います。

---

## 10.5 スレッド間通信（IPC）と非同期実行基盤の設計選択ガイド

実際のファームウェアでは、「通知だけ」では足りずデータの受け渡しが必要になります。Zephyr が提供する主要 IPC とワークキューの設計上の使い分けを整理します。

### 主要 IPC プリミティブ比較表

| プリミティブ | データ表現・内部構造 | コピー有無 | 主な用途と注意点 |
|---|---|---|---|
| `k_msgq` | 固定サイズアイテムのリングバッファ | **値コピー** | センサ構造体・コマンドの定型送信に最適。所有権移転が明快で断片化なし。サイズ大はコピー負荷に注意 |
| `k_fifo` / `k_lifo` | 単方向リンクリスト（FIFO / LIFO） | **ゼロコピー**（ポインタ連結） | 大容量パケットや動的バッファ渡し。**データ構造体の先頭ワード（`void *`）がカーネル内部ポインタ用に予約される**ため、専用メンバを先頭に置くこと。`k_mem_slab` と併用するのが定石 |
| `k_pipe` | バイト列ストリーム（バッファ付き） | 値コピー | UART / TCP 等の可変長バイトストリーム転送 |
| `k_event` | 32bit ビットマスク | なし（ビット集合） | 複数条件の OR（いずれか成立）/ AND（すべて成立）待機、複数スレッドへの一斉通知 |
| `k_poll` | 複数イベント配列 (`struct k_poll_event`) | なし（監視のみ） | 単一スレッドで複数オブジェクト（`k_sem`, `k_fifo`, `k_msgq`, `k_poll_signal`）を多重待機するイベントループ構築 |

### `k_work` / `k_work_q`：ISR ボトムハーフ委譲の RTOS 定石

デバイスドライバ設計における黄金律は、**「ISR（トップハーフ）は最小限のハードウェア処置だけを行い、重い処理やブロッキング処理はスレッド（ボトムハーフ）へ委譲する」**ことです。Zephyr ではシステムワークキュー（`k_sys_work_q`）と `struct k_work` を用いてこのパターンを簡潔に実装できます。

```mermaid
sequenceDiagram
    participant HW as UART / GPIO HW
    participant ISR as Driver ISR (IRQ context)
    participant WorkQ as k_sys_work_q (Thread context)
    participant App as Shared Resource / I2C / Mutex

    HW-->>ISR: ハードウェア割込み発生
    Note over ISR: 数 us 以内で完結させる
    ISR->>HW: ステータスレジスタ読出し & 割込みフラグクリア
    ISR->>WorkQ: k_work_submit(&my_work) (非ブロッキング)
    ISR-->>HW: ISR 終了 (割込み応答性を維持)
    Note over WorkQ: スケジューラがワークキュースレッドを実行
    WorkQ->>App: ワークハンドラ実行 (k_mutex_lock / I2C / プロトコル解析可)
```

典型的なボトムハーフ委譲の最小コード構造は次の通りです（コンパイル時に `K_WORK_DEFINE` で静的確保し、実行時の ISR から `k_work_submit()` で投入します）。

```c
static struct k_mutex bus_mutex;

/* Thread context: executed by k_sys_work_q */
static void sensor_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&bus_mutex, K_FOREVER);
	/* Perform blocking I2C/SPI transfer or protocol parsing safely here */
	k_mutex_unlock(&bus_mutex);
}

K_WORK_DEFINE(sensor_work, sensor_work_handler);

/* ISR context: keep execution minimal and non-blocking */
static void sensor_irq_isr(const void *arg)
{
	ARG_UNUSED(arg);
	/* 1. Clear hardware IRQ flag immediately */
	/* 2. Defer heavy work to thread context */
	(void)k_work_submit(&sensor_work);
}
```

> **設計の注意点：`k_sys_work_q` の独占を避ける**
> `k_sys_work_q` はカーネルや複数ドライバが共有する単一スレッドの FIFO キューです。あるワークハンドラが長い `k_sleep()` や低速バス待機で詰まると、他のすべてのシステムワークが遅延します。長時間ブロックする処理や高優先度・独立リアルタイム性が必要な処理には、`K_THREAD_STACK_DEFINE` と `k_work_queue_start()` で**専用ワークキュー**を分離するのが安全です。

---

## 10.6 ISR コンテキスト許可 API マトリクス

デバイスドライバやタイマコールバック（`k_timer` の `expiry_fn` も ISR コンテキスト）を書く際、最も頻繁に確認すべき制約を一覧にまとめます。

| API | ISR からの呼出し | timeout 引数の制約 | 理由・補足 |
|---|---|---|---|
| `k_sem_give()` | **可** | なし | 非ブロッキング。待機者があれば ready queue へ移し ISR 出口で再スケジュール |
| `k_sem_take()` | **条件付き可** | **`K_NO_WAIT` のみ** | 待機（`z_pend_curr`）は不可。`count==0` なら即 `-EBUSY` |
| `k_mutex_lock()` / `unlock()` | **不可** | すべて不可 | スレッド所有権・ブロック・優先度継承が ISR に存在しない |
| `k_condvar_wait()` | **不可** | すべて不可 | ミューテックスと対でブロック待機するため不可 |
| `k_condvar_signal()` / `broadcast()` | **可** | なし | 待機スレッドを起こすのみ（ただし通常はミューテックス保護下で呼ぶ設計が多い） |
| `k_spin_lock()` / `unlock()` | **可** | なし | ISR ⇔ スレッド間の短時間排他の基本手段 |
| `k_msgq_put()` / `get()` | **条件付き可** | **`K_NO_WAIT` のみ** | 満杯/空のとき即エラー返却で非ブロッキング動作 |
| `k_fifo_put()` / `get()` | **条件付き可** | `put`: 制約なし / `get`: **`K_NO_WAIT` のみ** | `k_fifo_put` は連結のみでブロックしない |
| `k_event_post()` / `set()` | **可** | なし | ビット設定と待機者起床のみ |
| `k_event_wait()` | **条件付き可** | **`K_NO_WAIT` のみ** | 待機不可 |
| `k_work_submit()` | **可** | なし | ワークキューへ登録して即座に返る（ボトムハーフ委譲の定石） |
| `atomic_*()` | **可** | なし | ハードウェア原子命令による単一ワード非ブロッキング操作 |

---

## 10.7 よくある並行性バグとアンチパターン

1. **バイナリセマフォ（`limit = 1`）で全イベント回数やデータを数えようとする**
   - ISR が高速に 10 回発火しても、`limit = 1` のセマフォでは `count` が `1` で飽和し、消費者スレッドが起きる頃には「1 回以上起きた」ことしか分かりません。さらにセマフォ自体はデータ本体を運びません。すべてのデータを取りこぼさず渡すには、`k_msgq` や `ring_buf`（＋同期）を使い、満杯時のドロップ方針を仕様として決める必要があります。
2. **スピンロック保持中にブロッキング API を呼ぶ**
   - `k_spin_lock()` の内側で `k_sleep()`、`k_mutex_lock()`、`k_sem_take(..., K_FOREVER)`、あるいは内部でロックを待つドライバ API（`printk` の同期出力含む場合あり）を呼ぶと、割込み禁止のままスケジューラへ突入し、アサーション失敗（`CONFIG_ASSERT=y`）またはシステムハングを引き起こします。スピンロック内は純粋なメモリ読み書き・レジスタ操作の数十命令以内に限定します。
3. **ISR コンテキストから `k_mutex_lock()` を呼ぶ**
   - 共有ドライバ関数をスレッドと ISR の両方から再利用しようとして、うっかり内部の `k_mutex_lock()` を踏む典型ミスです。ISR からも触れる状態は `k_spinlock` や `atomic_t` で保護するか、ISR から呼ぶ関数とスレッド専用関数を明確に分離します。
4. **ロック順序逆転による AB-BA デッドロック**
   - スレッド 1 が `mutex_A` → `mutex_B` の順に取得し、スレッド 2 が `mutex_B` → `mutex_A` の順に取得すると、双方が相手の保持するロックを永久に待ち合います。優先度継承はデッドロックを解消しません。システム全体でロックの階層順序（例: 常に `A -> B`）を規約化し、どうしても順序を守れない場合は `k_mutex_lock(..., K_NO_WAIT)` による試行・全解放リトライ設計を採ります。

---

## 10.8 GDB 観察レシピ

`scripts/lab.sh debugserver rv64`（または `cm33`）と `scripts/lab.sh gdb rv64`（または `cm33`）を起動し、`main` で停止した状態から `work_ready` セマフォの内部状態遷移を観察します（以下の停止位置・変数値は **ソース根拠に基づく予測値（今回未実測）** です。既存の検証記録 [docs/validation.md](../validation.md) では起動〜`main` 停止および `main`/`worker` の反復出力までが実測済みです）。

```gdb
# 1. セマフォの take / give 実装にブレークポイントを設定
break z_impl_k_sem_take
break z_impl_k_sem_give
continue

# --- worker が z_impl_k_sem_take に入った瞬間（予測） ---
p &work_ready
p work_ready.count
p work_ready.limit
p _kernel.cpus[0].current
p worker_id->base.pended_on

# 2. 1秒後の main による z_impl_k_sem_give 入口まで進める（予測）
continue
p _kernel.cpus[0].current
p work_ready.count
p worker_id->base.pended_on
p/x worker_id->base.thread_state
# 予測: worker は PENDING (bit1=0x02) で pended_on == &work_ready.wait_q、count == 0

# 3. 直接引き渡し（count が 0 のまま worker が ready 化）を確認する
break z_ready_thread
continue
p work_ready.count
p worker_id->base.pended_on
# 予測: give 処理で waiter を直接起こしたため count は依然 0、pended_on は NULL
```

**観察時の注意**:
- 最適化（`CONFIG_DEBUG_OPTIMIZATIONS=y` = `-Og`）でもインライン展開により行単位の停止位置が前後する場合があります。変数が `<optimized out>` になるときは `disassemble` でレジスタ内容を確認してください。
- `z_ready_thread` で `worker` の `pended_on` が `NULL` になっても、実際に CPU が `worker` へ切り替わるのは `z_reschedule()` 内のコンテキストスイッチ後です。

---

## 章末演習問題

### 問題 1
`app/src/main.c` で `worker` スレッドが `k_sem_take(&work_ready, K_FOREVER)` で待機中に、`main` スレッドが `k_sem_give(&work_ready)` を呼び出しました。この直後、`work_ready.count` の値は `0` と `1` のどちらになりますか？Zephyr v4.3.0 の `kernel/sem.c` の挙動に基づいて理由を説明してください。

### 問題 2
ある開発者が、共有カウンタを待つ独自同期機構で「`k_spin_lock(&lock)` で条件が偽であることを確認 → `k_spin_unlock(&lock, key)` → その後スレッドを待機キューへ入れて `z_swap()`」と実装しました。この実装に潜む致命的なバグの名称と発生シナリオ、そして Zephyr が `z_pend_curr()` でどう防いでいるかを説明してください。

### 問題 3
低優先度スレッド `L`（prio 10）が `mutex_M` を保持したまま処理中、高優先度スレッド `H`（prio 1）が `k_mutex_lock(&mutex_M, K_FOREVER)` を呼び出しました。直後に中優先度スレッド `M`（prio 5）が実行可能になった場合、Zephyr の優先度継承によって各スレッドはどのような順序で実行されますか？また、`k_mutex` の代わりにバイナリセマフォ `k_sem` を排他に使っていた場合はなぜ問題が起きるのですか？

### 問題 4
UART 受信割込み（115200 baud）で可変長フレームを受信し、フレーム末尾の改行コードを受信したら上位スレッドで重いプロトコル解析とフラッシュ書き込みを行うドライバを設計します。バイナリセマフォ単体では不十分な理由を述べ、ISR（トップハーフ）とスレッド（ボトムハーフ）の責務分離および適切な Zephyr プリミティブの組み合わせを提案してください。

---

### 解答・解説

- **解答 1**: **`0` のまま**です。`z_impl_k_sem_give()` は `z_unpend_first_thread(&sem->wait_q)` で待機中の `worker` を取り出すと、`sem->count` をインクリメントせず、`arch_thread_return_value_set(thread, 0)` で直接成功戻り値をセットして `z_ready_thread()` で実行可能にします。これにより他スレッドによるトークン横取りを防ぎつつ不要なカウンタ往復を省いています。
- **解答 2**: バグの名称は **Lost Wakeup（通知見失い）** です。`k_spin_unlock()` 直後から待機キュー登録までの隙間に ISR や別スレッドが通知（`give` / `signal`）を発行すると、待機キューが空のまま通知が通過し、直後に元スレッドが無条件で待機状態に入って永久に起きられなくなります。Zephyr では `z_pend_curr(&lock, key, wait_q, timeout)` がオブジェクトのロックと `key` をそのまま受け取り、割込み禁止を保ったままスケジューラロックへハンドオフして `wait_q` 登録と `z_swap()` まで原子的に完了させることで防いでいます。
- **解答 3**: `H` が待機に入る瞬間に `kernel/mutex.c` の優先度継承（`adjust_owner_prio`）が `L` の優先度を一時的に `H` 相当（prio 1）へ引き上げるため、`M`（prio 5）は `L` を横取りできません。したがって実行順は **`L`（クリティカルセクション完了・`unlock` まで）→ `H` → `M` → `L`（残り処理）** となります。バイナリセマフォ `k_sem` には「所有者（`owner`）」という概念が存在しないため、カーネルは誰の優先度を引き上げるべきか特定できず、優先度継承が働かない結果 `M` が `L` を横取りする無制限優先度逆転が発生します。
- **解答 4**: バイナリセマフォ単体は「イベントが 1 回以上起きた」という 1bit の通知しか保持できず、受信バイト列本体も連続受信回数も保存できないため、高負荷時にバイト欠損が起きます。推奨設計は次の通りです。
  1. **ISR（トップハーフ）**: UART 受信レジスタから 1 バイト読み出して割込みフラグをクリアし、静的に確保したリングバッファ（`ring_buf`）または `k_msgq`（`K_NO_WAIT`）へ即座に格納します。改行コード検出時（または一定サイズ到達時）に `k_sem_give()` または `k_work_submit()` で通知します。
  2. **スレッド（ボトムハーフ）**: 専用スレッドまたは専用ワークキュー（フラッシュ書込みで長時間ブロックするため `k_sys_work_q` は避ける）がバッファからフレームを取り出して解析・フラッシュ書込みを行います。併せてバッファ満杯時のドロップ統計カウンタ（`atomic_t`）とエラー復旧仕様を明文化します。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- **参照ソース（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）**:
  - [include/zephyr/kernel.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h) — `struct k_sem`, `K_SEM_DEFINE`, `struct k_mutex`, `struct k_condvar`, `struct k_msgq`, `struct k_fifo`, `struct k_event`, `struct k_poll_event`, `struct k_work`
  - [include/zephyr/spinlock.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/spinlock.h) — `struct k_spinlock`, `k_spin_lock`, `k_spin_unlock`
  - [include/zephyr/sys/atomic.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/sys/atomic.h) — `atomic_t` 公開 API
  - [kernel/sem.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sem.c) — `z_impl_k_sem_take`, `z_impl_k_sem_give`, `z_impl_k_sem_reset`
  - [kernel/mutex.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/mutex.c) — `z_impl_k_mutex_lock`, `z_impl_k_mutex_unlock`, `adjust_owner_prio`
  - [kernel/condvar.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/condvar.c) — `z_impl_k_condvar_wait`, `z_impl_k_condvar_signal`
  - [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c) — `z_pend_curr`, `z_unpend_first_thread`, `z_ready_thread`, `z_reschedule`
  - [kernel/work.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/work.c) — `k_work_submit`, `k_work_queue_start`
- **検証ステータス**:
  - 各同期プリミティブ・Wait Queue・ロックハンドオフ・優先度継承・アーキテクチャ原子命令の説明: **ソース確認済み（Zephyr v4.3.0）**
  - QEMU (`qemu_riscv64`, `mps2/an521/cpu0`) での `app/src/main.c`（`main: give semaphore` / `worker: received semaphore` 反復出力）: **実測済み**（[docs/validation.md](../validation.md)）
  - 10.8 節の `z_impl_k_sem_take` / `z_impl_k_sem_give` / `z_ready_thread` における GDB 停止・構造体フィールド観察: **ソース根拠に基づく予測値（今回未実測）**

---

[前章: 第9章 時間管理・システムタイマとタイムアウトキュー](ch09-time-timers-timeouts.md) | [目次](README.md) | [次章: 第11章 メモリ管理・スタック保護・特権分離とセキュリティ](ch11-memory-privilege-security.md)
