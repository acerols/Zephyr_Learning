# 詳解 Zephyr RTOS ソフトウェアアーキテクチャ設計 — Cortex-M33 & RISC-V 64 徹底解剖

## まえがき

組み込みソフトウェア開発において、リアルタイム OS（RTOS: Real-Time Operating System）の公開 API を使ってスレッドやセマフォを動かすこと自体は難しくありません。しかし、製品開発の現場で BSP（Board Support Package）を新規に立ち上げたり、原因不明のハードフォルトやスタック破壊を追跡したり、割込みレイテンシやメモリ消費量を限界までチューニングしたりする場面では、API の表面的な使い方だけでは太刀打ちできません。必要になるのは、「**コンパイル時に何が静的に確定し、実行時にどのカーネルデータ構造と CPU レジスタがどう遷移しているのか**」を、ソースコードとハードウェア仕様の両面から一貫して説明できる深い理解です。

本書は、Linux Foundation 主導で急速に普及が進むオープンソース RTOS である **Zephyr RTOS** のソフトウェアアーキテクチャを、単なる機能紹介ではなく「設計原理と内部実装の解剖書」として体系的に解説する技術書です。特に、現代の組み込みシステムで対照的なアーキテクチャ思想を持つ **Arm Cortex-M33（Armv8-M Mainline）** と **RISC-V 64（RV64GC, M-mode）** の 2 つの ISA（Instruction Set Architecture）を全章を通じて横断比較することで、OS の共通設計と CPU 依存設計の境界を鮮明に浮かび上がらせます。

### 想定読者

- 組み込み C 言語および MCU のレジスタ操作・ペリフェラル制御（HAL / BSP）の基礎知識を持ち、RTOS の内部実装を体系的に学びたいエンジニア
- 新規 SoC やカスタムボードへの Zephyr ポーティング、Devicetree / ドライバ設計を担当する BSP・ファームウェア開発者
- 例外・割込み・コンテキストスイッチ・メモリ保護（MPU / PMP / TrustZone-M）の仕組みを CPU アーキテクチャ水準で理解し、高度なデバッグ力を身につけたい開発者

### 対象バージョンと固定リビジョン

本書は最新ブランチ（`main`）の流動的な挙動ではなく、[west.yml](../../west.yml) で厳密に固定した以下のバージョンを基準としています。

| 項目 | 固定バージョン / 値 | 備考 |
|---|---|---|
| **Zephyr RTOS** | **v4.3.0** | upstream commit [`3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`](https://github.com/zephyrproject-rtos/zephyr/commit/3568e1b6d5cdd51a6b964a2a1d6d29200fea2056) |
| **Zephyr SDK** | **0.17.4** | `arm-zephyr-eabi` / `riscv64-zephyr-elf` ツールチェイン |
| **共通サンプル** | [app/src/main.c](../../app/src/main.c) | 2 スレッド + セマフォ + 1 秒周期スリープ（`CONFIG_SMP=n`） |

### 既存「9章実習コース」との関係性

本リポジトリには、本書とは別に [Zephyr RTOS アーキテクチャ解析教材（全9章）](../architecture/README.md) が収録されています。両者は同じサンプルアプリと 3 つのターゲット環境を共有しつつ、次のように役割を分担しています。

| 位置づけ | [9章実習コース（`docs/architecture/`）](../architecture/README.md) | 本書（`docs/book/`） |
|---|---|---|
| **主目的** | GDB による実践ハンズオン入門 | 設計原理と内部実装の体系的技術書リファレンス |
| **学習スタイル** | 具体的なブレークポイント追跡からボトムアップに体験 | 仕様・データ構造・コンパイル時機構・実行時遷移を網羅的に解説 |
| **推奨する使い方** | 初めて OS 内部を触る際の最初のステップとして実施 | 設計の背景・詳細仕様・比較表・移植指針を深く調べる際に精読 |

初めて Zephyr 内部に触れる方は [9章実習コース](../architecture/README.md) と並行しながら、あるいは本書の第1章から順に読み進めながら、必要に応じて該当箇所を参照してください。

---

## 本書の 3 つの重点テーマと読み方ガイド

Zephyr の設計思想を最も色濃く体現し、かつ実務で最もつまずきやすい以下の 3 領域を、本書では**重点章**として特に厚く掘り下げています。

1. **ブートプロセス（[第3章](ch03-boot-process.md)）**: 電源投入・リセットベクタからアセンブリ初期化（`__reset` / `z_arm_reset`）、C ランタイム準備（`z_prep_c` による `.bss`/`.data` 初期化）、共通カーネル起動（`z_cstart`）、そして 5 段階の初期化レベル（`EARLY` → `PRE_KERNEL_1` → `PRE_KERNEL_2` → `POST_KERNEL` → `APPLICATION`）を経て `main()` に到達するまでの全経路を完全に追跡します。
2. **Devicetree（[第4章](ch04-devicetree-internals.md)）**: `.dts` / `.dtsi` / `.overlay` と YAML バインディングから `edtlib.py`・`gen_defines.py` が `devicetree_generated.h` を生成し、実行時パースを一切行わずにコンパイル時マクロだけで `struct device` を静的に組み上げる仕組みを徹底解剖します。
3. **タスクスイッチ（[第8章](ch08-context-switch.md)）**: 共通カーネルの切替抽象化（`CONFIG_USE_SWITCH` / `z_swap`）を起点に、RV64 のソフトウェア主導 callee-saved 退避（`z_riscv_switch`）と Cortex-M33 のハードウェア自動スタッキング＋`PendSV` 遅延切替（`z_arm_pendsv`・`EXC_RETURN`・FPU Lazy Stacking）を命令・スタックフレーム単位で対比します。

```mermaid
flowchart LR
    P1["基礎・静的構成 (第1-2章)"] --> P2["重点: ブート (第3章)"]
    P2 --> P3["重点: Devicetree (第4章)"]
    P3 --> P4["デバイス・ドライバ (第5章)"]
    P2 --> P5["例外・割込み (第6章)"]
    P5 --> P6["スレッド・スケジューラ (第7章)"]
    P6 --> P7["重点: タスクスイッチ (第8章)"]
    P7 --> P8["時間・同期・保護 (第9-11章)"]
    P4 --> P9["ポーティング・検証 (第12章)"]
    P8 --> P9
    P9 --> AP["クイックリファレンス (付録)"]
```

### 目的別読み方ガイド

| 読者プロファイル | 推奨ルート | 狙い |
|---|---|---|
| **BSP / ボード立ち上げ担当者** | 第1章 → 第2章 → **第3章** → **第4章** → 第5章 → 第12章 → 付録 | メモリ配置、クロック・UART 初期化順序、Devicetree とドライバ結線を最短で習得 |
| **OS 移植・アーキテクチャ担当者** | 第1章 → **第3章** → 第6章 → 第7章 → **第8章** → 第9章 → 第11章 → 第12章 | 例外入口、スタック分離、コンテキスト切替、タイマ、MPU/PMP 保護の移植境界を把握 |
| **デバッグ・障害解析重視** | 第2章 → **第3章** → 第6章 → **第8章** → 第10章 → 第12章 + 付録 | リンカマップ、ハードフォルト解析、スタックフレーム復元、デッドロック診断を強化 |

---

## 総目次

全 12 章と付録により、商業技術書として約 120〜130 ページ相当の密度で Zephyr v4.3.0 の内部設計を網羅しています。

| 章 | タイトル・リンク | 主要トピック | アーキテクチャ焦点 | 目安ページ |
|---|---|---|---|---|
| 序 | [まえがき・本書の使い方（本章）](README.md) | 目的、重点テーマ、参照環境、表記ルール、クイックスタート | 全環境共通 | 約 4 頁 |
| 第1章 | [Zephyr RTOS 全体アーキテクチャと設計思想](ch01-architecture-overview.md) | 6 層責務分離、静的構成主義、単一アドレス空間、ディレクトリ構造 | 共通設計 / M33・RV64 俯瞰 | 約 9 頁 |
| 第2章 | [ビルドシステム・Kconfig・リンカスクリプトとメモリ設計](ch02-build-kconfig-linker.md) | CMake/West、Kconfig 解決、プリプロセス済みリンカスクリプト、ITERABLE SECTION、ELF 配置 | XIP (M33) vs RAM 展開 (RV64) | 約 11 頁 |
| **第3章** | **[ブートプロセス徹底解剖 — リセットから `main()` まで](ch03-boot-process.md)** *(重点)* | ベクタテーブル、`__reset`/`z_arm_reset`、`z_prep_c`、`z_cstart`、`SYS_INIT` 5 段階初期化、`bg_thread_main` | RV64 hart 選別 vs M33 MSP/PSP・SPLIM | 約 15 頁 |
| **第4章** | **[Devicetree の仕組みとコンパイル時ハードウェア抽象化](ch04-devicetree-internals.md)** *(重点)* | DTS/DTSI/Overlay、YAML バインディング、`edtlib.py` / `gen_defines.py`、`devicetree_generated.h`、`DT_*` マクロ | 3 ターゲット DTS 構造比較 | 約 12 頁 |
| 第5章 | [デバイスモデル・ドライバアーキテクチャと I/O サブシステム](ch05-device-model-drivers.md) | `struct device` / `device_ops`、`DEVICE_DT_INST_DEFINE`、初期化依存順、UART / RTT / pinctrl | NS16550 vs CMSDK APB vs RA SCI0/RTT | 約 9 頁 |
| 第6章 | [例外・割込みアーキテクチャ — NVIC と RISC-V Trap 徹底比較](ch06-exceptions-interrupts.md) | `VTOR`/NVIC/8-word 自動退避 vs `mtvec`/`mcause`/`_isr_wrapper`、割込みロック（`BASEPRI`/`mstatus.MIE`） | Armv8-M NVIC vs RV64 Trap/PLIC/CLINT | 約 10 頁 |
| 第7章 | [スレッドモデルとスケジューラ設計](ch07-threads-scheduler.md) | `struct k_thread`、協調/プリエンプティブ優先度、状態遷移、`SCHED_SIMPLE`（旧 `SCHED_DUMB`）/`SCALABLE`/`MULTIQ` | 共通カーネル中心＋arch 固有フィールド | 約 9 頁 |
| **第8章** | **[タスクスイッチ（コンテキストスイッチ）完全解説](ch08-context-switch.md)** *(重点)* | `CONFIG_USE_SWITCH` / `z_swap`、`z_riscv_switch`、`z_arm_pendsv`/`EXC_RETURN`、初回スレッド起動、FPU Lazy Stacking | RV64 同期切替 vs M33 PendSV 遅延切替 | 約 12 頁 |
| 第9章 | [時間管理・システムタイマとタイムアウトキュー](ch09-time-timers-timeouts.md) | 差分リスト `_timeout`、Tickless カーネル、`sys_clock_announce()`、SysTick と CLINT `mtimecmp` | M33 SysTick vs RV64 CLINT Timer | 約 9 頁 |
| 第10章 | [同期・排他・スレッド間通信（IPC）と並行性設計](ch10-synchronization-ipc.md) | Wait Queue、`k_sem`、`k_mutex`（優先度継承）、`k_spinlock`、ISR-to-Thread 連携 | UP/SMP 排他境界と割込みロック | 約 8 頁 |
| 第11章 | [メモリ管理・スタック保護・特権分離とセキュリティ](ch11-memory-privilege-security.md) | ヒープ/スラブ、`MSPLIM`/`PSPLIM`、MPU vs PMP、`CONFIG_USERSPACE`（`__syscall`）、TrustZone-M（SAU/IDAU） | M33 MPU/TZ-M vs RV64 PMP/U-mode | 約 8 頁 |
| 第12章 | [ポーティング設計・GDB/QEMU/HIL 検証とトラブルシューティング](ch12-porting-debugging-verification.md) | ボード移植チェックリスト（FPB-RA4E2 事例）、GDB/QEMU 実践、HIL/RTT 評価、障害診断フロー | QEMU 2 環境 → RA4E2 実機展開 | 約 8 頁 |
| 付録 | [レジスタ・Kconfig・シンボル・用語クイックリファレンス](appendix-reference.md) | Cortex-M33 SCB/特殊レジスタ、RV64 CSR/CLINT/PLIC、Kconfig 早見表、ソース索引、用語集 | M33・RV64 対照リファレンス | 約 6 頁 |

---

## 参照ターゲット 3 環境と共通サンプルアプリ

本書では、エミュレータ上の 2 つの異なる CPU アーキテクチャと、実機 Cortex-M33 マイコンボードの計 3 環境を統一的に扱います。

| 識別名 | `west` ボード名 | CPU / ISA | 実行・デバッグ手段 | タイマ / 割込み / コンソール |
|---|---|---|---|---|
| **RV64 QEMU** (`rv64`) | `qemu_riscv64` | RV64GC (64-bit, M-mode) | QEMU `virt` / `riscv64-zephyr-elf-gdb` | CLINT (`mtime`/`mtimecmp`) / PLIC / NS16550 UART |
| **Cortex-M33 QEMU** (`cm33`) | `mps2/an521/cpu0` | Arm Cortex-M33 (Armv8-M Mainline, Secure 既定) | QEMU MPS2 / `arm-zephyr-eabi-gdb` | SysTick / NVIC・SCB / CMSDK APB UART |
| **Cortex-M33 実機** (`ra4e2`) | `fpb_ra4e2` | Renesas RA4E2 (Arm Cortex-M33, 20 MHz HOCO + 200 MHz PLL) | J-Link SWD / SEGGER RTT | SysTick / NVIC・ICU / SCI0・RTT（[app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)） |

※ `fpb_ra4e2` は Zephyr v4.3.0 標準ボード一覧に含まれないため、同一 MCU ファミリの SoC 定義を用いた独自ボード定義（[boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts)）を本リポジトリに同梱しています。

共通サンプルアプリケーション [app/src/main.c](../../app/src/main.c) と [app/prj.conf](../../app/prj.conf) は極めて簡潔ですが、RTOS の本質的な動きをすべて内包しています。

- **静的定義（コンパイル時）**: `K_SEM_DEFINE(work_ready, 0, 1)` と `K_THREAD_DEFINE(worker_id, 1024, worker, ..., 5, 0, 0)` により、セマフォと優先度 5 の `worker` スレッドがリンカセクションに配置されます。
- **実行時挙動**: `CONFIG_SMP=n` の単一 CPU 環境で、`main` スレッドが `k_sleep(K_MSEC(1000))` でタイムアウト待機に入り、タイマ割込みによる起床後に `k_sem_give(&work_ready)` を実行すると、待機していた `worker` スレッドへコンテキストスイッチが発生します。

---

## 表記ルールと検証ステータス凡例

### 設計記述の 2 つの原則

1. **責務の境界を常に明示する**: すべての処理を以下の **6 層アーキテクチャ**（[第1章](ch01-architecture-overview.md) で詳述）のどこに属するかを切り分けて解説します（なお第 5 層の内部では SoC 定義 `soc/` とボード定義 `boards/` が明確に分離されます）。共通カーネルは原則として特定の UART レジスタやクロック回路を知らず、下位層との契約だけで動作します。
2. **コンパイル・リンク時と実行時を分離する**: Kconfig による条件コンパイル、Devicetree マクロ展開、リンカセクション配置といった**ビルド時決定事項**と、スタック操作・レジスタ遷移・割込み処理といった**実行時挙動**を混同せずに記述します。

```text
+-------------------------------------------------------------------------+
| 1. アプリケーション層      app/src/main.c, app/prj.conf, *.overlay       |
+-------------------------------------------------------------------------+
| 2. 公開 API 層             include/zephyr/{kernel.h, device.h, ...}     |
+-------------------------------------------------------------------------+
| 3. 共通カーネル層          kernel/ (init, sched, thread, timeout, sem)  |
+-----------------------------------+-------------------------------------+
| 4. アーキテクチャポート層          | 5. SoC / ボード層                   |
|    arch/arm/   (Cortex-M33)       |    SoC   : soc/ (クロック, IRQ)     |
|    arch/riscv/ (RV64GC)           |    ボード: boards/ (DTS, ピン)      |
|    (リセット, 例外, 切替, MPU/PMP) |    ※SoC 定義とボード定義を内部で分離|
+-----------------------------------+-------------------------------------+
| 6. デバイスドライバ & HAL 層       drivers/ (UART, Timer), modules/hal/ |
+-------------------------------------------------------------------------+
```

### 検証ステータスの厳格な区分

本書では、技術的根拠の透明性を保つため、すべての記述・数値・GDB 観察手順を次の 3 区分で明確に区別します。未実施の実機測定や架空の GDB 出力を「実測済み」として記載することは一切行いません。

| ステータス表記 | 意味 | 根拠ソース |
|---|---|---|
| **ソース確認済み（Zephyr v4.3.0）** | 固定リビジョンのソースコード・Kconfig・DTS・公式 ISA 仕様書から直接確認した仕様と処理経路 | Zephyr v4.3.0 (`3568e1b6...`) / Armv8-M・RISC-V 公式仕様 |
| **既存検証記録（`docs/validation.md`）** | 本リポジトリに記録済みのビルドサイズ、QEMU ログ、GDB 停止アドレス、または実機ペリフェラル評価ログ | [docs/validation.md](../validation.md) / [examples/fpb_ra4e2/README.md](../../examples/fpb_ra4e2/README.md) |
| **ソース根拠に基づく予測値（今回未実測）** | ソース・ビルド構成から論理的に導出した GDB 停止挙動・レジスタ値の期待値（本書執筆時点での新規実行ログではない） | 各章のソース解析・`.config`・`zephyr.map` の構造 |

参考として、[docs/validation.md](../validation.md) に記録済みの 3 ターゲットのベースライン実測事実を以下に要約します（アドレスやサイズはビルド条件により変動します）。

| ターゲット | 既存実測 ELF フットプリント | 既存実測 GDB / 実行確認範囲（`docs/validation.md`） |
|---|---|---|
| `qemu_riscv64` | RAM 51,104 B（XIP なし） | QEMU 起動バナー＋反復出力確認、GDB で `__reset` (`0x80000018`) → `z_prep_c` → `z_cstart` → `main` (`0x800003f8`) 停止確認（接続時 PC `0x1000`） |
| `mps2/an521/cpu0` | FLASH 26,944 B / RAM 7,400 B | QEMU 起動バナー＋反復出力確認、GDB で `z_arm_reset`（初期停止）→ `z_prep_c` → `z_cstart` → `main` (`0x100001e0`) 停止確認 |
| `fpb_ra4e2` | FLASH 32,776 B / RAM 6,040 B（※下記注記参照） | ELF/HEX・DTS・J-Link runner 生成確認（共通 `app/` の実機 GDB は未実施。ペリフェラル実機評価は [examples/fpb_ra4e2/README.md](../../examples/fpb_ra4e2/README.md) に別途収録） |

※ `docs/validation.md` の `fpb_ra4e2` ベースライン実測値（FLASH 32,776 B / RAM 6,040 B）は、[app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)（`CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096`）を追加する**以前**に記録された値です。現在の RTT 有効ビルドでは 4 KB のアップバッファ分を含め RAM 使用量がこれより増加します（詳細は [第2章](ch02-build-kconfig-linker.md)）。

---

## ビルド・GDB 観察環境のクイックスタート

初期セットアップ（WSL2 Ubuntu 24.04 または macOS）が未完了の場合は、先にリポジトリルートの [README.md](../../README.md) および [macOS セットアップ手順](../03-macos-setup.md) を参照してください。セットアップ完了後、すべてのビルド・実行・GDB 接続は [scripts/lab.sh](../../scripts/lab.sh) で統一的に操作できます。

```bash
# 1. 3 ターゲットのビルド（build/{rv64,cm33,ra4e2}/zephyr/ に生成物を出力）
bash scripts/lab.sh build rv64
bash scripts/lab.sh build cm33
bash scripts/lab.sh build ra4e2

# 2. QEMU での実行確認（終了は Ctrl+A に続けて X）
bash scripts/lab.sh run rv64
bash scripts/lab.sh run cm33
```

QEMU を GDB でステップ実行する場合は、2 つのターミナルを使用します（ポート `1234` を共有するため、RV64 と CM33 の `debugserver` を同時に起動しないでください）。

```bash
# ターミナル 1: QEMU GDB サーバを起動（初期状態で CPU 停止待機）
bash scripts/lab.sh debugserver rv64     # Cortex-M33 の場合は cm33

# ターミナル 2: SDK 付属 GDB で接続（main に自動ブレークポイント設定）
bash scripts/lab.sh gdb rv64             # Cortex-M33 の場合は cm33
```

実機 FPB-RA4E2 への書き込みおよび J-Link デバッグを行う場合は、フラッシュ上書きのリスクを確認したうえで [実機手順](../02-fpb-ra4e2.md) および [HIL/RTT 自動評価ガイド](../05-hil-rtt.md) に従ってください。

```bash
bash scripts/lab.sh flash ra4e2
bash scripts/lab.sh debug ra4e2
```

各ターゲットのビルド成果物は `build/<target>/zephyr/` に生成されます。本書を読み進める際は、ソースコードだけでなく必ず次の生成物を照合し、「自分のビルドで実際にどの分岐とドライバが有効になっているか」を確認してください。

| 生成ファイル（`build/<target>/zephyr/` 配下） | 主な確認内容 | 主な関連章 |
|---|---|---|
| `.config` | 最終解決された Kconfig シンボル一覧（有効・無効の確定値） | 第2章・全章 |
| `zephyr.dts` | ボード DTS / SoC DTSI / Overlay を統合した最終 Devicetree | 第4章・第5章 |
| `include/generated/zephyr/devicetree_generated.h` | `gen_defines.py` が生成した `DT_N_*` C マクロ定義群 | 第4章 |
| `zephyr.map` / `zephyr.elf` | リンク後のセクション配置、シンボル実アドレス、逆アセンブル対象 | 第2章・第3章・第8章・第12章 |

> [!TIP]
> GDB の初回接続時、`scripts/lab.sh gdb` は自動的に `break main` を設定します。第3章でブート開始地点（`__reset` や `z_arm_reset`）から追う場合は、最初の `continue` を実行する前に `info breakpoints` で自動ブレークポイントを確認し、目的の関数へブレークポイントを追加してください。

次章から、Zephyr RTOS の全体設計思想を解き明かしていきましょう。

---

[次章: 第1章 Zephyr RTOS 全体アーキテクチャと設計思想](ch01-architecture-overview.md) | [付録: クイックリファレンス](appendix-reference.md)
