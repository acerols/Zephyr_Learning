# 第7章 スレッドモデルとスケジューラ設計

本章では、Zephyr RTOS v4.3.0 における実行単位である**スレッド（Thread）**のデータ表現と、単一あるいは複数の CPU コアに実行権を割り当てる**スケジューラ（Scheduler）**の設計思想を徹底的に解剖します。第6章で扱ったハードウェア割込みと例外が「外部事象への即時応答」を担うのに対し、スレッドとスケジューラは「アプリケーションとカーネルの処理を優先度・状態・時間の軸で調停する」OS の中核です。

> **本章で学ぶこと・BSP / 組み込み開発者にとっての意義**
>
> - **責務の分離を体得する**: 「どのスレッドを次に走らせるか（スケジューラ：本章）」と「CPU レジスタとスタックを物理的に差し替える（コンテキストスイッチ：[第8章](ch08-context-switch.md)）」が、Zephyr では明確に分離されていることを構造体と関数境界から理解します。
> - **静的初期化と実行時状態をつなぐ**: `K_THREAD_DEFINE` マクロがコンパイル時・リンク時にどのセクションへ何を配置し、起動時にどう `struct k_thread` へ結実するのかを追い、RAM 容量やスタックサイズの設計根拠を持てるようになります。
> - **決定論的リアルタイム設計の土台を固める**: Cooperative（協調型）と Preemptive（プリエンプティブ型）の優先度空間、Ready Queue の 3 実装の計算量・フットプリント差、Idle スレッドと省電力命令（`wfi`）の関係、さらに SMP 拡張時の境界を理解することで、飢餓や優先度逆転を防ぐ設計判断ができるようになります。

本章全体を通じて、リポジトリ共通のサンプルアプリ [app/src/main.c](../../app/src/main.c)（`main` スレッド優先度 0、`worker` スレッド優先度 5、`idle` スレッド最下位優先度）と [app/prj.conf](../../app/prj.conf)（`CONFIG_SMP=n`, `CONFIG_MAIN_STACK_SIZE=1024`）を具体的な観察対象として用います。

---

## 7.1 スレッドの抽象化と `struct k_thread` (TCB) 完全解剖

Zephyr においてスレッドは、**独立したコールスタック領域**と、そのスレッドの実行状態を管理するカーネル構造体 **TCB（Thread Control Block：`struct k_thread`）** のペアで表現されます。RTOS の設計では、層ごとの責務を混ぜないことが移植性と保守性の生命線です。スレッド管理における責務境界は次のように切り分けられています。

| 層 | 主な配置場所 | スレッド・スケジューラにおける責務 |
|---|---|---|
| アプリケーション | [app/src/main.c](../../app/src/main.c) | `K_THREAD_DEFINE` / `k_thread_create` でスレッドを定義し、`k_sleep()` / `k_sem_take()` 等の公開 API を呼ぶ |
| 公開 API 層 | `include/zephyr/kernel.h` | `k_tid_t`、`struct k_thread`、`K_PRIO_COOP()` / `K_PRIO_PREEMPT()` 等の契約を提供 |
| 共通カーネル層 | `kernel/thread.c`, `kernel/sched.c`, `kernel/idle.c` | TCB 初期化、状態遷移、Ready Queue 管理、次スレッド選択、Idle ループ実行（CPU 非依存） |
| アーキテクチャポート | `arch/riscv/core/thread.c`, `arch/arm/core/cortex_m/thread.c` | `arch_new_thread()` による初期フレーム構築、`callee_saved` / `arch` 構造体定義、`arch_cpu_idle()` (`wfi`) |
| SoC / ボード / ドライバ | `soc/`, `boards/`, `drivers/timer/` | システムクロック割込みの供給、低消費電力モード固有の復帰処理（`CONFIG_PM` 利用時） |

### `_thread_base` と `struct k_thread` の主要フィールド

`struct k_thread` の実体は [`include/zephyr/kernel_structs.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel_structs.h) に定義されています。先頭メンバーとして配置される `struct _thread_base base` が、スケジューラと同期プリミティブが最も頻繁にアクセスする共通メタデータを集約しています。

| フィールド | 型・配置 | 役割と意味 |
|---|---|---|
| `base.qnode_dlist` / `base.qnode_rb` | 共用体（`sys_dnode_t` / `struct rbnode`） | Ready Queue または Wait Queue に接続するためのリンクノード（スレッドは同時に両方へは入らないため共用体で RAM を節約） |
| `base.pended_on` | `_wait_q_t *` | 現在待機中のオブジェクトの Wait Queue ポインタ。待機していなければ `NULL` |
| `base.prio` | `int8_t` | 実効スケジューリング優先度。**数値が小さいほど高優先度**（負値が Cooperative、0 以上が Preemptive） |
| `base.thread_state` | `uint8_t` | スレッドの現在状態を表す **8 ビット集合（ビットマスク）**。複数の属性ビットが同時に立ち得る |
| `base.sched_locked` | `uint8_t` | `k_sched_lock()` のネスト回数。0 以外のとき当該スレッドはプリエンプションを禁止する |
| `base.swap_data` | `void *` | ブロッキング API が復帰時に受け渡す戻り値やエラーコード（例：タイムアウト時は `-EAGAIN`）の一時保管場所 |
| `base.timeout` | `struct _timeout` | `k_sleep()` やタイムアウト付き待機時にシステムタイムアウトキューへ登録するノード（詳細は [第9章](ch09-time-timers-timeouts.md)） |
| `callee_saved` | `struct _callee_saved` | アーキテクチャ固有の callee-saved レジスタ退避域（RV64 は `sp`, `ra`, `s0-s11` 等、Cortex-M33 は `v1-v8` (`r4-r11`), `psp`） |
| `switch_handle` | `void *` | `CONFIG_USE_SWITCH=y` 構成（RV64 等）でコンテキスト保存完了と再開ハンドルを示すポインタ |
| `stack_info` | `struct _thread_stack_info` | スタックの開始アドレス `start`、サイズ `size`、ガード等のオフセット `delta`（デバッグ・MPU/PMP・`PSPLIM` 設定の根拠） |
| `arch` | `struct _thread_arch` | アーキテクチャ固有の拡張状態（Cortex-M33 の `basepri`, `mode_exc_return`, FPU 状態、RV64 の PMP / FPU 情報等） |

### `thread_state` ビット集合の正確な定義

Zephyr v4.3.0 の `kernel_structs.h` において、`base.thread_state` の各ビットには次の意味が割り当てられています。特に「阻害フラグ」と「キュー登録フラグ」が混在している点が重要です。

| ビット | マスク値 | シンボル名 | 意味 |
|---|---|---|---|
| bit 0 | `0x01` | `_THREAD_DUMMY` | 起動直後の仮スレッド（`z_dummy_thread_init` で生成されるブート用ダミー。正式なスレッドではない） |
| bit 1 | `0x02` | `_THREAD_PENDING` | セマフォ・ミューテックス等のカーネルオブジェクトの Wait Queue 上で待機中 |
| bit 2 | `0x04` | `_THREAD_SLEEPING` | `k_sleep()` 等によりタイマ満了待ちで休止中（遅延起動中の待機も含む） |
| bit 3 | `0x08` | `_THREAD_DEAD` | エントリ関数からの復帰または `k_thread_abort()` により終了済み |
| bit 4 | `0x10` | `_THREAD_SUSPENDED` | `k_thread_suspend()` により明示的に一時停止中（`k_thread_resume()` まで実行不可） |
| bit 5 | `0x20` | `_THREAD_ABORTING` | 終了処理の途中（SMP 構成で他コア上の実行完了を待つ間などに使用） |
| bit 6 | `0x40` | `_THREAD_PRESTART` | `K_FOREVER` 遅延で生成され、`k_thread_start()` が呼ばれる前の未開始状態 |
| bit 7 | `0x80` | `_THREAD_QUEUED` | **Ready Queue に現在接続されている**ことを示す実行可能側フラグ |

### グローバルカーネル状態 `_kernel` と TCB・スタックのメモリ配置図

スケジューラのグローバル状態は `struct z_kernel _kernel`（`kernel/init.c` で実体定義、`include/zephyr/kernel_structs.h` で型定義）に集約されています。非 SMP 構成（`CONFIG_SMP=n`）では CPU 配列の要素数は 1 であり、`_kernel.cpus[0].current` が現在 CPU 上で実行中の TCB を指し、`_kernel.ready_q.cache` が「次に実行すべき最優先スレッド」のキャッシュポインタを保持します。

```text
+--------------------------------------+      +-----------------------------------------+
| struct z_kernel _kernel (RAM / BSS)  |      | struct k_thread (TCB: 例 worker_id)     |
+--------------------------------------+      +-----------------------------------------+
| cpus[0]:                             |      | +0x00 base (struct _thread_base):       |
|   .current  -------------------------+--+   |   qnode_dlist / qnode_rb (Queue node)   |
|   .idle_thread -> &z_idle_threads[0] |  |   |   pended_on  (WaitQ* or NULL)           |
|   .nested      (ISR ネスト深度)       |  |   |   prio       (例: 5)                    |
|   .irq_stack   (割込みスタック末尾)   |  |   |   thread_state (bit7=QUEUED, bit1=PEND) |
| ready_q:                             |  |   |   sched_locked / swap_data / timeout    |
|   .runq        (Ready Queue 本体)    |  |   +-----------------------------------------+
|   .cache    -------------------------+--+-->| callee_saved (Arch固有保存レジスタ):    |
|                                      |      |   RV64: sp, ra, s0..s11                 |
+--------------------------------------+      |   CM33: v1..v8 (r4..r11), psp           |
                                              +-----------------------------------------+
  [スレッド専用スタック領域 (別メモリ空間)]    | init_data / fn_abort / switch_handle    |
+--------------------------------------+      | stack_info { start, size, delta }       |
| 低位アドレス: stack_info.start       | <----+ (MPU/PMP ガードまたは PSPLIM 下限境界)  |
|   [ガード領域 (構成依存)]            |      | arch (Arch固有拡張: basepri, FPU等)     |
|   ... 未使用領域 ...                 |      +-----------------------------------------+
|   <-- callee_saved.sp / psp (成長方向: 高位→低位)
|   [退避済み例外フレーム / 関数フレーム]
| 高位アドレス: start + size (スタック底)
+--------------------------------------+
```

ここで極めて重要な設計原則があります。**TCB（`struct k_thread`）とスレッドのコールスタックはメモリ上まったく別の領域に配置される**という点です。TCB は構造体として静的に `.bss`/`.noinit` へ置かれるか、アプリケーションが確保した変数として存在し、スタックは `K_THREAD_STACK_DEFINE` がアラインメント要件とハードウェア保護ガード（Armv8-M の `PSPLIM` や MPU、RISC-V の PMP）を満たす専用セクション（`.noinit` 配下等）へ確保します。

---

## 7.2 スレッド生成の 2 経路：静的生成と動的生成

Zephyr でスレッドを生成する経路には、**コンパイル時・リンク時にメタデータを確定させる静的生成（`K_THREAD_DEFINE`）**と、**実行時に API を呼び出して生成する動的生成（`k_thread_create`）**の 2 つがあります。どちらの経路を選んでも、最終的には共通カーネル関数 `z_setup_new_thread()` に合流します。

### コンパイル時・リンク時の静的生成（`K_THREAD_DEFINE`）

[app/src/main.c](../../app/src/main.c) では、`worker` スレッドを次のように静的定義しています。

```c
#define WORKER_STACK_SIZE 1024
#define WORKER_PRIORITY 5

K_THREAD_DEFINE(worker_id, WORKER_STACK_SIZE, worker, NULL, NULL, NULL,
                WORKER_PRIORITY, 0, 0);
```

`K_THREAD_DEFINE(name, stack_size, entry, p1, p2, p3, prio, options, delay)` の各引数と意味は次の通りです。

| 引数 | `main.c` の実引数 | 意味と制約 |
|---|---|---|
| `name` | `worker_id` | スレッド識別子。マクロにより `k_tid_t` 型の定数ポインタ `worker_id` が定義される |
| `stack_size` | `1024` | 要求する利用可能スタックサイズ（バイト）。アラインメント・ガード領域はマクロ内部で自動加算 |
| `entry` | `worker` | スレッドのエントリ関数（型 `k_thread_entry_t`: `void (*)(void *, void *, void *)`） |
| `p1`, `p2`, `p3` | `NULL, NULL, NULL` | エントリ関数に渡す 3 個の任意ポインタ引数 |
| `prio` | `5` | スケジューリング優先度（整数。ここでは Preemptive 優先度 5） |
| `options` | `0` | `K_USER`（ユーザモード）、`K_FP_REGS`（FPU 使用）、`K_ESSENTIAL`（終了時システムパニック）等のビットフラグ |
| `delay` | `0` | 起動遅延ミリ秒（`int` 型整数 ms：`K_MSEC()` ではない点に注意）。`0` で即時実行可能化、正の値で指定 ms 後に起動、**`SYS_FOREVER_MS`（`-1`）** を渡すと `_THREAD_PRESTART` 状態のまま留まり、`k_thread_start()` が呼ばれるまで開始しない |

このマクロは C プリプロセッサによって展開され、**コンパイル時・リンク時**に次の 3 つのオブジェクトを生成します（[`include/zephyr/kernel.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h)）。

1. **スタック領域**: `K_THREAD_STACK_DEFINE(_k_thread_stack_worker_id, 1024)` によりアライン済みのスタック配列を確保。
2. **TCB 実体**: `struct k_thread _k_thread_obj_worker_id` を静的データ領域へ配置し、`const k_tid_t worker_id = &_k_thread_obj_worker_id` を公開。
3. **静的初期化記述子**: `struct _static_thread_data _k_thread_data_worker_id` をリンカセクション **`_static_thread_data`**（`STRUCT_SECTION_ITERABLE(_static_thread_data, ...)` により配置）へ格納。ここには `init_thread`, `init_stack`, `init_stack_size`, `init_entry`, `init_p1..p3`, `init_prio`, `init_options`, `init_delay` が ROM/RAM 上の定数テーブルとして焼かれます。

### 実行時の動的生成（`k_thread_create`）と静的生成の使い分け

実行時に条件に応じてスレッドを起動したい場合は、呼び出し側で確保した TCB（`struct k_thread`）とスタック（`K_THREAD_STACK_DEFINE` 等）を渡して `k_thread_create()` を呼び出します。

```c
k_tid_t k_thread_create(struct k_thread *new_thread,
                        k_thread_stack_t *stack,
                        size_t stack_size,
                        k_thread_entry_t entry,
                        void *p1, void *p2, void *p3,
                        int prio, uint32_t options, k_timeout_t delay);
```

静的生成（`K_THREAD_DEFINE`）と動的生成（`k_thread_create`）の設計上の違いは次の通りです。

| 比較軸 | 静的生成 (`K_THREAD_DEFINE`) | 動的生成 (`k_thread_create`) |
|---|---|---|
| TCB・スタック確保時点 | コンパイル時・リンク時に固定配置（`zephyr.map` で総量を事前検証可能） | 呼び出し側が静的変数・スタックプール・ヒープ等から確保して渡す |
| 起動タイミング | `bg_thread_main()` → `z_init_static_threads()` で自動生成（`main()` 実行前） | 任意の実行時点で生成可能（条件分岐やエラー復旧後の再生成に対応） |
| `delay` 引数の型 | ミリ秒整数（`int`：`0` で即時、`SYS_FOREVER_MS` (`-1`) を渡すと `_THREAD_PRESTART` 状態に留まり `k_thread_start()` で開始） | `k_timeout_t` 型（`K_NO_WAIT`, `K_MSEC(100)`, `K_FOREVER` を明示指定可能） |
| 組み込み安全基準での推奨度 | **高**（メモリ枯渇が原理的に起きず、MISRA / 機能安全で好まれる） | 必要な場面に限定（TCB・スタックの寿命管理と再生成時の同期が必須） |

### 実行時の初期化パイプライン（静的・動的の合流）

ブートプロセス（[第3章](ch03-boot-process.md)参照）の終盤、`bg_thread_main()` が `POST_KERNEL` および `APPLICATION` レベルのデバイス初期化を完了した直後に `z_init_static_threads()`（[`kernel/init.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c)）を呼び出します。一方、実行中に `k_thread_create()` を呼ぶ動的経路は、呼び出し元のスレッドコンテキストから直接パイプラインへ入ります。

```mermaid
flowchart TD
    S1["コンパイル時: K_THREAD_DEFINE"] --> S2["リンカセクション _static_thread_data へ配置"]
    S2 --> S3["起動時: bg_thread_main() -> z_init_static_threads()"]
    S3 --> S4["STRUCT_SECTION_FOREACH で各静的スレッドを巡回"]
    S4 --> C1["共通: z_setup_new_thread() (kernel/thread.c)"]

    D1["実行時: アプリが k_thread_create() 呼出し"] --> C1

    C1 --> C2["stack_info 計算・TCB base ゼロクリア・prio/options 設定"]
    C2 --> C3["arch_new_thread() (arch/riscv または arch/arm)"]
    C3 --> C4["初回起動フレーム構築 (入口を z_thread_entry に設定)"]
    C4 --> C5["delay 判定: 0 なら z_ready_thread() で Ready Queue へ登録"]
    C5 --> C6["初回ディスパッチ後: z_thread_entry() (lib/os/thread_entry.c)"]
    C6 --> C7["entry(p1, p2, p3) 実行 -> 復帰時に k_thread_abort(current)"]
```

各ステージの役割は次の通りです。

- **`z_setup_new_thread()`**（[`kernel/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/thread.c)）: スタックの実効開始位置とサイズをガード領域や TLS 領域を差し引いて算出し、`new_thread->stack_info` に記録します。続いて `base.prio` や `base.thread_state`（初期は `_THREAD_PRESTART` 等の未起動フラグ）を初期化し、アーキテクチャ層の `arch_new_thread()` を呼び出します。
- **`arch_new_thread()`**（RV64: `arch/riscv/core/thread.c` / Cortex-M33: `arch/arm/core/cortex_m/thread.c`）: まだ一度も CPU で実行されていないスレッドに対し、「過去に中断されて退避されたかのように見える偽の初期スタックフレームと `callee_saved`」を構築します。その実行開始先（PC / `mepc`）に指定されるのが、ユーザー関数 `entry` そのものではなくラッパー関数 **`z_thread_entry`** である点が巧みです（詳細なフレーム構造は [第8章](ch08-context-switch.md) で命令レベルまで解剖します）。
- **`z_thread_entry()`**（[`lib/os/thread_entry.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/thread_entry.c)）: ユーザーのエントリ関数 `entry(p1, p2, p3)` を通常 C 関数として呼び出します。もし `entry` が無限ループを抜けて `return` してきた場合、`z_thread_entry()` が確実に `k_thread_abort(k_current_get())` を呼び出してスレッドを安全に `DEAD` 状態へ遷移させます。これにより、スタック底を超えて未定義アドレスへ戻る暴走を防ぎます。

なお、`z_init_static_threads()` は最初に全静的スレッドの `z_setup_new_thread()` を一括実行し、その後の 2 パス目で `k_thread_start()`（または遅延タイマ登録）を行う設計になっています。これは、静的スレッド A が起動直後に静的スレッド B の `k_tid_t` を参照しても、B の TCB が既に初期化済みであることを保証するためです。

---

## 7.3 スレッド状態遷移モデル

RTOS の入門書ではスレッド状態を `READY` / `RUNNING` / `BLOCKED` の単純な列挙値（enum）で描くことが多いですが、Zephyr の実装は**ビット集合による合成状態**を採用しています。

```mermaid
stateDiagram-v2
    [*] --> PRESTART : z_setup_new_thread (遅延あり/未開始)
    [*] --> READY_QUEUED : k_thread_start / delay=0 (z_ready_thread)
    PRESTART --> READY_QUEUED : k_thread_start / 遅延満了

    READY_QUEUED --> RUNNING : スケジューラ選択 + コンテキストスイッチ
    RUNNING --> READY_QUEUED : プリエンプション / k_yield / タイムスライス満了

    RUNNING --> PENDING : k_sem_take / k_mutex_lock 等で資源待ち
    RUNNING --> SLEEPING : k_sleep / k_usleep 等で時間待ち
    RUNNING --> SUSPENDED : k_thread_suspend

    PENDING --> READY_QUEUED : k_sem_give 等で資源獲得 / タイムアウト
    SLEEPING --> READY_QUEUED : sys_clock_announce によるタイムアウト満了
    SUSPENDED --> READY_QUEUED : k_thread_resume

    RUNNING --> DEAD : entry 復帰 / k_thread_abort
    READY_QUEUED --> DEAD : 他スレッドから k_thread_abort
    PENDING --> DEAD : 他スレッドから k_thread_abort
    SLEEPING --> DEAD : 他スレッドから k_thread_abort
    DEAD --> [*]
```

### なぜ `READY` は単純なビット値 `0` ではないのか

初心者が GDB で `thread->base.thread_state` を覗いた際によく混乱するポイントが、「実行中・待機中の通常スレッドの `thread_state` が `0x00` ではなく **`0x80`（`_THREAD_QUEUED`）** である一方、`idle` スレッドや `CONFIG_SMP=y` で実行中のスレッドでは **`0x00`** になる」現象です。これは Zephyr の状態判定ロジック（`kernel/include/ksched.h` の `z_is_thread_prevented_from_running()` および `z_is_thread_ready()`）に由来します。

1. **阻害ビット集合（Prevented Mask）**: `_THREAD_PENDING (0x02)`、`_THREAD_SLEEPING (0x04)`、`_THREAD_DEAD (0x08)`、`_THREAD_SUSPENDED (0x10)`、`_THREAD_DUMMY (0x01)`、`_THREAD_ABORTING (0x20)`、`_THREAD_PRESTART (0x40)` のいずれか 1 つでも立っていれば、そのスレッドは実行できません。たとえば、`k_sem_take()` で待っているスレッドに対して他スレッドから `k_thread_suspend()` を呼ぶと、`thread_state` は `0x02 | 0x10 = 0x12` となり、セマフォが解放されて `_THREAD_PENDING` が落ちても `_THREAD_SUSPENDED` が残るため即座には実行可能になりません。列挙値ではなくビット集合を使う理由は、こうした**独立した複数要因の直交合成**を 1 バイトで正確に追跡できるからです。
2. **`_THREAD_QUEUED (0x80)` と `RUNNING` (`current`) の関係**:
   - **非 SMP（`CONFIG_SMP=n`）構成**では、Zephyr v4.3.0 の `kernel/sched.c` において**現在実行中の通常スレッド（`_kernel.cpus[0].current`）も Ready Queue に接続されたまま維持されます**。そのため実行中の通常スレッドの `base.thread_state` は `0x00` ではなく **`0x80`（`_THREAD_QUEUED`）** です。一方、**`idle` スレッドは Ready Queue に一切登録されない特別扱い**であるため、実行中であっても `base.thread_state` は **`0x00`** になります。単一コア構成では、現在 CPU 上で実行中のスレッドは `_kernel.cpus[0].current == thread` で識別し、通常スレッドは READY・RUNNING を問わず `_THREAD_QUEUED (0x80)` が立っている点が特徴です。
   - **SMP（`CONFIG_SMP=y`）構成**では、ある CPU コア上で実行中のスレッドが誤って別コアに二重スケジュールされないよう、ディスパッチ時に Ready Queue から必ず取り除かれ（`_THREAD_QUEUED` クリア）、該当コアの `_kernel.cpus[cpu_id].current` へ移されます。したがって SMP 構成で実行中の通常スレッドは `base.thread_state == 0x00` となります。

つまり、**「`thread_state == 0x00` が常に RUNNING や READY を意味する」という思い込みは誤り**であり、正確には「阻害ビットがすべて 0 であり、かつ `CONFIG_SMP=n` の通常スレッドなら実行中・待機中ともに `_THREAD_QUEUED (0x80)` が立ち、`0x00` になるのは Ready Queue に入らない `idle` スレッドや、`CONFIG_SMP=y` でディスパッチ時にデキューされた実行中スレッドである」と理解する必要があります。

---

## 7.4 優先度空間とプリエンプション規則

Zephyr の優先度空間は、符号付き整数（`int` / TCB 内は `int8_t`）による**単一の数値軸**上に 4 つの領域が並んでいます。**数値が小さいほど優先度が高い**というルールは全領域で一貫しています。

```text
高優先度 (数値が小)                                                      低優先度 (数値が大)
<===========================================================================================>

 [ Meta-IRQ 帯 ]   [ Cooperative (協調) 帯 ]   |   [ Preemptive (プリエンプティブ) 帯 ]  [Idle]
<----------------><--------------------------->| <------------------------------------><------>
  負の最上位域       -CONFIG_NUM_COOP_PRIO ... -1 |  0  ...  CONFIG_NUM_PREEMPT_PRIO - 1  最下位
  (既定 0 個)        既定: -16 ... -1             |  既定: 0 ... 14                       15
  K_HIGHEST_THREAD_PRIO                           |  main=0, worker=5                     K_IDLE_PRIO

  ※ 0 未満 (負値): 他スレッドから通常プリエンプトされない (Meta-IRQ を除く)
  ※ 0 以上 (非負): より高優先度のスレッドが Ready になれば即座にプリエンプトされる
```

### 4 つの優先度帯と切替境界

1. **Meta-IRQ 優先度帯（`CONFIG_NUM_METAIRQ_PRIORITIES`、既定値 `0`）**:
   Cooperative 帯の最上位から確保される特殊な優先度帯です。割込み処理の後半（ボトムハーフ）をスレッドコンテキストで実行するための仕組みであり、**実行中の Cooperative スレッドですらプリエンプトして即座に実行権を奪う**ことができます。ただし、一般のアプリケーションスレッドに安易に割り当てると協調モデルの保証が崩れるため、ドライバやカーネルサブシステム限定で使います。
2. **Cooperative（協調型）優先度帯（負値：`-CONFIG_NUM_COOP_PRIORITIES` 〜 `-1`、既定 `-16` 〜 `-1`）**:
   `K_PRIO_COOP(x)` マクロで指定します。Cooperative スレッドが一度 CPU を獲得すると、**自らブロッキング API（`k_sleep()`, `k_sem_take()` 等）や `k_yield()` を呼び出すまで、他の通常スレッド（たとえ自分より高優先度の Cooperative スレッドであっても）にプリエンプトされません**。なお、ハードウェア割込み（ISR）自体は Cooperative スレッドの実行中でも通常どおり発生します。ISR がより高優先度のスレッドを Ready にしても、実行中スレッドが Cooperative であれば ISR 出口では切替が行われず、元の Cooperative スレッドへ戻ります。
3. **Preemptive（プリエンプティブ型）優先度帯（非負値：`0` 〜 `CONFIG_NUM_PREEMPT_PRIORITIES - 1`、既定 `0` 〜 `14`）**:
   `K_PRIO_PREEMPT(x)` マクロで指定します。サンプルアプリ [app/src/main.c](../../app/src/main.c) の `main` スレッド（既定優先度 `CONFIG_MAIN_THREAD_PRIORITY=0`）と `worker` スレッド（優先度 `5`）はいずれもこの領域に属します。Preemptive スレッド実行中に、より数値の小さい（高優先度の）スレッドが Ready になると、即座にプリエンプション（実行権の強制奪取）が発生します。
4. **Idle スレッド（最下位優先度：`K_IDLE_PRIO`）**:
   Preemptive 帯の直下（既定構成では優先度 `15`、システム上もっとも大きい数値）に配置されます。他に実行可能なスレッドが 1 つも存在しないときにのみ選択されます。

### `k_sched_lock()` / `k_sched_unlock()` による一時的プリエンプション抑止

Preemptive スレッドが短いクリティカルセクションを保護したい場合、割込み全体を禁止する `irq_lock()` を使うと割込みレイテンシが悪化します。代わりに **`k_sched_lock()`** を呼ぶと、自スレッドの `base.sched_locked` カウンタがインクリメントされ、**割込みは許可したまま他スレッドへのプリエンプションだけを一時的に抑止**できます（一時的に Cooperative スレッドのように振る舞います）。対応する **`k_sched_unlock()`** でカウンタが 0 に戻ると、ロック中に Ready になっていた高優先度スレッドがあればその場で再スケジュールが走ります。なお、`k_sched_lock()` 状態のままブロッキング API を呼ぶと、待機に入る際にロック状態が解除される仕様（かつ設計上は避けるべきパターン）である点に注意してください。

### タイムスライシング（`CONFIG_TIMESLICING`）

同じ Preemptive 優先度を持つ複数のスレッドが Ready Queue に並んでいる場合、デフォルト構成（`CONFIG_TIMESLICING=n`）では**先頭のスレッドが自ら手放すまで同優先度の他スレッドへは切り替わりません**。均等に CPU 時間を分け合いたい場合は `CONFIG_TIMESLICING=y` を有効にし、次の 2 パラメータを設定します。

- `CONFIG_TIMESLICE_SIZE`: 1 スレッドに連続付与する時間片（ミリ秒）。
- `CONFIG_TIMESLICE_PRIORITY`: タイムスライシングを適用する最上位の優先度値（この数値**以上**＝同優先度または低優先度の Preemptive スレッドのみ対象。負値の Cooperative スレッドには適用されません）。

タイムスライスが満了すると、タイマ割込みハンドラ内で `z_time_slice()`（`kernel/timeslicing.c`）が現在スレッドを同優先度キューの末尾へ移動し、再スケジュールを要求します。

---

## 7.5 Ready Queue の 3 実装徹底比較（`kernel/sched.c`）

Zephyr は極小 MCU（RAM 数 KB）から多数のスレッドを抱えるハイエンド組み込み機器まで単一コードベースで対応するため、Ready Queue のデータ構造を Kconfig で **3 種類からコンパイル時選択**できます（[`kernel/sched.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c)）。

> **Zephyr v4.3.0 における Kconfig シンボル名の注意点**
>
> 単純連結リスト実装は歴史的に `CONFIG_SCHED_DUMB` と呼ばれてきましたが、Zephyr v4.2 以降で **`CONFIG_SCHED_SIMPLE`** へ改名されました。Zephyr v4.3.0 では `CONFIG_SCHED_SIMPLE` が正式シンボルであり、`CONFIG_SCHED_DUMB` は移行期の非推奨エイリアスとして残存しています（Wait Queue 側の `CONFIG_WAITQ_SIMPLE` / `CONFIG_WAITQ_DUMB` も同様）。既存記事や古い `.config` を読む際は同一の実装と解釈してください。

| 項目 | `CONFIG_SCHED_SIMPLE`（旧 `CONFIG_SCHED_DUMB`） | `CONFIG_SCHED_SCALABLE` | `CONFIG_SCHED_MULTIQ` |
|---|---|---|---|
| 内部データ構造 | 単一の優先度順双方向連結リスト（`sys_dlist_t`） | 赤黒木（Red-Black Tree：`_priq_rb`） | 優先度別双方向連結リスト配列 + ビットマスク（`_priq_mq`） |
| 挿入計算量（`add`） | **$O(N)$**（先頭から優先度比較で線形走査し挿入位置を決定） | **$O(\log N)$**（平衡二分探索木への挿入・回転） | **$O(1)$**（優先度からバケット添字を直接計算し末尾へ追加） |
| 削除計算量（`remove`） | **$O(1)$**（双方向リンクの前後ポインタ張り替えのみ） | **$O(\log N)$**（木からの削除・再平衡） | **$O(1)$**（バケットから削除し、空ならビットマスクをクリア） |
| 最優先取得（`best`） | **$O(1)$**（リスト先頭ノードを返すだけ） | **$O(\log N)$**（`rb_get_min()` が `root` から最左端へ辿る。なお `CONFIG_SMP=n` の切替時 $O(1)$ 参照は `_kernel.ready_q.cache` による） | **$O(1)$**（ビットマスクに対し `CLZ`/先頭ビット検索命令で最上位バケット取得） |
| ROM コードサイズ | **最小**（基準。赤黒木コードを持たない） | 大（約 +1〜2 KB 程度の木操作コード増） | 小〜中（バケット配列操作とビット検索のみ） |
| RAM オーバーヘッド | **最小**（リストヘッド 1 個分＝ポインタ 2 個） | 小（木ルート + 各 TCB 内の `rbnode`） | 中（優先度総数分のリストヘッド配列：32 優先度で 32×2 ポインタ） |
| 推奨スレッド数・用途 | 同時 Ready スレッド数が少数（目安 3〜5 個以下）の超小型システム（**既定値**） | 同時 Ready スレッド数が多数（20 個超）、または `CONFIG_SCHED_DEADLINE`（EDF）利用時 | 優先度数が 32 以下で、多数のスレッドに対し厳密な $O(1)$ 応答が欲しいリアルタイム用途 |

3 つのデータ構造のメモリ上の連結イメージを対比すると、計算量と RAM コストのトレードオフが一目で理解できます。

```text
[1] CONFIG_SCHED_SIMPLE (_priq_simple: 優先度昇順の双方向連結リスト)
  runq.head <==> [prio 0: main] <==> [prio 5: worker] <==> [prio 8: log] <==> (tail)
  ※ 先頭が常に最優先 (best = O(1))。挿入は先頭から走査するため O(N)。

[2] CONFIG_SCHED_SCALABLE (_priq_rb: 赤黒木 struct rbtree)
  runq.lessthan_fn により優先度順を維持 (struct rbtree に最左端キャッシュポインタはない):
              [prio 5: worker] (Black)
               /                    \
    [prio 0: main] (Red)      [prio 8: log] (Red)
      ^-- rb_get_min() は root から最左端へ辿るため best = O(log N)、挿入/削除 = O(log N)
          (※ CONFIG_SMP=n のコンテキストスイッチ時 O(1) 参照は _kernel.ready_q.cache が担う)

[3] CONFIG_SCHED_MULTIQ (_priq_mq: 優先度別バケット配列 + ビットマスク)
  bitmask: [ ... 0 0 1 0 0 0 0 1 0 ... ]  <-- CLZ/先頭ビット探索で O(1) で最上位添字を取得
                     |         |
  queues[prio 0] --> [main]    |
  queues[prio 5] ------------> [worker_a] <==> [worker_b]  (同優先度は FIFO 連結)
```

### `_kernel.ready_q.cache` による $O(1)$ 最優先候補参照

非 SMP 構成（`CONFIG_SMP=n`）では、コンテキストスイッチのホットパス（特に Cortex-M33 の `z_arm_pendsv` アセンブリルーチン）から複雑な C 言語のキュー探索関数を呼び出すコストを避けるため、カーネルは **`_kernel.ready_q.cache`** というポインタを常に最新に維持します。

`z_ready_thread()` や `z_unready_thread()` が Ready Queue を更新するたびに、`update_cache()` が内部で次の最優先スレッド（`next_up()` の結果。Ready Queue が空なら `idle_thread`）を計算して `_kernel.ready_q.cache` へ書き戻します。これにより、アセンブリ実装のコンテキストスイッチ層は `_kernel.ready_q.cache` を 1 命令でロードするだけで、Ready Queue が `SIMPLE` / `SCALABLE` / `MULTIQ` のどれであっても $O(1)$ かつコード変更なしで次スレッドを取得できます。

---

## 7.6 `z_ready_thread` / `z_unready_thread` / `z_reschedule` と Idle スレッドの責務分離

スケジューラの中核 API（[`kernel/sched.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c)）を読むと、**「キュー操作」と「切替実行」が厳密に分離されている**ことが分かります。

1. **`z_ready_thread(struct k_thread *thread)`**:
   指定スレッドの阻害ビットがすべて 0 であることを確認し、Ready Queue へ追加して `_THREAD_QUEUED` ビットを立て、`update_cache()` を更新します。**この関数自体はコンテキストスイッチを起こしません。**
2. **`z_unready_thread(struct k_thread *thread)`**:
   指定スレッドを Ready Queue から外して `_THREAD_QUEUED` ビットを落とし、`update_cache()` を更新します。待機状態に入る直前や終了時に呼ばれます。
3. **`z_reschedule(struct k_spinlock *lock, k_spinlock_key_t key)`**（および `z_reschedule_irqlock()`）:
   現在の実行コンテキストが割込み内（`arch_is_in_isr()`）でないか、また `_kernel.ready_q.cache != _current` かつ現在スレッドがプリエンプト可能かを判定します。切替が必要と判断した場合にのみ、`z_swap()`（[第8章](ch08-context-switch.md)）を呼び出して実際のコンテキストスイッチを実行します。逆に、現在のスレッドより低い優先度のスレッドを `z_ready_thread()` で起こした直後の `z_reschedule()` は、スピンロックを解放してそのまま呼び出し元へ戻ります。

### Idle スレッド（`kernel/idle.c`）と `wfi` 命令による省電力待機

すべてのユーザースレッドが `PENDING` や `SLEEPING` に入り、Ready Queue が空になると、スケジューラは各 CPU に 1 つずつ用意された **Idle スレッド**（`z_idle_threads[0]`）を選択します。Idle スレッドの実体は [`kernel/idle.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/idle.c) の `idle()` 関数にあり、本質的には次の無限ループを実行しています。

- `CONFIG_PM=y`（システム電源管理有効時）: 次回タイムアウトまでの残りティック数（`z_get_next_timeout_expiry()`）を調べ、SoC 固有の省電力状態（Sleep / Deep Sleep 等）へ遷移可能なら `pm_system_suspend(ticks)` を呼び出します。
- `CONFIG_PM=n`（標準の `qemu_riscv64` / `mps2/an521/cpu0` / 試作 `fpb_ra4e2` 等）: `k_cpu_idle()` → アーキテクチャ固有の **`arch_cpu_idle()`** を呼び出します。

| 比較項目 | RV64 (`qemu_riscv64`) | Cortex-M33 (`mps2/an521/cpu0` / `fpb_ra4e2`) |
|---|---|---|
| `arch_cpu_idle()` 実装場所 | `arch/riscv/core/cpu_idle.c` | `arch/arm/core/cortex_m/cpu_idle.c` |
| CPU 停止命令 | **`wfi`**（Wait For Interrupt） | **`wfi`**（Wait For Interrupt） |
| 割込み解除と待機の順序 | `mstatus.MIE` を有効化（`irq_unlock`）して `wfi` を実行 | `cpsie i` / `BASEPRI=0` 解除と `dsb`/`isb` の前後制御を行い `wfi` を実行 |
| 復帰トリガ | CLINT タイマ割込み（MTI）や PLIC 外部割込みで即座に次命令へ進み Trap 突入 | SysTick や NVIC 外部割込み（`PRIMASK=1` でも保留割込みでウェイクアップ可能） |
| Ready Queue 連携方式 | `CONFIG_USE_SWITCH=y`（`z_get_next_switch_handle`） | `CONFIG_USE_SWITCH=n`（`_kernel.ready_q.cache` を PendSV で参照） |

このように Idle スレッドを「特別な例外状態」ではなく**最下位優先度の通常スレッド**として設計することで、スケジューラは「実行すべきスレッドが 1 つもない（`NULL` になる）」というコーナーケースを一切持たずに済みます。

---

## 7.7 `app/src/main.c` の 1 周期紙上トレースと SMP 拡張への設計境界

ここまでの知識を統合し、[app/src/main.c](../../app/src/main.c) の 1 周期（約 1000 ms）をソースコード根拠に基づき紙上でトレースします（`CONFIG_MAIN_THREAD_PRIORITY=0`、`WORKER_PRIORITY=5`、`K_IDLE_PRIO=15`、`CONFIG_SMP=n` を前提とした**ソース根拠に基づく予測トレース**です）。

| # | 発生イベント（実行主体） | `main` (prio 0) 状態 | `worker` (prio 5) 状態 | `idle` (prio 15) 状態 | `_kernel.cpus[0].current` (Before → After) | `_kernel.ready_q.cache` | 切替発生の理由 |
|---|---|---|---|---|---|---|---|
| 1 | `main()` 開始・バナー出力 | `RUNNING` (0x80) | `QUEUED` (0x80) | 待機 (0x00) | `main` → `main` | `main` | `main`(0) が `worker`(5) より高優先度のため継続 |
| 2 | `main` が `k_sleep(K_MSEC(1000))` 呼出し | `SLEEPING` (0x04) | `RUNNING` (0x80) | 待機 (0x00) | `main` → **`worker`** | `worker` | `main` が unready 化され、次点の `worker` へ協調切替 |
| 3 | `worker` が空の `work_ready` へ `k_sem_take(K_FOREVER)` | `SLEEPING` (0x04) | `PENDING` (0x02) | `RUNNING` (0x00) | `worker` → **`idle`** | `idle` | `worker` が Wait Queue に入り、Ready Queue が空になり `idle` へ |
| 4 | 1000 ms 経過（タイマ ISR: `sys_clock_announce`） | `QUEUED`→`RUNNING` (0x80) | `PENDING` (0x02) | 待機 (0x00) | `idle` → **`main`** | `main` | タイムアウト満了で `z_ready_thread(main)`。ISR 出口で `idle` をプリエンプト |
| 5 | `main` が `k_sem_give(&work_ready)` 呼出し | `RUNNING` (0x80) | `QUEUED` (0x80) | 待機 (0x00) | `main` → **`main`**（不変） | `main` | `worker` は `PENDING` 解除→`QUEUED` になるが、優先度 5 > 0 なので **`main` が継続** |
| 6 | `main` が次周期の `k_sleep(K_MSEC(1000))` 呼出し | `SLEEPING` (0x04) | `RUNNING` (0x80) | 待機 (0x00) | `main` → **`worker`** | `worker` | `main` が眠った瞬間に初めて `worker` が走り `printk` 実行 |
| 7 | `worker` がループ先頭で再び `k_sem_take(K_FOREVER)` | `SLEEPING` (0x04) | `PENDING` (0x02) | `RUNNING` (0x00) | `worker` → **`idle`** | `idle` | `work_ready` は既にカウント 0 のため即ブロックし `idle` へ戻る |

ステップ 5 に注目してください。**`k_sem_give()` を呼んだ瞬間に `worker` へ切り替わるわけではない**という事実が、優先度駆動プリエンプティブスケジューラの核心です。`main`（優先度 0）は `worker`（優先度 5）より優先度が高いため、`k_sem_give()` 内部の `z_reschedule()` は切替不要と判断してそのまま `main` に戻ります。実際に `worker` が動くのは、ステップ 6 で `main` が `k_sleep()` により自ら CPU を手放した瞬間です。

### SMP（`CONFIG_SMP=y`）へ拡張する際の設計境界

[app/prj.conf](../../app/prj.conf) では `CONFIG_SMP=n`（単一コア：UP）としていますが、マルチコア SoC（例：デュアルコア RV64 や Cortex-M マルチコア構成）で `CONFIG_SMP=y` を有効にすると、スケジューラの内部設計には次の 4 つの明確な境界が現れます。

1. **排他制御の強化（`_sched_spinlock`）**: UP 構成では自コアの割込み禁止（`irq_lock`）だけでスケジューラデータ構造を守れますが、SMP 構成では他コアが同時に Ready Queue へアクセスするため、グローバルなスピンロック **`_sched_spinlock`**（チケットスピンロック等）の取得が必須になります。
2. **CPU ごとの `current` と `ready_q.cache` の廃止**: `_kernel.cpus[cpu_id].current` がコア数分存在し、実行中スレッドは Ready Queue から必ず取り外されます。また「単一の最優先候補」という概念が成立しなくなるため、`_kernel.ready_q.cache` は使われず、ディスパッチ時に都度 `next_up()` で当該コアが実行可能な最優先スレッドを選びます。
3. **CPU アフィニティ（`CONFIG_SCHED_CPU_MASK`）**: 各スレッドの `base.cpu_mask` ビットマスクにより「どの CPU コアでの実行を許可するか」を制限できます。特定コアに直結した周辺ペリフェラルやキャッシュ局所性を活かす際に用います。
4. **IPI（Inter-Processor Interrupt）による再スケジュール通知**: コア 0 が高優先度スレッドを `z_ready_thread()` で起こした際、現在もっとも低優先度のスレッドを走らせているのがコア 1 である場合、コア 0 は **`arch_sched_broadcast_ipi()`**（RV64 では CLINT の MSIP ソフトウェア割込み等）を発行してコア 1 に割込みを掛け、コア 1 側で再スケジュールを実行させます。

---

## 7.8 よくあるスケジューリングの落とし穴と設計上の注意点

実務の組み込み開発や BSP ポーティングにおいて、スケジューラの仕様誤認から頻発する代表的な 4 つの落とし穴を整理します。

1. **Cooperative スレッドによる CPU 飢餓（Starvation）**:
   負の優先度（例：`-1`）を与えたスレッドの中で、待機なしにポーリングループ（`while (!reg_ready) {}`）や重い演算を行うと、優先度 `0` の `main` を含むすべての Preemptive スレッドと他の Cooperative スレッドが一切実行できなくなります。Cooperative スレッドでは必ずブロッキング待機か明示的な `k_yield()` を挟み、計算時間の上限を見積もる必要があります。
2. **優先度数値の大小誤認（他 RTOS からの移行罠）**:
   FreeRTOS では「数値が大きいほど高優先度」ですが、Zephyr は POSIX / 伝統的リアルタイム OS と同様に**「数値が小さいほど高優先度」**です。さらに負値が Cooperative という独自規約があるため、生の整数リテラルを直書きせず、可能な限り `K_PRIO_COOP(n)` / `K_PRIO_PREEMPT(n)` マクロで意図を明示する習慣が安全です。
3. **スタックオーバーフローによる静かなメモリ破壊**:
   `K_THREAD_DEFINE` の `stack_size` が不足すると、スタックが低位アドレス方向へ溢れて隣接するグローバル変数や他スレッドの TCB を破壊し、無関係な場所で HardFault や Trap が発生します。開発時は `CONFIG_THREAD_ANALYZER=y` / `CONFIG_INIT_STACKS=y` で未使用スタックのウォーターマークを計測し、Cortex-M33 では `CONFIG_HW_STACK_PROTECTION=y`（`PSPLIM` によるハードウェア検知）、RV64 では `CONFIG_PMP_STACK_GUARD=y` の併用を検討します。
4. **タイムスライシングへの誤った期待**:
   「同じ優先度のスレッドを 2 つ作れば自動で交互に動くはず」という思い込みは危険です。既定では `CONFIG_TIMESLICING=n` であるため、一方がブロックしない限りもう一方は永久に実行されません。また `CONFIG_TIMESLICING=y` にしても、Cooperative 帯や `CONFIG_TIMESLICE_PRIORITY` より高優先度のスレッドには適用されません。

---

## 7.9 観察レシピ・演習問題・参照ソース

### `.config` と GDB によるスケジューラ観察レシピ

まずビルド済みの `.config` から、スケジューラのコンパイル時選択を確認します（以下はコマンド例であり、実際の出力は各ターゲットのビルド生成物で確認してください）。

```bash
# RV64 ターゲットのスケジューラ関連設定を確認
grep -E 'CONFIG_(MAIN_THREAD_PRIORITY|NUM_COOP_PRIORITIES|NUM_PREEMPT_PRIORITIES|NUM_METAIRQ_PRIORITIES|SCHED_SIMPLE|SCHED_DUMB|SCHED_SCALABLE|SCHED_MULTIQ|TIMESLICING|SMP)=' build/rv64/zephyr/.config

# Cortex-M33 QEMU ターゲットでも比較
grep -E 'CONFIG_(MAIN_THREAD_PRIORITY|NUM_COOP_PRIORITIES|NUM_PREEMPT_PRIORITIES|SCHED_SIMPLE|SCHED_SCALABLE|SCHED_MULTIQ|TIMESLICING|SMP)=' build/cm33/zephyr/.config
```

次に、リポジトリ付属の [scripts/lab.sh](../../scripts/lab.sh) を使い、端末 1 で `./scripts/lab.sh debugserver rv64`（または `cm33`）、端末 2 で `./scripts/lab.sh gdb rv64` を起動します。GDB は自動的に `break main` を設定するため、`continue` で `main` 入口に停止させた後、次のコマンドを実行します。

```gdb
# 1. main 開始直後のカーネル状態を確認
p _kernel.cpus[0].current
p _kernel.ready_q.cache
p _kernel.cpus[0].current->base.prio
p/x _kernel.cpus[0].current->base.thread_state

# 2. 静的定義された worker_id の TCB 状態を確認
p worker_id
p worker_id->base.prio
p/x worker_id->base.thread_state
p/x worker_id->stack_info

# 3. worker エントリにブレークポイントを張り、main が k_sleep した後に停止
break worker
continue
p _kernel.cpus[0].current
p/x _kernel.cpus[0].current->base.thread_state
```

> **予測値と実測の区別**
>
> - **実測済み事実（[docs/validation.md](../validation.md) より）**: `qemu_riscv64`（RAM 51,104 B、`main` 0x800003f8）および `mps2/an521/cpu0`（FLASH 26,944 B / RAM 7,400 B、`main` 0x100001e0）で GDB により `main` への停止と `main`/`worker` の反復出力を確認済みです。
> - **ソース根拠に基づく予測値（上記 GDB 観察項目の期待値・今回未実測）**: `main` 停止時点では `_kernel.cpus[0].current->base.prio == 0`、`_kernel.cpus[0].current->base.thread_state == 0x80`（`CONFIG_SMP=n` では実行中の通常スレッドも Ready Queue に留まるため `_THREAD_QUEUED`）、`worker_id->base.prio == 5`、`worker_id->base.thread_state == 0x80`（`_THREAD_QUEUED`）が予測されます。`worker` 停止時点では `_kernel.cpus[0].current == worker_id` かつ `_kernel.cpus[0].current->base.thread_state == 0x80` となり、`main` 側の `thread_state` には `0x04`（`_THREAD_SLEEPING`）が立っていることが予測されます。

### 章末演習問題

1. **優先度変更の影響予測**: [app/src/main.c](../../app/src/main.c) の `WORKER_PRIORITY` を `5` から `-1`（Cooperative）に変更した場合、起動直後および `k_sem_give(&work_ready)` の瞬間の実行順序はどう変化するでしょうか？また、その後システムはデッドロックしますか？
2. **`thread_state` ビットの読解**: GDB で確認したあるスレッドの `base.thread_state` が `0x12` でした。このスレッドは現在どのような状態にあり、Ready Queue に戻るためには何が必要ですか？
3. **Ready Queue 実装の選定**: RAM が 16 KB の小型 Cortex-M33 システムで常駐スレッドが 4 本（`main`, `sensor`, `ble_tx`, `idle`）の場合と、通信・制御タスクが 40 本同時に Ready になり得る高機能コントローラの場合では、`CONFIG_SCHED_SIMPLE` / `CONFIG_SCHED_SCALABLE` / `CONFIG_SCHED_MULTIQ` のどれを選ぶべきでしょうか？理由とともに答えてください。
4. **`z_ready_thread` と `z_reschedule` の分離意義**: なぜ `z_ready_thread()` の内部で即座にコンテキストスイッチを行わず、`z_reschedule()` を分離しているのでしょうか？割込みハンドラ（ISR）や複数スレッド同時起床（例：イベントや条件変数ブロードキャスト）の観点から説明してください。

<details>
<summary>演習問題の解答・解説（クリックして展開）</summary>

1. **解答・解説**:
   `WORKER_PRIORITY` を `-1` にすると、`worker` は `main`（優先度 `0`）より高優先度かつ Cooperative になります。そのため起動直後は `main()` より先に `worker()` が走り始めますが、`worker()` は直後に空のセマフォに対して `k_sem_take(&work_ready, K_FOREVER)` でブロック（`PENDING`）するため、`main()` へ実行権が移り、システムはデッドロックしません。さらに 1 秒後、`main` が `k_sem_give(&work_ready)` を呼んだ瞬間、今度は `worker`（`-1`）の方が `main`（`0`）より高優先度であるため、**`k_sem_give()` 内の `z_reschedule()` で即座に `main` がプリエンプトされて `worker` へ切り替わります**（元の優先度 `5` のときと切替タイミングが変わります）。
2. **解答・解説**:
   `0x12 = 0x02 | 0x10` であり、**`_THREAD_PENDING`（bit 1）と `_THREAD_SUSPENDED`（bit 4）の両方**が立っています。つまり、カーネルオブジェクト（セマフォ等）を待機中であると同時に、`k_thread_suspend()` で一時停止もされている状態です。Ready Queue に戻るには、**待機中のオブジェクトが解放（またはタイムアウト）されて `_THREAD_PENDING` が消え、かつ `k_thread_resume()` が呼ばれて `_THREAD_SUSPENDED` も消える**という 2 つの条件を両方満たす必要があります。
3. **解答・解説**:
   常駐 4 本・RAM 16 KB の小型システムでは、探索長 $N$ が最大でも 3〜4 要素と極小であり、赤黒木コードや優先度配列 RAM のオーバーヘッドを避けられる **`CONFIG_SCHED_SIMPLE`**（旧 `CONFIG_SCHED_DUMB`）が最適です。一方、40 本が同時に Ready になり得るシステムでは、`SIMPLE` の $O(N)$ 線形挿入がボトルネックになります。優先度数（例：32 段階以内）に収まり厳密な $O(1)$ 挿入・選択と小さいコードサイズを両立したい場合は **`CONFIG_SCHED_MULTIQ`**、優先度空間が広い・あるいは EDF（`CONFIG_SCHED_DEADLINE`）など動的優先度比較を使う場合は **`CONFIG_SCHED_SCALABLE`**（赤黒木 $O(\log N)$）を選定します。
4. **解答・解説**:
   理由は 2 つあります。第 1 に、ISR コンテキストでは `z_ready_thread()` でスレッドを Ready Queue に入れることはできても、ISR 途中で直接スレッドへ切り替えることはできず、ISR 出口の統一パス（RV64 の `_isr_wrapper` や Cortex-M33 の PendSV）に切替を委ねる必要があるためです。第 2 に、複数スレッドを一度に起床させる操作では、全員を `z_ready_thread()` で Ready Queue に登録し終えたあと最後に 1 回だけ `z_reschedule()` を呼ぶことで、途中の不要なコンテキストスイッチやスピンロック再取得を防ぎ、最優先スレッドへ一発で遷移できるためです。

</details>

### 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- 公開 API・静的マクロ: [`include/zephyr/kernel.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h)
- TCB・`_kernel`・状態ビット定義: [`include/zephyr/kernel_structs.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel_structs.h)
- 静的スレッド初期化: [`kernel/init.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c)
- スレッド生成・共通設定: [`kernel/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/thread.c), [`lib/os/thread_entry.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/thread_entry.c)
- スケジューラ・Ready Queue・Idle: [`kernel/sched.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c), [`kernel/include/ksched.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/ksched.h), [`kernel/idle.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/idle.c), [`kernel/timeslicing.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timeslicing.c)
- サンプルアプリ・設定: [app/src/main.c](../../app/src/main.c), [app/prj.conf](../../app/prj.conf)
- **検証ステータス**: 構造体定義・状態ビット・スケジューラ処理フローは **ソース確認済み（Zephyr v4.3.0）**。ビルド・起動・`main` 停止・反復出力は [docs/validation.md](../validation.md) にて実測済み。第 7.7 節の 1 周期トレース表および第 7.9 節の `worker_id` 内部フィールド観察値は**ソース根拠に基づく予測値（今回未実測）**です。

---

[前章: 第6章 例外・割込みアーキテクチャ — NVIC と RISC-V Trap 徹底比較](ch06-exceptions-interrupts.md) | [目次](README.md) | [次章: 第8章 タスクスイッチ（コンテキストスイッチ）完全解説](ch08-context-switch.md)
