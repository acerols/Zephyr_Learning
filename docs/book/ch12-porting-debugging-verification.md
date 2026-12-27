# 第12章 ポーティング設計・GDB/QEMU/HIL 検証とトラブルシューティング

第1章から第11章まで、Zephyr RTOS の静的ビルド構造から CPU レジスタレベルの実行機構、そしてメモリ保護と特権分離までを体系的に解剖してきました。最終章である本章では、これらの知識を**「新しい SoC・ボードへ Zephyr をポーティングし、不具合を論理的に切り分け、実機まで自動検証する」**という現場のエンジニアリング実践へ統合します。

**本章で学ぶことと BSP / 組み込み開発者にとっての意義**
OS の仕組みを知っていることと、初めて触るカスタム基板で LED も UART も沈黙した状態から数時間で起動させられることの間には大きな隔たりがあります。その差を埋めるのが、**層別のポーティングチェックリスト**、**ELF / マップ / フォルトレジスタに基づく仮説検証型デバッグ**、そして**実機フラッシュを壊さない安全な HIL（Hardware-in-the-Loop）自動テスト設計**です。本章は、そのまま現場のチェックリストおよび障害解析ハンドブックとして使える構成になっています。

---

## 12.1 新規 SoC / Board ポーティングの 6 層チェックリスト

新しいハードウェアで Zephyr が動かないとき、最初に陥りがちな失敗は「アプリが悪いのか、DTS が悪いのか、クロックが悪いのか、リンカ配置が悪いのか」を混同して闇雲にソースを書き換えることです。Zephyr のレイヤ構造に沿って、問題を以下の **6 層**へ機械的に分類して下位層から順に合格条件を満たしていきます。

| 層 | 主な配置先 | 確認・実装項目 | 最小合格条件（Exit Criteria） |
|---|---|---|---|
| **1. Architecture** | `arch/arm/`, `arch/riscv/` | CPU ISA、割込み/例外入口、スタック規約、コンテキストスイッチ、MPU/PMP | `main` → `worker` → `main` の切替と復帰が破綻しない |
| **2. SoC** | `soc/<vendor>/<family>/` | リセット初期化、クロックツリー（発振器/PLL/分周）、割込みコントローラ（NVIC/PLIC/CLINT）、メモリ領域定義（`.dtsi`） | 有効な初期 PC/SP で起動し、`.data`/`.bss` 初期化とシステムクロック割込みが定周期で動作 |
| **3. Board** | `boards/<vendor>/<board>/` | `board.yml`, `<board>.dts`, `*-pinctrl.dtsi`, `*_defconfig`, `board.cmake`、外部振動子有無、LED/ボタン配線、デバッグプローブ指定 | 回路図と `zephyr.dts` のピン・メモリ・クロックが一致し、Board 固有の GPIO / UART が応答 |
| **4. Drivers** | `drivers/serial/`, `drivers/timer/`, `drivers/gpio/` 等 | `DEVICE_DT_INST_DEFINE`、MMIO レジスタ操作、IRQ 登録とフラグクリア、エラー/タイムアウト返却 | `device_is_ready()` が `true` で、正常系だけでなくタイムアウト・異常系でもハングしない |
| **5. Build** | `CMakeLists.txt`, `Kconfig`, `linker.ld` | ツールチェイン ABI、Flash/RAM 開始アドレスとサイズ、Kconfig 依存関係、オプション設定領域の扱い | `zephyr.elf` / `zephyr.map` のセクション配置と PT_LOAD が物理メモリマップと完全整合 |
| **6. Verification** | `scripts/`, `hil/`, `tests/` | QEMU と実機の差分把握、再現手順、GDB ブレークポイント、UART/RTT ログ検証、フラッシュバックアップ | 「到達確認」と「期待出力」が再現可能に PASS し、異常時のレジスタ証拠を採取できる |

障害切り分けの基本方針を次のフローチャートに示します。常に**下位層（Build → SoC/Board 起動 → Driver → App）の順**に事実を確定させます。

```mermaid
flowchart TD
    Start["起動失敗または期待動作せず"] --> L5{"Build 層: zephyr.map と readelf -l のアドレスは正しいか?"}
    L5 -- "No" --> FixL5["DTS reg / リンカスクリプト / Kconfig メモリ設定を修正"]
    L5 -- "Yes" --> L2{"SoC/Arch 層: リセットハンドラから z_cstart へ到達するか?"}
    L2 -- "No" --> FixL2["初期 SP / VTOR / クロック初期化 / ブートモードを確認"]
    L2 -- "Yes" --> L34{"Board/Driver 層: PRE_KERNEL 完了し main 到達・device_is_ready か?"}
    L34 -- "No" --> FixL34["zephyr.dts の status と pinctrl / init 戻り値 / スタック確認"]
    L34 -- "Yes" --> L1{"実行時動作: タイマ割込み・コンテキストスイッチ・I/O は正常か?"}
    L1 -- "No" --> FixL1["Fault/Trap レジスタ・IRQ フラグ・優先度/デッドロックを解析"]
    L1 -- "Yes" --> Pass["Verification 層: HIL / 回帰テストへ登録"]
```

### Zephyr HWMv2 カスタムボードのファイル責務構造（`boards/renesas/fpb_ra4e2/`）

Zephyr v4.x の Hardware Model v2（HWMv2）では、1 つのボード定義ディレクトリが明確なファイル単位で責務を分担します。既存 SoC 定義（`r7fa4e2b93cfm`）を流用しつつ新規ボードを立ち上げる最小構成は次の通りです。

```text
boards/renesas/fpb_ra4e2/
├── board.yml                # ボード名・ベンダ・搭載 SoC (r7fa4e2b93cfm) を宣言
├── Kconfig.fpb_ra4e2        # ボード選択時に SoC シンボル (SOC_R7FA4E2B93CFM) を select
├── fpb_ra4e2_defconfig      # ボード標準の既定 Kconfig (GPIO, SERIAL, UART_CONSOLE 等)
├── fpb_ra4e2.dts            # SoC .dtsi を include し、発振器/PLL/LED/ボタン/chosen を定義
├── fpb_ra4e2-pinctrl.dtsi   # SCI0 (TXD0/RXD0) など基板配線に対応したピンマルチプレクス定義
├── fpb_ra4e2.yaml           # Twister / テスト基盤向けの機能メタデータ (flash/ram/supported)
└── board.cmake              # west flash / west debug 用ランナー設定 (jlink --device=R7FA4E2B9)
```

このようにボード層を独立させておくことで、`app/` のアプリケーションコードや `soc/` 側の SoC 定義に手を入れずに、`-b fpb_ra4e2` の指定だけでボード固有のピン・クロック・フラッシュ手順を切り替えられます。

---

## 12.2 ケーススタディ：QEMU から実機 SoC / Board へ展開すると何が変わるか

QEMU での学習・開発から実機へ移行する際、**「再利用できる層（変わらないもの）」**と**「実機固有に再設計・再検証すべき層（変わるもの）」**を正確に見極めることが、ポーティング工数を劇的に縮めます。本リポジトリの 2 大系統で比較しましょう。

### ケース A：Cortex-M33 QEMU（`mps2/an521/cpu0`）→ 実機 Renesas FPB-RA4E2（`fpb_ra4e2`）

両者は同じ **Arm Cortex-M33（Armv8-M Mainline）** コアを採用しているため、例外フレーム・NVIC/SCB/SysTick・`swap_helper.S`・共通カーネル・サンプルアプリ `app/src/main.c` は**1 行も変更せずにそのまま動作**します。変わるのは SoC・Board・Driver・デバッグ接続の 4 点です。

1. **カスタムボード定義の分離**: 本リポジトリでは Zephyr v4.3.0 上流の SoC 定義（`r7fa4e2b93cfm.dtsi`）を再利用しつつ、基板固有の構成を [`boards/renesas/fpb_ra4e2/`](../../boards/renesas/fpb_ra4e2/)（`board.yml`, `fpb_ra4e2.dts`, `fpb_ra4e2-pinctrl.dtsi`, `fpb_ra4e2_defconfig`, `board.cmake`）として独立させています。
2. **クロックツリー**: QEMU ではクロック初期化を省略できても、実機 FPB-RA4E2 では初期ジャンパ構成で外部 24 MHz 水晶が未接続であるため、[`fpb_ra4e2.dts`](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) 内で内蔵 20 MHz 発振器（`&hoco`）をソースに選び、PLL（`div = <2>`, `mul = <20 0>` → 200 MHz PLL）を構成しています。製品マニュアルと実生成 `zephyr.dts` を突合せず推定値でレジスタを触ってはいけません。
3. **メモリマップとオプション設定領域**: `mps2/an521/cpu0` の Flash（実行領域）と RA4E2 のコードフラッシュ（`0x0000_0000`, 128 KiB）およびオプション設定メモリ（OFS/OSIS 等）は別物です。特に RA4E2 では `zephyr.bin` がコードフラッシュとオプション領域間の空白を含み得るため、実機検証サンプル（[`examples/fpb_ra4e2/extract_code_flash.py`](../../examples/fpb_ra4e2/extract_code_flash.py)）のように ELF のファイル実体付き `PT_LOAD` セグメントのみを安全に抽出する工夫が不可欠です。
4. **コンソールとデバッグ接続**: QEMU の CMSDK APB UART（`uart_cmsdk_apb.c`）に対し、RA4E2 は Renesas SCI0（`uart_renesas_ra_sci.c`）を持ち、さらに `app/boards/fpb_ra4e2.conf` で `CONFIG_UART_CONSOLE=n`・`CONFIG_RTT_CONSOLE=y` を選択して J-Link SWD 経由の **SEGGER RTT** コンソールへ切り替えています。

### ケース B：RV64 QEMU（`qemu_riscv64`）→ 実機 RISC-V 64 SoC（例：StarFive JH7110 系 / VisionFive 2 Lite）

RISC-V でも共通カーネルと `arch/riscv/core/` の骨格（トラップ処理・コンテキストスイッチ）は再利用できますが、QEMU `virt` プラットフォームから実機 SoC（JH7110 系など）へ移る際は Arm 以上にプラットフォーム差異が顕著になります。

| 観点 | QEMU（`qemu_riscv64` / `mps2/an521/cpu0`） | 実機 SoC（`fpb_ra4e2` / JH7110 系など） |
|---|---|---|
| **前段ブート** | QEMU が ELF を直接ロードしてリセットベクタへ遷移 | 内蔵ブート ROM →（RV64 では SPL / OpenSBI / U-Boot 等）→ Zephyr。RV64 実機では M-mode か S-mode かが前段ブートローダ依存 |
| **複数 Hart / コア** | 単一コア既定（`CONFIG_SMP=n`） | JH7110 のようなヘテロジニアス構成（例: S7 モニタコア + U74 アプリコア群）では `CONFIG_RV_BOOT_HART` とメモリ隔離設計が必須 |
| **クロック・電源** | 理想モデル（発振待ちなし） | 外部水晶・HOCO・PLL ロック待ち・ペリフェラルクロックゲーティング解除（CRG）が未実施だと MMIO アクセスで即ハング |
| **物理メモリマップ** | 固定仮想モデル（例: RV64 RAM `0x8000_0000`） | SoC 固有の Flash / SRAM / DDR 空間。実機と QEMU で固定アドレスを共有してはならない |
| **割込み・タイマ** | QEMU 標準 CLINT/PLIC または SysTick | PLIC ソース番号、タイマ基準クロック周波数（`timebase-frequency`）、RA 固有 ICU（Interrupt Controller Unit）のイベントリンク設定 |
| **デバッグ接続** | `localhost:1234` TCP GDB Stub | SWD（J-Link）または JTAG（OpenOCD / FTDI）。ハードウェアブレークポイント個数上限（Cortex-M33 FPB は通常 6〜8 個）に注意 |

---

## 12.3 統合エンドツーエンドトレース：`app/src/main.c` の完全 1 周期

ここで第1章〜第11章のすべての歯車がどう噛み合って動くかを、共通サンプル [`app/src/main.c`](../../app/src/main.c) の「リセット → `main()` → `k_sleep` → `worker` 待機 → タイマ ISR → `k_sem_give` → `worker` 出力」という 1 周期の統合シーケンス図で確認します。

```mermaid
sequenceDiagram
    participant Boot as リセット / Arch 初期化
    participant Init as 共通カーネル (z_cstart)
    participant Main as main スレッド (prio 0)
    participant Worker as worker スレッド (prio 5)
    participant Idle as idle スレッド
    participant Timer as タイマ ISR (SysTick / CLINT)

    Boot->>Init: reset.S -> z_prep_c (.data/.bss) -> z_cstart
    Init->>Init: INIT_LEVEL (EARLY -> PRE_KERNEL -> POST_KERNEL) & デバイス初期化
    Init->>Main: 静的スレッド worker 登録後、main() 呼出し
    Main->>Main: printk('architecture lab: main') -> UART / RTT
    Main->>Init: k_sleep(K_MSEC(1000)) -> timeout_q 登録 & Ready 離脱
    Init->>Worker: コンテキストスイッチ (z_arm_pendsv / z_riscv_switch)
    Worker->>Init: k_sem_take(&work_ready, K_FOREVER) -> count=0 のため wait_q 待機
    Init->>Idle: 実行可能スレッドなし -> idle (WFI / wfi)
    Timer->>Init: 1 秒経過 -> sys_clock_announce -> z_thread_timeout
    Init->>Main: main を Ready 復帰 -> コンテキストスイッチ
    Main->>Main: printk('main: give semaphore')
    Main->>Init: k_sem_give(&work_ready) -> wait_q の worker を直接 Ready 化 (count は 0 のまま)
    Main->>Init: 次ループの k_sleep(K_MSEC(1000)) -> Ready 離脱
    Init->>Worker: コンテキストスイッチ -> k_sem_take が 0 で復帰
    Worker->>Worker: printk('worker: received semaphore') -> UART / RTT
```

### 1周期のカーネル状態 Before / After 遷移表（ソース確認済み）

`app/src/main.c`（`CONFIG_SMP=n`、`main` 優先度 0、`worker` 優先度 5、`work_ready` 初期値 0・上限 1）の各フェーズにおけるカーネル内部状態の変化を追い切れることが、全章理解の達成基準です。

| フェーズ | イベント / 実行関数 | `cpus[0].current` | `main` 状態 | `worker` 状態 | `work_ready.count` / `wait_q` | `timeout_q` |
|---|---|---|---|---|---|---|
| **A. 起動直後** | `z_cstart` → `main()` 到達 | `main` | Running | Ready (`QUEUED`) | `count=0` / 空 | 空 |
| **B. 初回 Sleep** | `main` が `k_sleep(K_MSEC(1000))` | `main` → **`worker`** | `SLEEPING`（Ready 離脱） | Running | `count=0` / 空 | **`main` 期限登録** |
| **C. 初回 Take** | `worker` が `k_sem_take(K_FOREVER)` | `worker` → **`idle`** | `SLEEPING` | `PENDING`（Ready 離脱） | `count=0` / **`worker` 待機** | `main` 期限待機中 |
| **D. 1 秒満了** | タイマ ISR → `sys_clock_announce` → `z_thread_timeout` | `idle` → **`main`** | Running（Ready 復帰） | `PENDING` | `count=0` / `worker` 待機 | 空（期限消化） |
| **E. Give 実行** | `main` が `k_sem_give(&work_ready)` | `main`（優先度 0 > 5 のため継続） | Running | **Ready**（`wait_q` から直接復帰） | **`count=0` のまま** / 空 | 空 |
| **F. 次回 Sleep** | `main` が再び `k_sleep(K_MSEC(1000))` | `main` → **`worker`** | `SLEEPING` | Running（`k_sem_take` が `0` で復帰） | `count=0` / 空 | `main` 次回期限登録 |
| **G. 出力完了** | `worker` が `printk` → 再び `k_sem_take` | `worker` → `idle` | `SLEEPING` | `PENDING` | `count=0` / `worker` 待機 | `main` 期限待機中 |

ここでフェーズ E に注目してください。`k_sem_give()` 実行時に `wait_q` に待機中の `worker` がいるため、カーネルは `count` を `1` に増やさず、`worker` へ取得権を直接譲り渡して Ready Queue へ移します（したがって `count` は `0` のままです）。また `main`（優先度 0）の方が `worker`（優先度 5）より高優先度であるため、プリエンプションはフェーズ E の瞬間ではなく、フェーズ F で `main` が `k_sleep()` に入って実行権を手放したタイミングで発生します。

### 仕様駆動の検証実験（境界・異常系の確認）

正常系 1 パターンが動いただけでは、API 契約の理解やドライバの堅牢性は証明できません。実務や自己学習では、QEMU 上の作業ブランチで次のように**「変更前に期待値を文章化 → 小さな変更 → 戻り値と状態の検証」**を回す習慣が有効です。

| 実験バリエーション | 仕様に基づく期待結果（ソース確認済み） | 観察ポイント |
|---|---|---|
| `worker` の初回 `k_sem_take` を `K_NO_WAIT` へ変更 | `count=0` のため待機せず即座に **`-EBUSY`** を返却 | 戻り値を確認せず無条件ループすると CPU を 100% 占有するビジーループになる点を確認 |
| `worker` 起動前に `k_sem_give` を連続 2 回実行 | `limit=1` のため `count` は上限 **`1`** で飽和（2 回分の通知は蓄積されない） | 2 回目の `give` 後に `p work_ready.count` が `1` のままであること |
| `worker` の待機時間を `K_MSEC(300)`（`main` の 1000 ms より短く）設定 | 300 ms 経過後にタイムアウトし **`-EAGAIN`** を返却。1000 ms 後の `give` で正常取得 `0` | `worker` 側で戻り値 `ret == 0` と `ret == -EAGAIN` を分岐ログ出力して確認 |

同じアプリを実行した際の 3 ターゲット横断チェックポイント表を以下にまとめます。**実測値**（[docs/validation.md](../validation.md) 記録済み）と**ソース根拠に基づく予測値**を明確に区別しています。

| チェックポイント | `qemu_riscv64` (RV64) | `mps2/an521/cpu0` (M33 QEMU) | `fpb_ra4e2` (M33 実機) |
|---|---|---|---|
| **ELF サイズ（実測済み）** | RAM 51,104 B（リンク成功） | FLASH 26,944 B / RAM 7,400 B | FLASH 32,776 B / RAM 6,040 B |
| **リセット入口** | `__reset`（実測 `0x80000018`、接続時 PC `0x1000`） | `z_arm_reset`（接続時即停止） | `z_arm_reset`（コードフラッシュ先頭ベクタ経由） |
| **`main()` 到達** | 実測到達（`0x800003f8`） | 実測到達（`0x100001e0`） | ビルド済み（`app/` 実機到達は未実測） |
| **タイマ割込み源（ソース確認）** | CLINT `mtime`/`mtimecmp`（`riscv_machine_timer.c`） | Cortex-M SysTick（`cortex_m_systick.c`） | Cortex-M SysTick（`cortex_m_systick.c`） |
| **スイッチ実装（ソース確認）** | `z_riscv_switch`（`switch.S`） / `_isr_wrapper` | `z_arm_pendsv`（`swap_helper.S`） | `z_arm_pendsv`（`swap_helper.S`） |
| **コンソール出力先（設定確認）** | NS16550 UART（`uart_ns16550.c`） | CMSDK APB UART（`uart_cmsdk_apb.c`） | SEGGER RTT Ch0（`rtt_console.c`） |

---

## 12.4 GDB / QEMU / ELF / `zephyr.map` / `objdump` デバッグ実践レシピ

GDB でターゲットを止める前に、まず**ビルド生成物の静的解析**で前提を固めるのがプロの手順です。以下のコマンドはすべてホスト PC 上で安全に実行できます。

```bash
# 1. ビルドと実行 (scripts/lab.sh を使用)
./scripts/lab.sh build rv64
./scripts/lab.sh build cm33
./scripts/lab.sh build ra4e2

# 2. ELF のロードセグメント (PT_LOAD) と開始アドレスを確認
arm-zephyr-eabi-readelf -l build/ra4e2/zephyr/zephyr.elf
riscv64-zephyr-elf-readelf -l build/rv64/zephyr/zephyr.elf

# 3. 特定シンボルの配置とサイズを zephyr.map / nm で確認
grep -E '(z_cstart|work_ready|worker_id|z_main_stack)' build/cm33/zephyr/zephyr.map
arm-zephyr-eabi-nm -n build/cm33/zephyr/zephyr.elf | grep -E ' (main|worker|z_arm_pendsv)$'

# 4. 最適化結果 (-Og) をソース混在逆アセンブルで確認
arm-zephyr-eabi-objdump -d -S build/cm33/zephyr/zephyr.elf | grep -A 30 '<main>:'
```

### `-Og` 最適化におけるブレークポイントずれ対策と GDB 実践手順

本リポジトリの `app/prj.conf` は `CONFIG_DEBUG_OPTIMIZATIONS=y`（`-Og`）を有効にしています。`-Og` でも以下の 2 点に注意しないと「ブレークポイントが当たらない」現象に悩まされます。

1. **インラインラッパー問題**: `k_sem_take()` や `k_sleep()` は `__syscall` 生成ヘッダ内で `static inline` ラッパーになっており、`CONFIG_USERSPACE=n` ではコンパイラが直接 `z_impl_k_sem_take()` 呼び出しへ展開します。したがって、関数ブレークポイントは `break k_sem_take` ではなく **`break z_impl_k_sem_take`** に貼るのが確実です。
2. **行番号シフトと多重発火の制御**: ソースを 1 行でも編集すると `app/src/main.c:19` の行番号はずれます。また、`sys_clock_announce` や `z_arm_pendsv` は毎 tick・毎スイッチで高頻度に停止するため、観察フェーズを「起動」「タイマ」「同期と切替」の 3 回に分け、不要になったブレークポイントは `disable <番号>` または `ignore <番号> 10` でスキップします。

```gdb
# ターミナル1: ./scripts/lab.sh debugserver cm33  (または rv64)
# ターミナル2: ./scripts/lab.sh gdb cm33          (自動で main にブレーク設定)

# シンボル探索（名前が曖昧なとき）
info functions z_impl_k_sem

# 1周期の同期・切替を追う実践ブレークポイント群
break z_impl_k_sleep
break z_impl_k_sem_take
break z_impl_k_sem_give
info breakpoints

# 停止時のスタック・現在スレッド・逆アセンブル確認
bt
p _kernel.cpus[0].current
p work_ready.count
disassemble /r $pc, +24

# Cortex-M33: PSP が指すスタックフレーム (16ワード = 64バイト) をダンプ
x/16wx $psp

# RV64: sp が指すスタック (16ダブルワード = 128バイト) をダンプ
# x/16gx $sp
```

---

## 12.5 障害パターン別トラブルシューティング実践ガイド

組み込み RTOS 開発で遭遇する典型的な 5 大障害を、**「症状 → 仮説 → 確認対象 → 原因と対策」**の形式で整理します。

### パターン 1：Cortex-M33 Fault 解析（HardFault / UsageFault / MemManage / BusFault）

Cortex-M33 で異常停止し `z_arm_fault()` または `HardFault_Handler` に入った場合、最優先で確認すべき SCB レジスタは **`CFSR`（`0xE000ED28`）**、**`HFSR`（`0xE000ED2C`）**、**`MMFAR`（`0xE000ED34`）**、**`BFAR`（`0xE000ED38`）**、およびスタックへ自動退避された 8 ワード例外フレームの `PC`（オフセット `+0x18`）と `LR`（オフセット `+0x14`）です。

```text
CFSR (Configurable Fault Status Register, 0xE000ED28, 32-bit):
 31                         16 15           8 7            0
+-----------------------------+--------------+--------------+
|        UFSR [31:16]         |  BFSR [15:8] | MMFSR [7:0]  |
|        (UsageFault)         |  (BusFault)  | (MemManage)  |
+-----------------------------+--------------+--------------+
主要ビット:
  MMFSR (bits[7:0])  : bit0=IACCVIOL(命令違反), bit1=DACCVIOL(データ違反), bit7=MMARVALID(MMFAR有効)
  BFSR  (bits[15:8]) : bit0=IBUSERR, bit1=PRECISERR(正確データバスエラー), bit2=IMPRECISERR, bit7=BFARVALID(BFAR有効)
  UFSR  (bits[31:16]): bit0=UNDEFINSTR(未定義命令), bit1=INVSTATE(Thumb bit=0等),
                       bit4=STKOF(MSPLIM/PSPLIM スタック下限超過!), bit9=DIVBYZERO
```

```text
Cortex-M33 例外エントリ時に自動退避される基本 8-word スタックフレーム (32 bytes):
  オフセット  レジスタ   Fault 解析での読み方
  +0x00      R0        例外直前の第1引数 / 汎用レジスタ
  +0x04      R1        例外直前の第2引数
  +0x08      R2        例外直前の第3引数
  +0x0C      R3        例外直前の第4引数
  +0x10      R12       スクラッチレジスタ
  +0x14      LR (R14)  Fault を起こした関数の呼び出し元戻り先アドレス
  +0x18      PC (R15)  ★ Fault を引き起こした命令アドレス (精密 Fault 時)
  +0x1C      xPSR      Thumb ビット (bit24) や条件フラグの状態
  ※ Handler 内の LR (EXC_RETURN): bit2=1 なら例外元は PSP、bit2=0 なら MSP。
     bit4=0 の場合は FPU 拡張フレーム (S0-S15, FPSCR) が上位に続く。
```

```gdb
# Cortex-M33 Fault 発生時の標準ダンプ手順 (GDB)
x/1wx 0xE000ED28    # CFSR (UFSR | BFSR | MMFSR)
x/1wx 0xE000ED2C    # HFSR (bit30 FORCED=1 なら下位 Fault からの昇格)
x/1wx 0xE000ED34    # MMFAR (CFSR.MMARVALID=1 のとき違反アドレス)
x/1wx 0xE000ED38    # BFAR  (CFSR.BFARVALID=1 のとき違反アドレス)
p/x $lr             # EXC_RETURN: bit2=1 なら例外元は PSP、bit2=0 なら MSP
x/8wx $psp          # [0]=R0 [1]=R1 [2]=R2 [3]=R3 [4]=R12 [5]=LR [6]=PC [7]=xPSR
```

例えば `CFSR = 0x0010_0000`（UFSR bit4 `STKOF = 1`）であれば、一目で「`PSPLIM` / `MSPLIM` によるスタックオーバーフロー」と断定でき、スタックサイズ（`CONFIG_MAIN_STACK_SIZE` や `K_THREAD_STACK_DEFINE`）の拡張、または巨大なローカル配列の排除が対策となります。

### パターン 2：RV64 Trap 解析（`mcause` / `mepc` / `mtval`）

RV64 で予期しない同期例外（`mcause` bit63 = `0`）が発生した際は、3 つの CSR を読むだけで原因命令と違反アドレスを特定できます。

| `mcause` 下位コード | 例外名 | `mtval` に格納される情報 | よくある原因 |
|---|---|---|---|
| `1` | Instruction Access Fault | 違反した命令フェッチアドレス | 未マップ領域・PMP 実行禁止領域への関数ポインタジャンプ |
| `2` | Illegal Instruction | 不正な命令エンコーディング | 未有効の FPU/浮動小数点命令、または U-mode からの M-mode CSR 操作 |
| `4` / `6` | Load / Store Address Misaligned | 非アラインのメモリアドレス | アラインメント非対応ハードウェアでのパック構造体アクセス |
| `5` / `7` | Load / Store Access Fault | 違反したデータメモリアドレス | NULL ポインタ参照・未クロック有効ペリフェラルへの MMIO・PMP 違反 |
| `8` | Environment Call from U-mode | `0` | ユーザースレッドからのシステムコール `ECALL`（正常遷移または未登録番号） |

```gdb
# RV64 予期しない Trap 発生時の標準ダンプ手順 (GDB)
p/x $mcause   # bit63=0: 同期例外、bit63=1: 非同期割込み
p/x $mepc     # 例外を引き起こした正確な命令アドレス
p/x $mtval    # 違反メモリアドレス (Fault 時) または不正命令ワード (Illegal Instr 時)
x/4i $mepc    # 問題の命令周辺を逆アセンブル
```

### パターン 3〜5：頻出 3 パターンの症状・診断マトリクス

| パターン | 症状 | まず疑う仮説 | 確認コマンド / レジスタ | 典型原因と対策 |
|---|---|---|---|---|
| **3. 起動せず `main()` 未到達** | コンソール無出力、リセット後ハング | (a) `.data`/`.bss` 破損、(b) クロック/PLL 待ち無限ループ、(c) `PRE_KERNEL` ドライバ初期化失敗、(d) `z_main_stack` 不足 | GDB で接続し `Ctrl-C` → `bt` と `p/x $pc`。`zephyr.map` で `__init_PRE_KERNEL_1_start` 周辺を特定 | PLL/外部水晶の実装有無を DTS で修正（例: FPB-RA4E2 の HOCO 選択）。`z_sys_init_run_level` で止まるドライバのクロック・ピン設定を確認 |
| **4. 割込み不発 / 割込み嵐** | `k_sleep` から二度と戻らない、またはメインスレッドが全く進まない | (a) 不発: NVIC/PLIC マスク・`MIE`/`PRIMASK`・タイマ起動漏れ。(b) 嵐: ペリフェラル割込み要因フラグ未クリアによる無限再突入 | M33: `p/x $primask`, `p/x $basepri`, `x/1wx 0xE000ED04`(ICSR `VECTACTIVE`)。RV64: `p/x $mstatus`, `p/x $mie`, `p/x $mip`, `p/x $mcause` | ISR 内でペリフェラルのステータスビット（例: UART RX/TX、タイマ一致フラグ）または `mtimecmp` を確実に更新・クリアする |
| **5. `device_is_ready()` が `false`** | ドライバ API が `-ENODEV` 等を返す、または出力が出ない | (a) DTS ノードが `status = "disabled"`、(b) `pinctrl-0` 未設定、(c) `do_device_init()` が非ゼロを返して失敗 | `build/<t>/zephyr/zephyr.dts` で対象ノードの `status` を確認。GDB で `p *dev->state`（`initialized`, `init_res`）を参照 | ボード DTS / Overlay で `status = "okay"` とピン設定を補完。`init_res`（`uint8_t` に格納された正の errno 値：ドライバ `init` の負の戻り値を符号反転して保存）からドライバ `init` 関数の失敗箇所を特定 |

---

## 12.6 実機 FPB-RA4E2 の HIL / SEGGER RTT 自動検証設計

実機ボードでの手動デバッグは初回立ち上げには有効ですが、Kconfig や DTS を更新するたびに毎回手で再現していては退行（リグレッション）を防げません。本リポジトリでは、実機 FPB-RA4E2 を安全に自動評価するための **YAML 駆動 HIL（Hardware-in-the-Loop）基盤**（[`hil/fpb-ra4e2.yml`](../../hil/fpb-ra4e2.yml)、[`hil/runner.py`](../../hil/runner.py)、`.github/workflows/fpb-ra4e2-hil.yml`）を設計しています。

### ビルド・セキュリティ境界と責務分離

公開リポジトリに直接 self-hosted runner（自宅やラボの実機接続 Raspberry Pi 等）を登録すると、外部 PR から任意コードを実行される重大なセキュリティリスクが生じます。本構成では以下の 2 段階に責務を分離しています。

1. **GitHub-hosted Ubuntu ランナー（ビルド・準備）**: 40 桁コミット SHA（`source_sha`）に厳密ピン留めしたソースから `fpb_ra4e2` 用 `zephyr.elf` をビルドし、`hil/fpb-ra4e2.yml` を JSON 変換・検証（`runner.py prepare`）したうえで `SHA256SUMS` を付与して artifact 化します。
2. **Private Caller 側の専用 self-hosted ランナー（実機実行）**: `workflow_call` で再利用可能ワークフローを呼び出し、`sha256sum -c SHA256SUMS` で成果物改ざんがないことを確認してから、J-Link（USB VID `0x1366`）経由で実機評価を行います。

```text
[GitHub-hosted Ubuntu]                 [Private Self-Hosted Runner (例: Raspberry Pi)]
  source_sha (40桁固定)                  sha256sum -c SHA256SUMS (改ざん検証)
    │                                      │
    ▼                                      ├─ 安全ゲート: program_firmware=true かつ
  west build -b fpb_ra4e2                  │              write_confirmation=FLASH 時のみ書込み
  runner.py prepare (YAML検証)             ▼
    │                                    runner.py run (GDB/MI + RTT クライアント)
    ▼                                      ├─ TCP 127.0.0.1:2331 ──▶ JLinkGDBServer
  Artifact (zephyr.elf,                    ├─ TCP 127.0.0.1:19021 ─▶ RTT Ch0 受信 (_SEGGER_RTT)
   config.json, runner.py,                 │                           │ SWD (USB 0x1366:)
   SHA256SUMS) ──────────────────────────▶ └─ rtt.log / gdb.log        ▼
                                              を Artifact 保存      FPB-RA4E2 (SRAM 4KiB RingBuf)
```

### ブレークポイント検証と RTT 出力検証の分離（`hil/fpb-ra4e2.yml`）

```yaml
breakpoints:
  - main
  - app/src/main.c:19
breakpoint_timeout_seconds: 20
rtt:
  capture_seconds: 4
  expected:
    - "architecture lab: main"
    - "main: give semaphore"
    - "worker: received semaphore"
```

- **順序付きハードウェアブレークポイント（`breakpoints`）**: Cortex-M33 のハードウェアブレークポイント資源を圧迫しないよう、`hil/runner.py` はリストの先頭から **1 個ずつ設定 → 到達確認 → 削除** を繰り返します（最大 8 箇所、`breakpoint_timeout_seconds` でハングを強制タイムアウト）。
- **SEGGER RTT Channel 0 連続捕捉（`rtt`）**: `runner.py` は ELF の `_SEGGER_RTT` シンボルアドレスを取得し、J-Link GDB Server のローカル限定ポート（GDB `127.0.0.1:2331` / RTT `127.0.0.1:19021`）へ接続します。最後のブレークポイント通過後さらに `capture_seconds`（4 秒）自由実行させ、`expected` の各リテラル文字列が**指定順序で出現すること**を検証します。期待文字列以外のログも破棄せず全量を `rtt.log` として artifact 保存するため、失敗時の事後解析が容易です。

### 実機フラッシュ保護の安全ゲートと測定限界

- **二重の書き込み安全ゲート**: ワークフローの既定値は `program_firmware=false`（フラッシュを書き換えず CPUID やレジスタを読み取るだけの安全モード）です。実機へ書き込む場合のみ、手動実行で `program_firmware=true` **かつ** `write_confirmation=FLASH` を明示入力しなければ実行を拒否します。さらに前述の通り、既存ファームウェアがある実機では事前に J-Link Commander でコードフラッシュ 128 KiB（`0x0000_0000`, `0x20000`）をバックアップし、試験後に復元・`cmp` 一致確認を行う手順を徹底しています。
- **HIL 自動検証の限界を正しく認識する**: この HIL は「指定箇所への到達と期待メッセージ順序の成立」を証明するものであり、**厳密なリアルタイムレイテンシ（ジッタや最悪応答時間）の保証や、全異常系分岐のカバレッジを証明するものではありません**。また、GDB で MCU を停止している間は RTT 出力が滞留し、4 KiB バッファ（`CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096`）を超える大量ログは欠落し得る点にも留意が必要です。

---

## 12.7 本書を終えた後の発展テーマ

本書で固めたシングルコア RTOS の内部理解を土台に、次は実際の製品開発で直面する 5 つの発展領域へ無理なくステップアップできます。

1. **SMP（Symmetric Multi-Processing, `CONFIG_SMP=y`）**: 複数コア間での `_kernel.cpus[N]` 管理、グローバルスケジューラスピンロック、IPI（Inter-Processor Interrupt：`arch_sched_ipi()`）による他コア再スケジュール通知。
2. **電源管理（PM サブシステム、`CONFIG_PM` / `CONFIG_PM_DEVICE`）**: 第9章の Tickless Idle と連携し、アイドル時間長に応じて CPU の Deep Sleep（WFI/STOP/Standby）やペリフェラル電源ドメインを段階的に落とす省電力設計。
3. **ネットワーク・BLE スタック（`subsys/net/`, `subsys/bluetooth/`）**: `net_buf` によるゼロコピー志向の固定長バッファプール管理（第11章の `k_mem_slab` の発展形）と専用ワークキューによる非同期処理。
4. **不揮発ストレージとファイルシステム（Flash Map / NVS / LittleFS）**: Devicetree の `fixed-partitions` とフラッシュコントローラドライバを用いた設定値永続化・電源断耐性設計。
5. **MCUboot とセキュアブート・DFU**: 第11章の TrustZone-M と組み合わせ、署名検証付きファームウェア更新（A/B スロットスワップ）と安全ロールバックを実現する実戦構成。

---

## 12.8 章末総合演習問題と解答・解説

### 問題

1. **6 層切り分け**: 新規にポーティングした Cortex-M33 カスタムボードで、`main()` には到達し `printk()` も出るのに、`k_sleep(K_MSEC(1000))` を呼んだ直後から二度と戻ってきません。6 層チェックリストのどの層とどのレジスタ・関数を最優先で確認すべきですか？
2. **Cortex-M33 Fault デコード**: 実機デバッグ中に `HardFault` で停止し、GDB で読んだ結果が `HFSR = 0x4000_0000`、`CFSR = 0x0010_0000`、`LR = 0xFFFF_FFFD` でした。何が起きたか、また例外発生元の命令アドレス（`PC`）や呼出し元（`LR`）の確認には `MSP` と `PSP` のどちらをダンプすべきか答えてください。
3. **RV64 Trap 診断**: RV64 で停止した際に `mcause = 0x0000_0000_0000_0007`、`mepc = 0x8000_0510`、`mtval = 0x0000_0000_0000_0000` が観測されました。これは割込みか同期例外か、またどのようなバグが強く疑われますか？
4. **HIL テスト設計**: `hil/fpb-ra4e2.yml` で `breakpoints` に `app/src/main.c:19` を指定していますが、`app/src/main.c` の先頭にコメントを 3 行追加して再ビルドした際、どのような問題が起きますか？ また、HIL が PASS したからといって「1000 ms スリープの誤差が ±1 ms 以内である」と結論づけてよいですか？

### 解答・解説

1. **解答**: **SoC / Driver 層のシステムタイマ（SysTick または SoC 専用タイマ）および割込み設定**を最優先で確認します。具体的には、(1) SysTick の `CTRL`（`0xE000E010`：`ENABLE`・`TICKINT` ビット。ただしデバッグ後に実行を再開する場合は `CTRL` の読出しにより `COUNTFLAG` が破壊的にクリアされる点に注意：第9章 9.5 節・9.7 節参照）と `LOAD`/`VAL` が動作しているか、(2) `PRIMASK` / `BASEPRI` が割込みをマスクしたままになっていないか、(3) タイマ ISR から `sys_clock_announce()` が呼ばれているか、を GDB で確認します。
2. **解答**: `HFSR` bit30（`FORCED` = 1）は下位フォルトから `HardFault` へ昇格したことを示します。`CFSR = 0x0010_0000` は上位 16 ビット（UFSR）の bit4 = 1、すなわち **`STKOF`（ハードウェアスタックリミット超過によるスタックオーバーフロー）**です。また `EXC_RETURN = 0xFFFF_FFFD` は bit2 = 1（Thread mode / PSP 使用）であるため、例外フレームの `PC`/`LR` を確認するには **`x/8wx $psp`** をダンプします。
3. **解答**: `mcause` の最上位ビット（bit63）が `0` なので**同期例外**であり、コード `7` は **Store/AMO Access Fault** です。さらに `mtval = 0x0` であるため、命令アドレス `0x8000_0510` 付近で **NULL ポインタへの書き込み（または保護された `0x0` 番地への書き込み）**が発生したことが強く疑われます。
4. **解答**: コメント 3 行追加により元の 19 行目が 22 行目へずれるため、古い行番号のままでは意図しない位置（あるいはコードの存在しない行）へブレークポイントが設定され、未到達タイムアウトや誤判定の原因になります（YAML の行番号を同時に更新する必要があります）。また後半は**不可**です。HIL はブレークポイント到達（途中で停止を伴う）と RTT 文字列の順序出現を検証するものであり、厳密な周期精度・レイテンシ測定ではありません。

---

## 12.9 参照ソース（Zephyr v4.3.0 / 本リポジトリ）と検証ステータス

- **本リポジトリのサンプル・ボード・HIL 実装**:
  - [`app/src/main.c`](../../app/src/main.c) / [`app/prj.conf`](../../app/prj.conf) / [`app/boards/fpb_ra4e2.conf`](../../app/boards/fpb_ra4e2.conf)
  - [`boards/renesas/fpb_ra4e2/fpb_ra4e2.dts`](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) / [`boards/renesas/fpb_ra4e2/board.yml`](../../boards/renesas/fpb_ra4e2/board.yml) / [`boards/renesas/fpb_ra4e2/board.cmake`](../../boards/renesas/fpb_ra4e2/board.cmake)
  - [`scripts/lab.sh`](../../scripts/lab.sh) / [`hil/fpb-ra4e2.yml`](../../hil/fpb-ra4e2.yml) / [`hil/runner.py`](../../hil/runner.py) / [`docs/05-hil-rtt.md`](../05-hil-rtt.md)
  - [`examples/fpb_ra4e2/README.md`](../../examples/fpb_ra4e2/README.md)（実機ペリフェラル評価：`uart_echo` 61 バイト一致、`peripheral_check` ADC 8 回・AGTW0 5 回・`k_timer` 3 回成功）
- **Zephyr v4.3.0 上流ソース**:
  - [arch/arm/core/cortex_m/fault.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/fault.c)（`z_arm_fault`・CFSR/HFSR/MMFAR/BFAR 解析）
  - [arch/riscv/core/fatal.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/fatal.c)（`mcause`/`mepc`/`mtval` 例外表示）
  - [drivers/console/rtt_console.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/console/rtt_console.c) / [modules/segger/Kconfig](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/modules/segger/Kconfig)
- **検証ステータス**:
  - **実測済み（[docs/validation.md](../validation.md) / `examples/fpb_ra4e2/README.md` 記録範囲）**: `qemu_riscv64` と `mps2/an521/cpu0` の ELF リンク・QEMU 実行ログ・GDB `main()` 到達、および `fpb_ra4e2` の `app/` ELF ビルドと別サンプル（`uart_echo`, `peripheral_check`）の実機動作確認。
  - **ソース確認済み / 未実測**: 障害パターン別の Fault/Trap ダンプ値例は Armv8-M / RISC-V 仕様と Zephyr v4.3.0 ソースに基づく解析手順であり、`app/` を故意にクラッシュさせた実測ログではありません。また `fpb_ra4e2` での `app/` 実機 HIL 実行結果はプライベートランナー側の実行ログで確認する運用です。

---

[前章: 第11章 メモリ管理・スタック保護・特権分離とセキュリティ](ch11-memory-privilege-security.md) | [目次](README.md) | [付録: レジスタ・Kconfig・シンボル・用語クイックリファレンス](appendix-reference.md)
