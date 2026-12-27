# 第2章 ビルドシステム・Kconfig・リンカスクリプトとメモリ設計

第1章では、Zephyr RTOS が「コンパイル時解決」と「静的リソース配置」を設計の核に据えていることを学びました。しかし実際の開発現場で Zephyr を自在に操るには、「ソースコードを読む力」だけでは不十分です。**Kconfig がどの分岐を有効にし、マルチステージリンクがどの自動生成コードを差し込み、リンカスクリプトがどのアドレスにセクションを配置したか**を正確に追跡できて初めて、ファームウェアの真の姿が見えてきます。

> **なぜ BSP・組み込み開発者にビルドとリンカの徹底理解が必要なのか**
>
> 組み込み開発の不具合の相当数は、C コードのロジックミスではなく「設定が依存関係でサイレントに無効化されていた」「XIP 構成なのに `.data` の LMA/VMA コピーが抜けていた」「`__used` と `KEEP()` の欠落でドライバの初期化エントリがリンカに削除された」「スタックが `.noinit` の境界を越えて隣接変数を壊した」といったビルド・リンク層の問題に起因します。本章では、Zephyr v4.3.0 のビルドパイプラインから最終 ELF のメモリマップまでを一気通貫で解剖します。

---

## 2.1 `west`・CMake・Ninja の全体ビルドパイプライン

Zephyr のビルドは、役割の異なる **3つのツール** の連携で成り立っています。

1. **`west`（Zephyr メタツール）**：複数 Git リポジトリのバージョン固定（[west.yml](../../west.yml) で Zephyr v4.3.0 および `cmsis`, `cmsis_6`, `hal_renesas`, `segger` モジュールを取得・固定）と、`west build` / `west flash` / `west debug` の統一 CLI を提供します。
2. **CMake（構成・コード生成・ビルドグラフ構築）**：[app/CMakeLists.txt](../../app/CMakeLists.txt) から `find_package(Zephyr)` を呼び出し、ツールチェーン解決、Kconfig 解決、Devicetree コンパイル、リンカスクリプト前処理を実行し、`build/<target>/build.ninja` を生成します。
3. **Ninja（高速並列ビルド実行エンジン）**：CMake が生成した依存関係グラフに従い、C/ASM のコンパイル、オフセット抽出、マルチステージリンク、バイナリ変換（ELF → HEX / BIN）を実行します。

本リポジトリの [app/CMakeLists.txt](../../app/CMakeLists.txt) はわずか 5 行ですが、`list(APPEND BOARD_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")` によってリポジトリ内のカスタムボード定義（`boards/renesas/fpb_ra4e2/`）を Zephyr のボード検索パスへ追加している点が実務上の重要ポイントです。

全体のビルドパイプラインを Mermaid フロー図で確認しましょう。

```mermaid
flowchart TD
    IN_WEST["west.yml (Zephyr v4.3.0 + HAL モジュール固定)"]
    IN_CONF["Kconfig / defconfig / app/prj.conf / boards/*.conf"]
    IN_DTS["*.dts / *.dtsi / *.overlay + dts/bindings/*.yaml"]
    IN_SRC["C / ASM ソース (app + kernel + arch + soc + drivers)"]

    GEN_KCFG["Kconfig 解決 -> .config / autoconf.h"]
    GEN_DTS["DTS 前処理 + edtlib.py + gen_defines.py -> zephyr.dts / devicetree_generated.h"]
    GEN_OFF["offsets.c コンパイル + gen_offset_header.py -> offsets.h"]
    COMPILE["GCC クロスコンパイル -> *.obj + libzephyr.a"]
    LD_PRE0["第1リンク (linker_zephyr_pre0.cmd) -> zephyr_pre0.elf"]
    GEN_POST["ビルド時コード生成 (gen_isr_tables.py / gen_kobject_list.py / gen_app_partitions.py)"]
    LD_FINAL["最終リンク (linker.cmd) -> zephyr.elf"]
    OUT_ART["最終成果物 (zephyr.map / zephyr.hex / zephyr.bin / zephyr.lst)"]

    IN_WEST --> GEN_KCFG
    IN_WEST --> GEN_DTS
    IN_CONF --> GEN_KCFG
    IN_DTS --> GEN_DTS
    GEN_KCFG --> GEN_OFF
    GEN_DTS --> GEN_OFF
    GEN_KCFG --> COMPILE
    GEN_DTS --> COMPILE
    GEN_OFF --> COMPILE
    IN_SRC --> COMPILE
    COMPILE --> LD_PRE0
    LD_PRE0 --> GEN_POST
    GEN_POST --> LD_FINAL
    COMPILE --> LD_FINAL
    LD_FINAL --> OUT_ART
```

### 入力・中間生成物・最終成果物の完全マップ

ビルドディレクトリ `build/<target>/zephyr/` 配下に現れる主要ファイルの対応関係を整理します。

| 区分 | 代表ファイルパス | 生成・処理ツール | 役割と確認すべき内容 |
|---|---|---|---|
| **入力** | [west.yml](../../west.yml) | `west update` | Zephyr 本体（v4.3.0）と外部モジュール群の正確なリビジョン固定 |
| **入力** | `Kconfig`, `<board>_defconfig`, [app/prj.conf](../../app/prj.conf), `app/boards/<board>.conf` | `cmake/modules/kconfig.cmake` | ソフトウェア機能の有効化・数値パラメータ指定 |
| **入力** | `*.dts`, `*.dtsi`, `*.overlay`, `dts/bindings/*.yaml` | `cmake/modules/dts.cmake` | ハードウェアノード、レジスタ、IRQ、ピン、バインディング契約 |
| **中間生成** | `build/<target>/zephyr/.config` | `kconfiglib` (`kconfig.py`) | 依存関係解決後の最終的な全 Kconfig シンボル一覧 |
| **中間生成** | `build/<target>/zephyr/include/generated/zephyr/autoconf.h` | `kconfiglib` | `.config` を C の `#define CONFIG_*` へ変換した自動インクルードヘッダ |
| **中間生成** | `build/<target>/zephyr/zephyr.dts` | C プリプロセッサ (`cpp`) | 全 `.dtsi` と `.overlay` をマージした最終 Devicetree ソース |
| **中間生成** | `build/<target>/zephyr/include/generated/zephyr/devicetree_generated.h` | `edtlib.py` + `gen_defines.py` | DTS ノード・プロパティを大量の `DT_N_*` C マクロへ展開したヘッダ |
| **中間生成** | `build/<target>/zephyr/include/generated/zephyr/offsets.h` | `gen_offset_header.py` | アセンブリから参照する C 構造体メンバのバイトオフセット定数 |
| **中間生成** | `build/<target>/zephyr/linker_zephyr_pre0.cmd` / `linker.cmd` | C プリプロセッサ (`cpp`) | `.ld` テンプレートに Kconfig・DTS 定数を展開した最終リンカスクリプト |
| **中間生成** | `build/<target>/zephyr/zephyr_pre0.elf` | GNU `ld` | ビルド時コード生成（ISR 表・kobject 表等）の入力となる仮リンク ELF |
| **中間生成** | `build/<target>/zephyr/isr_tables.c` | `gen_isr_tables.py` | `.intList` から生成された静的割込みテーブル C ソース |
| **最終成果物** | `build/<target>/zephyr/zephyr.elf` | GNU `ld` | シンボル・DWARF デバッグ情報を含む実行ファイル（GDB 入力） |
| **最終成果物** | `build/<target>/zephyr/zephyr.map` | GNU `ld` (`-Map`) | 全セクション・全シンボルの配置アドレス、サイズ、削除セクション一覧 |
| **最終成果物** | `zephyr.hex` / `zephyr.bin` / `zephyr.lst` | `objcopy` / `objdump` | フラッシュ書込み用 Intel HEX / 生バイナリ / 逆アセンブルリスト |

---

## 2.2 Kconfig の仕組みと設定解決

Zephyr のソフトウェア構成は、Linux カーネル由来の **Kconfig** システム（Zephyr では Python 実装の `kconfiglib` で処理）によって管理されます。

### シンボル型と構文

Kconfig の各オプション（`config <SYMBOL>`）は主に以下の 5 種類の型を持ちます。

| 型 | 例 | `.config` での表記 | `autoconf.h` での展開 |
|---|---|---|---|
| **`bool`** | `CONFIG_PRINTK`, `CONFIG_SMP` | `CONFIG_PRINTK=y` または `# CONFIG_SMP is not set` | `#define CONFIG_PRINTK 1`（`n` のときは **出力されない**） |
| **`int`** | `CONFIG_MAIN_STACK_SIZE` | `CONFIG_MAIN_STACK_SIZE=1024` | `#define CONFIG_MAIN_STACK_SIZE 1024` |
| **`hex`** | `CONFIG_FLASH_BASE_ADDRESS` | `CONFIG_FLASH_BASE_ADDRESS=0x0` | `#define CONFIG_FLASH_BASE_ADDRESS 0x0` |
| **`string`** | `CONFIG_BOARD` | `CONFIG_BOARD="fpb_ra4e2"` | `#define CONFIG_BOARD "fpb_ra4e2"` |
| **`choice`** | コンソール種別やスケジューラ実装の排他選択 | 選択された1つの `bool` のみ `=y` | 選択されたシンボルのみ `#define ... 1` |

### `depends on` vs `select` vs `imply` の厳密な違い

Kconfig のトラブルで最も多いのが、依存関係を指定する 3 つのキーワードの挙動差の誤解です。

| キーワード | 意味 | 依存先の `depends on` を検証するか | ユーザによる上書き可否 | 典型的な用途と注意点 |
|---|---|---|---|---|
| **`depends on B`** | `B` が有効なときだけ自シンボル `A` を選択可能にする | はい（`B=n` なら `A` は強制無効） | `B=y` なら可、`B=n` なら不可 | 基本の前提条件。`prj.conf` で `A=y` と書いても `B=n` なら警告の上で無視される |
| **`select B`** | 自シンボル `A` が `y` になると、`B` を**強制的に `y`** にする | **いいえ（重要）**。`B` 自身の `depends on` を無視して強制 ON にするため、依存不整合警告の原因になる | `A=y` の間は `B=n` にできない | ハードウェア事実（例：[Kconfig.fpb_ra4e2](../../boards/renesas/fpb_ra4e2/Kconfig.fpb_ra4e2) の `select SOC_R7FA4E2B93CFM`）やプロンプトを持たない内部シンボルに限定すべき |
| **`imply B`** | 自シンボル `A` が `y` になると、`B` の**デフォルト値を `y`** にする | はい（`B` の `depends on` を尊重） | 可（`prj.conf` 等で `B=n` に明示上書きできる） | 推奨デフォルト機能の提案。ドライバやボードの推奨設定に安全 |

### マージ優先順位と `.config` / `autoconf.h` の読み方

複数の設定ファイルは、以下の順序で**下位から上位へ重ね書き（後勝ち）**されて解決されます。

```text
低優先度 ──────────────────────────────────────────────────────────> 高優先度
(1) Kconfig 内の default 値
  -> (2) Arch / SoC の defconfig
    -> (3) boards/<vendor>/<board>/<board>_defconfig
      -> (4) アプリの app/prj.conf
        -> (5) アプリのボード固有設定 app/boards/<board>.conf
          -> (6) コマンドライン指定 (-DEXTRA_CONF_FILE=... / -DCONFIG_FOO=y)
```

本リポジトリの `fpb_ra4e2` ビルドにおけるコンソール設定の解決過程を Before/After で追ってみましょう。

| 設定段階 | ファイル | `CONFIG_UART_CONSOLE` | `CONFIG_RTT_CONSOLE` | `CONFIG_USE_SEGGER_RTT` |
|---|---|---|---|---|
| (3) ボード既定 | [boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig](../../boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig) | `y` | 未指定 (`n`) | 未指定 (`n`) |
| (4) アプリ共通 | [app/prj.conf](../../app/prj.conf) | `y` | 未指定 (`n`) | 未指定 (`n`) |
| (5) アプリ・ボード別 | [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) | **`n` に上書き** | **`y` に上書き** | **`y` に上書き** |
| **最終解決 (`.config`)** | `build/ra4e2/zephyr/.config` | `# CONFIG_UART_CONSOLE is not set` | `CONFIG_RTT_CONSOLE=y` | `CONFIG_USE_SEGGER_RTT=y` |

ここで **`.config` における `# CONFIG_SMP is not set` の読み方** に注意してください。これは単なるコメントではなく、「シンボル `CONFIG_SMP` は Kconfig ツリーに存在するが、値が `n`（無効）に確定した」という正式な表記です。対応する `autoconf.h` には `#define CONFIG_SMP` が**一切出力されません**（`0` に定義されるのではなく未定義になります）。

そのため、Zephyr の C ソースコードでは `#ifdef CONFIG_FOO` に加え、**`IS_ENABLED(CONFIG_FOO)`** マクロ（`include/zephyr/sys/util_macro.h`）が多用されます。`IS_ENABLED(CONFIG_FOO)` は `CONFIG_FOO` が `1` なら `1`、未定義なら `0` に展開されるため、通常の C の `if (IS_ENABLED(CONFIG_FOO)) { ... }` として記述できます。これにより、無効な分岐側もコンパイラが構文・型チェックを行い、かつ定数畳み込みで機械語から完全に削除（デッドコード除去）されるという大きな利点があります。

---

## 2.3 マルチステージリンクとビルド時コード生成

一般的なベアメタル C プロジェクトでは、「ソースをコンパイル → 1回リンクして ELF 完成」という単純な流れをとります。しかし Zephyr のビルドログを注意深く見ると、**`zephyr_pre0.elf`** という中間 ELF を一度リンクしてから、さらに C ファイルを自動生成・コンパイルし、最後に **`zephyr.elf`** をリンクしていることがわかります。

なぜ Zephyr はわざわざ複数回リンクするのでしょうか？ 理由は、組み込み OS 特有の **「鶏と卵の循環依存」** を実行時コストゼロで解決するためです。

```text
[Stage 0: オフセット抽出]
  arch/<arch>/core/offsets/offsets.c --(GCC -c)--> offsets.c.obj
    --(scripts/build/gen_offset_header.py)--> include/generated/zephyr/offsets.h
      (これで reset.S / isr.S / switch.S / swap_helper.S がコンパイル可能になる)

[Stage 1: 仮リンク]
  全アプリ/カーネル/アーキテクチャ/ドライバ .obj --(ld)--> zephyr_pre0.elf
    (仮のシンボル表・セクション情報・.intList・DWARF デバッグ情報が揃う)

[Stage 2: ビルド時コード生成 (zephyr_pre0.elf を解析)]
  ├── scripts/build/gen_isr_tables.py     --> isr_tables.c (静的割込みベクタ & SW ISR 表)
  ├── scripts/build/gen_kobject_list.py   --> kobject_hash.c (CONFIG_USERSPACE=y 時の gperf 完全ハッシュ表)
  ├── scripts/build/gen_app_partitions.py --> app_smem_aligned.ld (アプリメモリパーティション境界)
  └── (構成により gen_relocate_app.py 等)

[Stage 3: 最終リンク (必要に応じ zephyr_pre1.elf を経由してサイズ収束)]
  全 .obj + isr_tables.c.obj (+ kobject_hash.c.obj) --(ld)--> zephyr.elf
    --(objcopy / objdump)--> zephyr.hex, zephyr.bin, zephyr.lst, zephyr.map
```

それぞれのビルド時生成ツールが果たすアーキテクチャ上の役割を掘り下げます。

### 1. `gen_offset_header.py` による構造体オフセット `offsets.h` 自動生成
コンテキストスイッチのアセンブリコード（RV64 の `arch/riscv/core/switch.S` や Cortex-M33 の `arch/arm/core/cortex_m/swap_helper.S`）は、C 言語で定義された `struct k_thread` 内部の `callee_saved` や `switch_handle` フィールドへ直接メモリアクセスします。しかし `struct k_thread` のレイアウトは Kconfig（`CONFIG_THREAD_MONITOR`, `CONFIG_FPU`, `CONFIG_USERSPACE` 等）によってバイト単位で変化するため、アセンブリにオフセット数値をハードコードすると設定変更のたびにメモリ破壊が起きます。

そこで Zephyr は `arch/<arch>/core/offsets/offsets.c` の中で `GEN_OFFSET_SYM(k_thread, callee_saved)` のような特殊マクロを用いてダミー関数をコンパイルし、オブジェクトファイル内に埋め込まれた絶対シンボル値を `scripts/build/gen_offset_header.py` で抽出して `include/generated/zephyr/offsets.h` に `#define ___thread_t_callee_saved_OFFSET 0x...` として出力します。これにより、どの Kconfig 組合せでも C 構造体とアセンブリの整合性が 100% 保証されます。

### 2. `gen_isr_tables.py` による静的割込みテーブル生成
各デバイスドライバは `IRQ_CONNECT(irq, prio, isr, arg, flags)` マクロで割込みハンドラを登録します。`IRQ_CONNECT` は実行時に関数呼び出しを行うのではなく、コンパイル時に割込み番号・ハンドラ関数ポインタ・引数を格納した構造体を **`.intList`** という特殊なリンカセクションへ配置します。第1リンクで `zephyr_pre0.elf` が生成されると、`scripts/build/gen_isr_tables.py` が `.intList` を読み取り、CPU の割込み番号を添字とする静的配列 `_sw_isr_table[]`（および必要に応じハードウェアベクタ表）を含む **`isr_tables.c`** を自動生成します。その結果、割込みテーブルは **ROM（Flash）上の定数配列** として配置でき、起動時の登録処理も RAM 消費も最小化されます。

### 3. `gen_kobject_list.py` と GNU `gperf`（`CONFIG_USERSPACE=y` 時）
ユーザーモード有効時、非特権スレッドが `k_sem_give(ptr)` をシステムコール経由で呼んだとき、カーネルは「渡された `ptr` が本当に有効な `struct k_sem` であり、悪意ある任意アドレスではないこと」を検証（`z_vrfy_k_sem_give`）しなければなりません。`scripts/build/gen_kobject_list.py` は `zephyr_pre0.elf` の DWARF デバッグ情報から全カーネルオブジェクトの確定アドレスと型を抽出し、完全ハッシュ生成器 **GNU `gperf`** に掛けて **`kobject_hash.c`** を生成します。これにより実行時は O(1) の定数時間でポインタ正当性検証が完了します（なお、本書サンプルは `CONFIG_USERSPACE=n` のためこのステップは省略されます）。

### 4. `gen_app_partitions.py`（`CONFIG_APPLICATION_MEMORY=y` 時）
アプリケーションメモリドメインを使う構成では、`K_APP_DMEM` / `K_APP_BMEM` に振り分けられた変数をパーティションごとに集約し、MPU/PMP のアライメント制約に適合させるリンカスクリプト断片を `zephyr_pre0.elf` の解析結果から自動生成します。

---

## 2.4 Iterable Sections（反復可能セクション）の仕組み

Zephyr のソースコードを初めて読む人が最も驚く仕組みの1つが、**「どこにも登録関数を呼び出すコードが見当たらないのに、デバイスや初期化関数や静的スレッドが自動的に実行される」**という挙動です。たとえば [app/src/main.c](../../app/src/main.c) には `K_THREAD_DEFINE(worker_id, ...)` がファイルスコープに置かれているだけで、`main()` の中から `worker` を生成・起動するコードは 1 行もありません。

これを可能にしているのが **Iterable Sections（反復可能セクション）** と、同じ原理に基づくリンカ整列セクションです。

### コンパイル時・リンク時・実行時の 3 段階メカニズム

仕組みは驚くほど明快で、**「コンパイラ属性で同じ接頭辞のセクションへ詰め込み → リンカスクリプトで名前順に並べて先頭・末尾シンボルで挟み → 実行時にその区間を配列としてポインタ走査する」**という 3 ステップで構成されます。

#### ステップ 1：コンパイル時（C マクロの展開）
汎用マクロは `include/zephyr/sys/iterable_sections.h` に定義されています。`STRUCT_SECTION_ITERABLE(struct_type, varname)` を使うと、おおよそ以下のような GCC 属性付き変数宣言に展開されます。

```c
/* 概念的な展開イメージ（include/zephyr/sys/iterable_sections.h 準拠） */
struct my_type varname
    __attribute__((section("._my_type.static.varname_")))
    __attribute__((used))
    __attribute__((aligned(__alignof__(struct my_type))));
```

ここで **`__attribute__((used))`** が決定的に重要です。C コードのどこからも変数名 `varname` を直接参照していなくても、コンパイラの最適化で削除させないための指定です。

#### ステップ 2：リンク時（リンカスクリプトによる整列と境界シンボル付与）
リンカスクリプト側（`include/zephyr/linker/iterable_sections.h`）では、`ITERABLE_SECTION_ROM(struct_type, align)`（読み取り専用 ROM 配置）または `ITERABLE_SECTION_RAM(struct_type, align)`（読み書き可能 RAM 配置）マクロが以下のように展開されます。

```ld
/* 概念的なリンカスクリプト展開イメージ */
_my_type_list_start = .;
KEEP(*(SORT_BY_NAME(._my_type.static.*)));
_my_type_list_end = .;
```

* **`KEEP(...)`**：リンカの不要セクション削除オプション（`--gc-sections`）からこのセクション群を保護します。
* **`SORT_BY_NAME(...)`**：セクション名を辞書順にソートして連続メモリへ並べます。この「名前順ソート」を利用することで、セクション名にレベル番号や優先度番号を埋め込めば、**リンク時に初期化実行順序まで確定**できます。
* **`_my_type_list_start` / `_my_type_list_end`**：配列の先頭と終端のアドレスを表すリンカシンボルです（実体のメモリは消費しません）。

#### ステップ 3：実行時（ポインタ走査）
カーネルはリンカが定義した `extern struct my_type _my_type_list_start[], _my_type_list_end[];` を参照し、`STRUCT_SECTION_FOREACH`（実体は単純な `for` ループ）で先頭から終端まで順に辿ります。

```text
ROM / Flash (または非 XIP 時の RAM) 上の連続メモリ配置イメージ
============================================================================
[ _static_thread_data_list_start ]  <-- リンカ定義シンボル（走査開始点）
  +---------------------------------------------------------------+
  | ._static_thread_data.static.worker_id_  (app/src/main.c 由来) |
  +---------------------------------------------------------------+
  | ._static_thread_data.static.sysworkq_   (有効時)              |
  +---------------------------------------------------------------+
[ _static_thread_data_list_end ]    <-- リンカ定義シンボル（走査終了点）

[ __init_start / __init_EARLY_start ]
  +-------------------------------------------------------------------+
  | .z_init_EARLY_P_0_SUB_0_          (レベル EARLY, 優先度 0, SUB 0) |
  +-------------------------------------------------------------------+
[ __init_PRE_KERNEL_1_start ]
  +-------------------------------------------------------------------+
  | .z_init_PRE_KERNEL_1_P_40_SUB_0_  (PRE_KERNEL_1, 優先度 40, SUB 0)|
  | .z_init_PRE_KERNEL_1_P_50_SUB_0_  (PRE_KERNEL_1, 優先度 50, SUB 0)|
  +-------------------------------------------------------------------+
[ __init_PRE_KERNEL_2_start ] ... [ __init_POST_KERNEL_start ] ... [ __init_end ]
============================================================================
```

### Zephyr カーネルにおける 3 大実例

| 仕組み | マクロ | セクション命名規則（Zephyr v4.3.0） | リンカ境界シンボル | 実行時の走査関数 |
|---|---|---|---|---|
| **システム初期化** | `SYS_INIT(fn, level, prio)` | `Z_INIT_ENTRY_SECTION(level, prio, sub_prio)` → `.z_init_<LEVEL>_P_<prio>_SUB_<sub_prio>_`（リンカでは `KEEP(*(SORT(.z_init_<LEVEL>_P_?_*)))` / `??` / `???` で桁数別ソート） | `__init_start`, `__init_<LEVEL>_start`, `__init_end` | `kernel/init.c` の `z_sys_init_run_level()` |
| **デバイス定義** | `DEVICE_DT_DEFINE` / `DEVICE_DT_INST_DEFINE` | `Z_DEVICE_SECTION_NAME`（デバイス用 iterable セクション配置。初期化エントリは `.z_init_<LEVEL>_P_<prio>_SUB_<sub_prio>_` へ連動） | `__device_start`, `__device_end` | `kernel/device.c` の `z_device_state_init()` / `do_device_init()` |
| **静的スレッド** | `K_THREAD_DEFINE(worker_id, ...)` | `._static_thread_data.static.*`（`STRUCT_SECTION_ITERABLE` 利用） | `_static_thread_data_list_start`, `_static_thread_data_list_end` | `kernel/init.c` の `z_init_static_threads()` |

この仕組みのおかげで、アプリケーションやドライバを追加・削除しても、カーネル側のコード（`kernel/init.c`）を 1 行も書き換える必要がありません。また、配列の格納先は ROM（Flash）に置けるため、RAM 消費もゼロに抑えられます。

---

## 2.5 メモリセグメント設計と XIP

組み込みファームウェアのメモリ設計を理解する核心は、**ELF セクションの分類** と **LMA vs VMA**、そして **`CONFIG_XIP`** の 3 つです。

### 主要セクションの役割

| セクション | 内容 | 属性 | リセット直後の扱い |
|---|---|---|---|
| **`.text`**（＋ベクタテーブル） | CPU が実行する機械語命令 | Read / Execute（不変） | XIP 時は Flash から直接実行。非 XIP 時は RAM 上にロード済み |
| **`.rodata`**（＋ROM Iterable Sections） | `const` 定数、文字列リテラル、`struct device` 本体、`struct init_entry` | Read Only（不変） | `.text` と同様に不揮発メモリ（または非 XIP の RAM）に常駐 |
| **`.data`** | **0 以外の初期値を持つ**静的・グローバル変数（例：`int x = 42;`、初期値付き `struct k_sem` 等） | Read / Write（可変） | **XIP 時は Flash (LMA) → RAM (VMA) へ `z_data_copy()` がコピー** |
| **`.bss`** | **初期値 0（または初期値省略）**の静的・グローバル変数（例：`static int cnt;`） | Read / Write（可変） | イメージ内に 0 バイト列は持たずサイズ情報のみ。起動時に `z_bss_zero()` が 0 クリア |
| **`.noinit`** | 初期値を必要としない大容量 RAM 領域。**スレッドスタック（`K_THREAD_STACK_DEFINE`）、割込みスタック（`z_interrupt_stacks`）**など | Read / Write（可変） | コピーも 0 クリアも行わない（起動高速化と ROM 節約のため。ただしデバッグ時に `CONFIG_INIT_STACKS=y` にすると `0xaa` パターンで埋める） |

### LMA と VMA、そして `CONFIG_XIP=y` vs `n` の決定的な違い

組み込みリンカスクリプトでは、各出力セクションに対して 2 種類のアドレスが定義されます。

* **VMA（Virtual Memory Address / 実行時アドレス）**：プログラムの実行中に CPU が命令フェッチやロード／ストアで実際にアクセスするアドレス（C コードで `&var` としたときに得られる値）。
* **LMA（Load Memory Address / 格納アドレス）**：ファームウェアイメージ（`.hex` / `.bin`）を Flash 等の記憶媒体に書き込む際の物理的な配置アドレス。

GNU リンカスクリプトでは、`.data` セクションに対して `> RAM AT> FLASH` のように指定します。これにより、**「`.data` の VMA は書き込み可能な RAM に置くが、初期値のビット列（LMA）は不揮発な Flash の `.rodata` の直後に詰めて格納する」**という配置が実現します。

ここで **`CONFIG_XIP`（Execute In Place：格納先メモリからの直接実行）** の有無によって、起動時の挙動が決定的に分岐します（ソース確認済み：Zephyr v4.3.0 `arch/arm/core/cortex_m/prep_c.c`, `arch/riscv/core/prep_c.c`, `kernel/xip.c`）。

| 観点 | `CONFIG_XIP=y`（`mps2/an521/cpu0`, `fpb_ra4e2`） | `CONFIG_XIP=n`（`qemu_riscv64`） |
|---|---|---|
| **イメージ格納と実行** | Flash（ROM）に書き込み、CPU は Flash から `.text`/`.rodata` を直接フェッチして実行 | 外部ローダまたは QEMU が ELF 全体を RAM（`0x80000000`〜）へロードしてから実行 |
| **`.data` の LMA vs VMA** | **LMA != VMA**（LMA は Flash 上 `__data_region_load_start`、VMA は SRAM 上 `__data_region_start`） | **LMA == VMA**（最初から RAM 上の実行アドレスにロード済み） |
| **起動時の `z_data_copy()`** | `z_prep_c()` から `z_data_copy()` を呼び、Flash → SRAM へ `.data`（および RAM 実行コード等）をコピー | コピー不要（`z_data_copy()` は呼ばれないか空実装） |
| **起動時の `z_bss_zero()`** | 必須（SRAM 上の `.bss` を 0 で埋める） | 必須（RAM 上の `.bss` を 0 で埋める） |
| **リセット直後の RAM 消費** | 極めて小さい（`.data` + `.bss` + `.noinit` のみ） | 大きい（`.text` + `.rodata` もすべて RAM を消費） |

起動前後のメモリ状態遷移（`CONFIG_XIP=y` 時）を確認しておきましょう。

| タイミング | Flash（`.data` の LMA 領域） | SRAM（`.data` の VMA 領域） | SRAM（`.bss` 領域） | SRAM（`.noinit` スタック領域） |
|---|---|---|---|---|
| **電源投入直後（`z_arm_reset` 入口）** | 初期値バイナリが保持されている | 不定値（ゴミデータ） | 不定値（ゴミデータ） | 不定値 |
| **`z_bss_zero()` 完了後** | 変化なし | まだ不定値（あるいはコピー済） | **すべて `0x00`** | 不定値（`z_interrupt_stacks` の使用済み部分のみ書込あり） |
| **`z_data_copy()` 完了後（`z_cstart()` 入口）** | 変化なし | **Flash から初期値が転写済み** | **すべて `0x00`** | スタック利用可能 |

---

## 2.6 Cortex-M33（Flash+SRAM / XIP）と RV64（QEMU virt RAM ロード / 非 XIP）のメモリマップ徹底比較

それでは、本書が追い続ける 3 ターゲットのメモリ空間を並べて可視化します。物理アドレスとメモリ配置の違いを頭の中に絵として描けるようになると、GDB でアドレスを見た瞬間に「これは Flash 上のコードか、SRAM 上の変数か、それとも周辺 MMIO か」を即座に判断できるようになります。

```text
  [Arm Cortex-M33: XIP 構成 (Flash + SRAM 分離)]       [RISC-V 64: qemu_riscv64 非 XIP (RAM ロード)]
  ------------------------------------------------     ------------------------------------------------
  * fpb_ra4e2 (R7FA4E2B93CFM: Flash 128KB/SRAM 40KB)   * QEMU virt プラットフォーム (M-mode)
  * mps2/an521/cpu0 (Secure Flash 0x10000000 起点)

  +----------------------------------------------+     +----------------------------------------------+
  | Flash / ROM 領域 (XIP 実行対象)               |     | 0x0000_1000 : QEMU 内蔵 Boot ROM             |
  |  fpb_ra4e2 : 0x0000_0000 (128 KB)            |     |   (GDB 接続直後の初期 PC = 0x1000)           |
  |  mps2/an521: 0x1000_0000 (Secure Flash)      |     +----------------------------------------------+
  |  +----------------------------------------+  |     | 0x0200_0000 : CLINT (MMIO)                   |
  |  | Vector Table (MSP 初期値, z_arm_reset) |  |     |   0x0200_4000 : mtimecmp (hart 0)            |
  |  | .text (カーネル / ドライバ / アプリ)   |  |     |   0x0200_BFF8 : mtime (64-bit カウンタ)       |
  |  | .rodata / initlevel / devices /        |  |     +----------------------------------------------+
  |  | _static_thread_data (ROM Iterables)    |  |     | 0x0C00_0000 : PLIC (外部割込みコントローラ)   |
  |  | .data の初期値イメージ (LMA 領域)       |  |     +----------------------------------------------+
  |  +----------------------------------------+  |     | 0x1000_0000 : NS16550 UART (MMIO)            |
  +----------------------------------------------+     +----------------------------------------------+
                        | (起動時 z_data_copy)         | 0x8000_0000 : DRAM / SRAM 領域 (非 XIP)       |
                        v                              |  +----------------------------------------+  |
  +----------------------------------------------+     |  | __reset / __initialize (text 先頭付近) |  |
  | SRAM 領域 (Read / Write)                      |     |  | .text (カーネル / ドライバ / アプリ)   |  |
  |  fpb_ra4e2 : 0x2000_0000 (40 KB)             |     |  | .rodata / initlevel / devices /        |  |
  |  mps2/an521: 0x3800_0000 等 (Secure SRAM)    |     |  | _static_thread_data (RAM 上に配置)     |  |
  |  +----------------------------------------+  |     |  | .data (LMA == VMA、コピー不要)         |  |
  |  | .data (VMA: 初期値付き変数, work_ready)|  |     |  | .bss  (z_bss_zero() で 0 クリア)       |  |
  |  | .bss  (z_bss_zero() で 0 クリア)       |  |     |  | .noinit (z_interrupt_stacks,           |  |
  |  | .noinit (z_interrupt_stacks,           |  |     |  |          z_main_stack, worker スタック)|  |
  |  |          z_main_stack, worker スタック)|  |     |  +----------------------------------------+  |
  |  +----------------------------------------+  |     +----------------------------------------------+
  +----------------------------------------------+
  | 0x4000_0000〜 : SoC ペリフェラル MMIO         |
  | 0xE000_E000〜 : Arm Core PPB (SysTick/NVIC/  |
  |                 SCB: VTOR, ICSR, MPU 等)     |
  +----------------------------------------------+
```

### 3 ターゲットのメモリ構成と既存実測サイズ比較

[docs/validation.md](../validation.md) に記録されている同一アプリ（[app/src/main.c](../../app/src/main.c)）の実測リンクサイズと、アーキテクチャ構成の比較表を以下に示します。

| 比較項目 | `qemu_riscv64` | `mps2/an521/cpu0` | `fpb_ra4e2` |
|---|---|---|---|
| **XIP (`CONFIG_XIP`)** | `n`（非 XIP） | `y`（XIP） | `y`（XIP） |
| **実測 FLASH 使用量**（`docs/validation.md` 引用） | 該当なし（全セクション RAM 配置） | **26,944 B** | **32,776 B** |
| **実測 RAM 使用量**（`docs/validation.md` 引用） | **51,104 B** | **7,400 B** | **6,040 B** |
| **実測 `main` アドレス**（`docs/validation.md` 引用） | `0x800003f8`（`__reset`: `0x80000018`） | `0x100001e0` | 未測定（実機未接続） |
| **実装メモリ上限**（ハードウェア/DTS 定義） | QEMU 仮想 RAM | MPS2 AN521 Secure 領域 | Code Flash 128 KB / SRAM 40 KB |
| **サイズ差の主な技術要因** | `.text`/`.rodata` も RAM 計上＋64 bit ポインタ＋割込みスタック等 | 32 bit Thumb-2 の高いコード密度＋軽量 QEMU UART ドライバ | 32 bit Thumb-2 だが Renesas クロック/HAL 初期化コードを含む（※下表の RAM 6,040 B は RTT 有効化前のベースライン値） |

※注記：上記表の実測バイト数およびアドレスは [docs/validation.md](../validation.md)（Zephyr v4.3.0 / SDK 0.17.4 / GCC 12.2.0）の既存記録からの引用です。特に **`fpb_ra4e2` の実測値（FLASH 32,776 B / RAM 6,040 B）は、[app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)（`CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096`）を有効化する以前に計測されたベースライン値** である点に注意してください。現行の RTT 有効構成では、カーネル・割込み・`main`・`worker`・`idle` の各スタック群（合計約 4.4 KB 以上）に加えて 4,096 B の SEGGER RTT アップバッファが RAM に確保されるため、合計 RAM 使用量は 6,040 B を大きく上回ります（概算 約 8.5 KB 以上）。現行の RTT 有効ビルドにおける正確な RAM 内訳は、後述の `west build -d build/ra4e2 -t ram_report` および `zephyr.map` で実測確認してください。

### `zephyr.map` の構造と読み方

リンク時に出力される `build/<target>/zephyr/zephyr.map` は、大きく 4 つのブロックで構成されています。

1. **`Archive member included to satisfy reference by file (symbol)`**：どのオブジェクトファイルがどの未解決シンボルを要求してライブラリ（`libzephyr.a` 等）から引き込まれたかの履歴。不要なドライバがなぜリンクされたかを突き止めるのに最適です。
2. **`Discarded input sections`**：`--gc-sections` により未参照と判定されて ELF から捨てられた関数・変数の一覧。「書いたはずの関数や `SYS_INIT` が動かない」とき、ここに載っていれば即座に原因が確定します。
3. **`Memory Configuration`**：リンカスクリプトが認識しているメモリ領域（`FLASH`, `RAM`, `IDT_LIST` 等）の開始アドレス（Origin）と長さ（Length）の一覧。
4. **`Linker script and memory map`**：出力セクションごとの VMA、サイズ、LMA（`load address 0x...`）、および含まれる全シンボルの正確なアドレス一覧。

---

## 2.7 よくあるビルド・リンク時の落とし穴

実務の BSP 開発・ボード移植で頻繁に遭遇する 5 つの落とし穴を、症状・原因・対策のセットで押さえておきましょう。

### 落とし穴 1：Kconfig 依存漏れによるサイレント無効化
* **症状**：`prj.conf` に `CONFIG_MY_DRIVER=y` と書いたのに、ドライバがビルドされない。
* **原因**：そのシンボルに `depends on CONFIG_FOO` があり、`CONFIG_FOO` が `n` のままだと、Kconfig はビルド警告を 1 行だけ出して `CONFIG_MY_DRIVER` を強制的に無効化します。ビルド自体は成功してしまうため見落としがちです。
* **対策**：ビルドログの `warning: ... was assigned the value 'y', but got the value 'n'` を決して無視せず、必ず `build/<target>/zephyr/.config` で最終値を確認します。

### 落とし穴 2：`.noinit` とスタック配置ミス
* **症状**：あるスレッドでローカル配列を大きく使った直後から、まったく無関係なグローバル変数の値がおかしくなる、またはハードフォールトが起きる。
* **原因**：スレッドスタックは `.noinit` セクションに配置され、上位アドレスから下位アドレスに向かって成長します。スタックサイズが不足して下限を突き抜けると、低位側に隣接する `.bss` や `.data`、あるいは別スレッドの `struct k_thread` を上書きします。また、通常の変数を誤って `.noinit` へ置くと、リセット時に 0 初期化されず不定値で動作してしまいます。
* **対策**：Cortex-M33 ではハードウェアスタックリミット（`CONFIG_HW_STACK_PROTECTION=y` → `MSPLIM`/`PSPLIM`）や `CONFIG_THREAD_ANALYZER=y` でスタック消費を監視し、`zephyr.map` でスタックの前後配置を把握します。

### 落とし穴 3：LMA/VMA 不一致・領域オーバーフロー
* **症状**：カスタムリンカスクリプトや RAM 実行関数（`__ramfunc`）を追加した際、Flash 書き込み直後に未定義命令例外が発生する、あるいはリンク時に `region 'FLASH' overflowed by ... bytes` で失敗する。
* **原因**：VMA を RAM に移したセクションに対して `AT> FLASH` と起動時コピー処理が対になっていないと、RAM 上に命令が存在しない状態で分岐してしまいます。また `CONFIG_DEBUG_OPTIMIZATIONS=y`（`-Og`）や `CONFIG_ASSERT=y` はコードサイズを押し上げるため、Flash 128 KB の `fpb_ra4e2` 等ではリリースビルド（`-Os`：`CONFIG_SIZE_OPTIMIZATIONS=y`）とのサイズ差を常に意識する必要があります。

### 落とし穴 4：オーバーレイ適用順ミスと `west build -p` 忘れ
* **症状**：`app/boards/<board>.conf` や `.overlay` を新規追加したのに、再ビルドしても設定が反映されない。
* **原因**：CMake は初回構成時に見つけたファイル一覧を `CMakeCache.txt` にキャッシュします。新しい `.conf` や `.overlay` を後からディレクトリに追加しただけでは再検出されない場合があります。
* **対策**：ファイル構成やボードを変更した際は `west build -p always`（pristine ビルド）でキャッシュをクリーンにして再構成します（[scripts/lab.sh](../../scripts/lab.sh) では `-p auto` を使用しています）。

### 落とし穴 5：`--gc-sections` による Iterable Section の消滅
* **症状**：自作のプラグイン機構で `__attribute__((section("._my_mod.static.a")))` と書いたが、実行時にリストが空になる。
* **原因**：Zephyr のビルドは `-ffunction-sections -fdata-sections` とリンカの `--gc-sections` を有効にしています。コンパイラ側の `__attribute__((used))` とリンカスクリプト側の `KEEP(...)` の**どちらか一方でも欠ける**と、直接参照されていないセクションは「未使用」とみなされてリンク時に削除されます。必ず Zephyr 標準の `STRUCT_SECTION_ITERABLE` と `ITERABLE_SECTION_ROM/RAM` マクロを使用してください。

---

## 2.8 `.config`・`zephyr.map`・`objdump` / `readelf` による実践観察レシピ

3 ターゲットをビルド済み（`bash scripts/lab.sh build rv64` / `cm33` / `ra4e2`）の状態で、本章で学んだ全概念を実際の生成物から検証するコマンドレシピです。以下に示す出力傾向は**ソース根拠に基づく予測値（今回未実測）**を含みます。手元の環境で実行し、実測結果と照合してください。

### レシピ 1：`.config` と `autoconf.h` の対応および XIP 設定の確認

```bash
for t in rv64 cm33 ra4e2; do
    echo "=== $t ==="
    grep -E 'CONFIG_(XIP|SMP|MAIN_STACK_SIZE|UART_CONSOLE|RTT_CONSOLE)=' "build/$t/zephyr/.config" || true
    grep -E '# CONFIG_(XIP|SMP|UART_CONSOLE) is not set' "build/$t/zephyr/.config" || true
done
```

* **期待される観察（ソース根拠に基づく予測）**：
  * `rv64`：`# CONFIG_XIP is not set`、`CONFIG_UART_CONSOLE=y`。
  * `cm33`：`CONFIG_XIP=y`、`CONFIG_UART_CONSOLE=y`。
  * `ra4e2`：`CONFIG_XIP=y`、`# CONFIG_UART_CONSOLE is not set`、`CONFIG_RTT_CONSOLE=y`。
  * 3 ターゲット共通で `# CONFIG_SMP is not set`、`CONFIG_MAIN_STACK_SIZE=1024`。`autoconf.h` を `grep CONFIG_SMP` すると該当行が 0 件であることも確認できます。

### レシピ 2：`readelf` で LMA (`PhysAddr`) vs VMA (`VirtAddr`) と主要セクションを確認

SDK 付属の `readelf`（RV64 は `riscv64-zephyr-elf-readelf`、Arm は `arm-zephyr-eabi-readelf`）でプログラムヘッダ（`-l`）とセクションヘッダ（`-S`）を観察します。

```bash
# Cortex-M33 (XIP): .data セグメントで VirtAddr (SRAM) != PhysAddr (FLASH) を確認
"$ZEPHYR_SDK_INSTALL_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-readelf" -l build/cm33/zephyr/zephyr.elf
"$ZEPHYR_SDK_INSTALL_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-readelf" -S build/cm33/zephyr/zephyr.elf \
    | grep -E 'Name|rom_start|text|rodata|initlevel|devices|_static_thread_data|datas|bss|noinit'

# RV64 (非 XIP): 全 LOAD セグメントで VirtAddr == PhysAddr (0x80000000 帯) を確認
"$ZEPHYR_SDK_INSTALL_DIR/riscv64-zephyr-elf/bin/riscv64-zephyr-elf-readelf" -l build/rv64/zephyr/zephyr.elf
"$ZEPHYR_SDK_INSTALL_DIR/riscv64-zephyr-elf/bin/riscv64-zephyr-elf-readelf" -S build/rv64/zephyr/zephyr.elf \
    | grep -E 'Name|text|rodata|initlevel|devices|_static_thread_data|datas|bss|noinit'
```

* **期待される観察（ソース根拠に基づく予測）**：
  * `cm33` の `LOAD` プログラムヘッダのうち `datas` を含むセグメントは、`VirtAddr` が SRAM 領域（`0x3800...` 等）、`PhysAddr` が Flash 領域（`0x1000...` 等）と異なり、LMA != VMA であることが目で確認できます。
  * `rv64` では全 `LOAD` セグメントで `VirtAddr == PhysAddr`（`0x8000...` 帯）となり、`noinit` セクションの `Type` が `NOBITS`（ELF ファイル上に実データを持たない）になっています。

### レシピ 3：`zephyr.map` で Iterable Sections とサンプルアプリのオブジェクトを探す

```bash
# 静的スレッド worker_id とセマフォ work_ready、デバイス一覧の配置を確認
grep -E '(_static_thread_data_list_|__init_PRE_KERNEL_1_start|__device_start|work_ready|worker_id|z_interrupt_stacks)' \
    build/cm33/zephyr/zephyr.map | head -n 30
```

* **期待される観察（ソース根拠に基づく予測）**：
  * `_static_thread_data_list_start` と `_static_thread_data_list_end` の間に `worker_id` 用の静的スレッドメタデータ構造体が並んでいることが確認できます。
  * `work_ready`（`K_SEM_DEFINE` は内部で `STRUCT_SECTION_ITERABLE(k_sem, work_ready)` に展開され、`DATA_REGION`［`__data_region_start`〜`__data_region_end`］内の RAM Iterable Section `k_sem_area` に配置される）と、`z_interrupt_stacks`（`noinit` 領域）が SRAM 内の別セクションに配置されている様子を確認できます。

### レシピ 4：ROM / RAM 内訳レポートとマルチステージ中間物の確認

```bash
# 中間生成物 offsets.h と isr_tables.c の中身を覗く
head -n 30 build/cm33/zephyr/include/generated/zephyr/offsets.h
head -n 40 build/cm33/zephyr/isr_tables.c

# ファイル・シンボル単位の ROM / RAM 使用量ツリー表示
west build -d build/cm33 -t rom_report
west build -d build/cm33 -t ram_report
```

`rom_report` / `ram_report` は、どのサブシステムやドライバが何バイト消費しているかをツリー形式で集計してくれるため、Flash 128 KB / SRAM 40 KB といった厳しいバジェット管理に欠かせません。

---

## 2.9 章末演習問題と解答・解説

### 問題

**問1（Kconfig の `select` と `depends on`）**
ある開発者が、自分のボード設定 `Kconfig.<board>` の中でドライバ `CONFIG_MY_SENSOR` を自動有効化するために `select MY_SENSOR` と記述しました。ところがビルド時に Kconfig から「`MY_SENSOR` has unmet direct dependencies (`I2C`)」という警告が出ました。なぜこの警告が発生したのか、またどのように修正するのが適切か説明してください。

**問2（マルチステージリンクと `offsets.h`）**
Zephyr のビルドで、通常の C/ASM ソースのコンパイルより前に `arch/<arch>/core/offsets/offsets.c` がコンパイルされ、さらに最終リンク `zephyr.elf` の前に `zephyr_pre0.elf` が生成されます。それぞれの工程を省略できない理由を 1 つずつ挙げてください。

**問3（Iterable Sections と `--gc-sections`）**
`app/src/main.c` で定義された `K_THREAD_DEFINE(worker_id, ...)` は、`main()` から一度も `worker_id` を参照していないにもかかわらず、リンカの `--gc-sections` で削除されずに起動時に自動実行されます。これを成立させているコンパイル時・リンク時・実行時の 3 つの要素を挙げてください。

**問4（XIP と LMA / VMA）**
`CONFIG_XIP=y` の Cortex-M33 ターゲット（`mps2/an521/cpu0` や `fpb_ra4e2`）において、仮に起動処理 `z_prep_c()` から `z_data_copy()` の呼び出しを削除したとします。この場合、[app/src/main.c](../../app/src/main.c) の `K_SEM_DEFINE(work_ready, 0, 1);` にはどのような異常が生じ得ますか？ 一方で `CONFIG_XIP=n` の `qemu_riscv64` ではなぜ同じ処理が不要なのでしょうか？

---

### 解答・解説

**解答1**
* **原因**：Kconfig の `select` 演算子は、対象シンボル（`MY_SENSOR`）が持つ `depends on` 条件（ここでは `I2C`）を検証せずに強制的に `y` にするため、前提となる `I2C` サブシステムが無効なまま `MY_SENSOR=y` となり、依存矛盾（unmet direct dependencies）が発生しました。
* **適切な修正**：ボードのデフォルト設定として有効にしたいだけであれば `Kconfig` の `select` ではなく `boards/<vendor>/<board>/<board>_defconfig` で `CONFIG_I2C=y` および `CONFIG_MY_SENSOR=y` を指定するか、Kconfig 側で `imply MY_SENSOR` を用いて依存条件を尊重しつつ推奨デフォルトにするのが適切です。

**解答2**
* **`offsets.c` 先行コンパイル（`offsets.h` 生成）を省略できない理由**：コンテキストスイッチや割込み入口のアセンブリ（`switch.S`, `swap_helper.S`, `isr.S`）が、Kconfig によってレイアウトが変化する `struct k_thread` 等のメンバオフセットを参照するため、アセンブリをコンパイルする時点で確定済みの `offsets.h` が必須になります。
* **`zephyr_pre0.elf`（第1リンク）を省略できない理由**：`gen_isr_tables.py` が `.intList` セクションから静的割込みテーブル `isr_tables.c` を生成する処理や、`CONFIG_USERSPACE=y` 時に `gen_kobject_list.py` が DWARF 情報から全カーネルオブジェクトの確定アドレスを抽出する処理は、一度全オブジェクトを仮リンクした ELF がなければ入力を得られないためです。

**解答3**
1. **コンパイル時**：`K_THREAD_DEFINE`（内部の `STRUCT_SECTION_ITERABLE`）が `__attribute__((section("._static_thread_data.static.worker_id_")))` と **`__attribute__((used))`** を付与し、コンパイラによる最適化削除を防いで専用セクションへ配置します。
2. **リンク時**：リンカスクリプト（`ITERABLE_SECTION_ROM`）が **`KEEP(*(SORT_BY_NAME(._static_thread_data.static.*)))`** で `--gc-sections` からの削除を防ぎつつ連続配置し、先頭・終端シンボル `_static_thread_data_list_start` / `_static_thread_data_list_end` を付与します。
3. **実行時**：起動時に `kernel/init.c` の `z_init_static_threads()` が `_static_thread_data_list_start` から `_static_thread_data_list_end` までポインタ走査し、見つかったエントリから `worker` スレッドをカーネルへ登録・起動します。

**解答4**
* **`CONFIG_XIP=y` で `z_data_copy()` を削除した場合の異常**：`K_SEM_DEFINE(work_ready, 0, 1)` は内部で `STRUCT_SECTION_ITERABLE(k_sem, work_ready)` に展開され、`DATA_REGION`（`__data_region_start`〜`__data_region_end`）内の RAM Iterable Section（`k_sem_area`）に配置されます。XIP 構成では、この `DATA_REGION` 全体が起動時に `z_data_copy()` によって Flash（LMA）から SRAM（VMA）へコピーされる仕組みです。そのため `z_data_copy()` が実行されないと、`limit = 1` 等の初期値が SRAM へ転写されず、`work_ready.count`・`work_ready.limit`・`wait_q` ポインタが電源投入直後の不定値（ゴミデータ）のままになります。その結果、`k_sem_take()` / `k_sem_give()` が `CONFIG_ASSERT=y` でアサート停止するか、不正メモリアクセスでフォールトします。
* **`CONFIG_XIP=n`（`qemu_riscv64`）で不要な理由**：非 XIP 構成では QEMU（または外部ブートローダ）が ELF の全 `LOAD` セグメントを最初から RAM 上の実行アドレスへ直接ロードするため、`.data` の **LMA と VMA が一致**しており、CPU がリセット入口へ到達した時点で初期値がすでに RAM 上に配置済みだからです。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

* **リポジトリ内ファイル**:
  * [west.yml](../../west.yml), [app/CMakeLists.txt](../../app/CMakeLists.txt), [app/prj.conf](../../app/prj.conf), [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)
  * [boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig](../../boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig), [boards/renesas/fpb_ra4e2/Kconfig.fpb_ra4e2](../../boards/renesas/fpb_ra4e2/Kconfig.fpb_ra4e2), [boards/renesas/fpb_ra4e2/board.cmake](../../boards/renesas/fpb_ra4e2/board.cmake)
  * [docs/validation.md](../validation.md), [docs/architecture/01-build-and-boot.md](../architecture/01-build-and-boot.md)
* **上流 Zephyr v4.3.0 ソース**:
  * [CMakeLists.txt](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/CMakeLists.txt), [cmake/modules/kconfig.cmake](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/cmake/modules/kconfig.cmake), [cmake/modules/dts.cmake](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/cmake/modules/dts.cmake)
  * [scripts/build/gen_offset_header.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/build/gen_offset_header.py), [scripts/build/gen_isr_tables.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/build/gen_isr_tables.py), [scripts/build/gen_kobject_list.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/build/gen_kobject_list.py), [scripts/build/gen_app_partitions.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/build/gen_app_partitions.py)
  * [include/zephyr/sys/iterable_sections.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/sys/iterable_sections.h), [include/zephyr/linker/iterable_sections.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/linker/iterable_sections.h), [include/zephyr/linker/common-rom.ld](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/linker/common-rom.ld), [include/zephyr/linker/common-ram.ld](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/linker/common-ram.ld)
  * [include/zephyr/init.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/init.h), [kernel/init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c), [kernel/xip.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/xip.c)
  * [arch/arm/core/offsets/offsets.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/offsets/offsets.c), [arch/riscv/core/offsets/offsets.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/offsets/offsets.c)
* **検証ステータス**:
  * ビルドパイプライン・Kconfig 解決・マルチステージリンク・Iterable Sections・XIP 動作：**ソース確認済み（Zephyr v4.3.0）**。
  * 2.6 節の 3 ターゲット FLASH/RAM サイズおよび `main` アドレス：**既存実測データ引用（[docs/validation.md](../validation.md)）**。
  * 2.8 節の `readelf` / `zephyr.map` / `rom_report` の期待出力傾向：**ソース根拠に基づく予測値（今回未実測）**。

---

[前章: 第1章 Zephyr RTOS 全体アーキテクチャと設計思想](ch01-architecture-overview.md) | [目次](README.md) | [次章: 第3章 ブートプロセス徹底解剖 — リセットから main() まで](ch03-boot-process.md)
