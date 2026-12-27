# 第9章 時間管理・システムタイマとタイムアウトキュー

## 本章で学ぶこと

組み込み RTOS における「時間」は、単なる待ち合わせ機能ではありません。周期制御のジッタ、通信プロトコルのタイムアウト、省電力スリープの滞在時間、さらにはウォッチドッグやリアルタイム締切の成否まで、時間管理サブシステムの設計がシステム全体の品質を左右します。

本章では、共通サンプル [app/src/main.c](../../app/src/main.c) の `k_sleep(K_MSEC(1000))` を起点に、以下の4つの層がどのように協調して「1秒待つ」という振る舞いを実現しているかを徹底解剖します。

1. **公開 API 層** (`include/zephyr/kernel.h`, `include/zephyr/sys_clock.h`): 時間表現 `k_timeout_t` と `k_sleep` / `k_timer` 等の契約
2. **共通カーネル層** (`kernel/timeout.c`, `kernel/include/timeout_q.h`, `kernel/sched.c`): 差分リンクリストによるタイムアウトキューと Tickless 制御
3. **システムタイマドライバ層** (`drivers/timer/riscv_machine_timer.c`, `drivers/timer/cortex_m_systick.c`): ハードウェアカウンタとカーネルを結ぶ抽象境界
4. **ハードウェア層**: RISC-V 64 の 64bit CLINT (`mtime` / `mtimecmp`) と Cortex-M33 の 24bit SysTick（および実機 FPB-RA4E2 でのタイマ周辺）

BSP 開発者やドライバ設計者にとって、ハードウェアカウンタのビット幅やロールオーバー特性、Tickless 契約、さらにはデバッガ接続時のレジスタ読出し副作用を正確に把握することは、実機特有の「まれに起きるタイムアウト異常」を根絶するための必須知識です。

---

## 9.1 時間の階層モデル：HW cycle / OS tick / uptime / `k_timeout_t`

Zephyr では時間を単一の数値として扱わず、責務の異なる4つの階層に分離しています。

```text
+-----------------------------------------------------------------------+
| アプリケーション / 公開 API 層                                        |
|  - k_timeout_t : 相対/絶対タイムアウト指定 (K_MSEC, K_TIMEOUT_ABS_*)  |
|  - uptime      : 起動からの経過時間 ms (k_uptime_get / k_uptime_get_32)|
+----------------------------------^------------------------------------+
                                   | コンパイル時定数による単位換算
                                   | CONFIG_SYS_CLOCK_TICKS_PER_SEC
+----------------------------------v------------------------------------+
| 共通カーネル層 (kernel/timeout.c, kernel/sched.c)                     |
|  - OS tick (k_ticks_t) : カーネル内部の論理時刻・タイムアウトキュー単位|
|    curr_tick / dticks / k_uptime_ticks()                              |
+----------------------------------^------------------------------------+
                                   | システムタイマドライバ契約
                                   | CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC
+----------------------------------v------------------------------------+
| システムタイマドライバ & ハードウェア層 (drivers/timer/*)             |
|  - HW cycle : タイマカウンタの計数単位 (k_cycle_get_32 / 64)          |
|    RV64: CLINT mtime (64bit) / Cortex-M33: SysTick VAL (24bit)        |
+-----------------------------------------------------------------------+
```

### 各時間単位の定義と Kconfig の関係

| 層 | 用語 / 型 | 意味と主な API | 決定タイミング |
|---|---|---|---|
| ハードウェア | HW cycle (`uint32_t` / `uint64_t`) | システムタイマの計数単位。CPU の命令実行クロックと一致するとは限らない。`k_cycle_get_32()` / `k_cycle_get_64()` | コンパイル時（DTS / `CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC`） |
| 共通カーネル | OS tick (`k_ticks_t`) | カーネルがタイムアウトや稼働時間を管理する論理時間単位。`k_uptime_ticks()` | コンパイル時（`CONFIG_SYS_CLOCK_TICKS_PER_SEC`） |
| 公開 API | uptime (`int64_t` / `uint32_t`) | 起動からの経過ミリ秒。`k_uptime_get()`（64bit 推奨）、`k_uptime_get_32()`（約49.7日でラップ） | 実行時（`curr_tick` から換算） |
| 公開 API | `k_timeout_t` | 「どれくらい待つか／いつまで待つか」を表す構造体 `{ k_ticks_t ticks; }` | コンパイル時（定数マクロ）または実行時 |

1 tick あたりのハードウェアサイクル数 `CYC_PER_TICK` は、コンパイル時に概ね `CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC` で定まります。例えばタイマクロックが `10 MHz`、`CONFIG_SYS_CLOCK_TICKS_PER_SEC=1000` であれば、`1 tick = 10,000 cycles = 1 ms` です。ただし、この値はターゲットボードの DTS と Kconfig に依存するため、必ずビルド後の `.config` で実効値を確認します。

### `k_timeout_t` の4種類の表現

Zephyr のブロッキング API（`k_sleep`, `k_sem_take`, `k_msgq_get` 等）は、生の整数ではなく型安全な `k_timeout_t` 構造体を受け取ります。既定で有効な `CONFIG_TIMEOUT_64BIT=y` 環境では、`k_ticks_t` は 64bit 符号付き整数（`int64_t`）となり、値域を次のように使い分けます。

1. **相対タイムアウト**: `K_MSEC(ms)`, `K_USEC(us)`, `K_SECONDS(s)`, `K_TICKS(t)`
   - 正の tick 値として表現され、「呼び出し時点から指定時間だけ待つ」意味を持ちます。ミリ秒・マイクロ秒から tick への変換では、指定時間より短く終わらないよう切り上げ（ceil）が行われます。
2. **絶対タイムアウト**: `K_TIMEOUT_ABS_TICKS(t)`, `K_TIMEOUT_ABS_MS(ms)`, `K_TIMEOUT_ABS_US(us)`
   - 起動基準のシステム時刻（uptime）に対する絶対締切を指定します。`CONFIG_TIMEOUT_64BIT=y` では負の値域にエンコードされ、カーネル内部の `Z_IS_TIMEOUT_RELATIVE(timeout)` によって相対タイムアウトと区別されます。定周期ループでドリフトを防ぐ用途に極めて有効です。
3. **待機なし (`K_NO_WAIT`)**:
   - 内部表現は `ticks == 0` です。同期オブジェクトなら即時試行（失敗時 `-EBUSY`）、`k_sleep(K_NO_WAIT)` なら自発的な CPU 譲渡（`k_yield()` 相当）として扱われます。
4. **無期限待機 (`K_FOREVER`)**:
   - 内部表現は `ticks == K_TICKS_FOREVER`（符号付き表現の `-1`）です。タイムアウトキューへノードを登録せず、イベント発生（`k_sem_give` 等）のみで起床します。

### 量子化誤差とジッタの設計理解

`k_sleep(K_MSEC(1000))` を呼んだとき、実測の待機時間は「ちょうど 1000.000 ms」にはなりません。以下の3要因が重なるためです。

1. **量子化誤差（Quantization Error）**: 呼び出し時刻が tick 境界の途中にあっても「最低でも要求時間以上は待つ」ことを保証するため、カーネルは後述する `+1` tick 補正を加えます。`1 tick = 1 ms` の設定では、これだけで最大 1 tick 分の上振れが生じます。
2. **割込み応答遅延**: タイマ満了時に高優先度割込みが実行中、またはスピンロック等で割込みがマスクされていると、タイマ ISR の開始が遅れます。
3. **スケジューリング待ち（Scheduling Jitter）**: タイムアウト満了コールバックはスレッドを ready queue へ戻すだけであり、より優先度の高いスレッドが実行中なら、そのスレッドが CPU を手放すまで再開できません。

したがって、RTOS 設計では「`k_sleep()` は下限時間（少なくとも T 以上待つ）を保証する API であり、厳密な周期・上限遅延の保証はハードウェアタイマや優先度設計を含めて担保する」という前提を持つ必要があります。

---

## 9.2 タイムアウトキューの内部アルゴリズム (`kernel/timeout.c`)

複数のスレッドや `k_timer` が同時に異なる期限で待機しても、カーネルはハードウェアタイマを1本しか必要としません。それを可能にしているのが `kernel/timeout.c` の**差分リンクリスト（Delta Queue）**です。

### `struct _timeout` と管理変数

タイムアウト1件は `include/zephyr/sys_clock.h` で定義される `struct _timeout` で表現されます。各スレッドは `struct k_thread` 内の `base.timeout` にこの構造体を内包しているため、スリープや待機ごとに動的メモリ確保（`malloc` 等）を行う必要がありません。

- `sys_dnode_t node`: 双方向リンクリスト（`timeout_list`）へ連結するためのノード
- `_timeout_func_t fn`: 満了時に呼び出すコールバック関数ポインタ（スレッド待機なら `z_thread_timeout`）
- `k_ticks_t dticks`: **直前のノード（先頭ノードなら現在基準時刻）からの差分 tick 数**

`kernel/timeout.c` はこのリストを静的グローバル変数 `timeout_list` で管理し、さらにカーネルの論理現在時刻 `curr_tick`、通知処理中の残余 tick `announce_remaining`、およびデータ保護用のスピンロック `timeout_lock` を保持します。

### 差分リンクリストの挿入と削除（完全図解）

各ノードが「絶対期限」ではなく「前のノードとの差分（`dticks`）」を保持する最大の利点は、**リストの先頭ノードの `dticks` だけを見れば、次のハードウェアタイマ割込みまでの時間が O(1) で分かる**点にあります。また、経過時間の進行も先頭ノードの `dticks` を減算するだけで済みます。

既存のリストに「10 tick 後に満了する A」と「30 tick 後に満了する B」が入っている状態へ、「15 tick 後に満了する C」を挿入し、その後ノードを削除する過程を追ってみましょう。

```text
[状態1] 初期状態: A(期限=10), B(期限=30)
  timeout_list --> [ A | dticks=10 ] <--> [ B | dticks=20 ] --> NULL
                     (累積: 10)             (累積: 10+20=30)

[状態2] C(期限=15) を z_add_timeout() で挿入する手順:
  1. 残り tick = 15 で先頭 A(10) と比較: 15 >= 10 なので通過、残り = 15 - 10 = 5
  2. 次ノード B(20) と比較: 5 < 20 なので B の直前へ挿入を決定
  3. C->dticks = 5 を設定し、後続 B->dticks を 20 - 5 = 15 に更新

  timeout_list --> [ A | dticks=10 ] <--> [ C | dticks=5 ] <--> [ B | dticks=15 ] --> NULL
                     (累積: 10)             (累積: 15)            (累積: 30)

[状態3a] 中間ノード C(dticks=5) を z_abort_timeout() で削除（キャンセル）:
  後続ノード B が存在するため、B->dticks += C->dticks (15 + 5 = 20) として総和を保存
  timeout_list --> [ A | dticks=10 ] <--> [ B | dticks=20 ] --> NULL

[状態3b] 先頭ノード A(dticks=10) を z_abort_timeout() で削除した場合:
  後続 C->dticks += A->dticks (5 + 10 = 15) と更新し、先頭が変わったため
  sys_clock_set_timeout() を呼んでハードウェアタイマ期限を 10 -> 15 に再設定する
  timeout_list --> [ C | dticks=15 ] <--> [ B | dticks=15 ] --> NULL
```

リスト挿入時の探索コストは待機ノード数 N に対して O(N) ですが、先頭確認・満了取り出しは O(1) であり、一般的な組み込み RTOS の同時待機数（数個〜数十個）ではキャッシュ効率・メモリフットプリントともに非常に優れたバランスを示します。

### `z_add_timeout()` の相対補正と絶対分岐

`z_add_timeout(struct _timeout *to, _timeout_func_t fn, k_timeout_t timeout)`（`kernel/timeout.c`）は、単に引数 `timeout.ticks` をそのまま `dticks` に入れるわけではありません。ソース確認済み（Zephyr v4.3.0）の重要ポイントは以下の3点です。

1. **`K_FOREVER` の早期除外**: `K_TIMEOUT_EQ(timeout, K_FOREVER)` なら何も登録せず即座に戻ります。
2. **相対タイムアウトの `+1` tick 補正と `elapsed()` 加算**:
   - 相対タイムアウトでは、呼び出し瞬間が現在 tick の終端（例: 0.99 ms 経過時点）かもしれないため、指定 tick に `1` を足して「要求時間未満で満了する」事象を防ぎます。
   - さらに Tickless 環境では、前回の `sys_clock_announce()` から現時点までに経過して未報告の tick 数 `elapsed()` が存在します。`timeout_list` の先頭ノードは前回通知時点を基準としているため、新しいノードの `dticks` に `elapsed()` を加算して基準時刻を揃えます。
3. **絶対タイムアウトの差分計算**:
   - `Z_IS_TIMEOUT_RELATIVE(timeout)` が偽の場合、現在時刻（`curr_tick + elapsed()`）から目標絶対 tick までの差分を計算します。目標時刻がすでに過去であれば最小値（即時満了扱い）にクランプします。

挿入の結果、新しいノードがリスト先頭になった場合は `sys_clock_set_timeout(next_timeout(), false)` を呼び出し、ハードウェアタイマの次回割込み時刻を前倒しで再設定します。

### `sys_clock_announce(int32_t ticks)`：ロック外コールバックと残余時間繰越

ハードウェアタイマの割込みハンドラ（ISR）から呼ばれるカーネル側の入口が `sys_clock_announce(int32_t ticks)` です。引数 `ticks` は前回通知以降に経過した tick 数を表します。

処理の流れは次の通りです。

1. `timeout_lock` を取得し、`announce_remaining = ticks` を設定します。
2. 先頭ノード `t = first()` が存在し、かつ `t->dticks <= announce_remaining` である間ループします。
   - `dt = t->dticks` を退避し、`curr_tick += dt`、`announce_remaining -= dt` と時刻を進めます。
   - ノード `t` を `timeout_list` から取り外し（`remove_timeout(t)`）、コールバック関数 `fn = t->fn` をローカル変数へ退避します。
   - **`timeout_lock` を一旦解放してから `fn(t)` を実行します。**
   - コールバック完了後、再び `timeout_lock` を取得してループの先頭へ戻ります。
3. 満了ノードが尽きた後、残った `announce_remaining` を先頭ノードの `dticks` から減算（残余時間の繰越）し、`curr_tick += announce_remaining`、`announce_remaining = 0` と更新します。
4. 最後に `sys_clock_set_timeout(next_timeout(), false)` を呼び、次の先頭ノードの期限（リストが空なら `K_TICKS_FOREVER`）をタイマドライバへ指示してロックを解放します。

> **設計の要点：なぜ `timeout_lock` の外で `fn(t)` を呼ぶのか？**
> 満了コールバック `fn(t)` は、スレッド起床（`z_thread_timeout` → スケジューラロック `_sched_spinlock` の取得）や、周期タイマ `k_timer` による次周期の再登録（`z_add_timeout` → 再び `timeout_lock` を取得）、あるいはユーザ定義コールバック内の `k_sem_give()` 等を実行します。もし `timeout_lock` を保持したまま `fn(t)` を呼ぶと、自己デッドロックやロック順序逆転（`timeout_lock` ↔ `_sched_spinlock`）が発生し、さらにユーザコールバック実行中ずっとタイムアウト管理がブロックされてしまいます。そのため、ノード取り外し後にロックを解放し、復帰後に再取得する安全な構造が採られています。

---

## 9.3 Tickless Kernel (`CONFIG_TICKLESS_KERNEL=y`) の設計とドライバ契約

従来の RTOS では、タイマ割込みを固定周期（例: 1 ms ごと）で常に発生させる「Periodic Tick 方式」が一般的でした。しかし、システムが 1 秒間スリープしている間にも CPU が 1,000 回起床しては何もせず寝直すことになり、バッテリ駆動機器の消費電力と CPU オーバーヘッドの両面で無駄が生じます。

Zephyr の **Tickless Kernel**（`CONFIG_TICKLESS_KERNEL=y`、多くのターゲットで既定有効）では、**「タイムアウトキューの先頭ノードが次に満了する時刻」にだけハードウェアタイマを設定**します。

```text
[Periodic Tick (CONFIG_TICKLESS_KERNEL=n)]
  IRQ:  |  |  |  |  |  |  |  |  |  |  |  ... (1000回/秒の定周期割込み)
  CPU:  [I][z][I][z][I][z][I][z][I][z][I]... (都度スリープから復帰)

[Tickless Kernel (CONFIG_TICKLESS_KERNEL=y)]
  IRQ:  |                                |   (必要な期限の1回または最小ラップ数のみ)
  CPU:  [sleep設定]---(深い省電力待機)---[起床・処理]
```

この仕組みをハードウェア非依存で成立させるため、共通カーネルとシステムタイマドライバの間には `include/zephyr/drivers/timer/system_timer.h` で定義された4つの関数契約が存在します。

| 関数 | 呼び出し方向 | 責務と契約 |
|---|---|---|
| `sys_clock_set_timeout(int32_t ticks, bool idle)` | カーネル → ドライバ | 次の割込みまでの要求 tick 数を通知。`ticks == K_TICKS_FOREVER` は期限なし（最長周期またはタイマ停止可）。`idle == true` はアイドル遷移直前であることを示すヒント |
| `sys_clock_elapsed(void)` | カーネル → ドライバ | 前回の `sys_clock_announce()` 以降に経過し、まだ通知していない tick 数を返す。`CONFIG_TICKLESS_KERNEL=n` 時は常に `0` 扱い |
| `sys_clock_announce(int32_t ticks)` | ドライバ → カーネル | ハードウェア経過分から算出した tick 数をカーネルへ報告し、満了コールバックを起動 |
| `sys_clock_cycle_get_32()` / `64()` | カーネル/アプリ → ドライバ | tick より細かいハードウェアサイクルカウンタの現在値を返す |

ドライバ実装者は、ハードウェアカウンタの最大表現範囲を超える `ticks` を `sys_clock_set_timeout()` で渡された場合、ドライバ内部で最大安全値にクランプして分割割込み（マルチラップ）を処理する責務を負います。これにより共通カーネルは「カウンタが 24bit か 64bit か」を意識せずに済みます。

---

## 9.4 `k_sleep(K_MSEC(1000))` 完全トレースと待機 API の使い分け

ここで [app/src/main.c](../../app/src/main.c) の `main()` が `k_sleep(K_MSEC(1000))` を呼んでから 1 秒後に戻ってくるまでの全工程を、層をまたいで追跡します。なお、`main`（優先度 0）は `worker`（優先度 5）より高優先度であるため、初回ループ開始時も 2 周目以降の `k_sem_give(&work_ready)` 直後も、`main` が `k_sleep(K_MSEC(1000))` を呼ぶ瞬間には `worker` が **`QUEUED`（Ready）** 状態にあります。したがって `main` が眠ると、まず `worker` へコンテキストスイッチし、`worker` が処理を終えて `k_sem_take(&work_ready, K_FOREVER)` で `PENDING` に入って初めて CPU が `idle` スレッド（`wfi`）へ移ります（第7章 7.7 節・第12章 12.3 節も参照）。

```mermaid
sequenceDiagram
    participant App as app main thread
    participant Sched as kernel/sched.c
    participant Tmo as kernel/timeout.c
    participant Drv as drivers/timer
    participant HW as HW Timer / CPU

    App->>Sched: k_sleep(K_MSEC(1000)) -> z_impl_k_sleep()
    Sched->>Sched: z_tick_sleep(): k_spin_lock(&_sched_spinlock)
    Sched->>Sched: unready_thread(_current)
    Sched->>Tmo: z_add_thread_timeout(_current, timeout)
    Tmo->>Tmo: z_add_timeout(): +1 tick & elapsed() 補正し timeout_list 挿入
    Tmo->>Drv: sys_clock_set_timeout(next_timeout, false)
    Drv->>HW: 比較器/リロードレジスタ更新 (mtimecmp / SysTick LOAD)
    Sched->>Sched: z_mark_thread_as_sleeping(_current)
    Sched->>HW: z_swap(): worker へスイッチ -> k_sem_take で PENDING -> idle へスイッチ
    Note over HW: 約 1000 ms 待機 (idle が WFI / k_cpu_idle 実行)
    HW-->>Drv: タイマ割込み発生 (timer_isr / sys_clock_isr)
    Drv->>Tmo: sys_clock_announce(dticks)
    Tmo->>Sched: ロック外で fn(t) = z_thread_timeout(t) 呼出し
    Sched->>Sched: CONTAINER_OF で struct k_thread 復元
    Sched->>Sched: z_sched_wake_thread() -> ready_thread(main)
    Drv->>HW: ISR 出口で再スケジュール (RV64 isr.S / CM33 PendSV)
    HW-->>App: main 再開 -> k_sleep() から 0 を返却
```

### 各ステップのソース根拠ウォークスルー（Zephyr v4.3.0）

1. **`z_impl_k_sleep(k_timeout_t timeout)` (`kernel/sched.c`)**:
   - `K_NO_WAIT` なら `k_yield()` 相当として処理します。それ以外では `k_timeout_t` を内部の `k_ticks_t` へ変換し（`K_FOREVER` が渡された場合は `K_TICKS_FOREVER` を渡す）、`z_tick_sleep(k_ticks_t ticks)` を呼び出します。`z_tick_sleep()` は `K_TICKS_FOREVER` を受け取るとタイムアウト登録を省いて永久スリープ経路へ入ります。
2. **`z_tick_sleep()` 内の状態遷移**:
   - スケジューラロック `_sched_spinlock` を取得し、`unready_thread(_current)` で `main` を ready queue から外します。
   - `z_add_thread_timeout(_current, timeout)`（`kernel/include/timeout_q.h`）を呼び、`_current->base.timeout` にコールバック `z_thread_timeout` を紐付けて `timeout_list` へ挿入します。
   - `z_mark_thread_as_sleeping(_current)` が `thread->base.thread_state` に `_THREAD_SLEEPING`（bit2 = `0x04`）を立てます。
   - `z_swap(&_sched_spinlock, key)` でコンテキストスイッチを実行します（第8章参照）。この時点で Ready Queue には優先度 5 の `worker` が存在するため、まず `worker` へ切り替わります。`worker` が（2 周目以降なら `printk` を実行した後）`k_sem_take(&work_ready, K_FOREVER)` で `PENDING` に入って初めて実行可能なユーザスレッドがゼロになり、`idle` スレッドが選ばれて CPU は省電力待機命令（RV64 の `wfi`、Cortex-M33 の `wfi`）へ入ります。
3. **満了と `CONTAINER_OF` によるスレッド復元**:
   - 1 秒相当の tick が経過するとタイマ ISR が `sys_clock_announce(dticks)` を呼び、期限到達した `struct _timeout *t` の `fn` である `z_thread_timeout(t)` を実行します。
   - `z_thread_timeout()` は `CONTAINER_OF(t, struct k_thread, base.timeout)` を用いて、メンバ `base.timeout` のアドレスから親構造体 `struct k_thread *`（すなわち `main` スレッド）のポインタを O(1) で算出します。
   - `_THREAD_SLEEPING` ビットを解除し、`z_sched_wake_thread()` / `ready_thread()` で `main` を ready queue に戻します。
4. **ISR 出口の再スケジュールと戻り値**:
   - ISR 終了時（RV64 の `arch/riscv/core/isr.S` での `z_get_next_switch_handle`、Cortex-M33 の `z_arm_int_exit` → PendSV）に、`idle` より優先度の高い `main` が選ばれてコンテキストスイッチが発生します。
   - `k_sleep()` は正常満了で `0` を返します。もし途中で他スレッドから `k_wakeup()` によって早期に起こされた場合は、未経過の残り時間（ミリ秒）を返します。

### Before / After 状態遷移表（`app/src/main.c`、`CONFIG_SMP=n`）

| 時点 | 実行中スレッド | `main` の状態 (`thread_state`) | `worker` の状態 (`thread_state`) | `timeout_list` の先頭 |
|---|---|---|---|---|
| `k_sleep()` 呼出直前 | `main` | `RUNNING` (`0x80`, UP では ready queue に在籍) | `QUEUED` (`0x80`, Ready) | 空 |
| `main` の `z_swap()` 直後 | `worker` | `SLEEPING` (`0x04`) | `RUNNING` (`0x80`) | `&z_main_thread.base.timeout` |
| `worker` が `k_sem_take()` 実行後 | `idle` (`0x00`) | `SLEEPING` (`0x04`) | `PENDING` (`0x02`, `work_ready` 待機) | `&z_main_thread.base.timeout` |
| `z_thread_timeout()` 実行後（ISR 内） | `idle`（ISR 実行中、`0x00`） | `QUEUED` (`0x80`, ready queue へ復帰) | `PENDING` (`0x02`) | 空 |
| ISR 出口の再スケジュール後 | `main` | `RUNNING` (`0x80`, `k_sleep()` が `0` を返却) | `PENDING` (`0x02`) | 空 |

### 待機・遅延・タイマ API の使い分け比較表

| API | CPU 解放 | 実行コンテキスト（呼出可否） | 精度・単位 | 主な用途と設計指針 |
|---|---|---|---|---|
| `k_sleep(timeout)` | 解放する | スレッドのみ（ISR 不可） | OS tick（`k_timeout_t`） | 汎用スリープ。絶対時刻 `K_TIMEOUT_ABS_*` 指定も可能 |
| `k_msleep(ms)` | 解放する | スレッドのみ（ISR 不可） | OS tick（ms 指定） | `k_sleep(K_MSEC(ms))` の糖衣構文。戻り値は残り ms |
| `k_usleep(us)` | 解放する | スレッドのみ（ISR 不可） | OS tick（us 指定、切り上げ） | マイクロ秒単位のスリープ。1 tick より短い値は 1 tick 以上に丸められる |
| `k_busy_wait(usec)` | **解放しない**（ポーリング） | スレッド / **ISR 可** | HW cycle 基準（高精度） | ハードウェアレジスタ安定待ち等の極短時間遅延（数 us〜数十 us）。長時間使用は厳禁 |
| `k_timer` (`kernel/timer.c`) | 解放する | start/stop はスレッド・ISR 可、満了 `expiry_fn` は **ISR 実行** | OS tick（単発/周期） | ドリフトのない定周期イベント生成。`expiry_fn` 内ではブロック禁止 |
| `k_work_delayable` | 解放する | スケジュールはスレッド・ISR 可、ハンドラは**ワークキュースレッド実行** | OS tick（遅延実行） | タイムアウト後にミューテックス取得や I2C 通信などブロッキング処理を伴う遅延処理 |

---

## 9.5 RV64 vs Cortex-M33 システムタイマドライバ徹底比較

共通カーネルが同一でも、下位のハードウェアタイマの設計思想は RISC-V 64 と Arm Cortex-M33 で大きく異なります。

### RV64: `drivers/timer/riscv_machine_timer.c`（CLINT 64bit 加算比較器）

RV64 QEMU (`qemu_riscv64`) では、`dts/riscv/qemu/virt-riscv.dtsi` により CLINT（Core Local Interruptor）のメモリマップドレジスタが定義されています。

- **`mtime`**（`0x0200BFF8`）: 全 hart 共通で一定の周波数で単調増加する **64bit カウンタ**
- **`mtimecmp`**（hart0 は `0x02004000`）: 各 hart 固有の **64bit 比較レジスタ**

ハードウェアは常時 `mtime >= mtimecmp` を比較し、条件を満たすと Machine Timer Interrupt（`mip.MTIP` bit7）をアサートします。`mie.MTIE`（bit7）と `mstatus.MIE`（bit3）が有効であれば、`mcause = 0x8000000000000007`（bit63=割込み、例外コード 7=MTI）でトラップが発生し、ドライバの `timer_isr()` が起動します。

`timer_isr()` は現在の 64bit `mtime` と前回記録した `last_count` の差分から経過 tick 数 `dticks = (now - last_count) / CYC_PER_TICK` を算出し、`last_count` を進めた上で `sys_clock_announce(dticks)` を呼び出します。`CONFIG_TICKLESS_KERNEL=n` なら `mtimecmp` を 1 tick 先へ更新し、`CONFIG_TICKLESS_KERNEL=y` ならカーネルが `sys_clock_set_timeout()` で指示した次の期限へ `mtimecmp` を一気に設定します。

64bit カウンタ最大の強みは**ロールオーバー問題が事実上存在しないこと**です。例えば 10 MHz で動作しても、2^64 / 10^7 秒 ≈ **約 58,494 年**間オーバーフローしないため、ドライバは長時間のスリープを細切れに分割する必要がなく、Tickless 動作が極めてシンプルかつ堅牢になります。

### Cortex-M33: `drivers/timer/cortex_m_systick.c`（24bit 減算カウンタ）

Cortex-M33 (`mps2/an521/cpu0` および実機 `fpb_ra4e2`) の標準システムタイマは、Armv8-M アーキテクチャ内蔵の **SysTick**（例外番号 15）です。PPB（Private Peripheral Bus）の固定アドレスに3つの主要レジスタが配置されます。

```text
SYST_CSR (CTRL) @ 0xE000E010 : SysTick Control and Status Register
 31                17  16  15                   3   2        1        0
+--------------------+---+---------------------+---+--------+--------+--------+
|      Reserved      |CF |      Reserved       | - |CLKSOURC|TICKINT | ENABLE |
+--------------------+---+---------------------+---+--------+--------+--------+
                      ^                               ^        ^        ^
                      |                               |        |        +-- bit0: カウンタ有効化
                      |                               |        +----------- bit1: 0到達時に例外15発生
                      |                               +-------------------- bit2: 1=CPUクロック / 0=外部基準
                      +--- bit16 COUNTFLAG: 最後に読んでから 1->0 へ遷移したら 1
                           【重要】このレジスタを読出すだけでハードウェアが 0 にクリアする!

SYST_RVR (LOAD) @ 0xE000E014 : 24bit リロード値 (bits[23:0], 最大 0x00FFFFFF = 16,777,215)
SYST_CVR (VAL)  @ 0xE000E018 : 24bit 現在カウント値 (bits[23:0], 任意値書込みで 0 クリア + COUNTFLAG クリア)
```

SysTick は **24bit 減算カウンタ**（最大カウント `0x00FFFFFF` = 16,777,215）であるため、RV64 の `mtime` にはない2つの重要な制約を抱えています。

1. **24bit レンジ制約とマルチラップ（Multi-Wrap）管理**:
   - 例えば CPU クロックが 100 MHz（`CLKSOURCE=1`）の場合、1回のリロードで計測できる最大時間は `16,777,216 / 100,000,000 ≈ 167.77 ms` に過ぎません。
   - したがって、`k_sleep(K_MSEC(1000))` のような 1 秒待機でも 1 回の設定では届きません。`drivers/timer/cortex_m_systick.c` は `MAX_TICKS`（24bit 上限内に収まる最大 tick 数）を計算し、要求 ticks がそれを超える場合は最大リロード値でタイマを複数回ラップさせ、`sys_clock_isr()` で毎回経過 tick を累積・通知します。
2. **`SYST_CSR` (`CTRL`) の破壊的読出し（Read-to-Clear）の罠**:
   - `SYST_CSR` の bit16（`COUNTFLAG`）は、カウンタが 1→0 にラップしたことをソフトウェア（`elapsed()` 等）が検出するための唯一のハードウェアフラグですが、**レジスタを1回読むだけで自動的に 0 へクリアされます**。
   - デバッグ中に GDB で `x/wx 0xE000E010` を実行したり、IDE のペリフェラルレジスタビューで SysTick を展開したままステップ実行すると、デバッガの読出しがドライバより先に `COUNTFLAG` を消してしまい、1ラップ分の時間が丸ごと欠落する原因になります。

### RV64 vs Cortex-M33 システムタイマ徹底比較表

| 比較項目 | RV64 (`qemu_riscv64`) | Cortex-M33 (`mps2/an521/cpu0`, `fpb_ra4e2`) |
|---|---|---|
| 標準ドライバ | `drivers/timer/riscv_machine_timer.c` | `drivers/timer/cortex_m_systick.c` |
| ハードウェア名称 | CLINT Machine Timer | Armv8-M SysTick（PPB 内蔵） |
| カウンタ幅・方向 | 64bit 単調**加算**カウンタ | 24bit **減算**リロードカウンタ |
| 主要レジスタ | `mtime` (`0x0200BFF8`), `mtimecmp` (`0x02004000`, hart0) | `CTRL` (`0xE000E010`), `LOAD` (`0xE000E014`), `VAL` (`0xE000E018`) |
| 割込み発生条件 | `mtime >= mtimecmp`（`mip.MTIP` bit7） | `VAL` が 1→0 へ遷移かつ `CTRL.TICKINT=1`（例外 15） |
| ISR 関数名 | `timer_isr` | `sys_clock_isr` |
| 長時間 Tickless 待機 | 単一設定で数万年レベルまで対応（ラップ不要） | 最大 `0x00FFFFFF` cycles ごとにマルチラップ必須 |
| デバッグ時の読出し副作用 | `mtime`/`mtimecmp` 読出しは非破壊 | **`CTRL` (`0xE000E010`) 読出しで `COUNTFLAG` が破壊的クリア** |
| 低消費電力スリープ時の制約 | SoC の常時稼働クロック源に載せやすい | CPU クロック停止を伴う深いスリープでは SysTick が停止する |

### 実機 FPB-RA4E2 でのタイマ周辺と `.config` 確認の重要性

実機ターゲットである Renesas FPB-RA4E2（R7FA4E2B93CFM、Cortex-M33）では、オンチップに複数のタイマ資源が存在します。[examples/fpb_ra4e2/README.md](../../examples/fpb_ra4e2/README.md) の実機評価（2026-12-26 実測）で確認された構成では、役割が明確に分離されています。

- **OS システムタイマ**: Cortex-M33 内蔵の **SysTick**（`CONFIG_CORTEX_M_SYSTICK=y`）が使用され、`k_sleep` や `k_timer`（100 ms 周期で 3 回満了、`elapsed_ms=100` を `k_uptime_get_32()` で実測）を駆動します。
- **独立ペリフェラルタイマ**: Renesas 固有の 32bit 低消費電力タイマ **AGTW0**（`drivers/counter/counter_renesas_ra_agt.c`、PCLKB 50 MHz、100 ms = 5,000,000 ticks）は、Zephyr の Counter サブシステム（`counter_set_top_value()`）経由でアプリケーションから独立利用されます。

ただし、他の Cortex-M SoC（STM32 の LPTIM や nRF の RTC/GRTC 等）では、深い省電力モード中に SysTick が停止する問題を避けるため、SoC 固有の低電力タイマを OS システムタイマとして差し替える構成が一般的です。したがって、新しいボードや SoC を扱う際は「Cortex-M だから SysTick のはず」と決めつけず、必ず生成された `build/<target>/zephyr/.config` で有効なタイマドライバを確認してください。

---

## 9.6 よくある時間管理の落とし穴

1. **`k_sleep()` の戻り値をエラーコードと誤解する**
   - `k_sem_take()` 等の多くは負値（`-EAGAIN`, `-EBUSY`）でエラーを返しますが、`k_sleep()` / `k_msleep()` の戻り値は「未経過の残り時間（ms）」です。正常満了なら `0`、`k_wakeup()` で早期起床されたら正の残り時間が返ります。`if (k_sleep(...) < 0)` のような判定は意図通りに機能しません。
2. **`k_sleep()` の単純反復によるドリフト蓄積（Cumulative Drift）**
   - `for (;;) { do_work(); k_sleep(K_MSEC(1000)); }` と書くと、毎回の `do_work()` 実行時間と量子化誤差（最大 1 tick）が周期ごとに加算され、長時間運転で時刻が確実に遅れていきます。定周期実行には `k_timer`（`k_timer_status_sync()` と併用）または前回の目標時刻に周期を加算した `k_sleep(K_TIMEOUT_ABS_TICKS(next_tick))` を使います。
3. **`k_timer` の満了コールバック（`expiry_fn`）でブロッキング API を呼ぶ**
   - `k_timer` の `expiry_fn` は `sys_clock_announce()` 経由で **タイマ ISR コンテキスト** から実行されます。ここで `k_mutex_lock()` や `k_sleep()`、`k_sem_take(..., K_FOREVER)` を呼ぶとシステム異常（`CONFIG_ASSERT=y` でアサーション失敗）になります。重い処理や排他が必要な処理は、`expiry_fn` から `k_sem_give()` または `k_work_submit()` でスレッドへ委譲します。
4. **デバッガ停止中の時間歪みとタイムアウト暴発**
   - GDB のブレークポイントで CPU を数秒停止している間、ハードウェアタイマ（特に QEMU の仮想クロックや、デバッグ停止連動が無効な実機タイマ）がカウントを進め続ける場合があります。再開直後に `sys_clock_announce()` へ巨大な `dticks` が渡され、すべてのタイムアウトが一斉に満了したり、通信ドライバがタイムアウトエラーを起こしたりするため、時間計測テスト中は不要なブレークポイント停止を避ける必要があります。

---

## 9.7 GDB / `.config` 観察レシピ

### 1. ビルド生成物 `.config` によるタイマ設定確認

まず、各ターゲットで選択されたクロック周波数・Tickless 設定・ドライバを `.config` から確認します。

```bash
grep -E 'CONFIG_(SYS_CLOCK_TICKS_PER_SEC|SYS_CLOCK_HW_CYCLES_PER_SEC|TICKLESS_KERNEL|TIMEOUT_64BIT|RISCV_MACHINE_TIMER|CORTEX_M_SYSTICK)=' \
  build/rv64/zephyr/.config
# cm33 / ra4e2 でも build/cm33/zephyr/.config, build/ra4e2/zephyr/.config に対して同様に確認
```

### 2. GDB による `k_sleep()` とタイムアウト満了の追跡

`scripts/lab.sh debugserver rv64`（または `cm33`）と `scripts/lab.sh gdb rv64`（または `cm33`）を起動し、`main` で停止した状態から以下を実行します（以下の挙動・変数値は **ソース根拠に基づく予測値（今回未実測）** です。既存の検証記録 [docs/validation.md](../validation.md) では起動〜`main` 停止および反復ログ出力までが実測済みです）。

```gdb
# 1. スリープ入口とタイムアウト満了コールバックにブレークポイントを設定
break z_impl_k_sleep
break z_thread_timeout
continue

# --- z_impl_k_sleep で停止（予測） ---
p timeout
p _kernel.cpus[0].current
bt

# 2. タイムアウト満了まで続行（約1秒後に z_thread_timeout で停止する予測）
continue
p timeout
bt

# 3. タイマ割込み・通知経路を1回だけ観察する
#    RV64 なら timer_isr、Cortex-M33 (SysTick) なら sys_clock_isr
break sys_clock_announce
# break timer_isr        # RV64 の場合
# break sys_clock_isr    # Cortex-M33 の場合
continue
p ticks
# 注意: tick ISR は頻繁に発火するため、1回観察したら disable / delete する
```

**観察時の重要な注意**:
- Cortex-M33 で SysTick を観察する際、**`x/wx 0xE000E010` (`SYST_CSR`) を実行してはいけません**（前述の通り `COUNTFLAG` が破壊的にクリアされます）。リロード値 `0xE000E014` (`LOAD`) の参照にとどめるか、ソフトウェア変数側で観察してください。
- `p ticks` は `sys_clock_announce` のプロローグ直後かつレジスタ最適化で上書きされる前でのみ有効です。値が `<optimized out>` になる場合は `info registers`（RV64 は `a0`、Cortex-M33 は `r0`）で第1引数を確認します。

---

## 章末演習問題

1. **問題 1**: `app/src/main.c` の `worker` スレッドは `k_sem_take(&work_ready, K_FOREVER)` を呼び出しています。このとき、`kernel/timeout.c` の `timeout_list` に `worker` のノードは登録されますか？また、ハードウェアタイマの設定は更新されますか？
2. **問題 2**: 差分リンクリスト `timeout_list` に、現在先頭から `[X: dticks=12] <-> [Y: dticks=18] <-> [Z: dticks=25]` が格納されています（各ノードの累積期限は X=12, Y=30, Z=55）。ここへ相対期限 20 tick のノード W を挿入し、その直後に先頭ノード X がキャンセル（`z_abort_timeout`）された場合、最終的なリストの並びと各ノードの `dticks` を答えてください。
3. **問題 3**: Cortex-M33（CPU クロック 100 MHz、`CLKSOURCE=1`）で SysTick をシステムタイマとして使用し、`k_sleep(K_MSEC(500))` を実行しました。`CONFIG_TICKLESS_KERNEL=y` が有効であっても、500 ms の間に SysTick 割込みが 1 回だけでは済まない理由を定量的に説明してください。また、同じ条件で RV64 の CLINT `mtime`/`mtimecmp` を使う場合はどう異なりますか？
4. **問題 4**: 100 ms 周期で I2C センサからデータを読み取る機能を実装したいとします。`k_timer` の満了コールバック `expiry_fn` の中で直接 `i2c_read()` を呼ぶ設計は適切ですか？問題点と、Zephyr における推奨設計を2つ挙げてください。

### 解答・解説

- **解答 1**: 登録されず、ハードウェアタイマの設定も更新されません。`K_FOREVER` は無期限待機を意味し、`z_add_timeout()` の冒頭で `K_TIMEOUT_EQ(timeout, K_FOREVER)` が真となり早期リターンするためです。`worker` は `work_ready.wait_q` のみに登録され、`k_sem_give()` によって起床します。
- **解答 2**: 最終的なリストは **`[W: dticks=20] <-> [Y: dticks=10] <-> [Z: dticks=25]`** です。
  1. W（期限 20）を挿入すると、X（12）を通過して残 8 となり、Y（18）の直前に入ります。Y は `18 - 8 = 10` へ更新され、`[X: 12] <-> [W: 8] <-> [Y: 10] <-> [Z: 25]` になります。
  2. 先頭 X（12）を削除すると、後続 W に 12 が加算されて `8 + 12 = 20` となり（累積期限は W=20, Y=30, Z=55 で不変）、先頭が変わったため `sys_clock_set_timeout()` で次回割込み期限が更新されます。
- **解答 3**: SysTick は 24bit 減算カウンタであり、最大カウント値は `0x00FFFFFF`（16,777,215、1周 16,777,216 サイクル）です。100 MHz クロックでは 1 回の最大計測時間は `16,777,216 / 100,000,000 ≈ 167.77 ms` に制限されます。そのため 500 ms 待機するには最低でも 3 回以上（端数・マージン込みで 3〜4 回）のマルチラップ割込みが不可欠です。一方、RV64 の `mtime` / `mtimecmp` は 64bit 加算比較器であるため、500 ms 先の比較値をそのまま 1 回設定するだけで済み、途中のラップ割込みは発生しません。
- **解答 4**: 不適切です。`k_timer` の `expiry_fn` はタイマ ISR コンテキストで実行されるため、内部でミューテックスやセマフォ待機を行うブロッキング API（多くの I2C ドライバの `i2c_read()`）を呼ぶことは禁止されています。推奨設計は次の2つです。
  1. **`k_timer` の `expiry_fn` から `k_work_submit()`（または `k_sem_give()`）でスレッドへ委譲する**: ISR は通知だけにとどめ、I2C 通信はワークキュースレッドや専用スレッドで実行します。
  2. **専用スレッド内で `k_timer_status_sync()` または `k_sleep(K_TIMEOUT_ABS_TICKS(...))` で定周期ループを組む**: ドリフトを抑えつつ、スレッドコンテキストのまま安全に I2C 通信を行えます。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- **参照ソース（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）**:
  - [include/zephyr/sys_clock.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/sys_clock.h) — `k_timeout_t`, `struct _timeout`, `K_MSEC`, `K_TIMEOUT_ABS_TICKS`, `K_NO_WAIT`, `K_FOREVER`
  - [include/zephyr/drivers/timer/system_timer.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/drivers/timer/system_timer.h) — `sys_clock_set_timeout`, `sys_clock_elapsed`, `sys_clock_announce` 契約
  - [kernel/include/timeout_q.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/timeout_q.h) — `z_add_thread_timeout`
  - [kernel/timeout.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timeout.c) — `timeout_list`, `z_add_timeout`, `z_abort_timeout`, `sys_clock_announce`
  - [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c) — `z_impl_k_sleep`, `z_tick_sleep`, `z_thread_timeout`
  - [kernel/timer.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timer.c) — `k_timer` 実装
  - [drivers/timer/riscv_machine_timer.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/riscv_machine_timer.c) — RV64 CLINT タイマドライバ（`timer_isr`）
  - [drivers/timer/cortex_m_systick.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/cortex_m_systick.c) — Cortex-M SysTick ドライバ（`sys_clock_isr`）
  - [dts/riscv/qemu/virt-riscv.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/riscv/qemu/virt-riscv.dtsi) — RV64 QEMU CLINT アドレス定義
  - [drivers/counter/counter_renesas_ra_agt.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/counter/counter_renesas_ra_agt.c) — Renesas RA AGTW ドライバ
- **検証ステータス**:
  - ソース構造・アルゴリズム・レジスタ仕様: **ソース確認済み（Zephyr v4.3.0）**
  - QEMU (`qemu_riscv64`, `mps2/an521/cpu0`) のビルド・`k_sleep(K_MSEC(1000))` 反復ログ: **実測済み**（[docs/validation.md](../validation.md)）
  - FPB-RA4E2 の `k_timer`（SysTick、100 ms × 3 回）および AGTW0（PCLKB 50 MHz、100 ms × 5 回）: **実測済み**（[examples/fpb_ra4e2/README.md](../../examples/fpb_ra4e2/README.md)）
  - 9.7 節の `z_impl_k_sleep` / `z_thread_timeout` / `sys_clock_announce` GDB 停止手順と出力: **ソース根拠に基づく予測値（今回未実測）**

---

[前章: 第8章 タスクスイッチ完全解説](ch08-context-switch.md) | [目次](README.md) | [次章: 第10章 同期・排他・スレッド間通信（IPC）と並行性設計](ch10-synchronization-ipc.md)
