# 第1章 Zephyr RTOS 全体アーキテクチャと設計思想

本章は、本書全体を見通すための地図にあたります。組み込み C 言語やベアメタルの BSP（Board Support Package）／HAL（Hardware Abstraction Layer）開発の経験を持つ読者が、Zephyr RTOS v4.3.0 のソースツリーを迷わず読み解き、**「アプリケーションコードの1行が、コンパイル時と実行時にそれぞれどの層を通ってハードウェアレジスタに到達するのか」**を説明できるようになることを目指します。

> **なぜ BSP・組み込み開発者に全体アーキテクチャの理解が不可欠なのか**
>
> Zephyr では、同じ `k_sleep()` や `printk()` を呼んでも、ビルド設定とターゲットによって実行されるコード経路が大きく変わります。症状が「アプリ」「共通カーネル」「CPU アーキテクチャポート」「SoC／ボード定義」「デバイスドライバ」のどの境界で起きているかを切り分けられなければ、実機立ち上げや移植時の不具合調査は場当たり的になります。本章で責務分離の座標軸を確立しておくことが、第2章以降のブート、Devicetree、割込み、コンテキストスイッチの精密な理解につながります。

---

## 1.1 なぜ組み込み RTOS として Zephyr が選ばれるのか

Linux に代表される汎用 OS は、豊富なメモリ（数百 MB〜数十 GB）と MMU（Memory Management Unit：仮想記憶管理機構）を前提とし、実行時に柔軟にプロセスを生成し、ドライバを動的にロードします。これに対し、マイコン（MCU）やエッジ SoC 上で動作する組み込みリアルタイム OS（RTOS）には、まったく異なる制約が課されます。

* **厳しい ROM / RAM バジェット**：コード格納用 Flash が 128 KB、作業用 SRAM が 40 KB といった環境（本書で扱う Renesas FPB-RA4E2 の実機スペック）でも、OS・ドライバ・通信スタック・アプリをすべて収める必要があります。
* **決定論的（Deterministic）なリアルタイム応答**：外部割込みやタイマ満了から既定マイクロ秒以内にハンドラや高優先度タスクへ到達しなければなりません。ガベージコレクションやページフォールト、ヒープ断片化による予測不能な遅延は許容されません。
* **多様なハードウェアへの横断的移植性**：Arm Cortex-M、RISC-V、x86、Xtensa、ARC など異なる命令セットアーキテクチャ（ISA）と、ベンダーごとに異なるクロック・ピン多重化・周辺回路を、共通のアプリケーションコードとドライバ API で扱う必要があります。

Zephyr RTOS は、これらの要件を満たすために以下の **4つの設計原則** を徹底しています。

1. **単一アドレス空間（Single Address Space）**
   既定構成の Zephyr では、カーネルコードもアプリケーションスレッドもデバイスドライバも、すべて単一のフラットな物理アドレス空間に同居します。Linux のようなプロセスごとの仮想アドレス空間やページテーブル切替を持たないため、スレッド切替（コンテキストスイッチ）のコストが極めて小さく、ROM/RAM 消費も抑えられます。メモリ保護が必要な場合は、MMU ではなくハードウェアの MPU（Memory Protection Unit）や PMP（Physical Memory Protection）を用いて領域単位のアクセス権限（Read / Write / Execute）を制限します（詳細は [第11章](ch11-memory-privilege-security.md)）。
2. **静的リソース割り当て（Static Allocation First）**
   スレッドの制御ブロック（`struct k_thread`）、スタック領域、セマフォ（`struct k_sem`）、デバイス構造体（`struct device`）などの主要カーネルオブジェクトは、原則として `K_THREAD_DEFINE` や `K_SEM_DEFINE` のようなマクロを用いて**コンパイル時・リンク時に静的に配置**します。実行時の動的メモリ確保（`malloc` / `k_malloc`）に依存しないため、ヒープ断片化や実行時のメモリ不足エラーを設計段階で排除でき、リンク終了時点で正確な RAM 使用量を把握できます。
3. **コンパイル時解決（Compile-Time Resolution）**
   ハードウェア構成の記述（Devicetree）や機能選択（Kconfig）の大部分は、ターゲット上で実行時に解析されるのではなく、**ホスト PC 上のビルドパイプラインで C マクロや静的配列へと展開**されます。不要な機能や使われないドライバはコード生成・リンク段階で除外されるため、実行時のパース負荷も不要なコードサイズ膨張も発生しません。
4. **モジュラー設計とベンダー中立の標準 API**
   カーネル本体、CPU アーキテクチャポート、SoC／ボード定義、各種ドライバ、外部 HAL モジュール（CMSIS、Renesas FSP HAL、SEGGER RTT 等）は明確に分離され、`west` マニフェスト（[west.yml](../../west.yml)）によってバージョン固定されます。アプリケーションは特定のベンダー SDK のレジスタ定義に直接依存せず、Zephyr 公開 API（`include/zephyr/`）を通じてハードウェアを利用します。

---

## 1.2 6層アーキテクチャと責務分離

Zephyr のソフトウェア構造は、責務の境界によって **6つの層** に整理できます。さらに、これらの層をコンパイル時に横断して結び付ける仕組みとして **Kconfig（ソフトウェア構成）** と **Devicetree（ハードウェア構成）** が存在します。

```text
+=======================================================================+  +------------------------+
| 1. アプリケーション層 (Application)                                    |  | ビルド時メタデータ層     |
|    app/src/main.c, app/prj.conf, app/boards/*.conf                    |  |                        |
+-----------------------------------------------------------------------+  | [Kconfig]              |
| 2. 公開 API 層 (Public API Contract)                                   |  | ソフトウェア機能選択    |
|    include/zephyr/kernel.h, device.h, drivers/uart.h, sys/printk.h    |  | -> .config             |
+-----------------------------------------------------------------------+  | -> autoconf.h          |
| 3. 共通カーネル層 (Architecture-Independent Kernel)                    |  |                        |
|    kernel/: init.c, sched.c, thread.c, timeout.c, sem.c, device.c     |  | [Devicetree + Bindings]|
+-----------------------------------------------------------------------+  | ハードウェア構造記述    |
| 4. アーキテクチャポート層 (CPU Architecture Port)                      |  | -> zephyr.dts          |
|    arch/arm/core/cortex_m/     |    arch/riscv/core/                  |  | -> devicetree_         |
|    リセット, 例外/割込み入口,   |    リセット, Trap 入口,              |  |    generated.h         |
|    PendSV 切替, MPU, SysTick   |    z_riscv_switch, PMP, CLINT/PLIC   |  |                        |
+-----------------------------------------------------------------------+  | [Linker Scripts]       |
| 5. SoC / ボード層 (Platform & Board Description)                       |  | メモリ配置・            |
|    soc/ (クロック, IRQ, MMIO)  |    boards/ (基板, ピン, LED, 発振器)  |  | Iterable Sections 整列  |
+-----------------------------------------------------------------------+  +------------------------+
| 6. デバイスドライバ & HAL 層 (Drivers & Vendor HAL)                    |
|    drivers/serial/, drivers/timer/, drivers/console/, modules/hal/*   |
+=======================================================================+
| ハードウェア (CPU Core / NVIC or CLINT+PLIC / Flash / SRAM / MMIO)     |
+=======================================================================+
```

各層の責務、代表的なパス、そして「何を知っていて、何を知らないべきか」を以下の表にまとめます。

| 層 | 主な責務 | 代表的なファイル・ディレクトリ | 知っていてよいこと / 知ってはならないこと |
|---|---|---|---|
| **1. アプリケーション** | 製品固有のロジック、スレッド構成、同期手順、コンフィグ選定 | [app/src/main.c](../../app/src/main.c), [app/prj.conf](../../app/prj.conf) | 公開 API と論理デバイス名（DT エイリアス等）を知る。CPU レジスタや MMIO アドレスを直接叩かない |
| **2. 公開 API** | アプリと OS 間の契約（引数・戻り値・呼出し可能コンテキスト・`__syscall` 境界） | `include/zephyr/kernel.h`, `include/zephyr/device.h` | 関数シグネチャと型定義を提供。内部実装の詳細は隠蔽する |
| **3. 共通カーネル** | 初期化順序制御、スケジューリング、Ready Queue、タイムアウト管理、同期機構、デバイス初期化起動 | `kernel/init.c`, `kernel/sched.c`, `kernel/timeout.c`, `kernel/sem.c`, `kernel/device.c` | `arch_*()` 抽象インタフェースのみを知る。Arm の `PSP` や RISC-V の `mstatus`、特定 UART アドレスは知らない |
| **4. アーキテクチャポート** | CPU 固有のリセット直後処理、例外・割込み入口／復帰、スタック構成、コンテキストスイッチ、MPU/PMP | `arch/arm/core/cortex_m/`, `arch/riscv/core/` | CPU ISA・特権・コア内蔵周辺（SCB/NVIC 等）を知る。個別基板のピン配線や外付け発振器は知らない |
| **5. SoC / ボード** | **SoC**: チップ固有のクロック木・メモリマップ・割込み番号・電源 / **ボード**: 基板固有の配線・水晶・LED・デバッグ接続 | `soc/`, `boards/`, [boards/renesas/fpb_ra4e2/](../../boards/renesas/fpb_ra4e2/) | チップおよび基板の物理仕様を DTS / Kconfig / 初期化フックで記述。カーネルのスケジューリング方針には介入しない |
| **6. ドライバ / HAL** | 周辺回路（UART、タイマ、GPIO、RTT 等）の MMIO 制御とドライバ API 実装 | `drivers/serial/`, `drivers/timer/`, `drivers/console/` | Devicetree から渡された基底アドレス・IRQ・クロックを使う。特定ボード名で `#ifdef` 分岐せず、DTS プロパティで差異を吸収する |

層間の依存方向を Mermaid 図で整理します。矢印は「呼び出し・依存の向き」を表しています。

```mermaid
flowchart TD
    APP["1. アプリケーション層 (app/src/main.c)"]
    API["2. 公開 API 層 (include/zephyr/*.h)"]
    KERN["3. 共通カーネル層 (kernel/)"]
    ARCH["4. アーキテクチャポート層 (arch/arm/, arch/riscv/)"]
    DRV["6. デバイスドライバ層 (drivers/)"]
    SOC["5. SoC / ボード層 (soc/, boards/, dts/)"]
    KCFG["Kconfig + Devicetree 生成ヘッダ"]
    HW["ハードウェア (CPU / メモリ / 周辺 MMIO)"]

    APP --> API
    API --> KERN
    API --> DRV
    KERN --> ARCH
    KERN --> DRV
    ARCH --> SOC
    DRV --> SOC
    ARCH --> HW
    DRV --> HW
    SOC --> HW
    KCFG -. "コンパイル時構成注入" .-> KERN
    KCFG -. "コンパイル時構成注入" .-> ARCH
    KCFG -. "コンパイル時構成注入" .-> DRV
    KCFG -. "コンパイル時構成注入" .-> SOC
```

この構造で特に重要なのは、**共通カーネル（`kernel/`）がドライバやアーキテクチャの具体的な実装を直接ハードコードしない**点です。共通カーネルは `arch_swap()` や `arch_switch()` のようなアーキテクチャ抽象関数を呼び、デバイスについては `struct device` の関数ポインタテーブル（`api` と `ops`）経由で間接呼び出しを行います。このおかげで、同じ `app/src/main.c` が無修正のまま RISC-V 64 でも Arm Cortex-M33 でも、さらには実機 FPB-RA4E2 でもビルド・動作します。

---

## 1.3 Linux / 汎用 OS との構造的対比

Linux や POSIX 環境での開発経験がある技術者が Zephyr を学び始めると、無意識に汎用 OS のメンタルモデルを当てはめて混乱することが少なくありません。ここで両者の構造的な違いを明確に切り分けておきます。

| 比較軸 | Linux（汎用 OS） | Zephyr RTOS（v4.3.0 既定・MCU 向け） |
|---|---|---|
| **アドレス空間と保護** | MMU による仮想記憶。プロセスごとに独立した仮想アドレス空間（ページテーブル切替） | 単一物理アドレス空間。必要に応じ MPU（Arm）/ PMP（RISC-V）で領域単位の R/W/X 制限 |
| **実行単位** | プロセス（資源分離単位）＋スレッド（実行単位） | スレッド（`struct k_thread`）のみ。全スレッドが同一イメージ内の関数・静的変数にアクセス可能（`CONFIG_USERSPACE=n` 時） |
| **起動とロード** | ブートローダがカーネルをロードし、ルート FS をマウント、`init` プロセスと動的共有ライブラリ（`ld.so`）を起動 | 単一の静的リンク済みファームウェアイメージ（`zephyr.elf` / `.hex` / `.bin`）。リセットベクタから直接起動し `z_cstart()` を経て `main()` へ到達 |
| **Devicetree の扱い** | DTB（Device Tree Blob）をメモリに配置し、**起動時にカーネルが動的パース**して `platform_device` を生成 | ビルド時に DTS と YAML バインディングから C マクロ群（`devicetree_generated.h`）へ変換し、**コンパイル時・リンク時に `struct device` を静的生成** |
| **メモリ確保** | `mmap` / `malloc` / ページキャッシュによる動的確保が基本 | `K_THREAD_DEFINE` / `K_SEM_DEFINE` 等の静的確保が基本。ヒープ（`k_malloc`）は任意機能 |
| **スケジューリングと遅延** | CFS/EEVDF 等によるスループット・公平性重視（PREEMPT_RT を除く） | 固定優先度プリエンプティブ＋協調（Cooperative）スレッドによる決定論的応答 |
| **システムコール** | 常にユーザー空間からカーネル空間へのトラップ（`svc` / `ecall`）を伴う | `CONFIG_USERSPACE=n`（既定）では通常の C 関数呼び出し（ゼロオーバーヘッド）。`CONFIG_USERSPACE=y` のユーザースレッド時のみ `SVC` / `ECALL` 経由で `z_vrfy_*` を通る |
| **典型フットプリント** | カーネル単体でも数 MB〜数十 MB | 最小構成で数 KB〜数十 KB（本書サンプルで FLASH 約 27〜33 KB、RAM 約 6〜51 KB） |

Linux における「`main()` がプロセスの最初のエントリポイントであり、OS がすでに完全に立ち上がった後に呼ばれる」という感覚は、部分的には Zephyr にも当てはまります（Zephyr でも `main()` が呼ばれる頃にはカーネル初期化とマルチスレッド化が完了しています）。しかし決定的に異なるのは、**Zephyr ではアプリも OS も同じ 1 本の ELF バイナリに静的に結合されており、`main()` の裏で動くリセットハンドラもスケジューラも、そのまま同じ GDB セッションで 1 命令ずつ追跡できる**点です。

---

## 1.4 Cortex-M33 (Armv8-M Mainline) と RISC-V 64 (RV64GC) のハードウェア設計哲学対比

本書では、あえて設計思想が対照的な2つの CPU アーキテクチャ——**Arm Cortex-M33（Armv8-M Mainline）** と **RISC-V 64（RV64GC）**——を全章にわたって並列比較します。

両者の根本的な違いを一言で表すなら、次のようになります。

* **Arm Cortex-M33：「ハードウェアによる自動化と組み込み最適化」**
  例外発生時のレジスタ退避、ベクタテーブルからのハンドラ直接分岐、割込み優先度ネスト管理、メインスタック（`MSP`）とプロセススタック（`PSP`）の自動切替までを CPU ハードウェア（SCB / NVIC）が担います。これにより、C 言語の通常関数をそのまま割込みハンドラとして書けるほどハードウェア支援が手厚い反面、例外復帰の特殊値（`EXC_RETURN`）や `BASEPRI`、`CONTROL`、TrustZone-M のバンク化レジスタなど、ハードウェア固有の暗黙ルールを正確に把握する必要があります。
* **RISC-V 64（RV64GC）：「最小限のハードウェアとソフトウェアによる明示制御」**
  ハードウェアは最小限の例外捕捉機構（`mtvec` へのジャンプ、`mepc`・`mcause`・`mstatus` の更新）のみを提供し、汎用レジスタの退避・復元、スタックの切替、割込み要因の判別とディスパッチ、コンテキストスイッチはすべて OS 側のアセンブリコード（`arch/riscv/core/isr.S` や `switch.S`）が明示的に実行します。コード量は増えますが、ハードウェアの「魔法」が少なく、CPU の状態遷移を完全に自分の目で追える透明性があります。

両アーキテクチャの主要項目を比較表に整理します。ここで登場するレジスタ名や機構は、第3章・第6章・第8章・第11章で1ビット単位まで掘り下げて解説します。

| 観点 | Arm Cortex-M33（Armv8-M Mainline） | RISC-V 64（RV64GC / QEMU `virt` M-mode） |
|---|---|---|
| **ISA / レジスタ幅** | 32 bit Thumb-2（16/32 bit 混在命令）、汎用レジスタ `R0`–`R12`, `SP`, `LR`, `PC` | 64 bit 固定長＋圧縮命令（`RV64GC` = `IMAFDC`）、汎用レジスタ `x0`–`x31`（ABI 名 `zero`, `ra`, `sp`, `a0`–`a7`, `s0`–`s11`, `t0`–`t6`） |
| **リセット入口** | ベクタテーブル（`VTOR`、既定は Flash 先頭）のワード0から初期 `MSP`、ワード1からリセットハンドラ `z_arm_reset` をハードウェアが自動ロード | プラットフォーム規定のリセット PC（QEMU `virt` は `0x1000` の内蔵 Boot ROM 経由で RAM 上の `__reset` へ遷移）からソフトウェアが明示的に初期化 |
| **スタックポインタ** | 2系統の物理 SP（`MSP`: 例外・起動用、`PSP`: スレッド用）をハードウェアが持ち、`CONTROL.SPSEL` と例外状態に応じて自動切替。さらに `MSPLIM` / `PSPLIM` でハードウェア下限監視 | 汎用レジスタ `sp` (`x2`) の1本のみ。割込みスタックへの切替や `mscratch` を使った待避は `arch/riscv/core/isr.S` がソフトウェアで実施 |
| **例外・割込み入口** | ハードウェアが `R0`–`R3`, `R12`, `LR`, `PC`, `xPSR` の 8 ワード基本フレームを自動スタック退避し、ベクタ番号に対応するハンドラへ直接分岐 | ハードウェアは `mepc` に復帰 PC、`mcause` に要因を保存して `mtvec`（`_isr_wrapper`）へ分岐するのみ。汎用レジスタ退避はすべてソフトウェア実装 |
| **例外復帰命令** | `EXC_RETURN`（例: `0xFFFFFFFD` 等）を `PC` へロード（`bx lr` 等）すると、ハードウェアがモード・SP・8 ワードフレームを自動復元 | `mret` 命令を実行し、`mstatus.MPIE` → `MIE`、`mstatus.MPP` → 特権モード、`mepc` → `PC` を復元。汎用レジスタは直前にソフトウェアで復元 |
| **割込みコントローラ** | コア密結合の **NVIC**（Nested Vectored Interrupt Controller）＋ **SCB**（System Control Block）。ハードウェアによる自動ネスト・プリエンプション | コア外部の **CLINT**（タイマ・ソフトウェア割込み）と **PLIC**（外部割込み調停）。M-mode の CSR（`mie`, `mip`, `mcause`）で一次判定 |
| **システムタイマ** | コア標準内蔵の 24 bit ダウンカウンタ **SysTick**（`0xE000E010`〜） | **CLINT** の 64 bit フリーランニングカウンタ `mtime`（`0x0200BFF8`）と比較レジスタ `mtimecmp`（hart 0: `0x02004000`） |
| **コンテキストスイッチ** | 最低優先度例外 **PendSV**（例外番号 14）を `ICSR.PENDSVSET` で保留し、`z_arm_pendsv` が残りレジスタ `R4`–`R11` 等を保存・復元 | 同期切替は `arch_switch()` → `z_riscv_switch` が Callee-saved レジスタを明示保存・復元。割込み起因は `isr.S` の出口で `z_get_next_switch_handle()` を呼んで切替 |
| **特権・セキュリティ** | **3軸直交**: Thread/Handler モード、特権/非特権（`CONTROL.nPRIV`）、TrustZone-M（Secure/Non-secure、SAU/IDAU） | **特権レベル**: M-mode（Machine）/ S-mode（Supervisor）/ U-mode（User）。本書 RV64 構成は M-mode 単一実行（`CONFIG_USERSPACE=n`） |
| **メモリ保護** | **MPU**（Memory Protection Unit）＋ Armv8-M スタックリミット（`MSPLIM` / `PSPLIM`） | **PMP**（Physical Memory Protection、`pmpcfgN` / `pmpaddrN` CSR） |

この対比を頭に置いておくと、第3章以降で Zephyr のコードを読む際、「なぜ Cortex-M では PendSV 例外をわざわざ発生させてスレッドを切り替えるのに、RISC-V では普通の関数呼び出し（`z_riscv_switch`）で切り替えられるのか？」といった核心的な疑問が氷解します。

---

## 1.5 本書で追い続ける 3 ターゲットとサンプルアプリ `app/src/main.c`

抽象論だけで OS を語ると、ビルド構成の違いや実機特有の制約が抜け落ちます。本書では、リポジトリに収められた**単一のサンプルアプリケーション [app/src/main.c](../../app/src/main.c)** を、性質の異なる **3つのターゲット** で追い続けます。

### 3 ターゲットの比較

| 項目 | 1. RV64 QEMU (`qemu_riscv64`) | 2. Cortex-M33 QEMU (`mps2/an521/cpu0`) | 3. Cortex-M33 実機 (`fpb_ra4e2`) |
|---|---|---|---|
| **アーキテクチャ / ISA** | RISC-V 64 (`RV64GC`) | Arm Cortex-M33 (Armv8-M Mainline) | Arm Cortex-M33 (Armv8-M Mainline) |
| **SoC / プラットフォーム** | QEMU `virt` 仮想マシン | Arm MPS2+ AN521 FPGA イメージ（QEMU 再現） | Renesas `R7FA4E2B93CFM`（カスタムボード定義） |
| **メモリ構成 / XIP** | RAM ロード・非 XIP（`CONFIG_XIP=n`、`0x80000000` 起点） | Flash + SRAM・XIP（`CONFIG_XIP=y`、Secure 側 `0x10000000` 起点等） | 内蔵 128 KB Code Flash + 40 KB SRAM・XIP（`CONFIG_XIP=y`） |
| **クロック源** | QEMU 仮想タイマ（固定周波数） | QEMU 仮想クロック | 内蔵 20 MHz HOCO ＋ 200 MHz PLL（既定ジャンパで外部 24 MHz 水晶は未接続） |
| **タイマ / 割込み** | CLINT (`mtime`/`mtimecmp`) + PLIC | SysTick + NVIC | SysTick + NVIC（および RA ICU） |
| **コンソール出力経路** | NS16550 UART (`uart_ns16550.c`) | CMSDK APB UART (`uart_cmsdk_apb.c`) | **SEGGER RTT** (`rtt_console.c`)※SCI0 UART は DTS 有効だが `fpb_ra4e2.conf` でコンソールを RTT へ切替 |
| **ビルド / 実行コマンド** | `bash scripts/lab.sh build rv64` / `run rv64` | `bash scripts/lab.sh build cm33` / `run cm33` | `bash scripts/lab.sh build ra4e2` / `flash ra4e2`（J-Link OB SWD） |
| **位置づけ** | ソフトウェア明示制御の代表・64 bit 環境 | ハードウェア自動化・Secure 既定の代表 | 実際のクロック・ピン・Flash/SRAM 制約・RTT を備えた実機検証対象 |

> **ポイント**：`mps2/an521/cpu0` と `fpb_ra4e2` はどちらも同じ Arm Cortex-M33 コアを採用しています。それでもメモリマップ、クロック初期化、UART ペリフェラル、コンソール出力経路がまったく異なります。この2つを比較することで、「アーキテクチャポート（`arch/arm/`）が吸収する部分」と「SoC／ボード／ドライバ（`soc/`, `boards/`, `drivers/`）が担う部分」の境界が鮮明になります。

### 共通サンプルアプリ `app/src/main.c` の解剖

本書で繰り返し解析対象とする [app/src/main.c](../../app/src/main.c) の全容を確認しましょう。わずか 37 行ですが、起動・静的オブジェクト配置・スレッド生成・タイマ待機・セマフォ同期・コンテキストスイッチ・コンソール出力という RTOS の主要要素がすべて詰まっています。

```c
/* app/src/main.c (抜粋・注釈付き) */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define WORKER_STACK_SIZE 1024
#define WORKER_PRIORITY 5

K_SEM_DEFINE(work_ready, 0, 1);

static void worker(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		k_sem_take(&work_ready, K_FOREVER);
		printk("worker: received semaphore\n");
	}
}

K_THREAD_DEFINE(worker_id, WORKER_STACK_SIZE, worker, NULL, NULL, NULL,
		WORKER_PRIORITY, 0, 0);

int main(void)
{
	printk("architecture lab: main\n");

	for (;;) {
		k_sleep(K_MSEC(1000));
		printk("main: give semaphore\n");
		k_sem_give(&work_ready);
	}

	return 0;
}
```

ここで使われている各マクロと API の契約を、初出として正確に定義しておきます。

* **`K_SEM_DEFINE(name, initial_count, count_limit)`**：セマフォ構造体（`struct k_sem`）をコンパイル時に静的定義します。ここでは名前 `work_ready`、初期カウント `0`（最初は空）、最大カウント `1`（バイナリセマフォ相当）で配置します。
* **`K_THREAD_DEFINE(name, stack_size, entry, p1, p2, p3, prio, options, delay)`**：静的スレッドと専用スタック（ここでは 1,024 バイト）をコンパイル時に確保し、起動時にカーネルが自動起動するためのメタデータ（`struct _static_thread_data`）を専用リンカセクションに登録します。`WORKER_PRIORITY` は `5`（Zephyr の数値優先度は**値が小さいほど高優先度**。`main` スレッドの既定優先度 `CONFIG_MAIN_THREAD_PRIORITY` は通常 `0` なので、`main` のほうが `worker` より高優先度です）、`options` は `0`（特権カーネルスレッド）、`delay` は `0`（即時起動可能）です。
* **`k_sem_take(sem, timeout)`**：セマフォのカウントが 1 以上なら 1 減らして即時復帰し、0 なら `timeout`（ここでは `K_FOREVER`＝無期限）の間、現在のスレッドを待機状態（`PENDING`）へ遷移させてセマフォの待ち行列（`wait_q`）に繋ぎ、スケジューラへ制御を渡します。
* **`k_sleep(timeout)`**：現在のスレッドを指定時間（`K_MSEC(1000)`＝1,000 ミリ秒）だけ休止状態（`SLEEPING`）へ遷移させ、カーネルのタイムアウトキューへ登録して他スレッドへ CPU を譲ります。
* **`k_sem_give(sem)`**：セマフォの `wait_q` に待機スレッド（ここでは `worker`）がいれば、カウントを増やす代わりに先頭の待機スレッドを起床させて Ready Queue へ移し、必要なら再スケジュール（プリエンプション判定）を行います。
* **`printk(fmt, ...)`**：軽量なカーネルコンソール出力関数です。内部のフック関数を通じて UART（QEMU 2種）または SEGGER RTT（FPB-RA4E2）へ文字を送出します。

また、共通設定ファイル [app/prj.conf](../../app/prj.conf) は以下の 8 行で構成されています。

```ini
CONFIG_PRINTK=y               # printk() 出力を有効化
CONFIG_CONSOLE=y              # コンソールサブシステムを有効化
CONFIG_SERIAL=y               # シリアルドライバサブシステムを有効化
CONFIG_UART_CONSOLE=y         # UART をコンソール出力先として選択（FPB ではボード conf で n に上書き）
CONFIG_DEBUG_OPTIMIZATIONS=y  # デバッグしやすい最適化レベル (-Og) を適用
CONFIG_ASSERT=y               # カーネル内部の __ASSERT() 検証を有効化
CONFIG_MAIN_STACK_SIZE=1024   # main スレッドのスタックサイズを 1024 B に設定
CONFIG_SMP=n                  # 単一 CPU 構成（Symmetric Multi-Processing 無効）を明示
```

### 起動から 1 周期回る全体実行シーケンス

`app/src/main.c` が電源投入（リセット）から起動し、`main` スレッドと `worker` スレッドが `work_ready` セマフォを介して 1 周期（約 1 秒）回る全体の流れをシーケンス図で俯瞰しましょう（ソース確認済み：Zephyr v4.3.0）。

```mermaid
sequenceDiagram
    participant Reset as リセット・起動層 (arch + kernel/init.c)
    participant Main as main スレッド (優先度 0)
    participant Worker as worker スレッド (優先度 5)
    participant Idle as idle スレッド (最低優先度)
    participant Timer as タイマ ISR (CLINT / SysTick)

    Reset->>Reset: reset.S -> z_prep_c() -> z_cstart()
    Reset->>Reset: EARLY / PRE_KERNEL_1 / PRE_KERNEL_2 初期化
    Reset->>Main: prepare_multithreading() -> bg_thread_main()
    Main->>Main: POST_KERNEL / APPLICATION 初期化
    Main->>Worker: z_init_static_threads() で worker を Ready Queue へ登録
    Main->>Main: app main() 開始 -> printk("architecture lab: main")
    Main->>Worker: k_sleep(K_MSEC(1000)) -> main は SLEEPING、worker へ切替
    Worker->>Idle: k_sem_take(&work_ready, K_FOREVER) -> worker は PENDING、idle へ切替
    Note over Idle,Timer: 約 1000 ms 経過（idle スレッドが wfi で省電力待機）
    Timer->>Timer: sys_clock_announce() -> タイムアウト満了 -> main を Ready Queue へ
    Timer->>Main: 割込み出口でプリエンプション -> main 再開
    Main->>Main: printk("main: give semaphore")
    Main->>Worker: k_sem_give(&work_ready) -> worker を Ready Queue へ（main が高優先度のため継続）
    Main->>Worker: 次周期の k_sleep(K_MSEC(1000)) -> main は SLEEPING、worker へ切替
    Worker->>Worker: k_sem_take() から復帰 -> printk("worker: received semaphore")
    Worker->>Idle: ループ先頭で再び k_sem_take() -> PENDING、idle へ切替
```

ここで注目すべき細かいポイントが 2 つあります。

1. **`k_sem_give(&work_ready)` の直後にすぐ `worker` へ切り替わらない理由**
   `main` スレッド（既定優先度 `0`）は `worker` スレッド（優先度 `5`）より高優先度です。そのため `k_sem_give(&work_ready)` で `worker` が `PENDING` から `QUEUED`（実行可能）に変わっても、優先度比較で `main` が勝ち、`main` が次のループ先頭で `k_sleep(K_MSEC(1000))` を呼んで自ら CPU を手放した瞬間に初めて `worker` へコンテキストスイッチします。
2. **「何もすることがない時間」を受け止める `idle` スレッドの存在**
   `main` が `SLEEPING`、`worker` が `PENDING` の間、Ready Queue には通常アプリスレッドが 1 つも残りません。その受け皿としてカーネルが必ず生成する最低優先度の `idle` スレッド（`kernel/idle.c`）が走り、Arm / RISC-V いずれも `wfi`（Wait For Interrupt）命令等で省電力待機しながら次のタイマ割込みを待ちます。

この 1 周期の前後におけるカーネル内部状態の遷移を表で確認しておきましょう（ソース確認済み：Zephyr v4.3.0）。

| タイミング | `main` 状態 | `worker` 状態 | `work_ready.count` | 実行中スレッド (`_current`) |
|---|---|---|---|---|
| `main()` 突入直後 | Running | `QUEUED`（Ready Queue 内） | `0` | `main` |
| `main` が初回 `k_sleep(1000ms)` 実行直後 | `SLEEPING`（timeout キュー内） | Running | `0` | `worker` |
| `worker` が `k_sem_take(K_FOREVER)` 実行直後 | `SLEEPING` | `PENDING`（`work_ready.wait_q` 内） | `0` | `idle` |
| 1000 ms 後のタイマ ISR 完了直後 | Running | `PENDING` | `0` | `main` |
| `main` が `k_sem_give(&work_ready)` 実行直後 | Running | `QUEUED`（Ready Queue 内） | `0`（待機者へ直接引渡し） | `main`（高優先度のため継続） |
| `main` が 2 回目の `k_sleep(1000ms)` 実行直後 | `SLEEPING` | Running（`k_sem_take` から復帰） | `0` | `worker` |

---

## 1.6 コンパイル時決定 vs 実行時決定のフレームワーク

Zephyr の設計や不具合調査で行き詰まったとき、最も強力な思考ツールが**「その仕様は 4 つの時間軸のどこで確定するのか？」**を分類することです。

| 時間軸 | 実行主体 | 主な入力と出力 | Zephyr における具体例 |
|---|---|---|---|
| **1. コンフィギュレーション時 / コード生成時（Build-time）** | ホスト PC（CMake, Kconfig, `edtlib.py`, `gen_defines.py`） | `prj.conf`, `*.dts`, `*.yaml` → `.config`, `autoconf.h`, `devicetree_generated.h` | 有効ドライバの選択、UART ベースアドレスの C マクロ化、`CONFIG_SMP=n` による単一 CPU コードパスの選択、スタックサイズ定数 |
| **2. コンパイル時 / リンク時（Compile & Link-time）** | クロスコンパイラ・リンカ（GCC, `ld`, `gen_isr_tables.py` 等） | C/ASM ソース＋リンカスクリプト → `zephyr.elf`, `zephyr.map` | `struct device`・`SYS_INIT` エントリ・`_static_thread_data` の静的配列化（Iterable Sections）、`.text`/`.data`/`.bss`/`.noinit` のアドレス確定、ISR テーブル生成 |
| **3. ブート初期化時（Boot-time）** | ターゲット CPU（`reset.S` → `z_prep_c` → `z_cstart` → `bg_thread_main`） | ROM 上のイメージとハードウェア初期状態 → 初期化済み RAM・ペリフェラル | `.bss` ゼロ化、XIP 時の `.data` コピー、クロック・PLL 設定、各初期化レベル（`EARLY`〜`APPLICATION`）でのデバイス `init()` 呼び出し、`worker` スレッドの登録 |
| **4. 通常実行時（Run-time）** | ターゲット CPU（スレッド＋ISR） | 外部割込み、タイマ tick、API 呼び出し → レジスタ・キュー状態遷移 | `work_ready` セマフォの `wait_q` 操作、Ready Queue の優先度選定、`k_sleep` タイムアウト登録、コンテキストスイッチ、UART/RTT への 1 バイト送出 |

たとえば「シリアル出力が出ない」という不具合に遭遇したとき、いきなりデバッガで `uart_poll_out()` にブレークポイントを張る前に、まず時間軸1（`.config` と `zephyr.dts` でそもそもどのコンソールバックエンドが選ばれたか）、次に時間軸2（`zephyr.map` に該当ドライバの関数と `struct device` がリンクされているか）、それから時間軸3（`do_device_init()` が `0` を返したか）、最後に時間軸4（クロック・ピン・MMIO レジスタ）の順に確認するのが定石です。

---

## 1.7 よくある誤解・落とし穴

組み込み開発者や Linux 経験者が Zephyr のアーキテクチャを学ぶ際に陥りやすい代表的な落とし穴を整理します。

### 落とし穴 1：Linux の常識をそのまま持ち込む
* **誤解**：「スレッドごとにメモリ空間が保護されており、あるスレッドのスタック溢れは他スレッドに影響しない」「`main()` がシステムの最初の実行関数である」。
* **実際**：既定構成（`CONFIG_USERSPACE=n`）では全スレッドが単一の物理アドレス空間を共有するため、スタックオーバーフローは隣接するグローバル変数や他スレッドのスタックを静かに破壊します（Armv8-M の `PSPLIM` やガード機能を有効にして初めて検出できます）。また、`main()` の前にはリセットハンドラ、C ランタイム初期化、カーネルおよび全デバイスの初期化処理がすでに完了しています。

### 落とし穴 2：Devicetree と Kconfig の役割を混同する
* **誤解**：「`fpb_ra4e2.dts` の `chosen` に `zephyr,console = &uart0;` と書いてあり、`&sci0` と `uart0` が `status = "okay"` なのだから、`printk()` は必ず UART0 に出力されるはずだ」。
* **実際**：**Devicetree は「ハードウェアが存在し利用可能であること」を記述するにすぎず、ソフトウェアとしてその機能を有効にするか・コンソール出力先をどれにするかは Kconfig が決定します**。実際、本リポジトリの [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) では `CONFIG_UART_CONSOLE=n` および `CONFIG_RTT_CONSOLE=y` を指定しているため、DTS に `zephyr,console = &uart0;` が残っていても、`printk()` の出力は UART ではなく SEGGER RTT チャネル 0 へ向かいます。最終的な真実は常にビルド後の `.config` と `zephyr.map` にあります。

### 落とし穴 3：「ソースファイルが存在する＝実行される」という単一ソース幻想
* **誤解**：「`kernel/sched.c` や `drivers/serial/uart_ns16550.c` を読んだから動作を把握した」。
* **実際**：Zephyr のソースコードには `CONFIG_*` による `#ifdef` / `IS_ENABLED()` 分岐や、アーキテクチャごとに同名の関数（例：`z_prep_c()` は `arch/arm/core/cortex_m/prep_c.c` と `arch/riscv/core/prep_c.c` の両方に存在）が多数あります。ソースコードだけを見て「この分岐を通るはずだ」と推測せず、必ず対象ビルドの `.config` と `zephyr.elf` の逆アセンブル／マップファイルで有効分岐を裏付ける習慣をつけてください。

### 落とし穴 4：セキュリティ状態・特権・メモリ保護を混同する
* **誤解**：「Cortex-M33 の Secure 状態は常に特権（Privileged）である」「MPU や PMP が有効ならプロセスごとに仮想アドレスが使える」。
* **実際**：Armv8-M の **Secure / Non-secure**（セキュリティ状態）と **Privileged / Unprivileged**（特権レベル）と **Thread / Handler**（動作モード）は互いに独立した3つの軸です（Secure 状態の非特権スレッドも存在し得ます）。また MPU/PMP は物理アドレスのアクセス権検証のみを行い、MMU のような仮想→物理アドレス変換は行いません。

---

## 1.8 ビルド生成物を使ったアーキテクチャ観察の入口

本書の学習では、ソースコードを読むだけで終わらせず、実際にビルドした成果物（`.config`, `zephyr.dts`, `zephyr.map`, `zephyr.elf`）と GDB を組み合わせて裏付けを取ります。

### 3 ターゲットのビルドと QEMU / GDB 起動

リポジトリルートから、付属スクリプト [scripts/lab.sh](../../scripts/lab.sh) を用いて 3 ターゲットをビルド・実行できます。

```bash
# 3 ターゲットのビルド（build/rv64, build/cm33, build/ra4e2 を生成）
bash scripts/lab.sh build rv64
bash scripts/lab.sh build cm33
bash scripts/lab.sh build ra4e2

# QEMU 上での通常実行（rv64 または cm33）
bash scripts/lab.sh run rv64
bash scripts/lab.sh run cm33

# GDB デバッグ（別々の 2 ターミナルで実行）
# Terminal 1:
bash scripts/lab.sh debugserver rv64
# Terminal 2:
bash scripts/lab.sh gdb rv64
```

ビルド後に各ターゲットのアーキテクチャ差異をひと目で確認するための最小観察コマンドは次のとおりです。

```bash
for t in rv64 cm33 ra4e2; do
    echo "=== target: $t ==="
    grep -E '^CONFIG_(RISCV|ARM|CPU_CORTEX_M33|XIP|SMP|UART_CONSOLE|RTT_CONSOLE|MAIN_THREAD_PRIORITY)=' \
        "build/$t/zephyr/.config" || true
done
```

### 既存の検証データ（`docs/validation.md` 引用）

本リポジトリの既存検証記録（[docs/validation.md](../validation.md)：Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`、Zephyr SDK 0.17.4、GNU GCC 12.2.0、GDB 12.1、Linux x86_64 環境での実測値）では、同一の `app/src/main.c` に対して以下の結果が確認されています。

| ターゲット | ビルド・リンク結果（既存実測値） | QEMU 実行ログ（既存実測値） | GDB 停止確認（既存実測値） |
|---|---|---|---|
| **`qemu_riscv64`** | 成功（**RAM 51,104 B**、非 XIP のため RAM 上に全配置） | `main` / `worker` の反復出力を確認 | 接続時 PC `0x1000`、`__reset` `0x80000018`、`main` `0x800003f8`（`__reset`→`z_prep_c`→`z_cstart`→`main`） |
| **`mps2/an521/cpu0`** | 成功（**FLASH 26,944 B**、**RAM 7,400 B**） | `main` / `worker` の反復出力を確認 | 接続時は `z_arm_reset` に停止、`main` `0x100001e0`（`z_arm_reset`→`z_prep_c`→`z_cstart`→`main`） |
| **`fpb_ra4e2`** | 成功（**FLASH 32,776 B**、**RAM 6,040 B**） | 対象外（実機ターゲット） | 未実施（`docs/validation.md` 時点ではハードウェア未接続。ELF/HEX・J-Link runner 生成を確認） |

> **数値の読み解き**：同じ `app/src/main.c` なのに、`qemu_riscv64` だけ RAM が 51,104 B と大きく FLASH 表示がないのは、QEMU `virt` 構成が非 XIP（`CONFIG_XIP=n`）でありコード領域（`.text`/`.rodata`）まで RAM 上に展開されるためです（さらに 64 bit ポインタや割込みスタックサイズの違いも寄与します）。一方、`mps2/an521/cpu0` と `fpb_ra4e2` は XIP（`CONFIG_XIP=y`）のため、コードは FLASH（26〜33 KB）に置かれ、SRAM 消費はわずか 6〜7.4 KB に収まっています。また、`fpb_ra4e2` の FLASH が `mps2/an521/cpu0` より約 5.8 KB 大きい主因は Renesas HAL のクロック・ペリフェラル初期化コードにあります。なお、`docs/validation.md` に記録されたこの `fpb_ra4e2` ベースライン値（FLASH 32,776 B / RAM 6,040 B）は、[app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)（`CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096` による SEGGER RTT 4 KB バッファ）を有効化する**以前**に計測された値であり、RTT を有効にした現行ビルドでは RAM 使用量がこれに応じて大きく増加します。メモリ構造と内訳確認の詳細は [第2章](ch02-build-kconfig-linker.md) で徹底解剖します。

※注記：上記表のアドレス（`0x800003f8` や `0x100001e0` 等）およびバイト数は、ツールチェーンや設定のわずかな変更で変動するビルド依存値です。手元のビルドでは必ず `zephyr.map` と `zephyr.elf` で最新値を確認してください。

---

## 1.9 章末演習問題と解答・解説

### 問題

**問1（責務分離）**
ある開発者が、新しいボードで動作する Zephyr アプリから「UART のボーレート設定レジスタに値を書き込みたい」と考え、`kernel/init.c` にその SoC 固有のレジスタアドレスを直接書き込むコードを追加しました。Zephyr の 6 層アーキテクチャの観点から、この修正が引き起こす問題点を挙げ、本来どの層・どの仕組みで解決すべきか説明してください。

**問2（優先度とスケジューリング予測）**
[app/src/main.c](../../app/src/main.c) において、`WORKER_PRIORITY` は `5`、`main` スレッドの既定優先度は `0` です。もし `WORKER_PRIORITY` を `-1`（`main` より高優先度、かつ協調スレッド優先度帯）に変更した場合、`main()` が `k_sem_give(&work_ready)` を呼んだ直後の実行順序はどう変化するでしょうか？

**問3（コンパイル時 vs 実行時、DTS vs Kconfig）**
`fpb_ra4e2` 向けのビルドで、`boards/renesas/fpb_ra4e2/fpb_ra4e2.dts` には `zephyr,console = &uart0;` と定義されているにもかかわらず、`printk()` の出力が UART0 の TX ピンから観測できません。最初に確認すべき 2 つのビルド生成物と、その理由を述べてください。

**問4（Arm Cortex-M33 vs RISC-V 64）**
Cortex-M33 と RISC-V 64 で外部割込みが発生した瞬間、ハードウェアが自動的に行う処理と、OS 側ソフトウェアが明示的に行う処理の境界はどのように異なりますか？ スタックポインタと汎用レジスタ退避の観点で対比してください。

---

### 解答・解説

**解答1**
* **問題点**：`kernel/init.c` はアーキテクチャ・SoC に非依存な「第3層：共通カーネル層」です。ここに特定 SoC の MMIO アドレスをハードコードすると、他の SoC や他アーキテクチャでのビルドが破壊されるだけでなく、アップストリーム更新とのマージも困難になり、デバイスモデルによる初期化順序や状態管理（`struct device`）からも逸脱します。
* **本来の解決策**：ボーレート値自体はボード固有のハードウェア設定として **Devicetree（第5層：`boards/<vendor>/<board>/*.dts` の `current-speed = <115200>;` 等）** に記述し、実際のレジスタ書き込みは **デバイスドライバ層（第6層：`drivers/serial/uart_*.c`）** が `DT_INST_PROP()` マクロで値を受け取って初期化時（または `uart_configure()` API 経由）に実行するのが正しい責務分離です。

**解答2**
* Zephyr では数値が小さいほど高優先度（負の値はプリエンプトされない協調スレッド優先度）です。`WORKER_PRIORITY` が `-1` の場合、`worker` は `main`（優先度 `0`）より高優先度になります。
* そのため、起動過程で `z_main_thread`（優先度 `0`）が `z_init_static_threads()` を実行して `worker`（優先度 `-1`）を Ready Queue へ投入した時点で、より高優先度の `worker` が即座に `z_main_thread` をプリエンプトし、`main()` へ入るより先に `worker` が実行されて `k_sem_take(&work_ready, K_FOREVER)` でブロックします（その後 `z_main_thread` へ戻って `main()` が開始されます）。
* その後 `main()` が 1,000 ms スリープして起床し、`k_sem_give(&work_ready)` を呼んだ瞬間、待機中だったより高優先度の `worker` が Ready Queue に戻るため、**`k_sem_give()` の内部（または直後の再スケジュール点）で即座に `main` がプリエンプトされ、`worker` にコンテキストスイッチ**します。`worker` が `"worker: received semaphore\n"` を出力して再び `k_sem_take()` でブロックした後に、`main` の `k_sem_give()` 呼び出しの次の行（次周期の `k_sleep()`）へ戻ります（ソース確認済み：Zephyr v4.3.0 `kernel/sem.c` / `kernel/sched.c`）。

**解答3**
* 最初に確認すべきビルド生成物は **`build/ra4e2/zephyr/.config`** と **`build/ra4e2/zephyr/zephyr.map`** です。
* **理由**：DTS の `chosen { zephyr,console = &uart0; }` はハードウェア上の候補を示すにすぎず、実際にどのコンソールバックエンドが有効化されるかは Kconfig（`.config`）で決まります。本リポジトリでは [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) が `CONFIG_UART_CONSOLE=n`、`CONFIG_RTT_CONSOLE=y` を指定しているため、`.config` で UART コンソールが無効化され、`zephyr.map` にも `uart_console` ではなく `rtt_console`（`SEGGER_RTT_Write`）がリンクされていることが確認できます。

**解答4**
* **Cortex-M33**：割込み発生時、CPU ハードウェアが自動的に動作モードを Thread mode から Handler mode へ、スタックポインタを `PSP` から `MSP` へ切り替え、さらに `R0`–`R3`, `R12`, `LR`, `PC`, `xPSR` の 8 ワード基本例外フレームを自動スタック退避したうえで、ベクタテーブルから該当ハンドラへ直接分岐します。OS 側ソフトウェアが追加退避するのは、コンテキストスイッチが必要になった際の残りレジスタ（`R4`–`R11` 等）です。
* **RISC-V 64**：CPU ハードウェアは `mepc`・`mcause`・`mstatus` を更新して `mtvec`（`_isr_wrapper`）へジャンプするだけで、汎用レジスタの退避もスタックポインタの切替も自動では行いません。OS 側のアセンブリ（`arch/riscv/core/isr.S`）が明示的にレジスタをスタックへ保存し、割込み用スタック（`z_interrupt_stacks`）へ `sp` を切り替えてから、要因に応じた ISR を呼び出します。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

* **リポジトリ内ファイル**:
  * [west.yml](../../west.yml)（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056` 固定）
  * [app/src/main.c](../../app/src/main.c), [app/prj.conf](../../app/prj.conf), [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)
  * [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts)
  * [scripts/lab.sh](../../scripts/lab.sh), [docs/validation.md](../validation.md), [docs/architecture/README.md](../architecture/README.md)
* **上流 Zephyr v4.3.0 ソース**:
  * [include/zephyr/kernel.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel.h)
  * [include/zephyr/device.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/device.h)
  * [kernel/init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c)
  * [kernel/sched.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c)
  * [kernel/sem.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sem.c)
  * [arch/arm/core/cortex_m/reset.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/reset.S)
  * [arch/riscv/core/reset.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/reset.S)
* **検証ステータス**:
  * アーキテクチャ構造・実行シーケンス・状態遷移表：**ソース確認済み（Zephyr v4.3.0）**。
  * 1.8 節の 3 ターゲット ELF サイズおよび QEMU/GDB 停止アドレス：**既存実測データ引用（[docs/validation.md](../validation.md)）**。新規の GDB 実行ログ・実機測定は本書執筆時点では追加実施していません。

---

[目次](README.md) | [次章: 第2章 ビルドシステム・Kconfig・リンカスクリプトとメモリ設計](ch02-build-kconfig-linker.md)
