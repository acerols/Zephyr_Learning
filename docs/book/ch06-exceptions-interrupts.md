# 第6章 例外・割込みアーキテクチャ — NVIC と RISC-V Trap 徹底比較

## 本章で学ぶこと

リアルタイム OS（RTOS）が「リアルタイム」であるための心臓部は、**例外・割込み（Exception / Interrupt / Trap）アーキテクチャ**です。本リポジトリのサンプルアプリ（[app/src/main.c](../../app/src/main.c)）でも、`main()` が `k_sleep(K_MSEC(1000))` で眠っている間、1 秒後に正確に起床して `k_sem_give(&work_ready)` を実行できるのは、ハードウェアタイマが CPU へ割込みを通知し、ISR（Interrupt Service Routine）がカーネルのタイムアウト機構を駆動しているからです。

しかし、CPU が実行中の命令列を中断し、コンテキストを退避して ISR を実行し、必要なら別スレッドへ切り替えて復帰する仕組みは、**Arm Cortex-M33（Armv8-M Mainline）** と **RISC-V 64（RV64 M-mode）** で設計思想が真っ向から異なります。Cortex-M33 は NVIC（Nested Vectored Interrupt Controller）とハードウェア自動スタッキングによって「ハードウェアが重い仕事を引き受ける」設計を採る一方、RV64 は最小限の CSR（Control and Status Register）更新だけをハードウェアで行い、レジスタ退避やスタック切替をソフトウェア（`_isr_wrapper`）に委ねる RISC らしい設計を採ります。

本章では、両アーキテクチャのハードウェア仕様（レジスタ・ビットフィールド・スタックレイアウト）と Zephyr v4.3.0 のアーキテクチャポート実装を徹底対比し、割込みが来ない・止まらない・クラッシュするといった現場の難題を根拠を持って解決できる力を養います。

---

## 6.1 割込み・例外・トラップの基本概念

アーキテクチャごとの細部に入る前に、混乱しやすい基本用語と状態概念を正確に定義しておきます。

### 非同期割込み（IRQ）と同期例外（Exception）

- **非同期割込み（Asynchronous Interrupt / IRQ）**: タイマ満了、UART の 1 バイト受信、GPIO ピンのエッジ変化など、CPU が現在実行している命令ストリームとは独立した外部・周辺イベントに起因して発生する制御移行です。
- **同期例外（Synchronous Exception）**: CPU 自身が実行した特定の命令に起因して発生する制御移行です。不正命令（Illegal Instruction）、未許可メモリアクセス（BusFault / Load Access Fault）、ゼロ除算などの異常系だけでなく、OS のシステムコールを意図的に呼び出す `SVC`（Arm）や `ECALL`（RISC-V）も含まれます。
- **アーキテクチャ用語の対応**: Arm Cortex-M では、外部割込みも内部 Fault もすべて統一的な「**例外番号（Exception Number）**」の空間で扱います。一方、RISC-V 仕様書では非同期割込みと同期例外を総称して「**トラップ（Trap）**」と呼び、`mcause` レジスタの最上位ビットで両者を区別します。

### Pending / Enable / Active / Mask の厳密な区別

割込みデバッグで最も多い誤解は、以下の 4 状態を混同することです。

| 状態・制御 | 主体 | 意味と挙動 |
|---|---|---|
| **Pending（保留）** | 周辺機器 / 割込みコントローラ | 割込み要求が発生して到着しているが、まだ CPU に受理・処理完了されていない状態。 |
| **Enable（許可）** | 周辺機器 / 割込みコントローラ | 該当する個別の割込みソースを CPU へ通すかどうかのスイッチ（例: NVIC `ISER`、`mie.MTIE`）。 |
| **Active（実行中）** | CPU / 割込みコントローラ | CPU が現在その割込みハンドラを実行中（またはさらに高優先度の割込みにプリエンプトされて待機中）である状態。 |
| **Mask（マスク）** | CPU コア | CPU が大域的または優先度閾値以下の割込みを一時的に受理しない状態（例: `PRIMASK`, `BASEPRI`, `mstatus.MIE`）。**周辺機器側の Pending フラグを消す操作ではない**ため、マスク解除直後に保留中の割込みが即座に発火する。 |

### 割込みネストとリアルタイム応答性

ある低優先度の割込み A を実行中に、より高優先度の割込み B が到着したとき、割込み A を一時中断して割込み B を先に処理することを**割込みネスト（Interrupt Nesting / Preemption）**と呼びます。割込み要求の発生から ISR の先頭命令が実行されるまでの時間（**割込みレイテンシ**）を最小化し、かつ後続の割込みを阻害しないため、RTOS の ISR は原則として「ハードウェア状態の回収とイベント通知（トップハーフ）」だけを短時間で終え、重い処理はスレッド（ボトムハーフ）へ委譲する設計を採ります。

---

## 6.2 Cortex-M33（Armv8-M Mainline）の例外・割込みハードウェアと Zephyr 実装

Cortex-M33 の最大の特徴は、**NVIC（外部割込み管理）** と **SCB（System Control Block：内部システム例外管理）** が CPU コアと密結合しており、例外進入時のコンテキスト退避・ベクタジャンプ・優先度調停・復帰までをハードウェアが自律的に実行する点にあります。

### NVIC と SCB システムレジスタ詳細表

Armv8-M Mainline のシステム制御空間（SCS: `0xE000E000`〜）に配置される主要レジスタは以下の通りです（ソース確認済み：Armv8-M Architecture Reference Manual および Zephyr v4.3.0）。

| レジスタ名 | アドレス | 主要ビットフィールドと役割 |
|---|---|---|
| `SCB->ICSR` | `0xE000ED04` | **Interrupt Control and State Register**。`PENDSVSET`（bit 28: 1 書込みで PendSV を Pending）、`PENDSVCLR`（bit 27: クリア）、`PENDSTSET`（bit 26: SysTick Pending）、`VECTPENDING`（bits[20:12]: 次に実行待機中の最高優先度例外番号）、`VECTACTIVE`（bits[8:0]: 現在実行中の例外番号。0=Thread mode、14=PendSV、15=SysTick、16+=外部 IRQ）。 |
| `SCB->VTOR` | `0xE000ED08` | **Vector Table Offset Register**。例外ベクタテーブルの先頭アドレスを指定（実装依存のアラインメント制約あり）。Security state ごとにバンクされる。 |
| `SCB->AIRCR` | `0xE000ED0C` | **Application Interrupt and Reset Control Register**。書込み時は上位 16 bit に `VECTKEY`（`0x05FA`）が必須。`PRIGROUP`（bits[10:8]）で優先度値の Group Priority（ネスト可否判定）と Subpriority（同時 Pending 時の調停）の分割ビット位置を決定する。 |
| `SCB->SHPR1..3` | `0xE000ED18`〜`0xE000ED20` | **System Handler Priority Registers**。`SHPR1`（例外 4〜7: MemManage, BusFault, UsageFault, SecureFault）、`SHPR2`（例外 11: SVCall）、`SHPR3`（例外 14: PendSV、例外 15: SysTick）の各 8 bit 優先度を設定。 |
| `NVIC->ISER0..15` | `0xE000E100`〜 | **Interrupt Set-Enable Registers**。bit `n` に 1 を書くと外部 IRQ `n`（例外番号 `16 + n`）を許可。0 書込みは無視。 |
| `NVIC->ICER0..15` | `0xE000E180`〜 | **Interrupt Clear-Enable Registers**。bit `n` に 1 を書くと外部 IRQ `n` を禁止。 |
| `NVIC->ISPR0..15` | `0xE000E200`〜 | **Interrupt Set-Pending Registers**。ソフトウェアから外部 IRQ `n` を Pending にする。 |
| `NVIC->ICPR0..15` | `0xE000E280`〜 | **Interrupt Clear-Pending Registers**。外部 IRQ `n` の Pending 状態をクリアする。 |
| `NVIC->IABR0..15` | `0xE000E300`〜 | **Interrupt Active Bit Registers**（読取り専用）。bit `n` が 1 なら外部 IRQ `n` が Active。 |
| `NVIC->IPR0..123` | `0xE000E400`〜 | **Interrupt Priority Registers**。1 IRQ あたり 8 bit 割当。MCU が実装する優先度ビット幅（例: 3 bit や 4 bit）は**上位ビット詰め（MSB aligned）**で解釈される点に注意。 |

`SCB->ICSR`（`0xE000ED04`）と Armv8-M の `EXC_RETURN` は、デバッガで割込み状態を診断する際に最も頻繁に読むビット列です。正確なビット配置を以下に示します。

```text
SCB->ICSR (0xE000ED04, 32-bit):
 31   30   28   27   26   25     22  20       12   8        0
+----+----+----+----+----+----+--+--+-----------+--+---------+
|PEND|PEND|PEND|PEND|PEND|PEND|..|IS|VECTPENDING|..|VECTACTV |
|NMI |NMI |SV  |SV  |ST  |ST  |  |RP| (9 bits)  |  |(9 bits) |
|SET |CLR |SET |CLR |SET |CLR |  |ND|           |  |         |
+----+----+----+----+----+----+--+--+-----------+--+---------+
 bit31 b30 b28  b27  b26  b25        bits[20:12]    bits[8:0]
 NMI   NMI PendSV    SysTick         待機最高例外    現在実行中例外
 ※ bit31 は Armv8-M Mainline で PENDNMISET（Armv7-M 旧称 NMIPENDSET）、bit30 は PENDNMICLR

Armv8-M EXC_RETURN (Handler 進入時に LR へ自動設定される 32-bit 特殊値):
 31                    24 23                  7   6   5   4   3   2  1  0
+------------------------+---------------------+---+---+---+---+---+--+--+
|       1111_1111        |    1111...1111      | S |DC |FT |Mod|SPS|0 |ES|
|        (0xFF)          |     (予約: 1)        |   |RS |ype| e |EL |  |  |
+------------------------+---------------------+---+---+---+---+---+--+--+
  S (bit6)    : 1=Secure スタックにフレーム退避, 0=Non-Secure スタック
  DCRS (bit5) : 1=デフォルトcallee退避規則, 0=Secure側で追加退避済み
  FType (bit4): 1=基本フレーム (8ワード), 0=FPU 拡張フレーム (26ワード)
  Mode (bit3) : 1=Thread mode へ復帰, 0=Handler mode へ復帰 (ネスト戻り)
  SPSEL (bit2): 1=PSP から復元, 0=MSP から復元
  ES (bit0)   : 1=Secure 状態へ復帰, 0=Non-Secure 状態へ復帰
```

代表的な `EXC_RETURN` の値を表で把握しておくと、GDB で `$lr` を見た瞬間に「どのセキュリティ状態・モード・スタック・フレーム種別から割り込まれたか」を即座に判別できます（Armv8-M では従来の Armv7-M との後方互換性を保つよう、`S=1, DCRS=1, ES=1` が `0xFFFFFFFD` / `0xFFFFFFF1` に対応する設計になっています）。

| `EXC_RETURN` 値 | `S` (bit6) | `FType` (bit4) | `Mode` (bit3) | `SPSEL` (bit2) | `ES` (bit0) | 復帰先の意味 |
|---|---:|---:|---:|---:|---:|---|
| `0xFFFFFFFD` | 1 | 1 | 1 | 1 | 1 | Secure（または TrustZone 無効時）、Thread mode、PSP、基本 8 ワードフレーム |
| `0xFFFFFFF1` | 1 | 1 | 0 | 0 | 1 | Secure（または TrustZone 無効時）、Handler mode、MSP、基本 8 ワードフレーム（ネスト復帰） |
| `0xFFFFFFED` | 1 | 0 | 1 | 1 | 1 | Secure（または TrustZone 無効時）、Thread mode、PSP、FPU 拡張フレーム |
| `0xFFFFFFBC` | 0 | 1 | 1 | 1 | 0 | Non-Secure（TrustZone 有効時）、Thread mode、PSP、基本 8 ワードフレーム |

### 例外番号空間と優先度数値規約

Cortex-M33 の例外ベクタテーブルは、エントリ 0 に初期 `MSP` 値を置き、エントリ 1 以降に例外ハンドラアドレス（Thumb 状態を示す LSB=1）が並びます。**優先度は数値が小さいほど高優先度**という規約です。

| 例外番号 | 名称 | 優先度種別 | Zephyr での主な役割 |
|---:|---|---|---|
| 1 | Reset | 固定 (-3) | `z_arm_reset`（第3章） |
| 2 | NMI | 固定 (-2) | ノンマスカブル割込み（`PRIMASK`/`BASEPRI` でマスク不可） |
| 3 | HardFault | 固定 (-1) | 回復不能・エスカレーション Fault 処理（`z_arm_hard_fault`） |
| 4 | MemManage | 可変 (`SHPR1`) | MPU 違反・実行禁止違反（`z_arm_mpu_fault`） |
| 5 | BusFault | 可変 (`SHPR1`) | バスエラー・未実装アドレス・クロック停止ペリフェラルアクセス |
| 6 | UsageFault | 可変 (`SHPR1`) | 未定義命令・非整列アクセス・`MSPLIM`/`PSPLIM` スタック下限違反（STKOF） |
| 7 | SecureFault | 可変 (`SHPR1`) | Armv8-M TrustZone 固有のセキュリティ境界違反 |
| 11 | SVCall | 可変 (`SHPR2`) | `SVC` 命令によるシステムコール・初期スレッド起動（`z_arm_svc`） |
| 14 | **PendSV** | 可変 (`SHPR3`) | **最低優先度**に設定し、遅延コンテキストスイッチ（`z_arm_pendsv`、第8章）に使用 |
| 15 | **SysTick** | 可変 (`SHPR3`) | システムタイマ（`sys_clock_isr`、第9章） |
| 16+ | 外部 IRQ 0..N | 可変 (`NVIC_IPR`) | UART・GPIO・DMA・SPI 等の周辺割込み（`IRQ n = 例外番号 16 + n`） |

### ハードウェア自動スタッキングと 8 ワード基本例外フレーム

Cortex-M33 で例外が発生すると、CPU ハードウェアは命令実行を中断し、**中断直前に使用していたスタック**（Thread mode で `CONTROL.SPSEL=1` なら `PSP`、Handler mode 中のネストなら `MSP`）へ **8 ワード（32 バイト）の基本例外フレーム**を自動的にプッシュします。その後、Handler mode へ移行してスタックポインタを **`MSP`**（割込みスタック：`z_interrupt_stacks`）へ切り替え、`LR` に特殊値 **`EXC_RETURN`** を書き込んでから、ベクタテーブルから読み出したハンドラ先頭へ分岐します。

```text
  高位アドレス (Higher Address)
  +---------------------------------------------------+  <-- 例外発生直前の SP (PSP または MSP)
  |  [任意: 4 バイト整列パディング (xPSR.bit9 = 1時)]   |
  +---------------------------------------------------+
  |  [FPU 有効かつ CONTROL.FPCA=1 時のみ:              |
  |   予約(4B), FPSCR(4B), S15..S0(64B) = 計 72 バイト] |
  +---------------------------------------------------+
  |  SP + 0x1C : xPSR   (bit9=整列記録, bit24=Tビット)  |  <-- ハードウェアが自動プッシュ開始
  |  SP + 0x18 : PC     (ReturnAddress: 復帰先命令)    |
  |  SP + 0x14 : LR     (中断前の R14)                 |
  |  SP + 0x10 : R12    (IP: Intra-Procedure scratch) |
  |  SP + 0x0C : R3                                   |
  |  SP + 0x08 : R2                                   |
  |  SP + 0x04 : R1                                   |
  |  SP + 0x00 : R0                                   |  <-- 例外進入後の退避先 SP
  +---------------------------------------------------+
  低位アドレス (Lower Address)
```

この自動スタッキングには、組み込み OS 設計上極めて重要な 4 つの仕組みが組み込まれています。

1. **AAPCS との完全整合**: 自動退避される `R0-R3, R12, LR` は Arm ABI（AAPCS）の caller-saved レジスタ群と完全一致します。したがって、C 言語で普通に書いた関数をそのまま例外ハンドラとしてベクタテーブルへ登録でき、アセンブララッパーなしで C コードへ入れるのです。
2. **8 バイトスタック整列（`xPSR.bit9`）**: AAPCS は関数入口での 8 バイト境界整列を要求します。例外発生時の SP が 4 バイト境界だった場合、ハードウェアが自動的に 4 バイトのパディングを挟んで 8 バイト整列させ、退避した `xPSR` の bit 9 を `1` にセットします。復帰時はこの bit 9 を見てパディングを自動除去します。
3. **FPU 拡張フレームと Lazy Stacking**: FPU 搭載構成でスレッドが浮動小数点命令を実行済み（`CONTROL.FPCA=1`）の場合、追加で 18 ワード（`S0-S15`, `FPSCR`, 予約）の領域が確保されます。`FPCCR.LSPEN=1`（Lazy Stacking）有効時は、例外入口で実際の `S0-S15` 退避を行わず領域確保だけにとどめ、ISR が実際に FPU 命令を実行した瞬間だけハードウェアが退避を行うことで割込みレイテンシ悪化を防ぎます。
4. **`EXC_RETURN`・Tail-Chaining・Late-Arrival**:
   - ハンドラから `bx lr` 等で `LR` に格納された上記の **`EXC_RETURN`**（`0xFFFFFFFD` 等）へ分岐すると、CPU がそのビット列に従ってモード・スタック・フレーム種別を判定し、ハードウェアアンスタッキングを自動実行します。
   - **Tail-Chaining（テールチェイニング）**: 例外 A の終了時に別の例外 B が Pending であれば、アンスタッキング→再スタッキングを丸ごと省略し、数サイクルで直接例外 B のハンドラへ飛びます。
   - **Late-Arrival（レイトアライバル）**: 低優先度例外のスタッキング処理中に高優先度例外が到着すると、進行中のスタッキングを共有したまま高優先度ハンドラを先に起動します。

```text
Tail-Chaining による連続例外の高速遷移 (例: SysTick 完了直後に PendSV 起動):

[従来型 CPU (最適化なし)]
Thread --> [Push] --> ISR A (SysTick) --> [Pop] --> [Push] --> ISR B (PendSV) --> [Pop] --> Thread
                                          |<-- 無駄なメモリ往復 -->|

[Cortex-M33 (Tail-Chaining)]
Thread --> [Push] --> ISR A (SysTick) ==(数サイクル直接遷移)==> ISR B (PendSV) --> [Pop] --> Thread
                                      ^-- Pop/Push を完全省略し割込みレイテンシを最小化
```

### 割込みマスク機構比較（`PRIMASK` / `BASEPRI` / `FAULTMASK`）と `arch_irq_lock()`

| マスクレジスタ | 効力範囲 | 主な用途 |
|---|---|---|
| `PRIMASK` (bit 0) | 1 にすると**全構成可能例外（優先度 0 以上）をマスク**（NMI・HardFault は除く）。 | Cortex-M0/M0+（`BASEPRI` 非搭載）や完全割込み禁止が必要な最小区間。 |
| `BASEPRI` (8 bit) | 非ゼロ値 `N` を書くと、**優先度値 `>= N`（`N` と同等または低優先度）の例外をマスク**。0 はマスク無効。 | **Cortex-M33 の Zephyr `arch_irq_lock()` 標準機構**。 |
| `FAULTMASK` (bit 0) | HardFault まで含めてマスク（NMI のみ許可）。例外復帰時にハードウェアが自動クリア。 | 重大 Fault 処理内部の極限定用途。 |

Zephyr の Cortex-M33 ポート（`CONFIG_ARMV7_M_ARMV8_M_MAINLINE`）が `arch_irq_lock()` に `PRIMASK` ではなく **`BASEPRI`** を採用する理由は明確です。`BASEPRI` に `_EXC_IRQ_DEFAULT_PRIO` 相当の閾値を設定することで、通常のカーネル管理 IRQ や PendSV/SysTick は安全にロックしつつ、それより高い数値上「小さい」優先度（例: 優先度 0）を割り当てた **`CONFIG_ZERO_LATENCY_IRQS`**（モータ制御 PWM や超高精度パルス計測など）をカーネルのクリティカルセクション中でも一切遅延させずに割り込ませられるからです。

### Zephyr（Cortex-M33）の 3 つの割込みディスパッチ経路

```mermaid
flowchart TD
    A["ハードウェア例外/IRQ 発生 (自動スタッキング後 MSP へ切替)"] --> B{"ベクタテーブル登録形態"}
    B -- "1. 通常 IRQ (IRQ_CONNECT)" --> C["z_arm_isr_wrapper (arch/arm/core/cortex_m/isr_wrapper.c)"]
    C --> D["IPSR から例外番号取得 -> irq = IPSR - 16"]
    D --> E["_sw_isr_table[irq].isr (arg) を呼出し"]
    E --> F["z_arm_int_exit (arch/arm/core/cortex_m/exc_exit.c)"]
    B -- "2. Direct IRQ (IRQ_DIRECT_CONNECT / SysTick)" --> G["直接ハンドラ呼出し (例: sys_clock_isr)"]
    G --> H["ハンドラ末尾で明示的に z_arm_int_exit または ISR_DIRECT_FOOTER"]
    F --> I{"別スレッドへの切替が必要か"}
    H --> I
    I -- "はい" --> J["SCB->ICSR に PENDSVSET (bit28) を書込み"]
    I -- "いいえ" --> K["bx lr (EXC_RETURN) で元のコンテキストへ復帰"]
    J --> K
    B -- "3. Zero-Latency IRQ (CONFIG_ZERO_LATENCY_IRQS)" --> L["BASEPRI 無視で最速実行 (カーネル API 呼出し厳禁)"]
    L --> K
```

1. **通常 IRQ（`IRQ_CONNECT`）**: コンパイル時に `_sw_isr_table[irq]` へ `(isr, arg)` を登録し、ハードウェアベクタテーブルには共通ラッパー `z_arm_isr_wrapper`（[`arch/arm/core/cortex_m/isr_wrapper.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/isr_wrapper.c)）を配置します。`z_arm_isr_wrapper` の内部処理は次の流れで進みます。
   - ① `z_arm_isr_enter()` で省電力状態復帰通知やトレース・実行時間計測フック（構成有効時）を実行する。
   - ② `IPSR`（`xPSR` の下位 9 bit：`__get_IPSR()`）を読み出し、システム例外分 `16` を引いて外部 IRQ 番号 `irq = IPSR - 16` を算出する。
   - ③ `const struct _isr_table_entry *ite = &_sw_isr_table[irq];` を参照し、`ite->isr(ite->arg)` で個別ドライバの ISR（例: `uart_cmsdk_apb_isr(dev)`）を呼び出す。
   - ④ 末尾で `z_arm_int_exit()`（[`arch/arm/core/cortex_m/exc_exit.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/exc_exit.c)）を呼び出す。`z_arm_int_exit()` は `arch_irq_lock()` で割込みをロックした上で、現在スレッドがプリエンプト可能かつ Ready Queue 先頭（`_kernel.ready_q.cache`）が別スレッドに変化しているかを検査し、切替が必要なら `SCB->ICSR = SCB_ICSR_PENDSVSET_Msk`（bit 28）をセットする。これにより、すべての通常 ISR が完了した直後に最低優先度の PendSV（例外 14）が Tail-Chaining で起動し、コンテキストスイッチを実行する。
2. **Direct IRQ（`IRQ_DIRECT_CONNECT` / 直接ベクタ）**: SysTick の `sys_clock_isr`（[`drivers/timer/cortex_m_systick.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/cortex_m_systick.c)）のように、`vector_table.S` から直接 C 関数へ遷移する経路です。`_sw_isr_table` 引きのコストを省けますが、再スケジュールを伴うカーネル API（`sys_clock_announce()` や `k_sem_give()` 等）を呼ぶ場合は、末尾で必ず `z_arm_int_exit()`（または `ISR_DIRECT_FOOTER(1)`）を呼ぶ責務があります。
3. **Zero-Latency IRQ（`CONFIG_ZERO_LATENCY_IRQS`）**: `BASEPRI` の保護対象外で動作するため、`arch_irq_lock()` 中のカーネル内部データ構造（Ready Queue 等）と競合します。そのため、Zero-Latency ISR から Zephyr カーネル API を呼び出すことは厳禁です。

---

## 6.3 RISC-V 64（RV64 M-mode）のトラップ・割込みハードウェアと Zephyr 実装

Cortex-M33 の至れり尽くせりのハードウェア自動化に対し、RISC-V 64（QEMU `virt`、Machine mode = 最高特権モード）の設計哲学は徹底してシンプルです。トラップ発生時、CPU ハードウェアが行うのは以下の 4 操作だけです。

1. `mepc` に中断時の PC を保存する
2. `mcause` に割込み/例外の原因コードを書き込む（異常アドレス等を伴う同期例外時は `mtval` にも記録）
3. `mstatus.MPIE ← mstatus.MIE`、`mstatus.MIE ← 0`（割込み自動禁止）、`mstatus.MPP ← トラップ前の特権モード` を更新する
4. `PC` を `mtvec` が指すトラップハンドラアドレスへジャンプする

**汎用レジスタの退避も、スタックポインタの切替も、ハードウェアは一切行いません。** それらはすべて Zephyr のアセンブラ入口 `_isr_wrapper`（[`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S)）の責務です。

### M-mode CSR 完全ビットフィールド解説（RV64: 64 bit 幅）

```text
mcause (64-bit):
 63   62                                                       0
+----+----------------------------------------------------------+
|Int |                  Exception Code (63 bits)                |
+----+----------------------------------------------------------+
  ^-- 1: 非同期割込み (例: 0x8000000000000007 = Machine Timer Interrupt)
      0: 同期例外     (例: 0x0000000000000002 = Illegal Instruction)

mstatus (抜粋ビット):
 ...  14..13   12..11    ...     7       ...      3      ...
+----+-------+--------+-------+------+---------+------+-------+
|    |  FS   |  MPP   |       | MPIE |         | MIE  |       |
+----+-------+--------+-------+------+---------+------+-------+
      FPU状態 復帰特権         前MIE            現在MIE
```

| CSR 名 | 主要ビット位置 | 役割と代表的な値 |
|---|---|---|
| `mtvec` | `BASE` bits[63:2], `MODE` bits[1:0] | トラップ入口ベースアドレス。`MODE=0`（**Direct**）は全トラップが `BASE` へジャンプ、`MODE=1`（**Vectored**）は同期例外が `BASE`、非同期割込みが `BASE + 4 × cause` へジャンプ。 |
| `mcause` | `Interrupt` bit 63, `Code` bits[62:0] | 非同期割込み代表値: **3**=MSI（Machine Software）、**7**=MTI（Machine Timer）、**11**=MEI（Machine External）。同期例外代表値: **2**=Illegal Instruction、**5**=Load Access Fault、**7**=Store/AMO Access Fault、**8**=ECALL from U-mode、**11**=ECALL from M-mode。 |
| `mepc` | 64 bit アドレス | 復帰 PC。非同期割込みでは次に実行すべき命令 PC、同期例外では例外を起こした命令 PC を保持（`ECALL` 復帰時はソフトウェアで `+4` して次命令へ進める）。 |
| `mstatus` | `MIE` (bit 3), `MPIE` (bit 7), `MPP` (bits[12:11]), `FS` (bits[14:13]) | `MIE`: M-mode 大域割込み許可。`MPIE`: トラップ前 `MIE` の退避先。`MPP`: トラップ前特権モード（M-mode=`11b`=3、U-mode=`00b`=0）。`FS`: 浮動小数点ユニット状態（00=Off, 01=Initial, 10=Clean, 11=Dirty）。 |
| `mie` / `mip` | bit 3 (`MSIE`/`MSIP`), bit 7 (`MTIE`/`MTIP`), bit 11 (`MEIE`/`MEIP`) | CPU ローカルな個別割込みの許可（`mie`）と保留状態（`mip`）。例えば `mie.MTIE=1` かつ `mstatus.MIE=1` で `mip.MTIP=1` になると MTI（cause 7）が発火する。 |
| `mscratch` | 64 bit 汎用作業 CSR | M-mode ソフトウェア専用の退避・作業レジスタ。Zephyr では構成に応じて `_current_cpu`（`&_kernel.cpus[0]`）ポインタ保持や U-mode からのトラップ入口での一時レジスタ退避に使用。 |

### 2 層割込みコントローラ構造：CLINT と PLIC

RISC-V（QEMU `virt` プラットフォーム：`dts/riscv/qemu/virt-riscv.dtsi`）では、割込みソースが「CPU に直結するローカル割込み（CLINT）」と「多数の外部周辺機器を集約する外部割込みコントローラ（PLIC）」の 2 層に分かれています。

1. **CLINT（Core-Local Interruptor）**:
   - **タイマ割込み（MTI: IRQ 7）**: 64 bit フリーランカウンタ `mtime`（`0x0200BFF8`）と hart 0 用比較レジスタ `mtimecmp`（`0x02004000`）を持ち、`mtime >= mtimecmp` の条件が成立している間、`mip.MTIP`（bit 7）がアサートされ続けます。**クリアする方法は `mtimecmp` へ現在より未来の値を書き込むこと**です（専用クリアビットはありません）。
   - **ソフトウェア割込み（MSI: IRQ 3）**: `msip` レジスタ（`0x02000000`）への 1 書込みで `mip.MSIP` を立て、SMP 構成でのコア間割込み（IPI）等に使います。
2. **PLIC（Platform-Level Interrupt Controller）**:
   - UART（NS16550）や VirtIO などの外部 IRQ ソースをまとめて調停し、hart の 1 本の外部割込み線 `mip.MEIP`（IRQ 11）へ通知します。
   - **4 つの主要レジスタ群**: ①各ソースの **Priority**（0 は無効、数値が大きいほど高優先度 — Cortex-M とは大小が逆である点に注意）、②hart コンテキストごとの **Enable** ビットマップ、③受理下限を決める **Threshold**、④割込み取得と完了通知を行う **Claim / Complete** レジスタ。
   - **Claim-Complete ハンドシェイク**: MEI（IRQ 11）で PLIC ハンドラが起動すると、まず **Claim レジスタを読む**ことで現在 Pending の中で最高優先度の外部 IRQ 番号を取得します（読出しの副作用でそのソースの Pending が自動クリアされます）。続いて該当ドライバの ISR（例: NS16550 ISR）を実行し、最後に **Complete レジスタへ同じ IRQ 番号を書き戻す**ことで PLIC に処理完了を通知します。

| コントローラ | 代表レジスタ（QEMU `virt` 基準） | アドレス / オフセット | 操作と意味 |
|---|---|---|---|
| CLINT | `msip` (hart 0) | `0x0200_0000` | bit 0 書込みで MSI（IRQ 3）を発火・クリア |
| CLINT | `mtimecmp` (hart 0) | `0x0200_4000` | 64 bit 比較値。`mtime >= mtimecmp` で MTI（IRQ 7）発火。未来値書込みでクリア |
| CLINT | `mtime` | `0x0200_BFF8` | 64 bit 共通フリーランタイマカウンタ |
| PLIC | Priority `[src]` | `PLIC_BASE + 4 * src` | 外部ソース `src` の優先度（0=無効、値が大きいほど高優先度） |
| PLIC | Pending ビットマップ | `PLIC_BASE + 0x1000` | 各ソースの保留状態（読取り専用） |
| PLIC | Enable ビットマップ | `PLIC_BASE + 0x2000 + ctx*0x80` | コンテキスト（hart/モード）ごとの個別ソース許可ビット |
| PLIC | Threshold / Claim-Complete | `PLIC_BASE + 0x200000 + ctx*0x1000` | `+0x0`: 優先度閾値、`+0x4`: 読出し=Claim / 書込み=Complete |

### `_isr_wrapper`（`arch/riscv/core/isr.S`）の命令レベル完全ウォークスルー

Cortex-M33 のハードウェア自動フレームと対比するため、RV64 の `_isr_wrapper` がスタック上に構築する `struct arch_esf`（Exception Stack Frame）のレイアウトを先に確認します。RV64 ではすべての汎用レジスタと CSR が 64 bit（8 バイト）幅であり、RISC-V ABI が要求する **16 バイトスタック整列**を満たす形で caller-saved レジスタ群と CSR が積まれます。

```text
  高位アドレス (Higher Address)
  +--------------------------------------------------------+  <-- トラップ発生直前の sp (16B 整列)
  |  [構成依存: sp (EXTRA_EXCEPTION_INFO) / soc_context /  |
  |             FPU 領域 / 16 バイト整列パディング]        |
  +--------------------------------------------------------+
  |  sp + 0x90 : s0       (x8 / fp: フレームポインタ)      |
  |  sp + 0x88 : mstatus  (MIE/MPIE/MPP/FS 等)             |
  |  sp + 0x80 : mepc     (トラップ復帰 PC)                |
  |  sp + 0x40..0x78 : a0..a7 (x10..x17: 引数・戻り値 8本) |
  |  sp + 0x08..0x38 : t0..t6 (x5..x7, x28..x31: 一時 7本) |
  |  sp + 0x00 : ra       (x1: リターンアドレス)           |  <-- ESF 構築後の sp (struct arch_esf *)
  +--------------------------------------------------------+
  低位アドレス (Lower Address)  ※ include/zephyr/arch/riscv/exception.h (RV64, 8B/要素)
```

Zephyr v4.3.0 の [`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S) における `_isr_wrapper` の処理は、以下の 7 段階で構成されます（RV64 ではアセンブラマクロ `sr` / `lr` が 64 bit ストア・ロード命令 `sd` / `ld` に展開されます）。

```mermaid
flowchart TD
    A["トラップ発生 (mtvec -> _isr_wrapper, MIE=0)"] --> B["1. caller-saved (ra, t0-t6, a0-a7) と mepc/mstatus を arch_esf へ sr 退避"]
    B --> C["2. _current_cpu->nested を確認・加算し 0->1 なら割込みスタックへ sp 切替"]
    C --> D["3. csrr t0, mcause で原因取得し bit63 (符号ビット) で分岐"]
    D -- "bit63 == 0 (同期例外)" --> E["ECALL (システムコール等) または z_riscv_fault へ分岐"]
    D -- "bit63 == 1 (非同期割込み)" --> F["4. 原因番号抽出 -> __soc_handle_irq / _sw_isr_table[cause] を jalr 呼出し"]
    F --> G["5. ISR 実行 (例: timer_isr -> sys_clock_announce / PLIC Claim-ISR-Complete)"]
    G --> H["6. nested 減算: 外側出口 (nested == 0) ならスレッド SP へ戻し再スケジュール判定"]
    H --> I{"z_get_next_switch_handle で別スレッド返却か"}
    I -- "はい" --> J["z_riscv_switch で callee-saved 切替 (第8章)"]
    I -- "いいえ" --> K["7. csrw mepc / csrw mstatus と caller-saved を lr 復元"]
    J --> K
    K --> L["mret (PC<-mepc, MIE<-MPIE, 特権<-MPP を原子復元)"]
```

各ステップで実際に実行される代表的な命令列と意味を確認しましょう。

1. **ESF（`struct arch_esf`）へのソフトウェア退避**:
   - スタックポインタ `sp` を `sizeof(struct arch_esf)` 分だけ減算し、`sr ra, __struct_arch_esf_ra_OFFSET(sp)` や `sr t0, ...`、`sr a0, ...` によって C 言語 ABI の caller-saved レジスタ群をすべて手動保存します。
   - さらに `csrr t0, mepc` と `csrr t1, mstatus` を読み出して同様にスタック上の ESF へ退避します（ネストやコンテキストスイッチに備えるため）。
2. **割込みスタックへの切替とネスト管理**:
   - `_current_cpu->nested`（割込みネスト深度カウンタ）を読み出してインクリメントします。
   - 元が `0`（スレッド実行中に来た最外側のトラップ）であれば、現在のスレッド `sp` を保存し、CPU 専用割込みスタック（`z_interrupt_stacks` の末尾）を `sp` へロードします。ネスト割込み（`nested >= 1`）ならすでに割込みスタック上にあるため切替は不要です。
3. **`mcause` 判定（同期例外 vs 非同期割込み）**:
   - `csrr t0, mcause` で原因レジスタを読みます。RV64 では bit 63 が符号ビットなので、`bge t0, zero, ...`（符号付き 0 以上＝bit 63 が 0）で同期例外パスへ分岐します。
   - 同期例外パスでは `ECALL`（ユーザスペースシステムコールやソフトウェアトリガ切替）を処理するか、Fault であれば保存済み ESF ポインタを引数に `z_riscv_fault()` を呼び出します。
4. **ISR ディスパッチ（`__soc_handle_irq` と `_sw_isr_table`）**:
   - 非同期割込み（`mcause < 0`）では、`and a0, a0, t0` 等で下位の原因コード（例: MTI なら `7`、MEI なら `11`）を取り出します。
   - 構成により `jal ra, __soc_handle_irq` で SoC 固有の割込み応答処理を実行した後、`_sw_isr_table` のベースアドレスに `cause × sizeof(struct _isr_table_entry)` を加算して引数（`a0`）と関数ポインタ（`t1`）をロードし、`jalr ra, t1, 0` で対象 ISR（MTI なら `timer_isr`、MEI なら PLIC ディスパッチャ）を呼び出します。
5. **外側出口での再スケジュール判定と `mret` 復帰**:
   - ISR から戻ると `nested` をデクリメントし、最外側（`nested == 0`）であればスレッドのスタックポインタを復元します。
   - ここで、Cortex-M33 のように PendSV へ遅延させるのではなく、**割込み出口その場で同期的に `z_get_next_switch_handle()` を呼び出します**。もしスケジューラが別スレッドのハンドルを返した場合、そのまま `z_riscv_switch()`（第8章）へ進んで callee-saved レジスタを切り替え、新スレッドのスタック上に積まれていた ESF へ切り替わります。
   - 最後に復帰対象スレッドの ESF から `lr t0, ...` → `csrw mepc, t0` および `csrw mstatus, t2` で CSR を戻し、caller-saved レジスタを `lr` で復元してから **`mret`** を実行します。`mret` 命令が `PC ← mepc`、`MIE ← MPIE`、`MPIE ← 1`、特権モード ← `MPP` を 1 命令で原子的に完了させます。

代表的なアセンブリ命令の読み方を整理しておきます（[`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S) の主要イディオム抜粋・解説）。

```asm
/* 1. 原因レジスタ読出しと割込み/例外判定 */
csrr  t0, mcause            /* CSR mcause の 64bit 値を t0 へ読出し */
bge   t0, zero, is_fault    /* bit63 == 0 (符号付き >= 0) なら同期例外へ分岐 */

/* 2. 原因番号を抽出し _sw_isr_table から ISR 関数と引数を取得 */
and   a0, a0, t0            /* 割込みフラグ bit63 を落とし原因番号のみを a0 に残す */
jal   ra, __soc_handle_irq  /* 必要に応じ SoC 固有の割込み応答処理を実行 */
/* t1 = &_sw_isr_table[cause].isr, a0 = _sw_isr_table[cause].arg をロード後 */
jalr  ra, t1, 0             /* t1 が指す ISR 関数へ間接ジャンプ (戻り先は ra) */

/* 3. 復帰直前の CSR 復元と原子的トラップ復帰 */
lr    t0, __struct_arch_esf_mepc_OFFSET(sp)
csrw  mepc, t0              /* 復帰先 PC を mepc へ書き戻す */
lr    t2, __struct_arch_esf_mstatus_OFFSET(sp)
csrw  mstatus, t2           /* 復帰時の特権・MIE 状態 (MPIE/MPP) を復元 */
/* caller-saved レジスタを lr で全復元し sp を戻した直後 */
mret                        /* PC <- mepc, MIE <- MPIE, 特権 <- MPP を原子実行 */
```

---

## 6.4 Cortex-M33 vs RV64 例外・割込みアーキテクチャ徹底比較

ここまでの解析を踏まえ、両アーキテクチャの設計トレードオフを総括します。

### アーキテクチャ徹底比較表

| 比較軸 | Arm Cortex-M33（Armv8-M Mainline） | RISC-V 64（RV64 M-mode） |
|---|---|---|
| 割込みコントローラ | CPU 内蔵 **NVIC** + **SCB**（単一統一空間） | 2 層構造：**CLINT**（ローカルタイマ/SW）＋ **PLIC**（外部集約） |
| 優先度数値規約 | **小さいほど高優先度**（上位ビット詰め） | PLIC では**大きいほど高優先度**（0 は無効） |
| レジスタ退避方式 | **ハードウェア自動スタッキング**（8 ワード＋任意 FPU） | **ソフトウェア手動退避**（`_isr_wrapper` で caller-saved＋CSR） |
| 割込みレイテンシ | 極めて低い・予測しやすい（Tail-Chaining / Late-Arrival） | ソフトウェア退避命令数に依存（キャッシュ/命令フェッチ影響あり） |
| スタック消費（入口） | 基本フレーム 32 B（＋整列 4 B / FPU 72 B） | RV64 ESF は 64 bit × 約 20 要素（~160 B 以上）と比較的大きい |
| 割込みスタック切替 | ハードウェアが自動で `PSP` → `MSP` へ切替 | ソフトウェアが `_current_cpu->nested` を見て手動で `sp` 切替 |
| 割込みネスト制御 | NVIC ハードウェアが Group Priority に従い自動ネスト | デフォルトは `MIE=0` で非ネスト（ネストには手動で `MIE=1` 再許可が必要） |
| マスク機構 (`arch_irq_lock`) | **`BASEPRI`**（Zero-Latency IRQ を残せる） | `mstatus.MIE` のクリア（大域マスク） |
| 割込み後のタスク切替 | **PendSV（例外 14）へ遅延**して切替 | 割込み出口で**同期的に `z_riscv_switch()` を直接実行** |
| 復帰命令 | `bx lr` / `pop {pc}` への `EXC_RETURN` ロード | **`mret`** 命令 |

### 組み込み設計におけるトレードオフの読み解き

この対比表は、単なる CPU 仕様の違いではなく**システム設計の定量的な制約**に直結します。

- **スレッドスタック見積りへの影響**: Cortex-M33 では例外進入時にスレッドスタック（`PSP`）へ積まれるのは基本 32 バイト（整列込 36 バイト）であり、ISR 本体のローカル変数はすべて `MSP`（`z_interrupt_stacks`）を消費します。一方 RV64 では、`struct arch_esf` 自体が 64 bit レジスタ約 20 本分（160 バイト超）をスレッドスタック上に消費するため、同じロジックのスレッドであっても RV64 の方がスレッドスタックの安全マージンを大きく確保する必要があります（本リポジトリの `app/src/main.c` で 1024 B を確保している理由の 1 つです）。
- **決定論的レイテンシ vs ソフトウェア柔軟性**: Cortex-M33 のハードウェア自動スタッキング・Tail-Chaining・`BASEPRI` による Zero-Latency IRQ は、モータ制御や電源制御などのハードリアルタイム領域で圧倒的な低ジッタ性能を発揮します。対照的に RV64 は、ハードウェアを極限まで簡素化した代わりに、トラップ入口のスタック切替・ネスト制御・割込み出口での同期タスク切替（PendSV 不要）をすべてソフトウェアで透明に制御でき、SMP マルチハートや S-mode への割込み委譲（`medeleg`/`mideleg`）へ自然に拡張できる柔軟性を持ちます。

### Before / After 状態遷移表（タイマ割込み 1 回あたり）

ソース確認済みの動作（RV64 の MTI IRQ 7 および Cortex-M33 の SysTick 例外 15）における、割込み直前・ISR 入口・復帰直後のレジスタおよびスタック遷移を対比します。

| 時点 | RV64 QEMU（`timer_isr` / `_isr_wrapper`） | Cortex-M33（`sys_clock_isr` / SysTick） |
|---|---|---|
| **Before**（スレッド実行中） | `mstatus.MIE=1`, `mip.MTIP=0`, `sp`=スレッドスタック, `nested=0` | `xPSR.IPSR=0` (Thread mode), `CONTROL.SPSEL=1` (`PSP` 使用), `ICSR.VECTACTIVE=0` |
| **割込み発火・入口** | `mtime >= mtimecmp` → `mcause=0x8000000000000007`, `mepc`=中断 PC, `mstatus.MIE=0`, `MPIE=1`, `MPP=3`。`_isr_wrapper` が ESF を積み `sp` を `z_interrupt_stacks` へ切替、`nested=1` | ハードウェアが 8 ワードを `PSP` へ自動プッシュし Handler mode へ遷移。`SP`=`MSP`, `xPSR.IPSR=15`, `ICSR.VECTACTIVE=15`, `LR=EXC_RETURN` |
| **ISR 内部処理** | `timer_isr` が `mtimecmp` を次回時刻へ更新（`MTIP` クリア）し `sys_clock_announce()` 実行 | `sys_clock_isr` が `sys_clock_announce()` 実行後、`z_arm_int_exit()` で必要なら `ICSR.PENDSVSET=1` |
| **After**（復帰直後） | `nested=0` に戻り `mepc`/`mstatus` と ESF 復元後に `mret` → `MIE=1`, `PC=mepc`（または新スレッド PC） | `bx lr` (`EXC_RETURN`) でハードウェアが 8 ワードを自動ポップ。PendSV が Pending なら Tail-Chaining で `z_arm_pendsv` へ遷移 |

---

## 6.5 よくある割込みバグと切り分けチェックリスト

BSP やドライバ開発の現場で「割込みが動かない」「システムが固まる」ときに、闇雲にソースを書き換える前に必ず順番に確認すべき 5 大トラブルパターンです。

1. **Pending クリア漏れによる割込み嵐（Interrupt Storm）**:
   - **症状**: 割込みが 1 回起きた直後からメインスレッドが一切進まず、同じ ISR が無限ループする。
   - **原因**: レベルトリガ型の周辺割込みフラグ（UART RX データ未読出し、タイマステータスフラグ未クリア、`mtimecmp` 未更新、PLIC Complete レジスタ未書込み）を消さずに ISR を抜けたため、復帰と同時に再び同じ割込みが発火する。また、クリア書込み直後にライトバッファ遅延で再発する場合はメモリバリア（`barrier_dsync_fence_full()`）やダミーリードを追加する。
2. **優先度設定ミス（大小逆転・上位詰め・`BASEPRI` 境界）**:
   - **症状**: 高優先度にしたつもりの割込みが低優先度割込みに負ける、あるいは `arch_irq_lock()` でロックされない。
   - **原因**: Cortex-M（数値が小さいほど高優先度）と PLIC（数値が大きいほど高優先度）の混同、あるいは NVIC 優先度レジスタの実装ビット幅（上位詰め）を意識せず生レジスタへ直接書いてしまうこと。Zephyr では必ず `IRQ_CONNECT()` / `irq_enable()` API を通し、アーキテクチャ層の変換に任せる。
3. **ISR 内でのブロッキング API 呼出し**:
   - **症状**: `CONFIG_ASSERT=y` でアサート失敗停止、またはスケジューラ破損によるハードフォールト。
   - **原因**: ISR から `k_sleep()`、`k_mutex_lock()`、タイムアウト非ゼロの `k_sem_take(..., K_MSEC(10))` などを呼び出した。ISR は待機キューに積めるスレッド構造体を持たないため、利用可能なのは `k_sem_give()`、`k_msgq_put(..., K_NO_WAIT)`、`k_work_submit()` 等の非ブロッキング API のみ。
4. **`IRQ_CONNECT` 忘れ・`irq_enable()` 忘れ・DTS 記述ミス**:
   - **症状**: 周辺機器のステータスフラグは立っているのに ISR に一度も入らない。
   - **切り分け順**: ①周辺機器側の割込み許可ビット → ②割込みコントローラ（NVIC `ISER` / PLIC Enable・Priority・Threshold）→ ③CPU 大域マスク（`PRIMASK`/`BASEPRI` / `mstatus.MIE`・`mie`）→ ④`_sw_isr_table` への登録（`IRQ_CONNECT`）とベクタ配置（`VTOR` / `mtvec`）。
5. **Direct IRQ / Zero-Latency IRQ でのカーネル API 誤用**:
   - **症状**: `IRQ_DIRECT_CONNECT` で登録した ISR で `k_sem_give()` を呼んでも高優先度スレッドがすぐ切り替わらない、または `CONFIG_ZERO_LATENCY_IRQS` で Ready Queue がランダムに壊れる。
   - **原因**: Direct IRQ で末尾の `z_arm_int_exit()`（`ISR_DIRECT_FOOTER(1)`）を呼び忘れると PendSV が要求されない。Zero-Latency IRQ は `BASEPRI` ロックを無視して走るため、カーネルオブジェクトへ一切触れてはならない。

---

## 6.6 GDB による割込み入口・出口観察レシピ

> **検証ステータス注記**: 以下の GDB 手順および期待レジスタ値は、Zephyr v4.3.0 ソースコードとアーキテクチャ仕様に基づく**ソース根拠の観察レシピ・予測値（今回未実測）**です。実測済みの起動アドレス等の範囲は [docs/validation.md](../validation.md) を参照してください。

### レシピ 1：RV64 QEMU で `_isr_wrapper` と M-mode CSR を観察する

`./scripts/lab.sh debugserver rv64` と `./scripts/lab.sh gdb rv64` を起動し、`main` へ到達させた後（タイマ割込みが動き始めた状態）で以下を実行します。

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

- **予測される観察ポイント**:
  - タイマ割込みで停止した場合、`$mcause` は **`0x8000000000000007`**（bit 63=1、cause=7=MTI）を示します。
  - `$mstatus` では `MIE`（bit 3）が `0`、`MPIE`（bit 7）が `1`、`MPP`（bits[12:11]）が `3`（M-mode）になっていることを確認できます。
  - `$mepc` は中断されたスレッド（例: `k_sleep` 後のアイドルスレッド `wfi` 付近）の命令アドレスを指します。
  - CSR 名が GDB で直接参照できない環境では `info all-registers` または ESF 退避後のスタックメモリを `x/16gx $sp` でダンプして確認します。

### レシピ 2：Cortex-M33 QEMU で `sys_clock_isr` と `SCB` レジスタを観察する

`./scripts/lab.sh debugserver cm33` と `./scripts/lab.sh gdb cm33` を起動し、`main` 到達後に以下を実行します。

```gdb
break *sys_clock_isr
continue
info registers
p/x $xpsr
p/x $lr
p/x $psp
p/x $msp
x/wx 0xe000ed08
x/wx 0xe000ed04
x/8wx $psp
```

- **予測される観察ポイント**:
  - `0xe000ed08`（`SCB->VTOR`）はベクタテーブルの先頭アドレスを示します。
  - `0xe000ed04`（`SCB->ICSR`）の下位 9 bit（`VECTACTIVE`）および `$xpsr` の下位 9 bit（`IPSR`）が **`15`（`0x0F` = SysTick）** になっていることを確認できます。
  - `break *sys_clock_isr` により C 関数のプロローグ実行前の先頭命令で停止しているため、`$lr` はハードウェアが設定した **`EXC_RETURN`**（上位が `0xFF......` の特殊パターン）をそのまま保持しています（`*` を付けない `break sys_clock_isr` ではプロローグ実行後に停止し、`$lr` が退避・上書きされることがあります）。
  - `x/8wx $psp`（Thread mode から割り込まれた場合）を実行すると、ハードウェアが自動スタッキングした `R0, R1, R2, R3, R12, LR, PC, xPSR` の 8 ワードが低位アドレスから順に並んでいる様子を直接観察できます。

---

## 6.7 章末演習問題

### 問題 1（`BASEPRI` と `PRIMASK` の使い分け）
Cortex-M33（Armv8-M Mainline）の Zephyr ポートが、`arch_irq_lock()` の実装に `PRIMASK` ではなく `BASEPRI` を用いる設計上の理由を説明してください。また、その恩恵を受ける `CONFIG_ZERO_LATENCY_IRQS` のハンドラ内で守らなければならない制約は何ですか？

### 問題 2（RV64 の `mcause` と PLIC ハンドシェイク）
RV64 QEMU 上の GDB で `_isr_wrapper` 停止時に `mcause = 0x800000000000000b`（下位 11）が観測されました。この割込みの種類は何であり、どのコントローラを経由して届いたものですか？また、そのコントローラで割込みを正常に完了させるために必要な 2 段階のレジスタ操作を答えてください。

### 問題 3（Cortex-M33 のハードウェア自動スタッキングと Pending クリア）
Cortex-M33 で外部 UART 割込み（IRQ 5、例外番号 21）が発生しました。①ハードウェアが自動的にスタックへ退避する 8 つのレジスタを低位アドレスから順に挙げてください。②このとき `arch_irq_lock()` で割込みをマスクした状態で UART 受信が発生した場合、マスク解除後に割込みは発火するか否か、Pending と Mask の違いから答えてください。

### 問題 4（割込み出口でのタスク切替方式の違い）
ISR 内で `k_sem_give()` を呼び出した結果、より高優先度のスレッドがレディ状態になりました。Cortex-M33 と RV64 では、このコンテキストスイッチをそれぞれ「どのタイミング・どの仕組み」で実行しますか？両者の違いを簡潔に対比してください。

---

### 解答・解説

- **解答 1**: `PRIMASK` はすべての構成可能優先度の例外を一律にマスクしてしまいますが、`BASEPRI` は指定閾値以上（低優先度側）の例外だけをマスクできます。これにより、カーネルがクリティカルセクションに入っている間も、閾値より高優先度に設定した `CONFIG_ZERO_LATENCY_IRQS` は遅延なく即座に割り込むことが可能です。ただし Zero-Latency IRQ はカーネルロックの保護外で実行されるため、Ready Queue 等を操作する Zephyr カーネル API を一切呼び出してはならないという厳格な制約があります。
- **解答 2**: `mcause` の bit 63 が `1`（非同期割込み）で下位コードが `11`（`0x0b`）なので、**Machine External Interrupt（MEI）** であり、外部割込みコントローラ **PLIC** を経由して届いた割込み（例: NS16550 UART 割込み）です。PLIC では ① **Claim レジスタを読み出して** 最高優先度の Pending ソース ID を取得（同時に Pending 自動クリア）し、該当 ISR を実行した後に、② **Complete レジスタへ同じ ID を書き込む** という Claim-Complete ハンドシェイクが必要です。
- **解答 3**: ①低位アドレス（新 SP）から順に **`R0, R1, R2, R3, R12, LR, PC, xPSR`** の 8 ワードです。②**発火します**。割込みマスク（`BASEPRI` や `PRIMASK`）は CPU コア側の受理を一時的に抑止するだけであり、周辺機器や NVIC の Pending 状態を消去しません。そのため、マスク解除（`arch_irq_unlock()`）の直後に保留されていた割込みが受理されます。
- **解答 4**: **Cortex-M33** では ISR 出口の `z_arm_int_exit()` が `SCB->ICSR` の `PENDSVSET`（bit 28）を立て、すべての通常 ISR が完了した後に最低優先度例外である **PendSV（例外 14）** へ遅延遷移（Tail-Chaining 活用）してコンテキストスイッチ（`z_arm_pendsv`）を行います。一方、**RV64** では PendSV に相当するハードウェア例外を持たないため、`_isr_wrapper` の最外側出口（`nested == 0`）で同期的に `z_get_next_switch_handle()` を呼び出し、別スレッドへ切り替える場合はその場で直接 `z_riscv_switch()` を実行します。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- **参照ソース（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）**:
  - Cortex-M33: [arch/arm/core/cortex_m/vector_table.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/vector_table.S), [arch/arm/core/cortex_m/isr_wrapper.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/isr_wrapper.c), [arch/arm/core/cortex_m/exc_exit.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/exc_exit.c), [drivers/timer/cortex_m_systick.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/cortex_m_systick.c)
  - RV64: [arch/riscv/core/isr.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S), [drivers/timer/riscv_machine_timer.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/timer/riscv_machine_timer.c), [dts/riscv/qemu/virt-riscv.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/riscv/qemu/virt-riscv.dtsi)
  - 仕様参照: Armv8-M Architecture Reference Manual / RISC-V Privileged Architecture Specification (Machine-Level ISA)
- **検証ステータス**:
  - レジスタアドレス・ビットフィールド・自動スタッキング構造・`_isr_wrapper` / `z_arm_isr_wrapper` / `z_arm_int_exit` の制御フローは **Zephyr v4.3.0 ソースおよびアーキテクチャ仕様確認済み**。
  - 6.6 節の GDB 観察レシピおよびレジスタ・スタック出力値は **ソース根拠に基づく予測値（今回未実測）**。

---

[前章: 第5章 デバイスモデル・ドライバアーキテクチャと I/O サブシステム](ch05-device-model-drivers.md) | [目次](README.md) | [次章: 第7章 スレッドモデルとスケジューラ設計](ch07-threads-scheduler.md)
