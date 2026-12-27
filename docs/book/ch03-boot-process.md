# 第3章 ブートプロセス徹底解剖 — リセットから `main()` まで

## 本章で学ぶこと・なぜ重要か

本書のサンプルアプリケーション [app/src/main.c](../../app/src/main.c) を開くと、`main()` 関数の先頭でいきなり `printk("architecture lab: main\n");` を呼び出し、直後から `k_sleep(K_MSEC(1000))` や `k_sem_give(&work_ready)` といった RTOS API を何の初期化手続きも書かずに使用しています。しかも `K_THREAD_DEFINE(worker_id, ...)` で定義した `worker` スレッドは、`main()` が明示的に生成関数を呼ばなくても自動的に起動し、`k_sem_take(&work_ready, K_FOREVER)` でセマフォを待ち受けます。

ベアメタル開発に慣れた BSP / 組み込みエンジニアなら、ここで当然の疑問が浮かぶはずです。

- 電源投入やリセット直後、CPU はどのアドレスから命令を取り出し、どのメモリをスタックとして使うのか。
- `.bss` のゼロクリアや `.data` の Flash → RAM コピーは誰がいつ実行しているのか。
- UART コンソールやシステムタイマ、割込みコントローラは `main()` の前にどのような順序で初期化されるのか。
- 「まだスケジューラもスレッドも存在しない単一実行流」から、「複数スレッドが優先度に従って切り替わるマルチスレッド世界」へ、どの瞬間にどう移行するのか。

ブートシーケンスの理解は、BSP 移植・ブートローダ統合（MCUboot / TF-M）・クロックやピン初期化の不具合調査・起動直後の HardFault やハングの解析に直結します。本章では **Zephyr v4.3.0** の実ソースコードを起点に、**Arm Cortex-M33（Armv8-M Mainline）** と **RISC-V 64（RV64GC）** の両アーキテクチャがハードウェアリセットから共通カーネルへ合流し、`main()` に到達するまでの全工程を、命令レベル・レジスタレベル・スタックレイアウトレベルで徹底解剖します。

---

## 3.1 ブートの全体アーキテクチャと 4 つのフェーズ

Zephyr の起動処理は、**コンパイル時・リンク時に確定する静的構造**（ベクタテーブル、リンカセクション配列、スタック領域シンボル）と、**実行時に CPU が段階的に前提条件を積み上げる 4 つのフェーズ**に分けて捉えると見通しが良くなります。

1. **Phase 0（ハードウェアリセット）**: CPU コア仕様が規定する最小限の初期状態ロード。Cortex-M33 は例外ベクタテーブル先頭 2 ワードから初期 `MSP` と初期 `PC` を自動ロードし、RV64（QEMU `virt`）はリセット PC（`0x1000` の内蔵 Boot ROM）から命令フェッチを開始して DRAM 先頭（`0x80000000`）の Zephyr イメージへ遷移します。
2. **Phase 1（アセンブリ極初期起動 / アーキテクチャポート）**: まだ C 言語の実行前提（有効なスタック、`.bss`/`.data`、大域ポインタ、安全化された例外環境）が整っていない状態で、最小限のレジスタ初期化・ブートコア選別・スタック設定を行い、`z_prep_c()` へ制御を渡します。
3. **Phase 2（C ランタイム準備 / アーキテクチャポート）**: `z_prep_c()` が `.bss` ゼロ化、XIP 構成時の `.data` コピー、ベクタテーブル再配置（ARM の `SCB->VTOR`）、割込みコントローラ基盤の初期化を完了させ、共通カーネルの入口 `z_cstart()` を呼び出します。
4. **Phase 3（共通カーネル初期化とマルチスレッド移行 / 共通カーネル）**: `kernel/init.c` の `z_cstart()` が `EARLY` → `PRE_KERNEL_1` → `PRE_KERNEL_2` の各初期化レベルを順に実行したのち、`prepare_multithreading()` で `main` スレッドと `idle` スレッドを構築して最初のコンテキストスイッチを行います。以降は `main` スレッド上の `bg_thread_main()` として `POST_KERNEL` → `APPLICATION` → 静的スレッド起動（`z_init_static_threads()`）を経て、ようやくアプリケーションの `main()` に到達します。

```mermaid
flowchart TD
    subgraph M33["Cortex-M33 起動経路 (arch/arm/core/cortex_m/)"]
        M0["Phase 0: HW リセット - ベクタ先頭2ワード自動ロード"]
        M1["Phase 1: z_arm_reset (reset.S) - CONTROL/SPLIM 初期化・PSP 切替"]
        M2["Phase 2: z_prep_c (prep_c.c) - VTOR・BSS/DATA・割込み初期化"]
        M0 --> M1 --> M2
    end

    subgraph RV64["RISC-V 64 起動経路 (arch/riscv/core/)"]
        R0["Phase 0: HW リセット - PC=0x1000 Boot ROM から 0x80000000 へ"]
        R1["Phase 1: __reset / __initialize (reset.S) - gp・mtvec・hart 選別・sp 設定"]
        R2["Phase 2: z_prep_c (prep_c.c) - BSS ゼロ化・DATA 準備"]
        R0 --> R1 --> R2
    end

    subgraph COMMON["Phase 3: 共通カーネル初期化 (kernel/init.c)"]
        C1["z_cstart() - EARLY / arch_kernel_init / dummy thread"]
        C2["PRE_KERNEL_1 / PRE_KERNEL_2 (単一実行流・ブロッキング不可)"]
        C3["prepare_multithreading() - main/idle 生成・初回スイッチ"]
        C4["bg_thread_main() - POST_KERNEL / APPLICATION"]
        C5["z_init_static_threads() - worker_id 起動"]
        C6["アプリケーション main() 到達"]
        C1 --> C2 --> C3 --> C4 --> C5 --> C6
    end

    M2 --> C1
    R2 --> C1
```

ここで重要なのは **層ごとの責務分離** です。下表のとおり、共通カーネル（`kernel/init.c`）は CPU のレジスタ名やベクタテーブル形式を一切知らず、アーキテクチャポートが「C 関数とスタックが安全に使える状態」まで整えてから合流します。

| 層 | 代表ファイル（Zephyr v4.3.0） | ブート時の主な責務 |
|---|---|---|
| **ハードウェア** | CPU 仕様書（Armv8-M / RISC-V Priv Spec） | リセット直後の PC/SP 初期化、特権モード設定、割込み初期マスク |
| **アーキテクチャポート** | `arch/arm/core/cortex_m/{vector_table.S,reset.S,prep_c.c}` / `arch/riscv/core/{reset.S,prep_c.c}` | 極初期レジスタ初期化、スタック切替、`.bss`/`.data` 準備、例外ベクタ・FPU 設定 |
| **SoC 層** | `soc/<vendor>/<family>/...` | `soc_reset_hook()`（ウォッチドッグ停止等）、`soc_early_init_hook()`、クロック/電源初期化 |
| **ボード層** | `boards/<vendor>/<board>/...` | `board_early_init_hook()`、ピン配線・ボード固有ハードウェア初期化 |
| **共通カーネル** | `kernel/init.c`, `kernel/device.c`, `kernel/sched.c` | `z_cstart()`、`SYS_INIT` レベル巡回、デバイス初期化、マルチスレッド移行 |
| **ドライバ層** | `drivers/serial/`, `drivers/timer/`, `drivers/console/` | `PRE_KERNEL_1/2` や `POST_KERNEL` に登録された `init` 関数の実行 |
| **アプリケーション** | [app/src/main.c](../../app/src/main.c) | 静的オブジェクト定義（`K_THREAD_DEFINE`, `K_SEM_DEFINE`）と `main()` 本体 |

---

## 3.2 Cortex-M33 のハードウェアリセットとアセンブリ起動完全トレース

Arm Cortex-M33（Armv8-M Mainline）は、従来の Armv7-A や RISC-V と異なり、**リセット直後の最初の命令実行より前に、ハードウェア自身がメモリから例外ベクタテーブルの先頭 2 ワードを読み取る**アーキテクチャを採用しています。

### 3.2.1 例外ベクタテーブル (`vector_table.S`) とハードウェア自動ロード

Zephyr v4.3.0 の `arch/arm/core/cortex_m/vector_table.S` は、リンク時にフラッシュ（またはブートイメージ）先頭の `.exc_vector_table` セクションへ配置される例外ベクタテーブル `_vector_table` を定義します。

```text
例外ベクタテーブル (_vector_table、通常 Flash 先頭 / VTOR 基準)
オフセット   サイズ   格納内容 (Zephyr v4.3.0)                              ハードウェアの扱い
+0x0000      4 B     z_main_stack + CONFIG_MAIN_STACK_SIZE                 リセット時に MSP へ自動ロード
+0x0004      4 B     z_arm_reset | 1  (Thumb 命令のため bit 0 = 1)         リセット時に PC へ自動ロード (T bit=1)
+0x0008      4 B     z_arm_nmi        (例外番号 2: NMI)                     NMI 発生時に分岐
+0x000C      4 B     z_arm_hard_fault (例外番号 3: HardFault)               HardFault 発生時に分岐
+0x0010      4 B     z_arm_mpu_fault  (例外番号 4: MemManage)               MPU 違反時に分岐
+0x0014      4 B     z_arm_bus_fault  (例外番号 5: BusFault)                バスエラー時に分岐
+0x0018      4 B     z_arm_usage_fault(例外番号 6: UsageFault)              未定義命令・STKOF 等で分岐
+0x001C      4 B     z_arm_secure_fault(例外番号 7: SecureFault, TZ-M 時)   TrustZone セキュリティ違反
 ...
+0x002C      4 B     z_arm_svc        (例外番号 11: SVCall)                 svc 命令で分岐
+0x0038      4 B     z_arm_pendsv     (例外番号 14: PendSV)                 コンテキストスイッチで使用
+0x003C      4 B     sys_clock_isr    (例外番号 15: SysTick, CONFIG_CORTEX_M_SYSTICK=y 時)  システムタイマ割込み
+0x0040〜    4 B×N   外部 IRQ 0 〜 N-1 (_irq_vector_table / _isr_wrapper)   NVIC 外部割込み
```

ここで、**Word 0（初期 `MSP`）が `z_interrupt_stacks` ではなく `z_main_stack + CONFIG_MAIN_STACK_SIZE` に設定されている点**に注目してください（ソース確認済み：`arch/arm/core/cortex_m/vector_table.S`）。これは偶然ではなく意図的な設計です。起動直後に `CONFIG_INIT_STACKS=y` が有効な場合、`z_arm_reset` は割込みスタック `z_interrupt_stacks` 全体を `0xaa` で塗り潰して（`memset` 相当）スタック使用量計測の準備を行います。もし最初から `MSP` が `z_interrupt_stacks` を指していると、自分が今使っているスタックを自分で破壊してしまいます。そこで、ごく短い初期段階だけ `z_main_stack` を仮のブートスタックとして借り、`z_interrupt_stacks` の初期化が終わってから本格的に割込みスタックへ乗り換えるのです。なお、`app/prj.conf` のように `CONFIG_INIT_STACKS=n` の構成であっても、`CONFIG_MULTITHREADING=y` 下の `vector_table.S` は起動経路を一貫させるため同様に `z_main_stack + CONFIG_MAIN_STACK_SIZE` を Word 0 へ配置します。

また、Word 1 の `z_arm_reset` の最下位ビット（bit 0）は、リンカによって自動的に `1` に設定されます。Armv8-M は Thumb 命令セットのみをサポートするため、CPU は Word 1 の bit 0 をプログラム状態レジスタ `xPSR` の `T` ビット（bit 24）へ取り込み、`PC` には bit 0 を 0 に丸めた偶数アドレスをセットします。もし手書きテーブルなどで bit 0 を `0` にしてしまうと、最初の命令フェッチで即座に `INVSTATE` による `UsageFault`（有効化前は `HardFault` に格上げ）が発生します。

ハードウェアリセット直後（`z_arm_reset` の 1 命令目を実行する瞬間）の Cortex-M33 の状態は次のとおりです。

| レジスタ / 状態 | リセット直後の値 | 意味 |
|---|---|---|
| `MSP` (Main Stack Pointer) | `*(VTOR + 0x00)` = `z_main_stack + CONFIG_MAIN_STACK_SIZE` | ハードウェアがベクタ先頭から自動ロード。ARM はフル降順スタックのため上限アドレスを指す |
| `PSP` (Process Stack Pointer) | 不定（リセット時 0 または未定義） | まだ未使用。`z_arm_reset` 内で明示設定する |
| `PC` (Program Counter) | `*(VTOR + 0x04) & ~1` = `z_arm_reset` | リセットハンドラの先頭アドレス |
| `LR` (`R14`, Link Register) | `0xFFFFFFFF` | アーキテクチャ仕様上のリセット値（戻り先なし） |
| `CONTROL` | `0x00000000` | Thread mode、特権レベル（`nPRIV=0`）、使用 SP=`MSP`（`SPSEL=0`）、FP 非アクティブ（`FPCA=0`） |
| `PRIMASK` / `BASEPRI` | `0` / `0` | 割込みマスクなし（ハードウェアリセット直後） |
| `MSPLIM` / `PSPLIM` | `0` / `0`（コールドリセット時） | ただしブートローダ経由ジャンプ時は前段の値が残留している可能性がある |

### 3.2.2 `z_arm_reset` (`reset.S`) の命令レベル完全解説

続いて CPU は `arch/arm/core/cortex_m/reset.S` の `z_arm_reset` を実行します。主要な命令シーケンス（Zephyr v4.3.0 構成の代表経路）を追いながら、1 行ごとの意図を解き明かします。

```asm
/* arch/arm/core/cortex_m/reset.S の主要シーケンス（概念抜粋・構成により #if 分岐あり） */
SECTION_SUBSEC_FUNC(TEXT, _reset_section, z_arm_reset)
    /* 1. 割込みロック（BASEPRI または PRIMASK で安全化） */
    /*    CONFIG_INIT_ARCH_HW_AT_BOOT=y の場合、ブートローダ残留状態を完全初期化 */
#if defined(CONFIG_INIT_ARCH_HW_AT_BOOT)
    movs.n  r0, #0
    msr     CONTROL, r0          /* Thread mode / 特権 / MSP 選択 / FPCA=0 へリセット */
    isb                          /* CONTROL 変更を以降の命令フェッチへ確実に反映 */
#if defined(CONFIG_CPU_CORTEX_M_HAS_SPLIM)
    movs.n  r0, #0
    msr     MSPLIM, r0           /* Main Stack 下限ガードを一時解除 (UsageFault 回避) */
    msr     PSPLIM, r0           /* Process Stack 下限ガードを一時解除 */
#endif
#endif

    /* 2. 割込みロック（実行中に未初期化ベクタへ飛ばないよう遮断） */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    cpsid   i                    /* Baseline (Cortex-M0/M0+/M23) は BASEPRI 非搭載のため PRIMASK=1 */
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    movs.n  r0, #_EXC_IRQ_DEFAULT_PRIO
    msr     BASEPRI, r0          /* Mainline (Cortex-M33) は BASEPRI で通常 IRQ を優先度マスク */
#endif

    /* 3. SoC 極初期フック（必要な場合：ウォッチドッグ停止、SRAM 電源投入等） */
#if defined(CONFIG_SOC_RESET_HOOK)
    bl      soc_reset_hook
#endif

    /* 4. 割込みスタックのパターン初期化（CONFIG_INIT_STACKS=y 時） */
#if defined(CONFIG_INIT_STACKS)
    ldr     r0, =z_interrupt_stacks
    ldr     r1, =0xaa
    ldr     r2, =CONFIG_ISR_STACK_SIZE + MPU_GUARD_ALIGN_AND_SIZE
    bl      arch_early_memset    /* 現在は MSP (= z_main_stack) 上なので安全に塗り潰せる */
#endif

    /* 5. PSP を z_interrupt_stacks の頂点へ設定し、Thread mode の SP を MSP → PSP へ切替 */
    ldr     r0, =z_interrupt_stacks
    ldr     r1, =CONFIG_ISR_STACK_SIZE + MPU_GUARD_ALIGN_AND_SIZE
    adds    r0, r0, r1           /* r0 = 割込みスタック最上位アドレス */
    msr     PSP, r0              /* PSP に一時的な起動用スタック（割込みスタック領域）を設定 */

    mrs     r0, CONTROL          /* 現在の CONTROL レジスタ値を r0 へ読出し */
    movs.n  r1, #2               /* bit 1 = CONTROL_SPSEL_Msk (0b0010) */
    orrs    r0, r1               /* SPSEL = 1: Thread mode で PSP を使用する設定 */
    msr     CONTROL, r0          /* CONTROL へ書戻し */
    isb                          /* 以降のスタック操作が確実に PSP を使うようパイプライン同期 */

    /* 6. C ランタイム準備へ遷移（通常戻らない） */
    bl      z_prep_c
```

ここで特に重要な 3 つの設計ポイントを深掘りします。

1. **なぜ `CONFIG_INIT_ARCH_HW_AT_BOOT` で `CONTROL` と `MSPLIM`/`PSPLIM` をゼロクリアするのか**:
   ハードウェアの電源オンリセット直後なら `CONTROL = 0`, `MSPLIM = 0`, `PSPLIM = 0` です。しかし実務の製品では、MCUboot のようなブートローダや TF-M（Trusted Firmware-M）、あるいはデバッガがアプリケーションの `z_arm_reset` へ直接ソフトウェアジャンプする（チェーンロード）構成が一般的です。このときブートローダが `CONTROL.SPSEL = 1` や独自の `MSPLIM`/`PSPLIM`（Armv8-M Mainline で導入されたハードウェア・スタック下限監視レジスタ）を残したままだと、Zephyr が新しいスタックアドレスをセットした瞬間に「現在の SP < SPLIM」と判定され、`UsageFault`（ステータス `CFSR.STKOF = 1`）で即死します。これを防ぐために `MSPLIM`/`PSPLIM` を 0 へ明示クリアしています。
2. **なぜ `msr CONTROL, r0` の直後に必ず `isb` が必要なのか**:
   Cortex-M33 はパイプライン実行を行うため、特殊レジスタ `CONTROL` を書き換えても、すでにフェッチ済みの後続命令が古いスタックポインタ（`MSP`）前提でデコード・実行される恐れがあります。`isb`（Instruction Synchronization Barrier）はパイプラインをフラッシュし、`CONTROL` 変更が確定してから次の命令をフェッチさせる建築上の必須命令です。
3. **なぜわざわざ `PSP` に `z_interrupt_stacks` を割り当てて 3 段階でスタックを切り替えるのか**:
   Armv8-M では **Handler mode（例外・割込み）は必ず `MSP` を使い、Thread mode（通常実行）は `CONTROL.SPSEL` に応じて `MSP` または `PSP` を選びます**。Zephyr の Cortex-M33 起動では、スタックの役割分離を次の **3 段階** で安全に完了させます。
   - **第 1 段階（リセット / `z_arm_reset`）**: ハードウェアがベクタ Word 0 から `MSP = z_main_stack` 上端をロード → `z_arm_reset` が `PSP = z_interrupt_stacks` 上端を設定して `CONTROL.SPSEL = 1` へ切替。これにより、以降の起動処理（`z_prep_c()`〜`prepare_multithreading()`）は `z_main_stack` の外側で実行できます。
   - **第 2 段階（`arch_kernel_init()` → `z_arm_interrupt_stack_setup()`）**: 共通カーネル入口直後の `arch_kernel_init()` 内で `MSP` を `z_interrupt_stacks` 上端へ設定し、`CONFIG_BUILTIN_STACK_GUARD=y` の場合は `MSPLIM` に `z_interrupt_stacks` 下限ガードを設定します。
   - **第 3 段階（`switch_to_main_thread()` → `arch_switch_to_main_thread()`）**: `z_main_thread` の準備完了後、`PSP` を `z_main_stack` へ切り替え（`CONFIG_BUILTIN_STACK_GUARD=y` なら `PSPLIM` も設定）、`MSP = z_interrupt_stacks`（ISR 用）と `PSP = z_main_stack`（Thread 用）という最終分離が成立します。

`CONTROL` レジスタ（32-bit 特殊レジスタ）のビットフィールド定義を整理しておきます。

| ビット位置 | フィールド名 | 値と意味 | ブート中の変化 |
|---|---|---|---|
| bit 0 | `nPRIV` | `0`: Thread mode 特権（Privileged）、`1`: 非特権（Unprivileged） | `0` のまま維持（`CONFIG_USERSPACE` のユーザスレッド切替時のみ `1`） |
| bit 1 | `SPSEL` | `0`: Thread mode で `MSP` 使用、`1`: Thread mode で `PSP` 使用 | リセット時 `0` → `z_arm_reset` で `1` へ変更 |
| bit 2 | `FPCA` | `0`: 浮動小数点コンテキスト非活性、`1`: 活性（Lazy Stacking 対象） | リセット時 `0`（FPU 命令実行時にハードウェアが自動で `1` にセット） |
| bit 3 | `SFPA` | TrustZone-M 構成時、Secure 側の FP コンテキスト活性フラグ | Secure 状態かつ FPU 有効時のみ意味を持つ |
| bits [31:4] | Reserved | 常に 0（書き込み無視） | `0` |

### 3.2.3 Cortex-M33 代表アセンブリ命令・オペランド解説表

| 命令 | オペランドと動作 | `reset.S` での役割 |
|---|---|---|
| `movs.n Rd, #imm` | 16-bit Narrow エンコーディングで即値 `#imm` を `Rd` へ転送し、ステータスフラグ（`N, Z`）を更新 | `r0` へ `0` やビットマスク `#2` をコンパクトにロード |
| `ldr Rd, =symbol` | アセンブラ疑似命令。定数プール（リテラルプール）経由で 32-bit アドレスまたは定数を `Rd` へロード | `z_interrupt_stacks` のアドレスや `CONFIG_ISR_STACK_SIZE` を取得 |
| `adds Rd, Rn, Rm` | `Rd = Rn + Rm` を計算しフラグを更新 | スタック基底アドレスにサイズを加算し、降順スタックの上端を算出 |
| `msr SPEC_REG, Rn` | 汎用レジスタ `Rn` の値を特殊レジスタ（`CONTROL`, `PSP`, `MSP`, `MSPLIM`, `PSPLIM`, `BASEPRI`）へ書込み | スタックポインタ・ガード下限・`CONTROL` 設定、および **Cortex-M33 (`CONFIG_ARMV7_M_ARMV8_M_MAINLINE`) の `BASEPRI = _EXC_IRQ_DEFAULT_PRIO` による初期割込みマスク** |
| `mrs Rd, SPEC_REG` | 特殊レジスタの値を汎用レジスタ `Rd` へ読出し | 現在の `CONTROL` 値を読み出してビット演算（Read-Modify-Write） |
| `orrs Rd, Rm` | `Rd = Rd \| Rm` のビット論理和を実行しフラグを更新 | `CONTROL` の他ビットを壊さず bit 1（`SPSEL`）のみを `1` にセット |
| `cpsid i` | Change Processor State Interrupt Disable。`PRIMASK.PM = 1` にし、NMI/HardFault 以外の全割込みを禁止 | Baseline 構成（`CONFIG_ARMV6_M_ARMV8_M_BASELINE`）での起動初期の割込み遮断（※Cortex-M33 Mainline では上記の `msr BASEPRI, r0` を使用） |
| `isb` | Instruction Synchronization Barrier。パイプラインをフラッシュし、直前のシステムレジスタ変更を後続命令へ確実に反映 | `CONTROL` や `VTOR` 変更直後の必須同期 |
| `dsb` | Data Synchronization Barrier。先行するすべてのメモリアクセスが完了するまで後続命令の実行を待機 | ベクタテーブル書換え・キャッシュ/MPU 操作後のメモリ整合性確保 |
| `bl label` | Branch with Link。次命令アドレス（Thumb bit 0=1 付き）を `LR` に保存して `label` へ分岐 | `soc_reset_hook`、`arch_early_memset`、`z_prep_c` の呼び出し |

---

## 3.3 RISC-V 64 (RV64) のリセットとアセンブリ起動完全トレース

RISC-V は Arm Cortex-M のような「ハードウェアによる固定形式のベクタテーブル自動ロード」を持たず、極めてシンプルな原則に従います。リセット解除後、すべての hart（Hardware Thread：CPU コア／実行スレッドの最小ハードウェア単位）は **Machine mode（M-mode、最高特権）かつ割込み禁止（`mstatus.MIE = 0`）** の状態で、プラットフォーム固有のリセットアドレスから命令実行を開始します。

### 3.3.1 QEMU `virt` のリセットアドレスとメモリマップ

本書で参照する `qemu_riscv64`（QEMU `virt` プラットフォーム）では、起動時に QEMU 内蔵の小さな Boot ROM が先頭で動作し、その後に DRAM 先頭へ配置された Zephyr イメージへ飛びます。これは [docs/validation.md](../validation.md) で実測された「GDB 接続時 `PC = 0x1000`、`__reset = 0x80000018`、`main = 0x800003f8`」というアドレス配置と完全に一致します。

```text
QEMU riscv64 virt 物理アドレス空間と起動時の制御遷移
+----------------------+-----------------------------------------------------------+
| アドレス              | 領域・役割                                                 |
+----------------------+-----------------------------------------------------------+
| 0x0000_1000          | QEMU 内蔵 Boot ROM (MROM)                                 |
|                      |   1. a0 = mhartid (0), a1 = FDT (DTB) アドレスを設定       |
|                      |   2. 0x8000_0000 へジャンプ                                |
+----------------------+-----------------------------------------------------------+
| 0x0200_0000          | CLINT (Core Local Interruptor)                            |
|   +0x4000            |   mtimecmp (hart 0 用比較レジスタ)                         |
|   +0xBFF8            |   mtime    (64-bit フリーランニングカウンタ)               |
+----------------------+-----------------------------------------------------------+
| 0x0C00_0000          | PLIC (Platform-Level Interrupt Controller: 外部割込み)     |
+----------------------+-----------------------------------------------------------+
| 0x1000_0000          | NS16550 UART (コンソール出力用 MMIO レジスタ群)            |
+----------------------+-----------------------------------------------------------+
| 0x8000_0000          | DRAM 開始 (Zephyr イメージロード先: 非 XIP / RAM 実行)     |
|   0x8000_0000付近     |   __start / __reset (arch/riscv/core/reset.S)             |
|   ...                |   .text / .rodata / .data / .bss / z_interrupt_stacks      |
+----------------------+-----------------------------------------------------------+
```

### 3.3.2 `arch/riscv/core/reset.S` の命令レベル完全解説

Zephyr v4.3.0 の `arch/riscv/core/reset.S` では、エントリーシンボル `__start` / `__reset` から `__initialize` へと進み、以下の手順で C ランタイム投入前の環境を組み立てます（ソース確認済み：`arch/riscv/core/reset.S`）。

```asm
/* arch/riscv/core/reset.S の主要シーケンス（概念抜粋・構成により #if 分岐あり） */
SECTION_FUNC(reset, __reset)
    /* 1. 割込み・トラップの一時禁止（ブートローダ経由の再突入でも安全化） */
    csrw    mstatus, zero        /* mstatus.MIE (bit 3) 等をクリアし割込み遮断 */
    csrw    mie, zero            /* 個別割込み許可 (MTIE/MEIE/MSIE) もすべて無効化 */

    /* 2. Global Pointer (gp) の初期化 — 必ず .option norelax で囲む！ */
#ifdef CONFIG_RISCV_GP
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
#endif

    /* 3. 初期トラップベクタ (mtvec) の設定（例外発生時に _isr_wrapper へ飛ぶようにする） */
    la      t0, _isr_wrapper
    csrw    mtvec, t0            /* 下位 2 bit = 00 (Direct mode) */

    /* 4. FPU の初期化（CONFIG_FPU=y 時：mstatus.FS を Initial=01 に設定し fcsr クリア） */
#ifdef CONFIG_FPU
    li      t0, MSTATUS_FS_INIT  /* bits[14:13] = 01 (0x2000) */
    csrs    mstatus, t0
    fscsr   zero                 /* 浮動小数点制御・ステータスレジスタ fcsr を 0 初期化 */
#endif

    /* 5. ブート hart の選別（マルチコア SoC での競合防止） */
SECTION_FUNC(TEXT, __initialize)
    csrr    a0, mhartid          /* 自分が何番目の hart かを CSR から取得 */
    li      t0, CONFIG_RV_BOOT_HART
    beq     a0, t0, boot_first_core

    /* 非ブート hart の経路 */
    j       boot_secondary_core  /* CONFIG_SMP=n なら wfi ループで待機、SMP なら起動信号待ち */

boot_first_core:
    /* 6. スタックポインタ (sp) を割込みスタックの上端へ設定 */
    la      sp, z_interrupt_stacks
    li      t0, CONFIG_ISR_STACK_SIZE
    add     sp, sp, t0           /* RISC-V も降順スタック。16 バイト境界アラインメント準拠 */

    /* 7. C ランタイム準備へ遷移（通常戻らない） */
    call    z_prep_c
```

ここで、RISC-V 固有の極めて重要な技術ポイントを 3 つ押さえておきましょう。

1. **`.option norelax` と `gp`（Global Pointer）の落とし穴**:
   RISC-V ツールチェインでは、よく参照されるグローバル変数へのアクセスを 2 命令（`auipc` + `addi`）から 1 命令（`addi rd, gp, offset`）へ縮める **リンカ緩和（Linker Relaxation, `--relax`）** が既定で有効です。この最適化は「`gp` レジスタがすでにリンカシンボル `__global_pointer$` を指している」ことを前提としています。ところが、`gp` 自身を初期化する `la gp, __global_pointer$` の箇所までリンカが緩和してしまうと、`auipc gp, ...; addi gp, gp, ...` がなんと **`mv gp, gp`（＝何もしない `addi gp, gp, 0`）に最適化されてしまう**のです。これを防ぐため、`.option push` / `.option norelax` / `.option pop` で囲み、この `la` だけは絶対に緩和させず PC 相対アドレッシングで確実に `__global_pointer$` を計算させます。
2. **ブート hart 選別（`mhartid` と `CONFIG_RV_BOOT_HART`）**:
   Cortex-M33 の単一コア MCU と異なり、RISC-V SoC の多くは複数 hart が同時にリセット解除されます。もし全 hart が同時に `.bss` をゼロクリアしたり `z_prep_c()` へ突入したりすると、メモリが即座に破壊されます。そのため Zephyr は `csrr a0, mhartid` で自分の ID を読み、`CONFIG_RV_BOOT_HART`（通常 `0`）と一致する 1 つだけを進め、それ以外は `boot_secondary_core` で待機（`CONFIG_SMP=n` では `wfi` 命令による省電力待機、`CONFIG_SMP=y` ではプライマリからの起動要求待ち）させます。
3. **スタックポインタと `mstatus.FS`**:
   RISC-V 呼び出し規約（RV64 ABI）は、`sp` が常に **16 バイト境界**に整列していることを要求します。Zephyr の `z_interrupt_stacks` と `CONFIG_ISR_STACK_SIZE` はこの整列制約を満たすように配置・加算されます。また `CONFIG_FPU=y` の構成では、`mstatus.FS`（bits[14:13]）が `00`（Off）のままだと最初の浮動小数点命令で **Illegal Instruction 例外（`mcause = 2`）** が発生するため、C 関数に入る前に `01`（Initial）へ設定しておきます。

RISC-V 起動時に操作する主要 CSR（Control and Status Register）のビットフィールドを以下にまとめます。

| CSR 名 | 主要ビット / フィールド | 値と意味 | ブート初期値・設定 |
|---|---|---|---|
| `mstatus` | `MIE` (bit 3) | `0`: M-mode 割込み禁止、`1`: 許可 | `0`（起動初期は禁止） |
| `mstatus` | `MPIE` (bit 7) | 直前の `MIE` を保持（`mret` 時に `MIE` へ復元） | `0` |
| `mstatus` | `MPP` (bits[12:11]) | 例外前の特権モード（`11`=M-mode, `00`=U-mode） | 最初のスレッド起動時に `11` 相当で `mret` 準備 |
| `mstatus` | `FS` (bits[14:13]) | FPU 状態（`00`=Off, `01`=Initial, `10`=Clean, `11`=Dirty） | `CONFIG_FPU=y` で `01` |
| `mtvec` | `MODE` (bits[1:0]) / `BASE` (bits[63:2]) | `MODE=00` は Direct mode（全トラップが `BASE` へ分岐） | `_isr_wrapper`（4 バイト整列アドレス） |
| `mie` | `MSIE`(3) / `MTIE`(7) / `MEIE`(11) | ソフトウェア / タイマ / 外部割込みの個別許可ビット | 起動初期はすべて `0` |
| `mhartid` | 全ビット（読み取り専用） | 実行中 hart の一意 ID（0, 1, ...） | `CONFIG_RV_BOOT_HART` と比較 |

### 3.3.3 RV64 アセンブリ命令・疑似命令・ディレクティブ解説表

| 命令 / ディレクティブ | オペランドと動作 | `reset.S` での役割 |
|---|---|---|
| `csrr rd, csr` | 疑似命令（実体 `csrrs rd, csr, x0`）。CSR の値を汎用レジスタ `rd` へ読出し | `mhartid` を `a0` へ取得 |
| `csrw csr, rs` | 疑似命令（実体 `csrrw x0, csr, rs`）。汎用レジスタ `rs` の値を CSR へ書込み | `mstatus`, `mie` のゼロ化、`mtvec` の設定 |
| `csrs csr, rs` | 疑似命令（実体 `csrrs x0, csr, rs`）。`rs` で `1` のビットを CSR へセット | `mstatus.FS` ビットの有効化 |
| `fscsr rs` | 疑似命令（実体 `csrrw x0, fcsr, rs`）。浮動小数点制御・ステータスレジスタ `fcsr` へ `rs` を書込み | `CONFIG_FPU=y` 時の `fcsr`（丸めモード・例外フラグ）0 初期化 |
| `li rd, imm` | Load Immediate 疑似命令。即値サイズに応じて `addi` / `lui` 等へ展開 | `CONFIG_RV_BOOT_HART` やスタックサイズのロード |
| `la rd, symbol` | Load Address 疑似命令。PC 相対（`auipc` + `addi`）でシンボルアドレスを算出 | `__global_pointer$`, `_isr_wrapper`, `z_interrupt_stacks` の取得 |
| `beq rs1, rs2, label` | `rs1 == rs2` なら `label` へ条件分岐 | ブート hart 判定（`a0 == t0` で `boot_first_core` へ） |
| `add rd, rs1, rs2` | `rd = rs1 + rs2`（64-bit 加算） | `z_interrupt_stacks` 先頭にサイズを加算し `sp` 上端を設定 |
| `wfi` | Wait For Interrupt。割込み要求が来るまで hart を低消費電力停止 | 非ブート hart の待機ループ |
| `call symbol` | 疑似命令（`auipc ra, ...` + `jalr ra, ...`）。戻り先を `ra` (`x1`) へ保存し関数呼出し | `z_prep_c` への遷移 |
| `.option push/norelax/pop` | アセンブラディレクティブ。囲んだ範囲のみリンカ緩和（`--relax`）を禁止 | `la gp, __global_pointer$` が `mv gp, gp` に潰されるのを防止 |

---

## 3.4 C ランタイム準備 (`z_prep_c`)

アセンブリから `z_prep_c()` に移った瞬間、スタックは使えるようになりましたが、**C 言語標準が保証する静的変数の初期状態はまだ成立していません**。具体的には次の 2 つが未完了です。

- **`.bss` セクション**: 初期値を持たない（または `0` 初期化の）静的・グローバル変数（例：`static int count;`、カーネル内部構造体 `_kernel`、静的セマフォの待機キューなど）。電源投入直後の SRAM は不定値（ゴミデータ）で埋まっています。
- **`.data` セクション**: `0` 以外の初期値を持つ書き換え可能な静的・グローバル変数（例：`static int retry = 3;`）。ROM / Flash から直接命令を実行する **XIP（Execute In Place）** 構成では、初期値イメージは Flash 上の **LMA（Load Memory Address）** に格納されており、実行時に参照する RAM 上の **VMA（Virtual Memory Address）** にはまだコピーされていません。

```text
XIP 構成 (Cortex-M33: mps2/an521, fpb_ra4e2)          非 XIP 構成 (RV64: qemu_riscv64)
+--------------------+       +--------------------+   +----------------------------------+
| Flash (ROM)        |       | SRAM (RAM)         |   | DRAM (0x8000_0000〜)             |
|  .vector_table     |       |  .data (VMA) <----+---| すでにローダ (QEMU/Bootloader) が |
|  .text / .rodata   |       |    z_data_copy()  |   | .text / .rodata / .data を       |
|  .data 初期値(LMA) |------>|  .bss             |   | すべて RAM へ展開済み            |
+--------------------+ コピー|    z_bss_zero()   |   |   → z_data_copy() は実質不要     |
                             |  stacks           |   |   → z_bss_zero() で .bss を 0 化 |
                             +--------------------+   +----------------------------------+
```

### 3.4.1 Cortex-M33 版 `z_prep_c()` (`arch/arm/core/cortex_m/prep_c.c`)

Cortex-M33 の `z_prep_c()` は、純粋な C メモリ準備に加えて Armv8-M 固有の例外・割込み・FPU 基盤を整えてから `z_cstart()` を呼びます（ソース確認済み：`arch/arm/core/cortex_m/prep_c.c`）。

1. **`relocate_vector_table()`**:
   `CONFIG_CPU_CORTEX_M_HAS_VTOR=y` の構成では、System Control Block の `SCB->VTOR`（`0xE000ED08`）へ本イメージのベクタテーブル先頭アドレス（`_vector_start`）を書き込み、`dsb` / `isb` で同期します。さらに `CONFIG_SRAM_VECTOR_TABLE=y` の場合は Flash から SRAM へベクタテーブルをコピーしたうえで `VTOR` を SRAM 側へ向けます。ブートローダ（`0x00000000` 配置）の後ろのオフセットに配置された Zephyr アプリが、自分の例外ハンドラへ正しく分岐できるのはこの処理のおかげです。
2. **`z_arm_floating_point_init()`**（`CONFIG_FPU=y` 時）:
   コプロセッサアクセス制御レジスタ `SCB->CPACR` の CP10/CP11 ビットを Full Access に設定し、`FPCCR`（Floating-Point Context Control Register）で自動状態保存（`ASPEN`）および Lazy Stacking（`LSPEN`）を構成します。
3. **`z_bss_zero()` および `z_data_copy()`**:
   リンカシンボル `__bss_start` 〜 `__bss_end` を 0 で埋め、`CONFIG_XIP=y` 時は `kernel/xip.c` の `z_data_copy()` が `__data_region_load_start`（Flash 側 LMA）から `__data_region_start` 〜 `__data_region_end`（SRAM 側 VMA）へコピーします。**この 2 関数が終わった時点から初めて、C のすべてのグローバル変数・静的変数が仕様どおりの値を持つようになります。**
4. **`z_arm_interrupt_init()`**:
   NVIC およびシステム例外ハンドラ優先度レジスタ（`SHPR1`〜`SHPR3`）を初期化します。Zephyr の Cortex-M 設計では、コンテキストスイッチを担う **PendSV（例外 14）を最低優先度**、システムコールや初回切替で使う **SVC（例外 11）を適切な高優先度** に設定し、すべての外部 IRQ を既定優先度へ揃えます。
5. **`z_cstart()` の呼び出し**:
   アーキテクチャ層の準備が完了し、共通カーネルへ制御を引き渡します（`FUNC_NORETURN` のため戻りません）。

### 3.4.2 RV64 版 `z_prep_c()` (`arch/riscv/core/prep_c.c`)

一方、RISC-V 版の `arch/riscv/core/prep_c.c` は極めて簡潔です（ソース確認済み：`arch/riscv/core/prep_c.c`）。

```c
/* arch/riscv/core/prep_c.c の処理構造（概念抜粋） */
FUNC_NORETURN void z_prep_c(void)
{
    z_bss_zero();
    z_data_copy();

    /* 構成に応じたアーキテクチャ・SoC 固有初期化（有効時） */
    /* 例: soc_interrupt_init(), arch_cache_init(), z_riscv_mm_init() 等 */

    z_cstart();
    CODE_UNREACHABLE;
}
```

Cortex-M33 と比べて処理が少なく見える理由は、RISC-V では「例外ベクタ `mtvec` の設定」と「FPU (`mstatus.FS`) の有効化」を前段の `reset.S` で済ませており、外部割込みコントローラ（PLIC）やタイマ（CLINT）の初期化はアーキテクチャ固定ではなく **Devicetree に紐づくドライバとして `PRE_KERNEL_1` / `PRE_KERNEL_2` で初期化する** 設計になっているためです。この違いは「ARM Cortex-M は NVIC/SCB/SysTick が CPU コアに統合されているのに対し、RISC-V は PLIC/CLINT が SoC ペリフェラルとして外出しされている」というハードウェア思想の差をそのまま反映しています。

---

## 3.5 共通カーネル初期化 (`z_cstart()`) と `SYS_INIT` 初期化レベル完全解説

Cortex-M33 と RV64 の両経路は、ここで共通カーネルの `kernel/init.c` にある `z_cstart()` に完全合流します。ここから先は、CPU 命令セットの違いをほぼ意識せずに読める OS コアの領域です。

### 3.5.1 `z_cstart()` の厳密な実行シーケンス

Zephyr v4.3.0 の `kernel/init.c` における `z_cstart()` の実行順を順に追います（ソース確認済み：`kernel/init.c`）。

```mermaid
sequenceDiagram
    participant Arch as z_prep_c (Arch Port)
    participant Init as z_cstart (kernel/init.c)
    participant Sys as z_sys_init_run_level
    participant Dev as kernel/device.c
    participant Sched as prepare_multithreading

    Arch->>Init: z_cstart() 呼出し (割込みロック中・ISR スタック上)
    Init->>Sys: 1. INIT_LEVEL_EARLY 実行
    Init->>Init: 2. arch_kernel_init() (Arch 共通カーネル準備)
    Init->>Init: 3. z_dummy_thread_init(&_thread_dummy)
    Init->>Dev: 4. z_device_state_init() (全 device_state 初期化)
    Init->>Init: 5. soc_early_init_hook() / board_early_init_hook()
    Init->>Sys: 6. INIT_LEVEL_PRE_KERNEL_1 実行 (クロック・ピン・割込み・UART等)
    Init->>Sys: 7. INIT_LEVEL_PRE_KERNEL_2 実行 (システムタイマ等)
    Init->>Sched: 8. stack_ptr = prepare_multithreading()
    Init->>Sched: 9. switch_to_main_thread(stack_ptr) -> arch_switch_to_main_thread()
```

各ステップがなぜこの順序でなければならないのか、依存関係に注目して整理します。

1. **`z_sys_init_run_level(INIT_LEVEL_EARLY)`**:
   アーキテクチャカーネル初期化よりさらに手前で実行すべき最小限のシステム初期化フックを走らせます。
2. **`arch_kernel_init()`**:
   アーキテクチャ層が提供するカーネル向け初期化を実行します。Cortex-M33 ではここで `z_arm_interrupt_stack_setup()` が呼ばれ、**`MSP` を `z_interrupt_stacks` 上端へ設定（`CONFIG_BUILTIN_STACK_GUARD=y` 時は `MSPLIM` も設定）** したうえで、MPU やフォルト例外のイネーブルを行います。RISC-V では PMP や例外基盤のカーネル連携初期化などを行います。
3. **`z_dummy_thread_init(&_thread_dummy)`**:
   **なぜまだマルチスレッドが始まっていないのに「ダミースレッド」を作るのでしょうか？**
   Zephyr の共通カーネル関数（スピンロックの所有権検証、`k_current_get()` / `_current` 参照、アサーションチェック、一部ドライバ内のロック取得や割込み出口判定）は、「現在実行中のスレッド制御ブロック `_current` が非 NULL の有効な `struct k_thread` を指している」ことを前提としています。`z_cstart()` の時点ではまだ `z_main_thread` もスケジューラも作られていません。そこで静的に確保された最小限のダミー TCB `&_thread_dummy` を `_current` へ設定し、「起動途中の単一実行流でも `_current` を参照してクラッシュしない」という不変条件を成立させています。
4. **`z_device_state_init()`（`kernel/device.c`）**:
   ビルド時にリンカセクションへ並べられた全デバイス（`struct device`）のランタイム状態構造体 `struct device_state`（`initialized` フラグや `init_res` エラーコードを含む）を安全な初期状態へ整えます。
5. **`soc_early_init_hook()` / `board_early_init_hook()`**:
   デバイスドライバが動き出す直前に、SoC 固有のバス/電源解除やボード固有のハードウェア準備を差し込む公式フックです。
6. **`z_sys_init_run_level(INIT_LEVEL_PRE_KERNEL_1)`**:
   カーネルのスケジューリングや同期プリミティブを一切必要としない低レベルドライバを初期化します。代表例は **割込みコントローラ（PLIC など）、クロック制御、ピン多重化（pinctrl）、GPIO、ポーリング UART / RTT コンソール** です。
7. **`z_sys_init_run_level(INIT_LEVEL_PRE_KERNEL_2)`**:
   `PRE_KERNEL_1` で初期化された基盤（クロックや割込みコントローラ）に依存するドライバを初期化します。代表例は **システムタイマ（Cortex-M SysTick / RISC-V Machine Timer）** です。この段階でもまだマルチスレッドは稼働していません。
8. **`prepare_multithreading()` と `switch_to_main_thread(stack_ptr)`**:
   次節（3.6 節）で詳しく解説する、マルチスレッド世界への決定的なジャンプです。

### 3.5.2 `z_sys_init_run_level()` とリンカセクションによる「ゼロコスト優先度ソート」

BSP 開発者が最も感心する Zephyr の設計の 1 つが、`SYS_INIT(fn, level, prio)` および `DEVICE_DT_DEFINE(..., level, prio, ...)` の実行機構です。Zephyr は起動時に配列をソートしたり、動的リストへ `register()` したりしません。**リンカ（`ld`）のセクション名ソート機能を使って、ビルド時に実行順序を完全確定させています。**

各 `SYS_INIT` やデバイス定義マクロは、Zephyr v4.3.0 の `Z_INIT_ENTRY_SECTION(level, prio, sub_prio)` により、次のような名前の専用セクションに `struct init_entry`（初期化関数ポインタまたは `struct device *` ポインタを保持）を 1 つ配置します。

```text
セクション命名規則 (Zephyr v4.3.0): .z_init_<LEVEL>_P_<prio>_SUB_<sub_prio>_
例: PRE_KERNEL_1, 優先度 40, サブ優先度 0 → .z_init_PRE_KERNEL_1_P_40_SUB_0_

リンク後の ROM (.rodata 領域) 内の連続配列レイアウト:
+------------------------------------------+  <-- __init_start / __init_EARLY_start
| struct init_entry (EARLY, P_0_SUB_0)     |
| struct init_entry (EARLY, P_50_SUB_0)    |
+------------------------------------------+  <-- __init_PRE_KERNEL_1_start
| struct init_entry (PK1, P_10_SUB_0)      |  例: クロック制御ドライバ
| struct init_entry (PK1, P_40_SUB_0)      |  例: PLIC / 割込みコントローラ
| struct init_entry (PK1, P_50_SUB_0)      |  例: UART ドライバ (CONFIG_SERIAL_INIT_PRIORITY)
| struct init_entry (PK1, P_60_SUB_0)      |  例: UART/RTT コンソール (CONFIG_CONSOLE_INIT_PRIORITY)
+------------------------------------------+  <-- __init_PRE_KERNEL_2_start
| struct init_entry (PK2, P_0_SUB_0)       |  例: システムタイマ (SysTick / RISC-V MTIMER)
| struct init_entry (PK2, P_50_SUB_0)      |
+------------------------------------------+  <-- __init_POST_KERNEL_start
| struct init_entry (POST, P_40_SUB_0)     |  例: ミューテックス/スレッドを使うドライバ
| struct init_entry (POST, P_90_SUB_0)     |
+------------------------------------------+  <-- __init_APPLICATION_start
| struct init_entry (APP, P_50_SUB_0)      |  例: アプリ側 SYS_INIT(..., APPLICATION, 50)
+------------------------------------------+  <-- __init_SMP_start (SMP 有効時)
| struct init_entry (SMP, ...)             |
+------------------------------------------+  <-- __init_end
```

リンカスクリプト（`include/zephyr/linker/common-rom/common-rom-init.ld`）が `KEEP(*(SORT(.z_init_PRE_KERNEL_1_P_?_*))); KEEP(*(SORT(.z_init_PRE_KERNEL_1_P_??_*))); KEEP(*(SORT(.z_init_PRE_KERNEL_1_P_???_*)));` のように桁数別＋辞書順ソートして連続配置するため、実行時の `z_sys_init_run_level(level)` は単に「開始ポインタ `__init_<LEVEL>_start` から終了ポインタ `__init_<LEVEL>_end` まで `for` ループで 1 要素ずつ呼び出すだけ」で、優先度 `0`（最優先）→ `99`（最後）の順序が 100% 保証されます。なお、**初期化優先度（`0`〜`99`）はブート時の関数呼び出し順を決めるだけの静的番号であり、スレッドの実行優先度とは完全に別物**です。

### 3.5.3 初期化レベル別「使える API / 禁止 API」マトリクス

`PRE_KERNEL` 段階と `POST_KERNEL` 段階の境界を誤解すると、ブート直後の原因不明なハングやアサーション失敗を招きます。下表を設計上の明確な契約として押さえてください。

| 初期化レベル | 実行コンテキスト | `k_busy_wait()` | `printk()` | 割込み発生 | `k_sleep()` / `k_sem_take(K_FOREVER)` / `k_mutex_lock()` | 理由・注意点 |
|---|---|---|---|---|---|---|
| **`EARLY`** | ISR スタック（`_thread_dummy` 未設定） | 条件付可 | 不可（コンソール未初期化） | 禁止 | **厳禁** | 最小限のレジスタ・メモリ準備のみ |
| **`PRE_KERNEL_1`** | ISR スタック（`_thread_dummy`） | 可（クロック次第） | コンソール初期化後なら可 | 原則禁止（起動中ロック） | **厳禁** | スケジューラ未初期化。ブロックすると切替先がなく破綻 |
| **`PRE_KERNEL_2`** | ISR スタック（`_thread_dummy`） | 可 | 可 | 原則禁止 | **厳禁** | まだマルチスレッド非稼働。タイマ登録は可能だが待機不可 |
| **`POST_KERNEL`** | **`z_main_thread`（`z_main_stack`）** | 可 | 可 | 許可 | **利用可** | スケジューラ稼働済み。ブロッキング I/O やワークキュー利用可 |
| **`APPLICATION`** | **`z_main_thread`（`z_main_stack`）** | 可 | 可 | 許可 | **利用可** | 全カーネルサービス・ドライバが利用可能 |

---

## 3.6 マルチスレッド移行と `main()` 到達 (`prepare_multithreading` → `bg_thread_main`)

`PRE_KERNEL_2` が完了すると、`z_cstart()` は `prepare_multithreading()` を呼び出します。ここが「単一の起動コード」から「RTOS マルチスレッド環境」へ変貌する決定的瞬間です。

### 3.6.1 `prepare_multithreading()` と `switch_to_main_thread()` による最初のコンテキストスイッチ

`z_cstart()` はまず **`prepare_multithreading()`** を呼び出し、以下のステップ 1〜3 を順に実行して `z_main_thread` の初期スタックポインタ `stack_ptr` を受け取ります。その後、呼び出し元である **`z_cstart()` が `switch_to_main_thread(stack_ptr)`**（内部で `arch_switch_to_main_thread()`）を呼び出してマルチスレッド環境へ飛び込みます（ソース確認済み：`kernel/init.c`）。

1. **`z_sched_init()`（`prepare_multithreading()` 内）**: Ready Queue（実行可能スレッドキュー）とタイムアウト管理キューを初期化します。
2. **`z_main_thread` の生成（`prepare_multithreading()` 内）**:
   `z_setup_new_thread()` を使い、`z_main_stack`（サイズ `CONFIG_MAIN_STACK_SIZE`、本ラボの `app/prj.conf` では `1024` バイト）と優先度 `CONFIG_MAIN_THREAD_PRIORITY`（既定 `0`、プリエンプティブ最高優先度）を持つメインスレッド `z_main_thread` を構築し、その準備済みスタックポインタ `stack_ptr` を取得します。**重要: このスレッドのエントリ関数はアプリケーションの `main()` ではなく、カーネル内部関数 `bg_thread_main()` です。**
3. **`z_idle_threads` の生成（`prepare_multithreading()` 内）**:
   他に実行可能なスレッドが 1 つもないときに走るアイドルスレッド（最低優先度 `K_LOWEST_THREAD_PRIO`、関数 `idle()`）を生成し、`prepare_multithreading()` はステップ 2 で得た `stack_ptr` を `z_cstart()` へ返します。
4. **`switch_to_main_thread(stack_ptr)` による初回コンテキストスイッチ（`z_cstart()` から呼出し）**:
   `z_cstart()` が `switch_to_main_thread(stack_ptr)` → `arch_switch_to_main_thread()` を呼び出し、割込みロックを解除して `z_main_thread` へ切り替えます。**この瞬間、CPU のアクティブなスレッドスタックが初めて `z_interrupt_stacks` から `z_main_stack` へ完全に乗り換えます。**

```text
ブート全工程における 3 段階のスタック役割遷移 (Cortex-M33 vs RV64)

【段階 1: z_arm_reset / reset.S 後 〜 arch_kernel_init() 前】
  Cortex-M33:  PSP ──> [ z_interrupt_stacks (一時使用中) ]    MSP ──> [ z_main_stack (リセット初期値) ]
  RV64:        sp  ──> [ z_interrupt_stacks (使用中)     ]

                            │  Cortex-M33: arch_kernel_init() -> z_arm_interrupt_stack_setup()
                            ▼  (MSP を z_interrupt_stacks へ切替、CONFIG_BUILTIN_STACK_GUARD=y 時は MSPLIM 設定)

【段階 2: arch_kernel_init() 後 〜 PRE_KERNEL_1/2 〜 prepare_multithreading()】
  Cortex-M33:  PSP ──> [ z_interrupt_stacks (一時使用中) ]    MSP ──> [ z_interrupt_stacks (+ MSPLIM) ]
  RV64:        sp  ──> [ z_interrupt_stacks (使用中)     ]

                            │  z_cstart() -> switch_to_main_thread(stack_ptr) -> arch_switch_to_main_thread()
                            ▼  (PSP / sp を z_main_stack へ切替、完全なスタック役割分離が成立)

【段階 3: bg_thread_main() 〜 main()】
  Cortex-M33:  PSP ──> [ z_main_stack (+ PSPLIM, Thread 用) ] MSP ──> [ z_interrupt_stacks (+ MSPLIM, ISR 専用) ]
  RV64:        sp  ──> [ z_main_stack (Thread 実行用)   ]     mscratch / _kernel.cpus[0].irq_stack ──> [ z_interrupt_stacks ]
```

Cortex-M33 では、すでに段階 2（`arch_kernel_init()` の `z_arm_interrupt_stack_setup()`）で `MSP` が `z_interrupt_stacks` 頂点（＋有効時は `MSPLIM` に下限）へ設定済みであり、段階 3（`arch_switch_to_main_thread()`）で `PSP` を `z_main_stack` の `stack_ptr`（＋有効時は `PSPLIM` に下限）へ切り替えて `z_thread_entry(bg_thread_main, ...)` へジャンプします。RV64 でも同様に `sp` を `z_main_stack` 上端へ切り替え、割込み時は `_isr_wrapper` が `_kernel.cpus[0].irq_stack`（実体は `z_interrupt_stacks`）へ退避する構造が完成します。

### 3.6.2 `bg_thread_main()` から静的スレッド起動、そして `main()` へ

こうして `z_main_thread` として走り出した `bg_thread_main()` は、残りのカーネル初期化とアプリケーション起動を仕上げます（ソース確認済み：`kernel/init.c`）。

1. **`z_sys_init_run_level(INIT_LEVEL_POST_KERNEL)`**:
   すでにマルチスレッドと割込みが有効なため、`k_sleep()` や `k_mutex_lock()`、システムワークキューに依存する上位ドライバ・サブシステム（例：I2C/SPI 経由センサ、ネットワークスタック等）を安全に初期化できます。
2. **`boot_banner()`**:
   `CONFIG_BOOT_BANNER=y`（既定）のとき、`*** Booting Zephyr OS build v4.3.0 ***` の起動バナーをコンソールへ出力します。QEMU 実行ログで最初に見えるバナーは、実は **`POST_KERNEL` 完了後、`main()` の直前** に出力されています。
3. **`z_sys_init_run_level(INIT_LEVEL_APPLICATION)`**:
   アプリケーション層が登録した `SYS_INIT(..., APPLICATION, prio)` を実行します。
4. **`z_init_static_threads()`**:
   リンカセクション `_static_thread_data_list` に集約されたすべての `K_THREAD_DEFINE(...)` 定義を巡回し、スレッド生成と Ready Queue への投入を行います。本書のサンプル [app/src/main.c](../../app/src/main.c) の `K_THREAD_DEFINE(worker_id, 1024, worker, NULL, NULL, NULL, 5, 0, 0)` は、**まさにこの瞬間に生成されて Ready Queue へ入ります**。
   - **ここで思考実験**: `worker_id` は遅延 `0` で開始されますが、なぜ `main()` より先に `worker()` が実行されないのでしょうか？
   - **答え**: `z_main_thread` の優先度は `CONFIG_MAIN_THREAD_PRIORITY = 0`、`worker_id` の優先度は `5` です。Zephyr では数値が小さいほど高優先度なので、`z_main_thread`（優先度 0）がそのまま CPU を保持して `main()` へ入り、`printk("architecture lab: main\n")` を出力して `k_sleep(K_MSEC(1000))` で眠った瞬間に初めて `worker_id`（優先度 5）へコンテキストスイッチし、`k_sem_take(&work_ready, K_FOREVER)` で待機に入ります。
5. **`main()` 呼び出し**:
   最後に `bg_thread_main()` がユーザーの `main()` を呼び出します。`main()` が `return` した場合、`z_main_thread` は終了状態（`DEAD`）へ遷移しますが、他のスレッド（`worker_id` 等）が存在すればシステム全体はそのまま動き続けます。

---

## 3.7 Cortex-M33 vs RV64 ブート工程完全対比表と状態遷移表

ここまでの詳細解析を、設計比較の視点とフェーズ別 Before/After の視点で一覧化します。

### 3.7.1 Cortex-M33 vs RV64 ブート設計比較表

| 比較観点 | Arm Cortex-M33 (`mps2/an521`, `fpb_ra4e2`) | RISC-V 64 (`qemu_riscv64`) |
|---|---|---|
| **ハードウェアリセット動作** | ベクタテーブル先頭 2 ワードから `MSP` と `PC` を自動ロード | 固定リセットアドレス（QEMU `virt` は `0x1000` Boot ROM）から M-mode 実行 |
| **最初の Zephyr 入口** | `z_arm_reset` (`arch/arm/core/cortex_m/reset.S`) | `__reset` → `__initialize` (`arch/riscv/core/reset.S`) |
| **初期スタック遷移** | 3 段階: HW `MSP=z_main_stack` → `reset.S` で `PSP=z_interrupt_stacks` → `arch_kernel_init()` で `MSP=ISR`(+`MSPLIM`) → 初回スイッチで `PSP=main`(+`PSPLIM`) | `reset.S` で `sp=z_interrupt_stacks` → 初回スイッチで `sp=z_main_stack`（ISR 時は `irq_stack` へ切替） |
| **マルチコア / hart 選別** | 単一コア既定（SMP 構成時は SoC 固有ブート手順） | `csrr a0, mhartid` と `CONFIG_RV_BOOT_HART` で明示選別、非ブート hart は `wfi` 待機 |
| **大域ポインタ初期化** | 不要（Arm ABI に `gp` 概念なし） | `CONFIG_RISCV_GP` 時に `.option norelax` 保護下で `la gp, __global_pointer$` |
| **例外ベクタ設定** | `z_prep_c()` 内の `relocate_vector_table()` で `SCB->VTOR` を設定 | `reset.S` 内で `csrw mtvec, _isr_wrapper` を設定 |
| **XIP / `.data` コピー** | 通常 `CONFIG_XIP=y`（Flash LMA → RAM VMA へ `z_data_copy()` 実行） | QEMU `virt` は非 XIP（DRAM ロード済み。`z_bss_zero()` のみ実質処理） |
| **割込みコントローラ初期化** | `z_prep_c()` 内の `z_arm_interrupt_init()`（コア内蔵 NVIC/SCB） | `PRE_KERNEL_1` のドライバ（外付け PLIC / CPU INTC） |
| **共通カーネル合流点** | `z_cstart()` (`kernel/init.c`) | `z_cstart()` (`kernel/init.c`) |

### 3.7.2 各フェーズの Before / After レジスタ・スタック・メモリ状態表

下表は Zephyr v4.3.0 ソースコードに基づく状態遷移の整理です（実測ログではなく **ソース確認済み設計値**）。

| 到達地点 | Cortex-M33 の状態 | RV64 の状態 | メモリ・カーネル状態 |
|---|---|---|---|
| **① HW リセット直後** | `PC = z_arm_reset`, `MSP = z_main_stack_top`, `CONTROL = 0`, `SPSEL = 0` | `PC = 0x1000` → `__reset`, `mstatus.MIE = 0`, `sp` 未設定, `gp` 未設定 | `.bss` 不定、`.data` 未コピー（XIP 時） |
| **② `z_prep_c()` 入口** | `CONTROL.SPSEL = 1`, `PSP = z_interrupt_stacks_top`, `MSP = z_main_stack_top`, `MSPLIM = PSPLIM = 0`, `BASEPRI` でマスク中 | `gp = __global_pointer$`, `mtvec = _isr_wrapper`, `sp = z_interrupt_stacks_top`, `mstatus.MIE = 0` | スタック有効。`.bss` / `.data` まだ未完了 |
| **③ `z_cstart()` 入口** | `SCB->VTOR = _vector_start`, NVIC/PendSV/SVC 優先度初期化済, `PSP = z_interrupt_stacks`, `MSP = z_main_stack_top` | `mtvec` 有効, `sp = z_interrupt_stacks`, `mstatus.MIE = 0` | **`.bss` ゼロ化完了、`.data` コピー完了**。`_current` 未設定 |
| **④ `PRE_KERNEL_1` 実行中** | **`MSP = z_interrupt_stacks_top`（`MSPLIM` 設定済）**, `PSP = z_interrupt_stacks`, 割込みロック継続 | `sp = z_interrupt_stacks`, `mstatus.MIE = 0` | `arch_kernel_init()` 完了、`_current = &_thread_dummy`, `device_state` 初期化済。ブロッキング API 不可 |
| **⑤ `bg_thread_main()` 入口** | **`PSP = z_main_stack`（`PSPLIM` 設定済）**, **`MSP = z_interrupt_stacks`（`MSPLIM` 設定済）**, 割込みアンロック | **`sp = z_main_stack`**, **`mstatus.MIE = 1`**, ISR 用スタック分離済 | `_current = &z_main_thread`（優先度 0）。スケジューラ稼働中 |
| **⑥ `main()` 入口** | ⑤ と同じ（`z_main_stack` 消費が進む） | ⑤ と同じ（`z_main_stack` 消費が進む） | `POST_KERNEL` / `APPLICATION` 完了。`worker_id` が Ready Queue に登録済み |

---

## 3.8 よくあるブート障害とトラブルシューティング

実務の BSP 開発やボード移植で頻発する 6 つのブート障害と、その根本原因・診断手順をまとめます。

### 障害 1: `.bss` ゼロ化・`.data` コピー前の静的変数参照
- **症状**: `soc_reset_hook()` や極初期アセンブリから呼んだ C 関数内でセットしたグローバルフラグが、`main()` で見ると `0`（または初期値）に戻っている。あるいはポインタ変数がゴミ値で BusFault / Load Access Fault になる。
- **原因**: `soc_reset_hook()` は `z_prep_c()` の `z_bss_zero()` / `z_data_copy()` より **前** に呼ばれます。そこで `.bss` 変数へ書き込んでも、直後の `z_bss_zero()` が綺麗さっぱり 0 で上書きします。
- **対策**: `soc_reset_hook()` 内ではハードウェアレジスタ操作のみにとどめ、C 状態変数を扱う初期化は `INIT_LEVEL_EARLY` または `soc_early_init_hook()` 以降に配置します。

### 障害 2: `PRE_KERNEL_1` / `PRE_KERNEL_2` 内でのブロッキング API 呼び出し
- **症状**: ドライバの `init` 関数内で `k_sleep(K_MSEC(10))` や `k_sem_take(&sem, K_FOREVER)` を呼んだ瞬間、`CONFIG_ASSERT=y` でアサーション失敗、または無効構成時にハング・HardFault が発生する。
- **原因**: `PRE_KERNEL` 段階では `prepare_multithreading()` が未実行であり、スケジューラも待機先の `idle` スレッドも存在しません。
- **対策**: 短時間ウェイトが必要なら `k_busy_wait()` を使い、ブロッキング待ちやスレッド連携が不可欠なドライバは初期化レベルを `POST_KERNEL` へ引き上げます。

### 障害 3: `SCB->VTOR` アラインメント違反（Cortex-M33）
- **症状**: ブートローダ後ろのオフセット配置や SRAM ベクタテーブル再配置（`CONFIG_SRAM_VECTOR_TABLE=y`）を有効化した途端、最初の割込みや `svc` で全く別のアドレスへ飛び HardFault になる。
- **原因**: Armv8-M の `SCB->VTOR` は下位 7 ビット（最低 128 バイト境界）が常に 0 に固定されており、さらに「ベクタ総数 × 4 バイト以上の最小の 2 のべき乗」に整列していなければなりません（例：例外 16 + IRQ 64 = 80 エントリ = 320 バイト → 512 バイト境界が必要）。整列が足りないと下位ビットが切り捨てられ、意図しないアドレスをベクタテーブルとして参照します。
- **対策**: `zephyr.map` で `_vector_start` のアドレス下位ビットを確認し、リンカ設定（`CONFIG_FLASH_LOAD_OFFSET` や `ROM_ADDR`）を必要な 2 のべき乗境界に合わせます。

### 障害 4: ブートローダ併用時の `MSPLIM` / `PSPLIM` 残留による `UsageFault`
- **症状**: デバッガ単体実行では正常起動するのに、MCUboot やセキュアブート経由でジャンプすると `z_arm_reset` の直後で即 `HardFault` / `UsageFault`（`CFSR.STKOF = 1`）になる。
- **原因**: 前段ブートローダが設定した `MSPLIM` / `PSPLIM` がアプリ側のスタック領域より高いアドレスのまま残留しています。
- **対策**: アプリ側で `CONFIG_INIT_ARCH_HW_AT_BOOT=y` を有効にし、`z_arm_reset` 冒頭で `CONTROL` と `MSPLIM`/`PSPLIM` を確実に 0 リセットします。

### 障害 5: `SYS_INIT` / デバイス初期化優先度の逆転
- **症状**: UART ドライバの `init` がクロック設定や `pinctrl` より先に実行され、ペリフェラルレジスタへの書き込みで BusFault になる、あるいはボーレートが狂う。
- **原因**: 同じ `PRE_KERNEL_1` レベル内で、依存される側（クロック/電源/ピン）の優先度数値が、依存する側（UART）より大きく（＝遅く）なっている。
- **対策**: ビルド生成物 `zephyr.map` の `.z_init_PRE_KERNEL_1_P_*` セクション配置順を確認し、`CONFIG_CLOCK_CONTROL_INIT_PRIORITY` < `CONFIG_SERIAL_INIT_PRIORITY` < `CONFIG_CONSOLE_INIT_PRIORITY` の大小関係が保たれているかを検証します。

### 障害 6: XIP 構成での `.data` コピー漏れ・リンカ領域不整合
- **症状**: `static int x = 42;` のような初期値あり変数が起動時にデタラメな値になっている。
- **原因**: カスタム SoC やボード移植時に `CONFIG_XIP` 設定とリンカスクリプトの `AT>`（LMA 指定）が不整合になり、`z_data_copy()` が誤ったアドレスからコピーしている、あるいは非 XIP 扱いになってコピーが省略されている。
- **対策**: `zephyr.map` で `__data_region_load_start`（Flash 側 LMA）と `__data_region_start` / `__data_region_end`（RAM 側 VMA）の整合、および `.config` の `CONFIG_XIP` 値を確認します。

---

## 3.9 GDB によるブート観察レシピ

本リポジトリの QEMU デバッグ環境を使って、リセットから `main()` までの状態変化を実際に追跡する手順を示します。まず [docs/validation.md](../validation.md) で確認済みの実測事実を基準アンカーとして再掲します。

- **既知の実測済み事実（[docs/validation.md](../validation.md) より）**:
  - `qemu_riscv64`: GDB 接続時の初期 `PC = 0x1000`（Boot ROM）、`__reset = 0x80000018`、`main = 0x800003f8`（ビルド条件により変動）。`__reset → z_prep_c → z_cstart → main` の到達を実測確認済み。
  - `mps2/an521/cpu0`: GDB 接続時点で `z_arm_reset` に停止、`main = 0x100001e0`（ビルド条件により変動）。`z_arm_reset → z_prep_c → z_cstart → main` の到達を実測確認済み。
- **以下に示す詳細なブレークポイント（`bg_thread_main`, `prepare_multithreading`, `z_init_static_threads` 等）および各停止点でのレジスタ値は「ソース根拠に基づく予測値（今回未実測）」**です。

### 3.9.1 RV64 QEMU (`qemu_riscv64`) の観察手順

2 つのターミナルでデバッグサーバと GDB を起動します。

```bash
# Terminal 1
bash scripts/lab.sh debugserver rv64
# Terminal 2
bash scripts/lab.sh gdb rv64
```

GDB プロンプトで最初の `continue` を打つ前にブレークポイントを仕込みます（スクリプトが自動設定した `main` ブレークは `info breakpoints` で確認できます）。

```gdb
# 入口と主要フェーズにブレークポイントを設定
break __initialize
break z_prep_c
break z_cstart
break prepare_multithreading
break bg_thread_main
info breakpoints

# 0) 接続直後: Boot ROM 上の PC を確認（実測アンカー: 0x1000 付近）
info registers pc sp gp mstatus mtvec mhartid

# 1) __initialize 停止時（予測値: mhartid=0, mstatus.MIE=0, mtvec=_isr_wrapper）
continue
info registers pc sp gp mstatus mtvec mhartid
x/8i $pc

# 2) z_prep_c 停止時（予測値: sp が z_interrupt_stacks 上端付近へ変化）
continue
info registers pc sp gp

# 3) z_cstart 停止時（予測値: .bss ゼロ化完了済み）
continue
print _kernel.cpus[0].current

# 4) bg_thread_main 停止時（予測値: sp が z_main_stack 領域へ乗り換え、mstatus.MIE=1）
continue
info registers pc sp mstatus
print _kernel.cpus[0].current == &z_main_thread

# 5) main 停止時（予測値: worker_id が Ready Queue に存在）
continue
bt
```

### 3.9.2 Cortex-M33 QEMU (`mps2/an521/cpu0`) の観察手順

```bash
# Terminal 1
bash scripts/lab.sh debugserver cm33
# Terminal 2
bash scripts/lab.sh gdb cm33
```

Cortex-M33 QEMU は **接続時点で既に `z_arm_reset` に停止している** 点に注意してください（[docs/validation.md](../validation.md) で確認済み）。

```gdb
# 0) 接続直後（z_arm_reset 先頭）: CONTROL=0, MSP=z_main_stack 上端 を確認（予測値）
info registers pc sp msp psp control primask basepri
x/12i $pc

# 主要フェーズにブレークポイント設定
break z_prep_c
break z_cstart
break bg_thread_main

# 1) z_prep_c 停止時（予測値: CONTROL=0x2 (SPSEL=1), PSP=z_interrupt_stacks 上端）
continue
info registers pc msp psp control

# 2) z_cstart 停止時（予測値: SCB->VTOR=0x10000000 付近の _vector_start、.bss=0）
continue
x/1wx 0xE000ED08

# 3) bg_thread_main 停止時（予測値: MSP=z_interrupt_stacks 上端, PSP=z_main_stack 領域）
continue
info registers pc msp psp control
print _kernel.cpus[0].current == &z_main_thread

# 4) main 停止時
continue
bt
```

さらに、ビルド生成物だけで `SYS_INIT` の実行順序を事前確認したい場合は、次のコマンドが極めて有効です。

```bash
# PRE_KERNEL_1 〜 APPLICATION の初期化エントリ実行順を map ファイルから確認
grep -E '__init_.*_start|\.z_init_' build/cm33/zephyr/zephyr.map | head -40
```

---

## 3.10 章末演習問題と解答・解説

### 問題

**問 3.1（Cortex-M33 ベクタ先頭とスタック切替）**
`arch/arm/core/cortex_m/vector_table.S` の Word 0（初期 `MSP`）が `z_interrupt_stacks` ではなく `z_main_stack + CONFIG_MAIN_STACK_SIZE` を指し、その直後の `z_arm_reset` でわざわざ `PSP` に `z_interrupt_stacks` を設定して `CONTROL.SPSEL = 1` に切り替える理由を、2 つの観点から説明してください。

**問 3.2（RISC-V リンカ緩和と `gp`）**
`arch/riscv/core/reset.S` で `la gp, __global_pointer$` の前後を `.option push` / `.option norelax` / `.option pop` で囲まなかった場合、リンク後の機械語にどのような異常が起き、実行時にどのような症状になるか説明してください。

**問 3.3（`SYS_INIT` と `PRE_KERNEL` の制約）**
ある開発者が、外部センサの初期化中に 10 ms 待つ必要があるため、`DEVICE_DT_INST_DEFINE(..., PRE_KERNEL_2, 50, ...)` で登録した `init` 関数内に `k_sleep(K_MSEC(10))` を書きました。なぜこれが誤りなのか、また正しい設計変更の選択肢を 2 つ挙げてください。

**問 3.4（静的スレッドの実行開始タイミング）**
[app/src/main.c](../../app/src/main.c) で定義されている `worker_id`（優先度 `5`、遅延 `0`）は、ブート中のどの関数によって開始され、なぜ `printk("architecture lab: main\n");` より先に `worker()` が走らないのかを説明してください。

### 解答・解説

- **問 3.1 の解答**:
  1. `CONFIG_INIT_STACKS=y` 有効時、`z_arm_reset` は `z_interrupt_stacks` 全体を `0xaa` で初期化する。もし初期 `MSP` が `z_interrupt_stacks` 上にあると、自分自身が使用中のスタックを破壊してしまうため、最初に `z_main_stack` を仮スタックとして借りている。
  2. `z_interrupt_stacks` の初期化が終わった後は、`PSP` を `z_interrupt_stacks` 上へ移して `z_prep_c()` 〜 `prepare_multithreading()` を実行することで、後の `z_main_thread` 生成時に `z_main_stack` を外側から安全に初期化できる。その後、`arch_kernel_init()` の `z_arm_interrupt_stack_setup()` で `MSP = z_interrupt_stacks`（有効時は `MSPLIM` も設定）、続く `arch_switch_to_main_thread()` で `PSP = z_main_stack`（有効時は `PSPLIM` も設定）へと 3 段階で綺麗に分離できる。
- **問 3.2 の解答**:
  リンカ緩和（`--relax`）が「`gp` は既に `__global_pointer$` を保持している」と仮定して `la gp, __global_pointer$` を `addi gp, gp, 0`（実質 NOP）へ縮退させてしまう。結果として実行時に `gp` が 0（または不定値）のまま残り、以降に `gp` 相対アドレッシングを使うすべてのグローバル変数アクセスが無効アドレスを参照してクラッシュ（Load/Store Access Fault）する。
- **問 3.3 の解答**:
  `PRE_KERNEL_2` は `prepare_multithreading()` より前であり、スケジューラも待機先スレッド（`idle`）もまだ稼働していないため、スレッドをスリープさせる `k_sleep()` は呼び出せない（アサーション失敗やハングの原因になる）。正しい選択肢は、(1) そのデバイスの初期化レベルを `POST_KERNEL` へ変更する（最も推奨）、または (2) どうしても `PRE_KERNEL_2` で初期化する必要があるなら短時間ビジーループの `k_busy_wait(10000)` を使う（ただしブート時間が延びる点に注意）。
- **問 3.4 の解答**:
  `worker_id` は `bg_thread_main()` の後半で呼ばれる `z_init_static_threads()` によって生成され Ready Queue へ入る。この時点で実行中の `z_main_thread` の優先度は既定値 `0`（最高プリエンプティブ優先度）であり、`worker_id` の優先度 `5` より高優先度（数値が小さい）であるため、即座にはプリエンプトされない。`main()` が `printk("architecture lab: main\n")` を出力して `k_sleep(K_MSEC(1000))` でブロックした瞬間に初めて `worker_id` へコンテキストスイッチする。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- **参照ソース（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）**:
  - [arch/arm/core/cortex_m/vector_table.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/vector_table.S)
  - [arch/arm/core/cortex_m/reset.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/reset.S)
  - [arch/arm/core/cortex_m/prep_c.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/prep_c.c)
  - [arch/riscv/core/reset.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/reset.S)
  - [arch/riscv/core/prep_c.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/prep_c.c)
  - [kernel/init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c)
  - [app/src/main.c](../../app/src/main.c) / [app/prj.conf](../../app/prj.conf)
- **検証ステータス**:
  - **ソース確認済み**: 本章のブートシーケンス、レジスタ操作、`SYS_INIT` 機構、スタック切替ロジックは Zephyr v4.3.0 上流ソースに基づきます。
  - **実測引用範囲**: `qemu_riscv64`（PC `0x1000` / `__reset` `0x80000018` / `main` `0x800003f8`）および `mps2/an521/cpu0`（接続時 `z_arm_reset` 停止 / `main` `0x100001e0`）の基本到達確認は [docs/validation.md](../validation.md) の記録を引用しています。
  - **未実測範囲**: 3.9 節に追加した中間ブレークポイント（`prepare_multithreading`, `bg_thread_main`）および各レジスタ遷移の期待値は、ソース根拠に基づく予測値（今回未実測）です。

---

[前章: 第2章 ビルドシステム・Kconfig・リンカスクリプトとメモリ設計](ch02-build-kconfig-linker.md) | [目次](README.md) | [次章: 第4章 Devicetree の仕組みとコンパイル時ハードウェア抽象化](ch04-devicetree-internals.md)
