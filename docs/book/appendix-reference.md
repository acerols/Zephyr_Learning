# 付録 レジスタ・Kconfig・シンボル・用語クイックリファレンス

本付録は、本書全体を通じて登場する **Arm Cortex-M33（Armv8-M Mainline）** および **RISC-V 64（RV64GC, M-mode）** の重要ハードウェアレジスタ、主要 Kconfig シンボル、Zephyr v4.3.0 の中核ソースファイル・カーネル構造体、および組み込み RTOS 専門用語を一覧できる実践リファレンスです。GDB デバッグや新規ボード移植、コードリーディング時の手引きとして活用してください。

> [!NOTE]
> **検証ステータス**: 本付録のレジスタアドレス・ビット定義・CSR 仕様は Armv8-M Architecture Reference Manual および RISC-V Privileged Architecture Specification に基づく**仕様確認済み**情報であり、Zephyr 側のファイルパス・シンボル・Kconfig 挙動は **Zephyr v4.3.0**（upstream commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）の**ソース確認済み**情報です。個別のビルドで有効な Kconfig 値と実アドレスは必ず `build/<target>/zephyr/.config` および `zephyr.map` で確認してください。

---

## A.1 Arm Cortex-M33 (Armv8-M Mainline) 重要レジスタ・システム制御ブロック一覧

Cortex-M33 のシステム制御は、PPB（Private Peripheral Bus、`0xE000E000` 周辺）上の MMIO レジスタ群と、`MRS`/`MSR` 命令で操作するコア特殊レジスタの 2 系統に分かれます。

### A.1.1 システム制御ブロック（SCB）・SysTick・FPU 制御レジスタ（MMIO）

| レジスタ | アドレス | 主要ビットフィールド | 役割と Zephyr v4.3.0 での利用箇所 | 参照章 |
|---|---|---|---|---|
| `ICSR` | `0xE000ED04` | `PENDSVSET`[28], `PENDSVCLR`[27], `PENDSTSET`[26], `VECTPENDING`[20:12], `RETTOBASE`[11], `VECTACTIVE`[8:0] | 割込み状態確認とソフトウェア保留。`PENDSVSET=1` 書込みで PendSV 例外を発行しコンテキストスイッチを遅延起動（`arch_swap` / `z_arm_int_exit`） | 第6章・第8章 |
| `VTOR` | `0xE000ED08` | `TBLOFF`[31:7]（実装依存のアライメント要件あり） | 例外ベクタテーブル先頭アドレスを指定。ブート時（`z_arm_reset` / `z_prep_c`）に RAM/FLASH の `_vector_start` を設定 | 第3章・第6章 |
| `AIRCR` | `0xE000ED0C` | `VECTKEY`[31:16] (`0x05FA` 必須), `PRIGROUP`[10:8], `SYSRESETREQ`[2] | 割込み優先度グループ分割（プリエンプト優先度とサブ優先度の境界）およびシステムリセット要求 | 第6章・第12章 |
| `SHPR1` | `0xE000ED18` | `PRI_4`[7:0] (MemManage), `PRI_5`[15:8] (BusFault), `PRI_6`[23:16] (UsageFault), `PRI_7`[31:24] (SecureFault) | 各フォルトハンドラの優先度設定（上位ビットのみ実装、数値が小さいほど高優先度） | 第6章・第11章 |
| `SHPR2` | `0xE000ED1C` | `PRI_11`[31:24] (SVCall) | `SVC` 例外の優先度設定。システムコール（`CONFIG_USERSPACE`）やオフロード切替の入口優先度を決定 | 第6章・第8章・第11章 |
| `SHPR3` | `0xE000ED20` | `PRI_12`[7:0] (DebugMon), `PRI_14`[23:16] (PendSV), `PRI_15`[31:24] (SysTick) | PendSV（通常最低優先度）と SysTick の優先度設定。PendSV を最低に保つことで他 ISR 完了後に切替を実行 | 第6章・第8章・第9章 |
| `CFSR` | `0xE000ED28` | `MMFSR`[7:0], `BFSR`[15:8], `UFSR`[31:16]（`STKOF`[20]=スタック下限違反, `UNDEFINSTR`[16], `INVSTATE`[17]） | 設定可能フォルトの詳細原因。`MSPLIM`/`PSPLIM` 違反時は `UFSR.STKOF` が立ち、フォルトダンプで直接特定可能 | 第6章・第11章・第12章 |
| `HFSR` | `0xE000ED2C` | `DEBUGEVT`[31], `FORCED`[30]（下位フォルトからのエスカレーション）, `VECTTBL`[1]（ベクタ読出し失敗） | HardFault 発生要因。`FORCED=1` の場合は必ず `CFSR` を併読して真の原因を特定 | 第6章・第12章 |
| `MMFAR` | `0xE000ED34` | 32-bit フォルトアドレス | `MemManage` Fault の原因アドレスを保持（`CFSR` の `MMFSR.MMARVALID`[7] = 1 のとき有効） | 第11章・第12章 |
| `BFAR` | `0xE000ED38` | 32-bit フォルトアドレス | 正確 `BusFault` の原因アドレスを保持（`CFSR` の `BFSR.BFARVALID`[15] = 1 のとき有効） | 第12章 |
| `SysTick CTRL` | `0xE000E010` | `COUNTFLAG`[16]（**読出しで自動クリア**）, `CLKSOURCE`[2] (1=CPU クロック), `TICKINT`[1], `ENABLE`[0] | システムタイマ制御。`drivers/timer/cortex_m_systick.c` が管理。デバッガからの不用意な読出しで `COUNTFLAG` が消える点に注意 | 第9章・第12章 |
| `SysTick LOAD` | `0xE000E014` | `RELOAD`[23:0] (24-bit) | カウンタが 0 に達した際のリロード値（サイクル数 − 1）。Tickless 運用時は次回タイムアウトに合わせて動的更新 | 第9章 |
| `SysTick VAL` | `0xE000E018` | `CURRENT`[23:0] (24-bit, 任意書込みで 0 クリア＆`COUNTFLAG` クリア) | 24-bit ダウンカウンタの現在値。経過サイクル数算出（`sys_clock_elapsed()`）に使用 | 第9章 |
| `FPCCR` | `0xE000EF34` | `ASPEN`[31]（自動状態保存有効）, `LSPEN`[30]（Lazy Stacking 有効）, `LSPACT`[0]（遅延退避保留中） | FPU 拡張フレームの自動遅延退避（Lazy Stacking）制御。`CONFIG_FPU_SHARING=y` 時の割込みレイテンシ削減の要 | 第8章・第11章 |

### A.1.2 コア特殊レジスタ（`MRS` / `MSR` 命令で操作）

| レジスタ | 主要ビット / 幅 | 役割と Zephyr v4.3.0 での利用箇所 | 参照章 |
|---|---|---|---|
| `MSP` / `PSP` | 32-bit ポインタ | `MSP`（Main Stack Pointer）は Handler mode および起動直後に使用し `z_interrupt_stacks` を指す。`PSP`（Process Stack Pointer）は Thread mode の各スレッドスタックを指す | 第3章・第6章・第8章 |
| `MSPLIM` / `PSPLIM` | 32-bit 下限アドレス（Armv8-M Mainline 固有） | 各スタックポインタのハードウェア下限境界。`SP < *SPLIM` となるプッシュで UsageFault（`STKOF`）を即座に発火。`CONFIG_CPU_CORTEX_M_HAS_SPLIM` および `CONFIG_HW_STACK_PROTECTION` で有効化 | 第3章・第8章・第11章 |
| `CONTROL` | `nPRIV`[0] (0=特権/1=非特権), `SPSEL`[1] (0=MSP/1=PSP), `FPCA`[2] (FP 使用中), `SFPA`[3] (Secure FP) | Thread mode の実行権限・使用スタック・FPU コンテキスト有無を制御。`z_arm_reset` で `SPSEL=1` へ切替え、ユーザーモード遷移時に `nPRIV=1` を設定 | 第3章・第8章・第11章 |
| `PRIMASK` | `PM`[0] (1=マスク有効) | `PM=1` で NMI・HardFault 以外の設定可能例外をすべて禁止。起動初期やゼロレイテンシ割込みを使わない場合の簡易ロックに利用 | 第3章・第6章 |
| `BASEPRI` | 優先度閾値 [7:0]（0=マスク無効） | 非 0 設定時、その値以上（同優先度または低優先度）の例外をマスク。Zephyr の `arch_irq_lock()` は `BASEPRI_MAX` を用いて既定割込みを遮断しつつゼロレイテンシ割込みを許容 | 第6章・第8章・第10章 |
| `FAULTMASK` | `FM`[0] (1=マスク有効) | `FM=1` で NMI 以外の全例外（HardFault 含む）を禁止。例外復帰時にハードウェアが自動クリア | 第6章 |

### A.1.3 `EXC_RETURN` ビット構成と代表値（Armv8-M Mainline）

例外進入時、ハードウェアは戻り先モードとスタック種別を符号化した特殊値 `EXC_RETURN` を `LR` に書き込みます。Handler mode 末尾で `BX LR` 等を実行すると、CPU はこの値を検知して例外復帰（Unstacking）を行います。

```text
31                 24 23                7  6    5      4      3      2     1    0
+--------------------+-------------------+---+------+------+------+------+---+----+
|   PREFIX (0xFF)    |    RES1 (all 1)   | S | DCRS | FType| Mode | SPSEL| 0 | ES |
+--------------------+-------------------+---+------+------+------+------+---+----+
  S     [6]: 1=Secure スタック / 0=Non-Secure スタック (非TZ環境では 1)
  DCRS  [5]: 1=既定の caller-saved のみ退避 / 0=callee-saved も HW 退避 (S->NS 遷移)
  FType [4]: 1=基本 8-word フレーム (32B) / 0=FP 拡張フレーム (104B)
  Mode  [3]: 1=Thread mode へ復帰 / 0=Handler mode へ復帰 (ネスト割込み)
  SPSEL [2]: 1=PSP から復元 / 0=MSP から復元
  ES    [0]: 1=Secure 状態へ復帰 / 0=Non-Secure 状態へ復帰 (非TZ環境では 1)
```

| 代表的な `EXC_RETURN` 値 | 復帰先モード | 復元スタック | フレーム種別 | 主な出現場面（Secure / 非 TZ 環境） |
|---|---|---|---|---|
| `0xFFFFFFFD` | Thread mode | `PSP` | 基本 8-word (32 B) | FPU 未使用スレッドからの通常割込み・PendSV 復帰 |
| `0xFFFFFFED` | Thread mode | `PSP` | FP 拡張 (104 B) | FPU 使用中スレッド（`CONTROL.FPCA=1`）からの割込み・PendSV 復帰 |
| `0xFFFFFFF9` | Thread mode | `MSP` | 基本 8-word (32 B) | `PSP` 切替前（ブート初期）に例外が発生した場合の復帰 |
| `0xFFFFFFF1` | Handler mode | `MSP` | 基本 8-word (32 B) | 高優先度 ISR が低優先度 ISR へプリエンプトしたネスト割込みからの復帰 |

---

## A.2 RISC-V 64 (RV64GC, M-mode) 重要 CSR・MMIO 一覧

RISC-V はハードウェアによる自動レジスタ退避を行わず、M-mode CSR（Control and Status Register）を通じて最小限のトラップ情報のみを提供します。外部割込みやタイマは CPU コア外の MMIO（CLINT / PLIC）として定義されます。

### A.2.1 Machine モード CSR 一覧（`csrr` / `csrw` / `csrs` / `csrc`）

| CSR 名 | アドレス | 主要ビットフィールド（RV64） | 役割と Zephyr v4.3.0 での利用箇所 | 参照章 |
|---|---|---|---|---|
| `mstatus` | `0x300` | `MIE`[3] (M 割込み許可), `MPIE`[7] (トラップ前 `MIE`), `MPP`[12:11] (`11`=M / `01`=S / `00`=U), `FS`[14:13] (FP 状態) | CPU グローバル状態制御。トラップ時に `MPIE←MIE`, `MIE←0`, `MPP←現権限` が自動更新され、`mret` で逆復元。`arch_irq_lock()` は `MIE` をクリア | 第3章・第6章・第8章・第11章 |
| `mie` | `0x304` | `MSIE`[3] (Software), `MTIE`[7] (Timer), `MEIE`[11] (External) | 個別割込みソースの許可マスク。CLINT タイマ有効化時に `MTIE=1`、PLIC 接続時に `MEIE=1` を設定 | 第6章・第9章 |
| `mtvec` | `0x305` | `BASE`[63:2] (4B アライン), `MODE`[1:0] (`0`=Direct / `1`=Vectored) | トラップ発生時のジャンプ先。Zephyr RV64 では既定で Direct モードとし全トラップを `_isr_wrapper`（`arch/riscv/core/isr.S`）へ集約 | 第3章・第6章 |
| `mscratch` | `0x340` | 64-bit 汎用スクラッチ | M-mode 専用退避領域。割込み進入時の割込みスタック切替や、ユーザーモード導入時のカーネル構造体ポインタ取得に利用 | 第6章・第11章 |
| `mepc` | `0x341` | 64-bit 仮想/物理 PC（命令アライン） | トラップ発生時 PC（同期例外は原因命令、非同期割込みは次の未実行命令）。`mret` で PC へ復帰。`ecall` 例外時はソフトウェアが `+4` 加算 | 第6章・第8章 |
| `mcause` | `0x342` | `Interrupt`[63] (1=非同期割込み / 0=同期例外), `Exception Code`[62:0] | トラップ要因識別。割込み: `3`=MSI, `7`=MTI (タイマ), `11`=MEI (PLIC 外部)。例外: `2`=Illegal inst, `5`/`7`=Load/Store fault, `8`/`11`=ECALL (U/M) | 第6章・第9章・第11章 |
| `mtval` | `0x343` | 64-bit 補足値（アドレスまたは命令ワード） | 例外原因の追加情報（アクセスフォルトアドレス、不正命令ビット列など）。非同期割込み時は通常 0 | 第6章・第12章 |
| `mip` | `0x344` | `MSIP`[3], `MTIP`[7], `MEIP`[11] | 各割込みの保留状態。`MTIP` は CLINT の `mtime >= mtimecmp` で自動アサートされ、`mtimecmp` 更新でクリアされる（`mip` 直接クリア不可） | 第6章・第9章 |
| `mhartid` | `0xF14` | 64-bit ハードウェアスレッド ID（読出し専用） | 実行中 hart の識別番号。`arch/riscv/core/reset.S` が `CONFIG_RV_BOOT_HART`（既定 0）と比較し、非ブート hart を待機させる | 第3章 |
| `pmpcfg0` / `pmpcfg2` | `0x3A0` / `0x3A2` | 8-bit × 8 エントリ/CSR: `L`[7] (Lock), `A`[4:3] (OFF/TOR/NA4/NAPOT), `X`[2], `W`[1], `R`[0] | 物理メモリ保護（PMP）属性設定。**RV64 では偶数番号（`pmpcfg0`, `pmpcfg2`, ...）のみ存在**。`arch/riscv/core/pmp.c` が管理 | 第11章 |
| `pmpaddr0`–`15` | `0x3B0`–`0x3BF` | 物理アドレス [55:2]（下位 2 bit 省略の 4B 単位、最大 `pmpaddr63`） | 各 PMP エントリの境界アドレスまたは NAPOT エンコード領域を指定。スタックガードや U-mode メモリ隔離に使用 | 第11章 |

```text
mstatus (RV64, 下位 16 ビット抜粋):
 15  14  13  12  11  10   9   8   7    6   5   4   3    2   1   0
+---+---+---+---+---+---+---+---+----+---+---+---+----+---+---+---+
|   |   FS  |  MPP  |   |   |   |MPIE|   |   |   | MIE|   |   |   |
+---+---+---+---+---+---+---+---+----+---+---+---+----+---+---+---+
  FS[14:13]: 00=Off, 01=Initial, 10=Clean, 11=Dirty
  MPP[12:11]: 11=M-mode, 01=S-mode, 00=U-mode
  MPIE[7] / MIE[3]: トラップ前 / 現在の M-mode 割込み許可

mcause (RV64, 64 ビット):
 63   62                                                         0
+----+------------------------------------------------------------+
|Intr|                    Exception Code                          |
+----+------------------------------------------------------------+
  Intr=1 (非同期割込み): 3=MSI, 7=MTI (CLINT), 11=MEI (PLIC)
  Intr=0 (同期例外):     2=Illegal inst, 5=Load fault, 7=Store fault,
                         8=ECALL(U-mode), 11=ECALL(M-mode)
```

### A.2.2 QEMU `virt` プラットフォーム MMIO 概要（`qemu_riscv64`）

| デバイス / レジスタ | 物理アドレス（QEMU `virt`） | 幅 | 役割と対応ドライバ | 参照章 |
|---|---|---|---|---|
| **CLINT** `msip` (hart 0) | `0x02000000` | 32-bit | bit 0 書込みで hart 0 の Machine Software Interrupt (`mip.MSIP`) を生成（SMP IPI 等で使用） | 第6章 |
| **CLINT** `mtimecmp` (hart 0) | `0x02004000` | 64-bit | 次回タイマ割込み比較値。`mtime >= mtimecmp` で `MTIP` 発火。`drivers/timer/riscv_machine_timer.c` が更新 | 第6章・第9章 |
| **CLINT** `mtime` | `0x0200BFF8` | 64-bit | 全 hart 共有のフリーランニングカウンタ（QEMU `virt` では 10 MHz 駆動）。時間経過計測の基準 | 第9章 |
| **PLIC** Priority / Pending | `0x0C000000` / `0x0C001000` | 32-bit 配列 | 外部割込みソースごとの優先度設定（`0x0C000000 + 4*irq`）と保留ビット参照 | 第6章 |
| **PLIC** Enable / Claim-Complete | `0x0C002000`〜 / `0x0C200000`〜 | 32-bit | コンテキスト別許可マスク、優先度閾値、および Claim（割込み ID 取得）/ Complete（処理完了通知） | 第6章 |
| **NS16550 UART** | `0x10000000` | 8-bit レジスタ群 | QEMU `virt` の標準シリアルコンソール。`drivers/serial/uart_ns16550.c` が `chosen/zephyr,console` 経由で制御 | 第4章・第5章 |

---

## A.3 主要 Kconfig シンボル早見表

Kconfig はコンパイル時にソース分岐・構造体サイズ・有効サブシステムを確定させます。「本ラボ設定」は [app/prj.conf](../../app/prj.conf) および [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) に明示された値を示します。

### アーキテクチャ・ブート・メモリ配置

| Kconfig シンボル | 既定傾向 / 本ラボ設定 | 機能と影響範囲 | 参照章 |
|---|---|---|---|
| `CONFIG_SMP` | 既定 `n` / ラボ `n` | マルチコア対称マルチプロセッシングの有効化。`n` の場合は単一 CPU 最適化されスピンロックの原子待ちが省略される | 第1章・第7章・第10章 |
| `CONFIG_RV_BOOT_HART` | 既定 `0` | RISC-V で起動処理を担うプライマリ hart ID。`reset.S` で `mhartid` と照合 | 第3章 |
| `CONFIG_INIT_ARCH_HW_AT_BOOT` | Cortex-M33 で既定 `y` | `z_arm_reset` で `CONTROL`/`VTOR`/`MSPLIM` 等を安全な初期値へ明示リセット | 第3章 |
| `CONFIG_CPU_CORTEX_M_HAS_SPLIM` | Armv8-M Mainline で `y` | `MSPLIM`/`PSPLIM` ハードウェアスタック下限レジスタの有無を示す SoC/アーキテクチャ能力シンボル | 第3章・第11章 |
| `CONFIG_XIP` | M33 実機/MPS2 で `y`, RV64 QEMU で `n` | Execute-In-Place。`y` のとき `.text`/`.rodata` を FLASH 上で直接実行し、起動時に `.data` のみ RAM へコピー | 第2章・第3章 |
| `CONFIG_ROM_START_OFFSET` | ボード依存（既定 `0x0`） | ベクタテーブル先頭前に確保するオフセット（ブートローダ用ヘッダ配置など） | 第2章 |

### スケジューラ・スレッド・コンテキストスイッチ

| Kconfig シンボル | 既定傾向 / 本ラボ設定 | 機能と影響範囲 | 参照章 |
|---|---|---|---|
| `CONFIG_MULTITHREADING` | 既定 `y` | マルチスレッド・スケジューラ有効化。`n` にすると `main()` 単独の超軽量シングルスレッド構成となる | 第3章・第7章 |
| `CONFIG_PREEMPT_ENABLED` / `CONFIG_COOP_ENABLED` | 既定ともに `y` | プリエンプティブスレッド（優先度 0 以上）および協調スレッド（負の優先度）のサポート | 第7章 |
| `CONFIG_NUM_PREEMPT_PRIORITIES` / `CONFIG_NUM_COOP_PRIORITIES` | 既定 `15` / `16` | 各優先度帯のレベル数。`SCHED_MULTIQ` 使用時の Ready Queue 配列サイズに直結 | 第7章 |
| `CONFIG_MAIN_STACK_SIZE` / `CONFIG_IDLE_STACK_SIZE` / `CONFIG_ISR_STACK_SIZE` | ラボ `MAIN=1024`, 他は arch 既定 | `main` スレッド・`idle` スレッド・割込みスタック（`z_interrupt_stacks`）の静的バイトサイズ | 第2章・第3章・第7章 |
| `CONFIG_SCHED_SIMPLE`（旧 `CONFIG_SCHED_DUMB`） / `CONFIG_SCHED_SCALABLE` / `CONFIG_SCHED_MULTIQ` | 既定 `SIMPLE`（小規模向け） | Ready Queue のデータ構造選択（単純連結リスト / 赤黒木 `_priq_rb` / 優先度別配列リスト） | 第7章 |
| `CONFIG_USE_SWITCH` | RV64 で `y`, Cortex-M33 で `n` | `arch_switch()` による同期スイッチ方式（RV64）か、`arch_swap()`＋PendSV 方式（Cortex-M33）かの選択 | 第8章 |
| `CONFIG_TIMESLICING` | 既定 `n` | 同一優先度のプリエンプティブスレッド間で一定時間ごとに強制ラウンドロビン切替を実行 | 第7章・第9章 |

### 割込み・システムタイマ

| Kconfig シンボル | 既定傾向 / 本ラボ設定 | 機能と影響範囲 | 参照章 |
|---|---|---|---|
| `CONFIG_SYS_CLOCK_TICKS_PER_SEC` | ボード/arch 既定（例: `10000` 等） | カーネル tick 周波数（Hz）。タイムアウト分解能とタイマ再設定頻度に影響 | 第9章 |
| `CONFIG_TICKLESS_KERNEL` | 既定 `y` | 周期ティック割込みを省き、次の最短タイムアウト時刻までタイマ割込みを遅延させて低消費電力化 | 第9章 |
| `CONFIG_CORTEX_M_SYSTICK` / `CONFIG_RISCV_MACHINE_TIMER` | 各アーキテクチャで `y` | Cortex-M SysTick / RISC-V CLINT Machine Timer ドライバの有効化 | 第9章 |
| `CONFIG_ZERO_LATENCY_IRQS` | Cortex-M33 で利用可能 | `BASEPRI` によるカーネルロックの影響を受けない最高優先度割込み（カーネル API 呼出し不可） | 第6章 |
| `CONFIG_GEN_ISR_TABLES` / `CONFIG_DYNAMIC_INTERRUPTS` | 既定 `y` / `n` | `_sw_isr_table` のビルド時静的生成（`gen_isr_tables.py`）と、実行時 `irq_connect_dynamic()` の許可 | 第2章・第6章 |

### デバイス・コンソール・ドライバ

| Kconfig シンボル | 既定傾向 / 本ラボ設定 | 機能と影響範囲 | 参照章 |
|---|---|---|---|
| `CONFIG_CONSOLE` / `CONFIG_SERIAL` / `CONFIG_UART_CONSOLE` | ラボ `y`（RA4E2 は `UART_CONSOLE=n`） | シリアルドライバおよび UART 経由コンソール出力の有効化 | 第5章 |
| `CONFIG_PRINTK` | ラボ `y` | 軽量カーネル出力 `printk()` の有効化（ISR 内からも呼出し可能） | 第5章・第12章 |
| `CONFIG_USE_SEGGER_RTT` / `CONFIG_RTT_CONSOLE` | RA4E2 のみ `y` | J-Link 経由の RAM リングバッファ高速コンソール（SEGGER RTT）を `printk()` 出力先へ接続 | 第5章・第12章 |
| `CONFIG_PINCTRL` | SoC 依存（RA4E2 で `y`） | Devicetree の `pinctrl-0` ノードに基づき周辺機器初期化前にピン多重化設定を自動適用 | 第4章・第5章 |
| `CONFIG_DEVICE_DEPS` | 既定 `n`（PM 等で有効化） | Devicetree 依存グラフからデバイス間依存関係ハンドルテーブルを生成 | 第4章・第5章 |

### メモリ保護・ユーザーモード・セキュリティ・FPU

| Kconfig シンボル | 既定傾向 / 本ラボ設定 | 機能と影響範囲 | 参照章 |
|---|---|---|---|
| `CONFIG_HW_STACK_PROTECTION` | ボード依存 | ハードウェア機構（M33 の `PSPLIM`/MPU または RV64 の PMP ガード）によるスタックオーバーフロー即時検出 | 第11章 |
| `CONFIG_ARM_MPU` / `CONFIG_PMP_STACK_GUARD` | アーキテクチャ依存 | Arm MPU または RISC-V PMP を用いたメモリ領域保護・スタックガードページの構成 | 第11章 |
| `CONFIG_USERSPACE` | 既定 `n` | 非特権スレッド（U-mode / `nPRIV=1`）、メモリドメイン隔離、および `__syscall` 境界検証（`z_vrfy_*`）を有効化 | 第11章 |
| `CONFIG_TRUSTED_EXECUTION_SECURE` / `_NONSECURE` | `mps2/an521/cpu0` は Secure 既定 | TrustZone-M の Secure / Non-Secure ビルド選択。SAU 設定や NSC（Non-Secure Callable）ゲート生成を制御 | 第11章 |
| `CONFIG_FPU` / `CONFIG_FPU_SHARING` | 既定 `n` | ハードウェア FPU 命令の許可と、複数スレッド間での FPU レジスタ自動退避・Lazy Stacking 管理 | 第8章 |

### デバッグ・最適化・診断

| Kconfig シンボル | 既定傾向 / 本ラボ設定 | 機能と影響範囲 | 参照章 |
|---|---|---|---|
| `CONFIG_DEBUG_OPTIMIZATIONS` / `CONFIG_NO_OPTIMIZATIONS` / `CONFIG_SIZE_OPTIMIZATIONS` | ラボ `DEBUG_OPTIMIZATIONS=y` (`-Og`) | コンパイラ最適化レベル。`-Og` は GDB での変数・行番号追跡とコードサイズを両立（`-O0` はサイズ増大に注意） | 第2章・第12章 |
| `CONFIG_ASSERT` | ラボ `y` | `__ASSERT()` マクロを有効化し、カーネル内部不変条件の破綻を即座に検出（製品版ではオーバーヘッド確認が必要） | 第10章・第12章 |
| `CONFIG_THREAD_NAME` / `CONFIG_THREAD_MONITOR` | 既定 `n` | スレッド名文字列の保持と全スレッド連結リスト（`_kernel.threads`）の維持。GDB のスレッド一覧調査に極めて有用 | 第7章・第12章 |
| `CONFIG_INIT_STACKS` / `CONFIG_STACK_SENTINEL` | 既定 `n` | スタック領域を `0xAA` で事前充填し未使用残量を計測可能化／スタック末尾の番兵値破壊を切替時に検査 | 第11章・第12章 |

---

## A.4 主要 Zephyr v4.3.0 ソースファイル・カーネル構造体索引

すべての外部リンクは Zephyr **v4.3.0** タグ固定です。

| 層 | ファイルパス（v4.3.0 公式リンク） | 代表シンボル / 構造体 | 対応章 |
|---|---|---|---|
| **公開 API / 構造体** | [`include/zephyr/kernel.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h) | `K_THREAD_DEFINE`, `K_SEM_DEFINE`, `k_sleep`, `k_sem_take`, `k_sem_give`, `struct k_sem`, `struct k_mutex` | 第1章・第7章・第10章 |
| **公開 API / 構造体** | [`include/zephyr/kernel_structs.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel_structs.h) | `struct k_thread`, `struct _thread_base`, `struct _cpu`, `struct z_kernel` (`_kernel`) | 第7章・第8章 |
| **公開 API / 構造体** | [`include/zephyr/device.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/device.h) | `struct device`, `struct device_ops`, `DEVICE_DT_DEFINE`, `DEVICE_DT_INST_DEFINE`, `DEVICE_DT_GET`, `device_is_ready` | 第4章・第5章 |
| **公開 API / 構造体** | [`include/zephyr/init.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/init.h) | `SYS_INIT`, `struct init_entry`, `INIT_LEVEL_*` (`EARLY`〜`APPLICATION`) | 第2章・第3章 |
| **公開 API / 構造体** | [`include/zephyr/spinlock.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/spinlock.h) | `struct k_spinlock`, `k_spin_lock`, `k_spin_unlock` | 第10章 |
| **共通カーネル** | [`kernel/init.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c) | `z_cstart`, `z_sys_init_run_level`, `prepare_multithreading`, `bg_thread_main`, `z_init_static_threads` | 第3章 |
| **共通カーネル** | [`kernel/device.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/device.c) | `do_device_init`, `z_device_state_init` | 第3章・第5章 |
| **共通カーネル** | [`kernel/sched.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c) | `z_ready_thread`, `z_unpend_first_thread`, `z_reschedule`, `z_get_next_switch_handle`, `z_tick_sleep` | 第7章・第8章・第9章 |
| **共通カーネル** | [`kernel/include/kswap.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/kswap.h) | `z_swap_irqlock`, `z_swap`, `arch_switch` / `arch_swap` 切替境界 | 第8章 |
| **共通カーネル** | [`kernel/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/thread.c) / [`lib/os/thread_entry.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/thread_entry.c) | `z_setup_new_thread`, `k_thread_create`, `z_thread_entry` | 第7章・第8章 |
| **共通カーネル** | [`kernel/timeout.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timeout.c) / [`kernel/include/timeout_q.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/timeout_q.h) | `struct _timeout`, `z_add_timeout`, `z_abort_timeout`, `z_add_thread_timeout`, `sys_clock_announce` | 第9章 |
| **共通カーネル** | [`kernel/sem.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sem.c) / [`kernel/mutex.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/mutex.c) | `z_impl_k_sem_take`, `z_impl_k_sem_give`, `z_impl_k_mutex_lock`（優先度継承） | 第10章 |
| **RV64 ポート** | [`arch/riscv/core/reset.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/reset.S) / [`arch/riscv/core/prep_c.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/prep_c.c) | `__reset`, `__initialize`, `z_prep_c` | 第3章 |
| **RV64 ポート** | [`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S) | `_isr_wrapper`, `__soc_handle_irq`, ECALL システムコールディスパッチ, `mret` 復帰経路 | 第6章・第8章・第11章 |
| **RV64 ポート** | [`arch/riscv/core/switch.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/switch.S) / [`arch/riscv/core/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/thread.c) | `z_riscv_switch`, `DO_CALLEE_SAVED`, `z_riscv_thread_start`, `arch_new_thread`, `arch_user_mode_enter` | 第8章・第11章 |
| **RV64 ポート** | [`arch/riscv/core/pmp.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/pmp.c) / [`include/zephyr/arch/riscv/syscall.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/arch/riscv/syscall.h) | `z_riscv_pmp_init`, `z_riscv_pmp_usermode_prepare`, `z_riscv_pmp_usermode_enable`, `z_riscv_pmp_stackguard_prepare`, `arch_syscall_invoke*` | 第11章 |
| **Cortex-M33 ポート** | [`arch/arm/core/cortex_m/vector_table.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/vector_table.S) / [`reset.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/reset.S) / [`prep_c.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/prep_c.c) | `_vector_table`, `z_arm_reset`, `z_prep_c` | 第3章・第6章 |
| **Cortex-M33 ポート** | [`arch/arm/core/cortex_m/isr_wrapper.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/isr_wrapper.c) / [`exc_exit.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/exc_exit.c) | `_isr_wrapper`, `z_arm_int_exit` | 第6章・第8章 |
| **Cortex-M33 ポート** | [`arch/arm/core/cortex_m/swap_helper.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S) / [`thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/thread.c) | `z_arm_pendsv`, `z_arm_svc`, `arch_new_thread`, `struct _callee_saved` | 第8章 |
| **Cortex-M33 ポート** | [`arch/arm/core/mpu/arm_mpu.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/mpu/arm_mpu.c) | `z_arm_mpu_init`, `z_arm_configure_dynamic_mpu_regions` | 第11章 |
| **タイマ / シリアル** | [`drivers/timer/riscv_machine_timer.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/riscv_machine_timer.c) / [`cortex_m_systick.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/cortex_m_systick.c) | `sys_clock_set_timeout`, `sys_clock_elapsed`, タイマ ISR | 第9章 |
| **タイマ / シリアル** | [`drivers/serial/uart_ns16550.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_ns16550.c) / [`uart_cmsdk_apb.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_cmsdk_apb.c) / [`uart_renesas_ra_sci.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_renesas_ra_sci.c) | 3 ターゲットそれぞれの UART ドライバ実装（`DEVICE_DT_INST_DEFINE`） | 第4章・第5章 |
| **DTS ツール鎖** | [`scripts/dts/python-devicetree/src/devicetree/edtlib.py`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/dts/python-devicetree/src/devicetree/edtlib.py) / [`scripts/dts/gen_defines.py`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/dts/gen_defines.py) | DTS と YAML バインディングの統合解析、`devicetree_generated.h` 生成 | 第4章 |
| **本リポジトリ固有** | [app/src/main.c](../../app/src/main.c) / [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) | 共通サンプル (`work_ready`, `worker_id`)、RA4E2 独自ボード DTS（20 MHz HOCO + PLL） | 全章・第12章 |

### A.4.1 主要カーネル構造体・`thread_state` ビット早見表（GDB 観察用）

GDB で `p _kernel.cpus[0]` や `p *(_kernel.cpus[0].current)` を参照する際の主要フィールド対応です。

| 構造体 | 代表フィールド | 役割と確認ポイント |
|---|---|---|
| `struct z_kernel` (`_kernel`) | `cpus[0]`, `ready_q`, `threads` | カーネル全体のルート状態。`cpus[0].current` が現在実行中スレッド（TCB）、`cpus[0].nested` が割込みネスト深度 |
| `struct k_thread` | `base.thread_state`, `base.prio`, `callee_saved`, `switch_handle`, `stack_info` | スレッド制御ブロック（TCB）。RV64（`CONFIG_USE_SWITCH=y`）は `callee_saved` に `sp, ra, s0-s11` を退避し、`switch_handle` に切替完了ハンドオフ用の TCB ポインタを保持。M33 は `callee_saved` に `r4-r11, psp` を保持 |
| `struct device` | `name`, `config`, `api`, `state`, `data`, `ops`, `flags` | `state->initialized` と `state->init_res` で `device_is_ready()` の成否を判定。`ops.init` が初期化関数ポインタ |
| `struct _timeout` | `node`, `fn`, `dticks` | タイムアウトキューの要素。`dticks` は直前ノードからの**差分 tick 数**を保持 |

`struct _thread_base` の `thread_state` ビットマスク（`include/zephyr/kernel_structs.h` 確認済み全ビット）:

| ビット | マスク値 | 定数名 | 意味 |
|---|---|---|---|
| bit 0 | `0x01` | `_THREAD_DUMMY` | 起動初期のダミースレッド（実体スレッドではない） |
| bit 1 | `0x02` | `_THREAD_PENDING` | セマフォ・ミューテックス等の Wait Queue で待機中 |
| bit 2 | `0x04` | `_THREAD_SLEEPING` | `k_sleep()` 等でタイムアウト満了を待機中 |
| bit 3 | `0x08` | `_THREAD_DEAD` | 実行終了済みスレッド |
| bit 4 | `0x10` | `_THREAD_SUSPENDED` | `k_thread_suspend()` で一時停止中 |
| bit 5 | `0x20` | `_THREAD_ABORTING` | `k_thread_abort()` による終了遷移処理中 |
| bit 6 | `0x40` | `_THREAD_PRESTART` | 初期化済みだが未開始（`k_thread_start()` または起動遅延待ち） |
| bit 7 | `0x80` | `_THREAD_QUEUED` | Ready Queue に登録済み（実行可能状態） |

---

## A.5 組み込み RTOS / Zephyr 専門用語集（Glossary）

| 用語 | 簡潔な定義 |
|---|---|
| **ABI** (Application Binary Interface) | 関数呼出し規約（引数レジスタ、戻り値、caller/callee-saved 区分、スタックアライメント）を定めるバイナリ仕様。Arm AAPCS / RISC-V psABI が代表例 |
| **BASEPRI** | Arm Cortex-M（Mainline）の優先度マスクレジスタ。設定値以上の数値（低優先度側）の例外を遮断し、より高優先度の割込みを許容する |
| **Bindings (YAML)** | `dts/bindings/*.yaml` に記述する Devicetree スキーマ定義。`compatible` 文字列に対応するプロパティ型・必須条件を規定する |
| **BSP** (Board Support Package) | 特定基板上で OS を動かすためのハードウェア定義・クロック設定・ピン配置・初期ドライバ構成の総称 |
| **Callee-saved / Caller-saved** | 関数呼出しをまたいで被呼出側が保存責任を持つレジスタ（例: ARM `r4-r11`, RV64 `s0-s11`）と、呼出側が退避するレジスタ（例: ARM `r0-r3`, RV64 `t0-t6, a0-a7`） |
| **CLINT** (Core Local Interruptor) | RISC-V のコア直結割込みコントローラ。`mtime`/`mtimecmp` タイマ割込み（MTI）とソフトウェア割込み（MSI）を生成する |
| **Cooperative Thread（協調スレッド）** | 負の優先度値を持つ Zephyr スレッド。自らブロックまたは `k_yield()` するまで、他のスレッドに CPU を奪われない |
| **CSR** (Control and Status Register) | RISC-V CPU 内部の制御・状態レジスタ群。通常のメモリ命令ではなく専用命令（`csrr`/`csrw` 等）でアクセスする |
| **Device Model** | Zephyr における統一デバイス抽象化。`struct device` に静的な設定（`config`）・API 関数表（`api`）・動的状態（`data`/`state`）を分離格納する |
| **Devicetree (DTS / DTSI / Overlay)** | ハードウェア構成を木構造で宣言する記述言語。SoC 共通の `.dtsi`、ボード固有の `.dts`、アプリ差分 `.overlay` を結合して利用する |
| **EDT** (Extended Devicetree) | `edtlib.py` が DTS と YAML バインディングを突合して構築する型付き中間表現。`gen_defines.py` がここから C マクロを生成する |
| **EXC_RETURN** | Arm Cortex-M で例外進入時に `LR` へ設定される特殊ビット列（`0xFFxxxxxx`）。分岐命令で読み込むことでハードウェア例外復帰を起動する |
| **Hart** (Hardware Thread) | RISC-V における独立した命令実行コンテキスト（ハードウェアスレッド）。`mhartid` CSR で識別される |
| **HIL** (Hardware-in-the-Loop) | 実機マイコンをデバッガ・計測系に接続し、自動書き込み・ブレークポイント検証・ログ比較を行う検証手法 |
| **IDAU / SAU** | Armv8-M TrustZone-M で物理アドレスの Secure / Non-Secure / NSC 属性を判定する固定回路（IDAU）およびプログラマブル設定ユニット（SAU） |
| **IRQ Lock** | `irq_lock()` / `irq_unlock()` による自 CPU 上の割込み遮断機構。UP 環境の最小排他プリミティブ（SMP ではスピンロックを併用） |
| **ISR** (Interrupt Service Routine) | ハードウェア割込みに応答して実行されるハンドラ。ブロックするカーネル API（`k_sleep` や待機付き `k_sem_take`）は呼べない |
| **Iterable Section** | リンカスクリプトの `STRUCT_SECTION_ITERABLE` 等で特定構造体を連続領域に配置し、実行時に配列のように走査する Zephyr 独自の静的登録機構 |
| **Kconfig** | Linux カーネル由来のコンパイル時設定システム。依存関係解決を経て `.config` と `autoconf.h` を生成する |
| **Lazy Stacking** | Arm Cortex-M FPU の遅延退避機能。例外進入時にスタック領域のみ確保し、ISR が実際に FPU 命令を実行した瞬間だけ `S0-S15` を退避する |
| **MMIO** (Memory-Mapped I/O) | 周辺機器の制御レジスタを通常の物理アドレス空間に割り当て、ロード・ストア命令（`volatile` アクセス）で操作する方式 |
| **MPU** (Memory Protection Unit) | Arm Cortex-M の領域単位メモリ保護ハードウェア。実行権限・R/W 属性を課し、スタック保護やユーザーモード隔離を実現する |
| **MSP / PSP** | Arm Cortex-M の 2 本のスタックポインタ。割込み・ブート用の Main Stack Pointer（MSP）とスレッド用の Process Stack Pointer（PSP） |
| **MSPLIM / PSPLIM** | Armv8-M Mainline で追加されたスタック下限監視レジスタ。スタックオーバーフロー時にメモリ破壊の前に UsageFault（`STKOF`）を発生させる |
| **NVIC** (Nested Vectored Interrupt Controller) | Arm Cortex-M コア統合の割込みコントローラ。ハードウェア優先度調停、ベクタ自動分岐、Tail-Chaining、ネスト割込みを担う |
| **PendSV** | Arm Cortex-M のソフトウェア保留可能な例外（例外番号 14）。最低優先度に設定し、全 ISR 完了後に安全にコンテキストスイッチを行う |
| **Pinctrl** | SoC の GPIO ピン多重化（UART TX/RX 等への機能切替）と電気的特性（プルアップ等）を Devicetree から統一管理するサブシステム |
| **PLIC** (Platform-Level Interrupt Controller) | RISC-V プラットフォームの外部割込み集約コントローラ。UART 等の周辺割込みを調停し `mip.MEIP` 経由で hart へ通知する |
| **PMP** (Physical Memory Protection) | RISC-V の物理アドレス保護機構。`pmpcfg` / `pmpaddr` で領域ごとの R/W/X 権限と Lock 属性を定義する |
| **Preemptive Thread（プリエンプティブスレッド）** | 0 以上の優先度値を持つ Zephyr スレッド。より高優先度のスレッドが実行可能になると、割込み復帰時などに即座に CPU を譲る |
| **Priority Inheritance（優先度継承）** | ミューテックス保持中の低優先度スレッドに対し、待機中の高優先度スレッドの優先度を一時的に引き継いで優先度逆転を防ぐ仕組み |
| **Ready Queue** | 実行可能（`QUEUED`）状態のスレッドを優先度順に管理するカーネルデータ構造。`SCHED_SIMPLE`（旧 `SCHED_DUMB`） / `SCALABLE` / `MULTIQ` から選択可能 |
| **RTT** (Real-Time Transfer) | SEGGER 社が提供する J-Link 経由の高速メモリリングバッファ通信方式。UART ピンや割込みを使わずにログ出力できる |
| **SCB** (System Control Block) | Arm Cortex-M のシステム制御 MMIO レジスタ群（`0xE000ED00`〜）。`VTOR`, `ICSR`, `AIRCR`, `SHPR`, フォルトステータス等を含む |
| **Spinlock** | `k_spin_lock()` による排他制御。割込みロックに加え、SMP 環境では他 CPU からの同時進入を原子変数でビジーウェイト抑止する |
| **SysTick** | Arm Cortex-M 標準内蔵の 24-bit ダウンカウンタタイマ（例外番号 15）。OS のシステムティック／タイムアウト基準クロックとして広く利用される |
| **TCB** (Thread Control Block) | スレッドの優先度・状態・スタック情報・退避レジスタを保持する管理構造体。Zephyr では `struct k_thread` がこれに該当する |
| **Tickless Kernel** | 固定周期のタイマ割込みを廃止し、タイムアウトキューの先頭期限に合わせて次回のタイマ割込み時刻だけを動的に設定する時間管理方式 |
| **Trap** | RISC-V における同期例外（不正命令・ECALL 等）と非同期割込み（タイマ・外部割込み等）を包括する制御遷移イベントの総称 |
| **West** | Zephyr 公式のマルチリポジトリ管理・ビルド・書き込み・デバッグ統合メタツール（`west.yml` でモジュール版数を固定） |
| **XIP** (Execute-In-Place) | プログラムコードを RAM へ展開せず、不揮発性メモリ（NOR Flash 等）上から CPU が直接命令フェッチして実行する方式 |

---

## A.6 公式仕様・参考資料リンク

本書の執筆・検証において参照した一次仕様書および公式ドキュメントは以下のとおりです。

- **Zephyr RTOS v4.3.0**
  - 公式ソースツリー（固定タグ）: [zephyrproject-rtos/zephyr `v4.3.0`](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0)
  - 参照コミット: [`3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`](https://github.com/zephyrproject-rtos/zephyr/commit/3568e1b6d5cdd51a6b964a2a1d6d29200fea2056)
  - 公式ドキュメント: [Zephyr Project Documentation](https://docs.zephyrproject.org/latest/)（ボード参照: [qemu_riscv64](https://docs.zephyrproject.org/latest/boards/qemu/riscv64/doc/index.html) / [mps2](https://docs.zephyrproject.org/latest/boards/arm/mps2/doc/index.html)）
  - Zephyr SDK 0.17.4: [sdk-ng v0.17.4 Release](https://github.com/zephyrproject-rtos/sdk-ng/releases/tag/v0.17.4)
- **CPU アーキテクチャ公式仕様**
  - Arm: [Armv8-M Architecture Reference Manual](https://developer.arm.com/documentation/ddi0553/latest/) / [Arm Cortex-M33 Processor Technical Reference Manual](https://developer.arm.com/documentation/100230/latest/)
  - RISC-V: [RISC-V ISA Specifications（Unprivileged Volume I / Privileged Volume II）](https://riscv.org/technical/specifications/)
- **Devicetree・実機ハードウェア仕様**
  - Devicetree 仕様: [Devicetree Specification](https://www.devicetree.org/specifications/)
  - Renesas FPB-RA4E2: [Renesas FPB-RA4E2 製品ページ・データシート](https://www.renesas.com/ja/design-resources/boards-kits/fpb-ra4e2)
- **本リポジトリ内の関連資料**
  - [9章実習コース（`docs/architecture/README.md`）](../architecture/README.md) — GDB ハンズオン入門教材
  - [検証記録（`docs/validation.md`）](../validation.md) — 3 ターゲットのビルド・QEMU/GDB ベースライン実測記録
  - [実機ペリフェラル評価（`examples/fpb_ra4e2/README.md`）](../../examples/fpb_ra4e2/README.md) — FPB-RA4E2 実測ログとサンプル群

---

[前章: 第12章 ポーティング設計・GDB/QEMU/HIL 検証とトラブルシューティング](ch12-porting-debugging-verification.md) | [目次](README.md)
