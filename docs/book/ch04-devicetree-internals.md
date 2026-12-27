# 第4章 Devicetree の仕組みとコンパイル時ハードウェア抽象化

## 本章で学ぶこと・なぜ重要か

Zephyr RTOS を学び始めた組み込みエンジニアが最初に圧倒されやすい壁の 1 つが **Devicetree（デバイスツリー）** です。`.dts` / `.dtsi` / `.overlay` ファイル、YAML 形式の Binding、そして C コードの中に現れる `DT_NODELABEL(...)`、`DT_INST_REG_ADDR(inst)`、`GPIO_DT_SPEC_GET(...)` といった見慣れないマクロ群を前に、「魔法のように動いているが、エラーが出た瞬間に何を見ればよいかわからない」と感じる方は少なくありません。

しかし、Devicetree の実体は決して黒魔術ではありません。Zephyr のビルドシステムは、ハードウェア構成を記述したテキストファイル群を **Python スクリプトで解析・検証し、大量の `#define` マクロへ機械的に変換するコンパイル時コード生成器** です。いったん内部のパイプラインと生成物（`zephyr.dts` と `devicetree_generated.h`）の構造を理解してしまえば、複雑なコンパイルエラーも「ただの C プリプロセッサのトークン連結」として冷静に解読できるようになります。

本章では **Zephyr v4.3.0** を基準に、以下を徹底解剖します。

- なぜ Zephyr は Linux のような実行時 DTB パースではなく、コンパイル時マクロ展開を採用したのか。
- Devicetree 構文の全重要要素と、`.dtsi` → `.dts` → `.overlay` の階層マージ規則。
- C プリプロセッサ → `edtlib`（YAML Binding 検証）→ `gen_defines.py` → `devicetree_generated.h` のビルドパイプライン内部。
- `DT_NODELABEL`・`DT_REG_ADDR`・`DT_PROP`・`GPIO_DT_SPEC_GET`（内部で `DT_GPIO_CTLR` / `DT_GPIO_PIN` / `DT_GPIO_FLAGS` を展開）・`DT_INST_FOREACH_STATUS_OKAY` の 1 段階ずつのマクロ展開トレース。
- Kconfig と Devicetree の厳密な役割分担と `$(dt_compat_enabled,...)` による結合メカニズム。
- 本書の 3 ターゲット（`qemu_riscv64`、`mps2/an521/cpu0`、そして本リポジトリの実機ボード [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts)）の実 DTS 構造徹底比較。

---

## 4.1 なぜ Zephyr はコンパイル時 Devicetree を選んだのか — Linux FDT との決定的違い

Devicetree という仕様そのものは、もともと Open Firmware や Linux カーネル（Arm / RISC-V / PowerPC）で広く使われてきた「ハードウェア構成を OS のバイナリ本体から分離するためのデータ記述形式」です。ところが、**Linux と Zephyr では Devicetree の扱い方が根本から異なります。**

Linux では、`.dts` ファイルを `dtc`（Device Tree Compiler）でバイナリ形式の **DTB（Device Tree Blob / FDT: Flattened Device Tree）** にコンパイルし、ブートローダ（U-Boot 等）が RAM へロードしてカーネルへ渡します。Linux カーネルは **実行時（起動時）** に DTB バイナリを解析し、文字列比較でドライバを探し、`kmalloc()` でデバイス構造体を動的に確保して初期化します。1 つの Linux カーネルバイナリで数十種類のボードを起動できる高い柔軟性がある反面、DTB パーサのコードサイズ、DTB 自身のメモリ消費、起動時の解析時間、動的メモリ確保というコストを支払っています。

一方、Zephyr RTOS が主戦場とするマイクロコントローラ（例：本書の `fpb_ra4e2` は Flash 128 KB / SRAM 40 KB）では、実行時に DTB バイナリを保持したり文字列パースを行ったりする余裕はありません。そこで Zephyr は **「Devicetree の記述言語・階層構造という優れた資産だけを借り、解析と解決はすべてビルド時に完結させる」** という設計判断を下しました。

| 比較項目 | Linux カーネル (実行時 FDT / DTB) | Zephyr RTOS (コンパイル時マクロ展開) |
|---|---|---|
| **最終格納形式** | `.dtb` バイナリを Flash / RAM に別ファイル配置 | `devicetree_generated.h` の C プリプロセッサ `#define` 定数群 |
| **実行時パーサ** | 必要（`libfdt` / `of_*` API が文字列検索・解析） | **不要（実行時オーバーヘッド 0 バイト・0 サイクル）** |
| **ROM / RAM コスト** | DTB 本体 + パーサコード + 動的確保された構造体 | 実際にドライバが参照した定数のみ ROM（`.rodata`）へ静的配置 |
| **型・プロパティ欠落の検出** | 起動時に `of_property_read_*` がエラーを返す（実行時検出） | **`edtlib` の YAML Binding 検証と C コンパイル時に即時エラー（ビルド時検出）** |
| **コンパイラ最適化** | 実行時値のため間接参照が残る | レジスタ基底アドレス等が即値定数になり **定数畳み込み・不要分岐削除** が効く |
| **1 バイナリ複数ボード対応** | 可能（ボードごとに DTB のみ差し替え） | 不可（ボードごとに再ビルドする前提） |

たとえばドライバ内で `const uintptr_t base = DT_REG_ADDR(DT_NODELABEL(uart0));` と書いた場合、コンパイラに渡る実体は単なる `const uintptr_t base = 0x10000000;` です。実行時のパース処理も、文字列テーブルも、ヒープ確保も一切残らない **ゼロコスト抽象化** がここに実現されています。

---

## 4.2 Devicetree 構文と階層継承モデル

Devicetree はルートノード `/` を頂点とする木構造（ツリー）で、システム上の CPU・メモリ・バス・割込みコントローラ・ペリフェラル・LED/ボタン・クロック・ピン設定を表現します。

### 4.2.1 ファイル階層とマージ規則（`.dtsi` → `.dts` → `.overlay`）

Zephyr のハードウェア記述は 1 つの巨大ファイルに書くのではなく、再利用性を高めるために **抽象度の高い層から具体的な層へと重ね合わせる階層継承モデル** を採ります。

```text
下位（汎用・部品定義）                                           上位（具体・用途別上書き）
+-------------------------------+
| SoC 共通 / パッケージ (.dtsi)  |  例: r7fa4e2b93cfm.dtsi (CPU, NVIC, Flash, SRAM, SCI0〜, IOPORT)
|   多くのペリフェラルは         |      既定で status = "disabled" にしておく
|   status = "disabled"         |
+---------------+---------------+
                | #include
                v
+-------------------------------+
| ボード固有 (.dts + pinctrl)    |  例: fpb_ra4e2.dts + fpb_ra4e2-pinctrl.dtsi
|   基板上で使うペリフェラルを    |      chosen, aliases, leds, buttons, クロック倍率,
|   status = "okay" で有効化     |      &sci0 { pinctrl-0 = <&sci0_default>; status = "okay"; };
+---------------+---------------+
                | 自動マージ / -DDTC_OVERLAY_FILE
                v
+-------------------------------+
| シールド / アプリ (.overlay)   |  例: app/boards/<board>.overlay
|   アプリ固有のセンサ追加や     |      &uart0 { current-speed = <921600>; };
|   ボーレート・ピン変更を上書き |      /delete-property/ ..., /delete-node/ ...
+---------------+---------------+
                | C プリプロセッサ + dtlib マージ
                v
     [ build/<target>/zephyr/zephyr.dts (最終解決済みツリー) ]
```

マージ時の重要ルールは **「後勝ち（Later definitions override earlier ones）」** です。

- **ノード参照による追記・上書き (`&label { ... };`)**: すでに下位 `.dtsi` で `sci0: sci0@40118000 { status = "disabled"; };` と定義されているノードに対し、ボード `.dts` で `&sci0 { status = "okay"; };` と書くと、既存プロパティ（`reg`, `interrupts`, `compatible` 等）はそのまま保持され、`status` だけが `"okay"` に上書きされます。
- **プロパティ削除 (`/delete-property/ prop-name;`)**: 下位定義が持つ不要なプロパティ（例：デフォルトのフロー制御指定など）を完全に消去します。
- **ノード削除 (`/delete-node/ &label;` または `/delete-node/ node-name;`)**: 下位定義の不要なノードをツリーから丸ごと取り除きます。

### 4.2.2 Devicetree の全重要要素リファレンス

実務で `.dts` を正確に読み書きするために、すべての主要構文要素を厳密に定義します。

| 構文要素 | 記述例 | 厳密な意味と仕様上の注意点 |
|---|---|---|
| **ノード名とユニットアドレス** | `uart@10000000` | `<汎用名>@<ユニットアドレス>`。`@` 以降は原則として最初の `reg` エントリの開始アドレス（16進・`0x` なし）と一致させる |
| **ノードラベル** | `uart0: uart@10000000` | ツリー階層に依存せず `&uart0` や `DT_NODELABEL(uart0)` で一意参照するための C 識別子風エイリアス |
| **`compatible`** | `compatible = "ns16550";` | **最重要プロパティ**。どの YAML Binding とドライバに紐づくかを決める文字列リスト。先頭が最も具体的（`"vendor,device"`）、後方が汎用フォールバック |
| **`reg`** | `reg = <0x10000000 0x100>;` | MMIO レジスタ空間の `<基底アドレス サイズ>` ペア列。各値が何セル（1 セル = 32 bit）かは **親ノードの `#address-cells` と `#size-cells`** で決まる |
| **`#address-cells` / `#size-cells`** | `#address-cells = <2>;` | 直下の子ノードの `reg` でアドレスに使う 32-bit セル数とサイズに使うセル数。64-bit アドレス空間では `<2>`（例：`<0x0 0x80000000 0x0 0x08000000>` = `0x80000000` から 128 MB） |
| **`ranges`** | `ranges = <0x0 0x40000000 0x100000>;` | 子バスのアドレス空間を親バスの物理アドレス空間へ変換するマッピング `<子アドレス 親アドレス 長さ>`。空定義 `ranges;` は 1:1 恒等変換を意味する |
| **`interrupts` / `interrupt-parent`** | `interrupts = <10 1>;` | 対象デバイスが接続された割込み線仕様。どのコントローラへ繋ぐかが `interrupt-parent`（親から継承可）、セル数と意味は接続先コントローラの `#interrupt-cells` で決まる |
| **`phandle` / `phandle-array`** | `gpios = <&ioport2 7 GPIO_ACTIVE_HIGH>;` | 別ノードへの参照（`&label`）と引数（specifier）の組。例では「コントローラ `ioport2` の 7 番ピン、Active High」を表す |
| **`status`** | `status = "okay";` / `"disabled"` | ノードの有効/無効。**仕様上の注意：`status` プロパティを省略したノードは暗黙に `"okay"` とみなされる**。そのため SoC `.dtsi` では明示的に `"disabled"` と書くのが慣例 |
| **`chosen`** | `zephyr,console = &uart0;` | ルート直下の特殊ノード `/chosen`。OS やサブシステムが「コンソール用 UART」「主 SRAM」「Flash」などの標準役割にどのノードを使うかを選ぶ |
| **`aliases`** | `led0 = &user_led1;` | ルート直下の `/aliases`。基板ごとに名前が違う LED やスイッチに共通の短い別名（`led0`, `sw0`）を与え、アプリコードの移植性を高める |
| **`pinctrl-0` / `pinctrl-names`** | `pinctrl-0 = <&sci0_default>;` `pinctrl-names = "default";` | ペリフェラルのピン多重化（Alternate Function）や電気的特性（プルアップ等）を状態名（`"default"`, `"sleep"`）と紐づける |

---

## 4.3 ビルドパイプライン内部完全解剖

CMake の構成フェーズ（`west build` 実行時の最初期）において、Zephyr は以下の **3 段階パイプライン** で Devicetree を処理します。

```mermaid
flowchart LR
    subgraph IN["入力ファイル群"]
        DTSI["SoC .dtsi / Board .dts"]
        OVL["App / Shield .overlay"]
        HDR["dt-bindings/*.h (定数マクロ)"]
        YAML["dts/bindings/**/*.yaml (スキーマ)"]
    end

    subgraph S1["Stage 1: 前処理"]
        CPP["C プリプロセッサ (gcc -E)"]
        PRE["zephyr.dts.pre (結合済み DTS)"]
        CPP --> PRE
    end

    subgraph S2["Stage 2: 解析と検証"]
        DTLIB["dtlib.py (DTS 構文木構築)"]
        EDTLIB["edtlib.py (Binding 照合・型検証・EDT 生成)"]
        DTLIB --> EDTLIB
    end

    subgraph S3["Stage 3: コード生成"]
        GEN["gen_defines.py"]
        OUT_H["devicetree_generated.h (数万行の #define)"]
        OUT_DTS["zephyr.dts (最終解決済み DTS)"]
        OUT_PKL["edt.pickle (Kconfig/他ツール用)"]
        GEN --> OUT_H
        GEN --> OUT_DTS
        GEN --> OUT_PKL
    end

    DTSI --> CPP
    OVL --> CPP
    HDR --> CPP
    PRE --> DTLIB
    YAML --> EDTLIB
    EDTLIB --> GEN
```

### Stage 1: C プリプロセッサによる結合と定数展開 (`zephyr.dts.pre`)
Devicetree 構文自体には `#include` や C のビット演算定数（例：`GPIO_PULL_UP | GPIO_ACTIVE_LOW`、`INPUT_KEY_0`、`RA_PSEL(...)`）を評価する機能がありません。そこで Zephyr は最初に **C プリプロセッサ（`gcc -E -x assembler-with-cpp` 相当）** を走らせ、ボード `.dts`、それが `#include` する SoC `.dtsi`、`include/zephyr/dt-bindings/*.h`、さらに指定された `.overlay` ファイルを 1 本のテキストファイル `build/<target>/zephyr/zephyr.dts.pre` へ結合・展開します。

### Stage 2: `edtlib` による構文解析と YAML Binding スキーマ検証
続いて Python ライブラリ `scripts/dts/python-devicetree/src/devicetree/` 配下の 2 層が動きます（ソース確認済み：`scripts/dts/python-devicetree/src/devicetree/edtlib.py`）。

1. **`dtlib.py`（低水準パーサ）**: `zephyr.dts.pre` を構文解析し、ノード参照 `&label` のマージ、`/delete-property/`、`/delete-node/` をすべて解決して純粋な Devicetree 木を構築します。
2. **`edtlib.py`（Extended Device Tree + Binding 検証器）**: 各ノードの `compatible` プロパティ（および親バス種別 `on-bus`）を手掛かりに、`dts/bindings/**/*.yaml` から対応する **YAML Binding** を探し出し、すべてのプロパティの型・必須有無・`enum` 値・`reg` のアドレス変換（`ranges` 適用済み）・`interrupts` の specifier 解釈・`phandle-array`（`gpios`, `clocks`, `pinctrl` 等）を厳密に検証して **EDT（Extended Device Tree）オブジェクト** を生成します。

YAML Binding がどのような契約書になっているか、簡略化した例を見てみましょう。

```yaml
# dts/bindings/serial/ns16550.yaml に相当する構造概念
description: NS16550 compatible UART controller
compatible: "ns16550"          # DTS の compatible = "ns16550" と一致
include: [uart-controller.yaml, base.yaml]  # 共通プロパティ (current-speed, status 等) を継承

properties:
  reg:
    required: true             # レジスタ範囲が欠けていればビルドエラー！
  interrupts:
    required: true
  clock-frequency:
    type: int
    description: Clock frequency for baud rate calculation
  reg-shift:
    type: int
    default: 0                 # DTS に未記述なら自動で 0 になる既定値
```

もし `fpb_ra4e2.dts` などで必須プロパティを書き忘れたり、型が `int` の場所に文字列を書いたり、存在しない `compatible` 名をタイポしたりすると、C コンパイラが動くより前の **Stage 2 の時点で `edtlib` が明確なエラーを出してビルドを止めます**。また、`specifier-space` や `gpio-cells` / `clock-cells`、`child-binding`（親ノード配下の子ノードすべてに適用するスキーマ。例：`gpio-leds` の子 `led1`, `led2`）もこの YAML Binding で定義されています。

### Stage 3: `gen_defines.py` によるマクロと中間成果物の生成
最後に `scripts/dts/gen_defines.py`（ソース確認済み）が EDT オブジェクトを走査し、ビルドディレクトリ配下に次の 3 つの最重要成果物を出力します。

1. **`build/<target>/zephyr/include/generated/zephyr/devicetree_generated.h`**: 全ノード・全プロパティ・全インスタンス・全依存関係を C プリプロセッサマクロへ変換したヘッダファイル（アプリケーションやドライバは直接 include せず、必ず `#include <zephyr/devicetree.h>` 経由で間接的に取り込みます）。
2. **`build/<target>/zephyr/zephyr.dts`**: すべての `.dtsi` と `.overlay` がマージされ、コメントとして参照元ファイル情報も付記された「最終解決済み DTS」。**デバッグ時に真っ先に開くべき最重要ファイル**です。
3. **`build/<target>/zephyr/edt.pickle`**: Python のシリアライズ形式の EDT。後段の Kconfig 評価（`$(dt_compat_enabled,...)`）やコード生成スクリプトが毎回 DTS を再パースせずに済むよう再利用されます。

---

## 4.4 `devicetree_generated.h` と C プリプロセッサマクロの正体（完全展開トレース）

Devicetree マクロの仕組みを一気に腹落ちさせる鍵は、たった 1 つの概念——**Node Identifier（ノード識別子）**——を理解することです。

### 4.4.1 Node Identifier と Node Ordinal の命名規則

`gen_defines.py` は、ツリー内のすべてのノードパスを以下の単純な文字置換ルールで一意の C トークン（Node Identifier）へ変換します。

- パス区切り `/` → `_S_`
- 英数字以外の記号（`-`, `@`, `,`, `.` 等） → `_`
- 大文字 → 小文字

```text
DTS パス                        Node Identifier トークン
/                           →   DT_N
/soc                        →   DT_N_S_soc
/soc/uart@10000000          →   DT_N_S_soc_S_uart_10000000
/leds/led1                  →   DT_N_S_leds_S_led1
/soc/sci0@40118000/uart     →   DT_N_S_soc_S_sci0_40118000_S_uart
```

重要なのは、**Node Identifier は C の変数でも数値でも文字列でもなく、「他のマクロと `##` でトークン連結するための中間記号」** である点です。さらに各ノードには、ツリー全体で一意な連番整数 **Node Ordinal（`DT_N_S_..._ORD`）** が振られ、デバイス間の依存関係テーブル（`struct device` の `deps` 配列）の構築に使われます。

そして公開 API である 4 種類のノード取得マクロは、`devicetree_generated.h` 内の別名定義を通じて **すべて同一の Node Identifier トークンへ帰着** します。

```c
/* devicetree_generated.h 内に生成されるエイリアスマクロの仕組み */
#define DT_N_NODELABEL_uart0          DT_N_S_soc_S_uart_10000000
#define DT_N_ALIAS_led0               DT_N_S_leds_S_led1
#define DT_CHOSEN_zephyr_console      DT_N_S_soc_S_uart_10000000

/* つまり以下の 4 表現はすべて同じトークンへ展開される */
DT_PATH(soc, uart_10000000)       /* → DT_N_S_soc_S_uart_10000000 */
DT_NODELABEL(uart0)               /* → DT_N_S_soc_S_uart_10000000 */
DT_CHOSEN(zephyr_console)         /* → DT_N_S_soc_S_uart_10000000 */
DT_ALIAS(led0)                    /* → DT_N_S_leds_S_led1         */
```

### 4.4.2 代表マクロの 1 段階ずつ展開ウォークスルー

実際に C プリプロセッサがマクロをどう展開していくのか、4 つの代表的な呼び出しを 1 ステップずつ追跡します。

#### 例 1: レジスタ基底アドレス取得 `DT_REG_ADDR(DT_NODELABEL(uart0))`
```text
Step 0: DT_REG_ADDR(DT_NODELABEL(uart0))
Step 1: DT_REG_ADDR_BY_IDX(DT_NODELABEL(uart0), 0)
Step 2: DT_NODELABEL(uart0) を展開 → DT_N_NODELABEL_uart0 → DT_N_S_soc_S_uart_10000000
Step 3: トークン連結 (node_id ## _REG_IDX_ ## 0 ## _VAL_ADDRESS)
        → DT_N_S_soc_S_uart_10000000_REG_IDX_0_VAL_ADDRESS
Step 4: devicetree_generated.h の定義を参照
        → 0x10000000  (UL 等の定数リテラル。ranges 変換もビルド時適用済み！)
```
同様に `DT_REG_SIZE(DT_NODELABEL(uart0))` は `DT_N_S_soc_S_uart_10000000_REG_IDX_0_VAL_SIZE` → `0x100` へ展開されます。

#### 例 2: 一般プロパティ取得 `DT_PROP(DT_NODELABEL(uart0), current_speed)`
DTS 上ではハイフン付きの `current-speed = <115200>;` と書かれていますが、C の識別子にハイフンは使えないため、マクロ引数では必ずアンダースコア `current_speed` を使います。
```text
Step 0: DT_PROP(DT_NODELABEL(uart0), current_speed)
Step 1: DT_CAT(DT_N_S_soc_S_sci0_40118000_S_uart, _P_current_speed)
Step 2: DT_N_S_soc_S_sci0_40118000_S_uart_P_current_speed
Step 3: 115200
```

#### 例 3: 割込み番号取得 `DT_IRQN(DT_NODELABEL(uart0))`
```text
Step 0: DT_IRQN(DT_NODELABEL(uart0))
Step 1: DT_IRQ_BY_IDX(DT_NODELABEL(uart0), 0, irq)
Step 2: DT_N_S_soc_S_uart_10000000_IRQ_IDX_0_VAL_irq
Step 3: 10  (例: QEMU virt PLIC 上の UART0 割込み番号。定数整数へ展開)
```

#### 例 4: phandle-array からの構造体初期化 `GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios)`
`fpb_ra4e2.dts` の `user_led1: led1 { gpios = <&ioport2 7 GPIO_ACTIVE_HIGH>; };` に対して `<zephyr/drivers/gpio.h>` の `GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios)` を呼ぶと、内部で `DEVICE_DT_GET(DT_GPIO_CTLR(...))`・`DT_GPIO_PIN(...)`・`DT_GPIO_FLAGS(...)` が展開され、**コントローラデバイス参照・ピン番号・電気フラグの 3 要素がすべてコンパイル時定数として構造体初期化子へ変換** されます。

```c
/* 記述したコード */
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

/* プリプロセッサ展開後（概念形） */
static const struct gpio_dt_spec led = {
    .port     = DEVICE_DT_GET(DT_N_S_soc_S_gpio_40080040),   /* &ioport2 (gpio@40080040) の struct device* */
    .pin      = 7,                                           /* specifier cell 0 (pin) */
    .dt_flags = GPIO_ACTIVE_HIGH,                            /* specifier cell 1 (flags) */
};
```

このように、ボードを変えて LED の接続先が `ioport2` の 7 番から別ポートの別ピン・Active Low に変わっても、**アプリケーションの C コードは 1 文字も書き換える必要がありません**。

### 4.4.3 インスタンスベースドライバマクロ (`DT_DRV_COMPAT` と `DT_INST_*`) の仕組み

ドライバ開発者が書くコードでは、`DT_NODELABEL(uart0)` のように特定のラベル名へ依存する書き方はしません。ボードによっては UART が 1 個だけだったり、UART0・UART1・UART2 の 3 個が有効だったりするからです。そこで Zephyr のドライバは **「特定の `compatible` を持ち、かつ `status = "okay"` なすべてのノードに対して、0, 1, ..., N-1 のインスタンス番号を自動採番して静的に展開する」** 仕組みを使います。

```c
/* 例: drivers/serial/uart_ns16550.c の典型パターン */
#define DT_DRV_COMPAT ns16550

/* インスタンス番号 n を受け取って 1 台分の config / data / device を定義するマクロ */
#define UART_NS16550_DEVICE_INIT(n)                                       \
    static const struct uart_ns16550_dev_config uart_ns16550_cfg_##n = {  \
        .base = DT_INST_REG_ADDR(n),                                      \
        .irq  = DT_INST_IRQN(n),                                          \
    };                                                                    \
    static struct uart_ns16550_dev_data uart_ns16550_data_##n;            \
    DEVICE_DT_INST_DEFINE(n, uart_ns16550_init, NULL,                     \
                          &uart_ns16550_data_##n, &uart_ns16550_cfg_##n,  \
                          PRE_KERNEL_1, CONFIG_SERIAL_INIT_PRIORITY,      \
                          &uart_ns16550_driver_api);

/* status = "okay" な ns16550 ノード数だけ UART_NS16550_DEVICE_INIT(0), (1)... を自動生成！ */
DT_INST_FOREACH_STATUS_OKAY(UART_NS16550_DEVICE_INIT)
```

舞台裏で `devicetree_generated.h` が生成しているリンク構造を ASCII 図で示します。

```text
#define DT_DRV_COMPAT ns16550
        │
        ▼
DT_INST_FOREACH_STATUS_OKAY(fn)
  ──▶ DT_FOREACH_OKAY_INST_ns16550(fn)
        ──▶ fn(0) fn(1) ...   (status="okay" な ns16550 が 2 個なら 0, 1 を展開)
             │
             ▼ fn(0) 内の DT_INST_REG_ADDR(0)
               ──▶ DT_REG_ADDR(DT_DRV_INST(0))
                     ──▶ DT_REG_ADDR(DT_N_INST_0_ns16550)
                           │
                           ▼ devicetree_generated.h のマッピング
                     #define DT_N_INST_0_ns16550  DT_N_S_soc_S_uart_10000000
                           │
                           ▼
                     DT_N_S_soc_S_uart_10000000_REG_IDX_0_VAL_ADDRESS → 0x10000000
```

ボード側で `uart1` を `status = "okay"` に 1 行追加して再ビルドするだけで、ドライバの C ソースを一切編集せずに 2 台目の `struct device`、専用 `config`/`data`、そして `PRE_KERNEL_1` の初期化エントリまでが自動的に静的配置される——これが Zephyr の Devicetree とデバイスモデルが噛み合う最大の美点です（デバイスモデル本体は [第5章](ch05-device-model-drivers.md) で詳解します）。

---

## 4.5 Kconfig と Devicetree の役割分担と結合メカニズム

現場の Zephyr 学習者が最もよく陥る誤解が、**「DTS で `status = "okay"` と書けば、そのドライバは自動的にビルドされて動くはずだ」** という思い込みです。半分正しく、半分誤りです。

### 4.5.1 責務分離の黄金律
- **Devicetree の責務（「何がそこに接続されているか」）**: 物理ハードウェアの存在、レジスタ基底アドレス、メモリ容量、割込み番号、クロック配線、ピン配置、基板上 LED/ボタンの接続先。
- **Kconfig の責務（「どのソフトウェア機能・ドライバを組み込むか」）**: OS サブシステムの有効化（`CONFIG_SERIAL=y`, `CONFIG_GPIO=y`）、コンソールバックエンドの選択（`CONFIG_UART_CONSOLE` vs `CONFIG_RTT_CONSOLE`）、割込み駆動 vs ポーリング、リングバッファサイズ、スタックサイズ、デバッグ最適化。

### 4.5.2 `$(dt_compat_enabled,...)` による自動連動の正体
では、なぜ多くのドライバは `prj.conf` にドライバ固有シンボル（例：`CONFIG_UART_NS16550=y`）を明示しなくても、DTS で `status = "okay"` にしただけで自動的に有効化されるのでしょうか。

それはビルドシステムの Kconfig 評価段階で、EDT（`edt.pickle`）を参照する **カスタム Kconfig プリプロセッサ関数** が動くからです。Zephyr は全 Binding の `compatible` に対して `Kconfig.dts` で次のようなシンボルを自動生成します。

```kconfig
# 自動生成される DT_HAS_<COMPAT>_ENABLED パターン
DT_COMPAT_NS16550 := ns16550

config DT_HAS_NS16550_ENABLED
    def_bool $(dt_compat_enabled,$(DT_COMPAT_NS16550))
```

そして各ドライバの `Kconfig`（例：`drivers/serial/Kconfig.ns16550`）が次のように記述されています。

```kconfig
config UART_NS16550
    bool "NS16550 serial driver"
    default y
    depends on DT_HAS_NS16550_ENABLED   # DTS に status="okay" な ns16550 がある場合のみ y
    depends on SERIAL                   # かつ上位サブシステム CONFIG_SERIAL=y が必要！
```

つまり、**上位サブシステム（`CONFIG_SERIAL=y` や `CONFIG_GPIO=y` 等）が有効であれば**、`DT_HAS_<COMPAT>_ENABLED` が `y` になることで該当ハードウェア用ドライバの既定値も自動的に `y` になります。逆に上位サブシステムが `n` だったり、アプリ側 `.conf` で明示的に `=n` に上書きされたりすれば、DTS が `"okay"` でもそのソフトウェア機能は組み込まれません。

### 4.5.3 DT × Kconfig 4 象限マトリクス

| Devicetree (`status`) | Kconfig（サブシステム / ドライバ） | ビルドおよび実行時の結果 | 典型シナリオ |
|---|---|---|---|
| **`"okay"`** | **`y`** | **正常動作**: ドライバ `.c` がコンパイルされ、`DT_INST_FOREACH_STATUS_OKAY` でインスタンス生成・ブート時初期化される | 通常の有効デバイス（QEMU の UART、FPB の GPIO 等） |
| **`"okay"`** | **`n`** | **ドライバ非組込み**: DTS には存在するが C ソースがリンクされず、`DEVICE_DT_GET` するとリンクエラー（未定義シンボル）になる | FPB-RA4E2 で `zephyr,console = &uart0` のまま `CONFIG_UART_CONSOLE=n` にした場合のコンソール経路 |
| **`"disabled"`** | **`y`** | **0 インスタンス生成**: ドライバコードは有効候補だが `DT_INST_FOREACH_STATUS_OKAY` が空展開され、`struct device` が 1 つも作られない | `CONFIG_SERIAL=y` だがボード上の UART ノードをすべて無効にした場合 |
| **`"disabled"`** | **`n`** | **完全無効**: ROM / RAM 消費ゼロ | 未使用の SPI / I2C / CAN コントローラ等 |

---

## 4.6 3 ターゲットの実 DTS 構造徹底比較

ここで、本書が扱う 3 つのターゲット（`qemu_riscv64`、`mps2/an521/cpu0`、`fpb_ra4e2`）の実際の Devicetree 構造を読み比べ、アーキテクチャとボードの違いが DTS にどう現れるかを具体的に確認します。

### 4.6.1 ターゲット 1: RV64 QEMU (`qemu_riscv64`)
`boards/qemu/riscv64/qemu_riscv64.dts` は共通基盤 `dts/riscv/qemu/virt-riscv.dtsi` をインクルードして QEMU `virt` マシンの物理ハードウェアを表現しています（ソース確認済み）。

- **64-bit アドレス空間 (`#address-cells = <2>`, `#size-cells = <2>`)**: DRAM ノードは `0x80000000` から配置され、`chosen { zephyr,sram = &ram0; zephyr,console = &uart0; };` として非 XIP の RAM 実行構成を記述します。
- **CPU 割込みコントローラ (`riscv,cpu-intc`) と CLINT**: 各 CPU コア配下に `hlic`（Hart Local Interrupt Controller）がぶら下がり、CLINT（`0x02000000`、`mtime = 0x0200BFF8`、`mtimecmp = 0x02004000`）のマシンタイマ割込みが **IRQ 7** として接続されています。
- **PLIC と NS16550 UART**: 外部割込みを束ねる PLIC（`0x0C000000`）の下流に、`compatible = "ns16550"` な `uart0: uart@10000000` がぶら下がり、`drivers/serial/uart_ns16550.c` がインスタンス化されます。

### 4.6.2 ターゲット 2: Cortex-M33 QEMU (`mps2/an521/cpu0`)
`boards/arm/mps2/mps2_an521_cpu0.dts` と共通ファイル `boards/arm/mps2/mps2_an521-common.dtsi` は、Arm SSE-200（デュアル Cortex-M33 + TrustZone-M）を搭載する MPS2+ AN521 を記述します（ソース確認済み）。

- **Secure / Non-secure アドレス空間エイリアス**: Armv8-M TrustZone-M 構成の SSE-200 では、IDAU/SAU の設計により同じ物理メモリやペリフェラルが bit 28 の違いで Secure 側（例：Code `0x10000000`〜、Secure SRAM は `0x30000000`〜 の ISRAM および `0x38000000`〜 の SSRAM2/3［第2章で触れた実際の `zephyr,sram` 配置先］、Peripheral `0x50000000`〜）と Non-secure 側（`0x00000000`〜、`0x20000000`〜 / `0x28000000`〜、`0x40000000`〜）にマップされます。`mps2/an521/cpu0` は既定で Secure ファームウェアとしてビルドされるため、[docs/validation.md](../validation.md) で実測された `main` アドレスも `0x100001e0`（Secure Code 領域）に配置されます。
- **コア統合 NVIC/SysTick と CMSDK APB UART**: 割込みコントローラは Cortex-M33 内蔵の NVIC（`arm,v8m-nvic`）、システムタイマは SysTick、コンソール UART は `compatible = "arm,cmsdk-uart"` の `uart0`（`drivers/serial/uart_cmsdk_apb.c`）が選ばれます。

### 4.6.3 ターゲット 3: Cortex-M33 実機 (`fpb_ra4e2`) — 実ファイル完全行単位解剖

最後に、本リポジトリに格納されている実機ボード定義 [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) と [boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi](../../boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi) を実際に行単位で読み解きます。これこそが実務のボードポーティングで BSP エンジニアが書くファイルそのものです。

```dts
/* boards/renesas/fpb_ra4e2/fpb_ra4e2.dts の構造解析 */
/dts-v1/;

#include <renesas/ra/ra4/r7fa4e2b93cfm.dtsi>        /* ① SoC 定義 (128KB Flash / 40KB SRAM / SCI0 / IOPORT 等) */
#include <dt-bindings/gpio/gpio.h>                   /* ② GPIO_ACTIVE_HIGH / GPIO_PULL_UP 等の定数マクロ */
#include <dt-bindings/input/input-event-codes.h>     /* ③ INPUT_KEY_0 等のキーコード定数 */
#include "fpb_ra4e2-pinctrl.dtsi"                    /* ④ 基板固有のピン多重化グループ (&sci0_default) */

/ {
    model = "Renesas FPB-RA4E2";
    compatible = "renesas,ra4e2", "renesas,ra";

    chosen {
        zephyr,sram = &sram0;                        /* ⑤ リンカスクリプトが使う主 RAM (40 KB) */
        zephyr,flash-controller = &flash1;
        zephyr,flash = &flash0;                      /* ⑥ XIP 配置先の主 Flash (128 KB) */
        zephyr,console = &uart0;                     /* ⑦ ボード既定のコンソール出力先 */
        zephyr,shell-uart = &uart0;
    };

    leds {
        compatible = "gpio-leds";                    /* ⑧ child-binding により子ノードが LED 契約に適合 */
        user_led1: led1 {
            gpios = <&ioport2 7 GPIO_ACTIVE_HIGH>;   /* ⑨ Port 2 Pin 7, High で点灯 */
            label = "LED1";
        };
        user_led2: led2 {
            gpios = <&ioport2 6 GPIO_ACTIVE_HIGH>;   /* Port 2 Pin 6 */
            label = "LED2";
        };
    };

    buttons {
        compatible = "gpio-keys";
        user_button: s1 {
            gpios = <&ioport3 4 (GPIO_PULL_UP | GPIO_ACTIVE_LOW)>; /* ⑩ Port 3 Pin 4, 内部プルアップ・押下時 Low */
            label = "S1";
            zephyr,code = <INPUT_KEY_0>;
        };
    };

    aliases {
        led0 = &user_led1;                           /* ⑪ 汎用サンプル (blinky 等) が参照する標準エイリアス */
        led1 = &user_led2;
        sw0 = &user_button;
    };
};
```

続いて、後半の **クロック構成・SCI0 UART・GPIO ポート有効化** のブロックを読み解きます。

```dts
/* 既定ジャンパでは外部 24 MHz 水晶発振子が未接続のため、
 * 内蔵 20 MHz HOCO (High-speed On-Chip Oscillator) + 200 MHz PLL を使用する設計判断 */
&subclk {
    status = "okay";
};

&pll {
    clocks = <&hoco>;          /* 入力クロック源: 内蔵 20 MHz HOCO */
    div = <2>;                 /* 20 MHz / 2 = 10 MHz (分周) */
    mul = <20 0>;              /* 10 MHz × 20.0 = 200 MHz (整数部 20, 小数部 0) */
    status = "okay";
};

&sci0 {                        /* 親ペリフェラル SCI0 (Serial Communications Interface 0) */
    pinctrl-0 = <&sci0_default>;
    pinctrl-names = "default";
    status = "okay";           /* 親を "okay" にしないと子 uart0 も機能しない！ */

    uart0: uart {              /* SCI0 を UART モードで使う子ノード */
        current-speed = <115200>;
        status = "okay";
    };
};

&ioport2 { status = "okay"; }; /* LED1/LED2 が繋がる Port 2 を有効化 */
&ioport3 { status = "okay"; }; /* スイッチ S1 が繋がる Port 3 を有効化 */
```

そして [fpb_ra4e2-pinctrl.dtsi](../../boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi) では、`&sci0` が参照する `&sci0_default` が次のように定義されています。

```dts
&pinctrl {
    sci0_default: sci0_default {
        group1 {
            /* SCI0 TX: P411, RX: P410 (基板上 J-Link 仮想 COM に接続) */
            psels = <RA_PSEL(RA_PSEL_SCI_0, 4, 11)>,
                    <RA_PSEL(RA_PSEL_SCI_0, 4, 10)>;
        };
    };
};
```

#### 重要ケーススタディ: `fpb_ra4e2.dts` と `app/boards/fpb_ra4e2.conf` の相互作用
ここで、実務で極めて重要な教訓を含む「DTS と Kconfig の交差点」を確認しましょう。

1. ボード定義側の [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) では `chosen { zephyr,console = &uart0; };` と記述され、[boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig](../../boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig) でも `CONFIG_UART_CONSOLE=y` が既定になっています。
2. しかし本リポジトリのアプリケーションは、実機向け設定ファイル [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) で以下を上書きしています。
   ```kconfig
   CONFIG_UART_CONSOLE=n
   CONFIG_USE_SEGGER_RTT=y
   CONFIG_RTT_CONSOLE=y
   CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096
   CONFIG_SEGGER_RTT_SECTION_NONE=y
   CONFIG_SEGGER_RTT_INIT_MODE_ALWAYS=y
   ```
3. 結果として、最終生成物 `build/ra4e2/zephyr/zephyr.dts` には **`zephyr,console = &uart0;` と `&sci0` / `uart0` の `status = "okay"` がそのまま残っているにもかかわらず**、`uart_console.c` はリンクされず、代わりに `drivers/console/rtt_console.c` が `printk()` フックを登録します。したがって実機の `printk()` 出力は P411/P410 の UART ではなく、**SWD 経由の SEGGER RTT RAM バッファへ送出**されます。

**教訓**: 「`zephyr.dts` に `zephyr,console = &uart0;` があるから UART に文字が出るはずだ」と即断してはいけません。必ず **`.config`（どのコンソール/ドライバが有効か）と `zephyr.map`（どのシンボルが実際にリンクされたか）の両方** を突き合わせて確認するのが鉄則です。

### 4.6.4 3 ターゲット DTS・Kconfig 徹底比較表

| 比較軸 | RV64 QEMU (`qemu_riscv64`) | Cortex-M33 QEMU (`mps2/an521/cpu0`) | Cortex-M33 実機 (`fpb_ra4e2`) |
|---|---|---|---|
| **主 DTS / DTSI** | `qemu_riscv64.dts` + `dts/riscv/qemu/virt-riscv.dtsi` | `mps2_an521_cpu0.dts` + `mps2_an521-common.dtsi` | [fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) + `r7fa4e2b93cfm.dtsi` |
| **アドレスセル幅** | `#address-cells = <2>` (64-bit) | `#address-cells = <1>` (32-bit) | `#address-cells = <1>` (32-bit) |
| **メモリ構成 (既知サイズ)** | DRAM 非 XIP（実測使用 RAM 51,104 B） | Secure Flash/SRAM（実測 FLASH 26,944 B / RAM 7,400 B） | 128 KB Flash / 40 KB SRAM（実測 FLASH 32,776 B / RAM 6,040 B） |
| **割込みコントローラ** | `riscv,cpu-intc` + PLIC (`0x0C000000`) | コア内蔵 NVIC (`arm,v8m-nvic`) | コア内蔵 NVIC + Renesas ICU |
| **システムタイマ** | CLINT (`mtime` `0x0200BFF8`, IRQ 7) | SysTick (`0xE000E010`) | SysTick (`0xE000E010`) |
| **DTS 上の UART** | NS16550 (`0x10000000`, `uart_ns16550.c`) | CMSDK APB (`uart_cmsdk_apb.c`) | SCI0 → `uart0` (`115200` bps, `uart_renesas_ra_sci.c`) |
| **ピン制御 (`pinctrl`)** | 仮想機のため不要 | 仮想機のため不要 | 必須（`sci0_default`: P411 TX / P410 RX） |
| **本ラボの実 `printk` 経路** | UART (`uart_console.c`) | UART (`uart_console.c`) | **SEGGER RTT (`rtt_console.c`, `app/boards/fpb_ra4e2.conf` 上書き)** |

*(注: 上表の使用 FLASH / RAM バイト数は [docs/validation.md](../validation.md) の実測記録から引用しています。なお `fpb_ra4e2` の RAM 6,040 B は [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) の `CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096` を有効化する前のベースライン値です。)*

---

## 4.7 よくある Devicetree トラブルとデバッグ手法

Devicetree 関連のエラーは、原因の 9 割が以下の 4 パターンに収束します。機械的な切り分け手順を身につけましょう。

### トラブル 1: `error: 'DT_N_S_soc_S_uart_40000000_P_current_speed' undeclared`
最も頻繁に出会う C コンパイルエラーですが、実は **最も親切なエラーメッセージ** です。識別子を左から分解するだけで原因が 100% 特定できます。

1. `DT_N_S_soc_S_uart_40000000` → ノードパス `/soc/uart@40000000` を指している。
2. `_P_current_speed` → プロパティ `current-speed` を参照しようとしている。
3. 未定義になる原因は次の 3 つのいずれかです：
   - そのノードに `current-speed` プロパティ自体が書かれていない（また Binding の `default` もない）。
   - ノードが存在するにもかかわらず `status = "disabled";` のままになっている（`DT_INST_*` 系の場合）。
   - マクロ引数でハイフンとアンダースコアを間違えた、あるいはノードラベルをタイポした。

### トラブル 2: `edtlib` 段階での Binding 不一致・必須プロパティ欠落
- **症状**: CMake 構成フェーズ中に Python のトレースバックが出て `devicetree error: ...` で停止する。
- **典型原因**:
  - `compatible = "renesas,ra-sci-uart";` のような文字列のスペルミスにより、該当する YAML Binding が見つからない。
  - Binding で `required: true` になっている `reg` や `interrupts`、`pinctrl-0` を書き忘れた。
  - 独自ボードの `.dts` 内で `#include <dt-bindings/...>` を書き忘れ、`GPIO_ACTIVE_HIGH` がそのまま未展開トークンとして `dtlib` に渡ってしまった。

### トラブル 3: 親ノードの `status` 見落としとピン競合
- **症状**: `uart0` に `status = "okay";` を書いたのに、通信が一切動作しない、あるいはビルド時に `DT_N_INST_0_...` が生成されない。
- **原因**: `fpb_ra4e2.dts` の `&sci0 { status = "okay"; uart0: uart { status = "okay"; }; };` のように親子階層を持つペリフェラルでは、**親ノード（`&sci0`）が `"disabled"` のままだと子ノードが正しく初期化されない** ケースが多発します。また同じ物理ピン（例：`P411`）を SPI と UART の両方の `pinctrl` に割り当ててしまうと、後から初期化したドライバがピン設定を上書きして前のペリフェラルが沈黙します。

### トラブル 4: `#address-cells` / `#size-cells` ミスと DTC 警告
- **症状**: `reg = <0x80000000 0x1000>;` と書いたのに 64-bit 親バス下で「セル数が足りない」警告が出る、または意図しないアドレスへ解釈される。なお [docs/validation.md](../validation.md) でも記録されているように、上流 SoC `.dtsi` 側の TRNG ノード定義等に由来する DTC 警告が出る場合もあるため、「警告がアプリ/ボードの変更由来か、上流 SoC `.dtsi` 由来か」を `zephyr.dts` のコメント行から切り分ける習慣が重要です。

### ビルド生成物の調査コマンドレシピ

実機や GDB を動かす前に、以下のシェルコマンドだけで Devicetree と Kconfig の解決結果を完全に可視化できます（出力例はソース根拠に基づく予測であり、ターゲットのビルド後に各自の環境で確認してください）。

```bash
# 1. 最終解決済み zephyr.dts で chosen と特定ノード（例: uart0, sci0）を確認
grep -n -C 8 'chosen {' build/ra4e2/zephyr/zephyr.dts
grep -n -A 15 'uart0:' build/ra4e2/zephyr/zephyr.dts

# 2. devicetree_generated.h から特定ノードの全展開マクロを抽出
grep 'DT_N_NODELABEL_uart0' build/ra4e2/zephyr/include/generated/zephyr/devicetree_generated.h
grep 'DT_N_S_leds_S_led1_P_gpios' build/ra4e2/zephyr/include/generated/zephyr/devicetree_generated.h

# 3. DT と Kconfig の連動結果（DT_HAS_* とドライバ有効化）を突き合わせる
grep -E 'CONFIG_(DT_HAS_.*UART|UART_CONSOLE|RTT_CONSOLE|SERIAL)=' build/ra4e2/zephyr/.config

# 4. 実際にリンクされたコンソール/UART ドライバを map ファイルで確定させる
grep -E 'uart_renesas_ra_sci|rtt_console|uart_console' build/ra4e2/zephyr/zephyr.map | head -20
```

---

## 4.8 章末演習問題と解答・解説

### 問題

**問 4.1（コンパイル時展開の利点と制約）**
Zephyr が Linux のような「実行時 DTB パース」ではなく「コンパイル時マクロ展開（`devicetree_generated.h`）」を採用した理由を、メモリ消費・エラー検出タイミング・最適化の 3 点から説明してください。また、この方式が引き換えにしているトレードオフは何ですか。

**問 4.2（マクロ展開エラーの解読）**
ビルド時に `error: 'DT_N_S_leds_S_led1_P_gpios_IDX_0_PH' undeclared`（あるいは `DT_N_S_leds_S_led1_P_gpios_IDX_0_VAL_pin` 等）に類するエラーが出た場合、まずどのパスのノードとどのプロパティを疑うべきか、また次に確認すべきビルド生成物ファイル名を 2 つ挙げてください。

**問 4.3（`DT_INST_FOREACH_STATUS_OKAY` の役割）**
ドライバ実装の中で `DT_NODELABEL(uart0)` を直接ハードコードせず、`#define DT_DRV_COMPAT ...` と `DT_INST_FOREACH_STATUS_OKAY(fn)` を使う設計上のメリットを説明してください。

**問 4.4（`fpb_ra4e2` の `zephyr,console` と RTT の関係）**
[boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) には `chosen { zephyr,console = &uart0; };` かつ `&sci0` / `uart0` に `status = "okay";` が記述されているにもかかわらず、本リポジトリの `ra4e2` ビルドでは `printk()` の出力が UART0 に出ません。その理由を Kconfig との相互作用から説明し、実際の出力先をビルド生成物で確認する方法を述べてください。

### 解答・解説

- **問 4.1 の解答**:
  (1) **メモリ消費**: 実行時 DTB バイナリ・パーサコード・動的確保ヒープが不要になり、必要な定数のみ ROM に配置される。(2) **エラー検出**: `edtlib` の YAML Binding 検証と C コンパイラにより、プロパティ欠落や型違反を実機投入前のビルド時に検出できる。(3) **最適化**: レジスタアドレス等が定数リテラルになるため定数畳み込みや不要コード削除が効く。**トレードオフ**: 1 つのコンパイル済みバイナリで複数の異なるボード構成を動的切替する運用はできず、ハードウェア構成変更のたびに再ビルドが必要になる。
- **問 4.2 の解答**:
  トークン `DT_N_S_leds_S_led1` はノードパス `/leds/led1`、`_P_gpios` はそのノードの `gpios` プロパティを指している。したがって `/leds/led1` ノードの定義・`status`・`gpios` プロパティの記述（または参照先 phandle）に誤りがある可能性が高い。まず確認すべきビルド生成物は、(1) `build/<target>/zephyr/zephyr.dts`（最終マージ済みツリーで `/leds/led1` がどう解決されたか）と (2) `build/<target>/zephyr/include/generated/zephyr/devicetree_generated.h`（関連マクロが生成されているか）の 2 つ。
- **問 4.3 の解答**:
  ボードごとにノードラベル名（`uart0`, `usart1`, `sci0` 等）や有効なインスタンス数（1 個〜複数個）が異なるため、`DT_NODELABEL()` をドライバ内に書くと特定ボード専用になってしまう。`DT_DRV_COMPAT` と `DT_INST_FOREACH_STATUS_OKAY(fn)` を使えば、同じハードウェアブロック（同じ `compatible`）であれば、ボード側で `status = "okay"` にした個数分だけドライバコード無修正で自動的に `config`/`data`/`struct device` が静的配置される。
- **問 4.4 の解答**:
  DTS の `chosen { zephyr,console = &uart0; };` と `status = "okay";` は「ハードウェア上の UART0 が利用可能であり、ボード既定のコンソール候補であること」を示すにすぎない。本ラボでは [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) で `CONFIG_UART_CONSOLE=n`・`CONFIG_USE_SEGGER_RTT=y`・`CONFIG_RTT_CONSOLE=y` を指定しているため、Kconfig 側で UART コンソールが無効化され、代わりに SEGGER RTT コンソール（`drivers/console/rtt_console.c`）が `printk()` の出力先に選択される。ビルド生成物では `build/ra4e2/zephyr/.config` の `CONFIG_UART_CONSOLE` / `CONFIG_RTT_CONSOLE` と、`build/ra4e2/zephyr/zephyr.map` に `rtt_console` / `SEGGER_RTT_Write` がリンクされていることで確定できる。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- **参照ソース（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）**:
  - [scripts/dts/python-devicetree/src/devicetree/edtlib.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/dts/python-devicetree/src/devicetree/edtlib.py)
  - [scripts/dts/gen_defines.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/dts/gen_defines.py)
  - [include/zephyr/devicetree.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/devicetree.h)
  - [dts/riscv/qemu/virt-riscv.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/riscv/qemu/virt-riscv.dtsi)
  - [boards/arm/mps2/mps2_an521-common.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/boards/arm/mps2/mps2_an521-common.dtsi)
  - リポジトリ内ボード・設定: [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts), [boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi](../../boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi), [boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig](../../boards/renesas/fpb_ra4e2/fpb_ra4e2_defconfig), [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf)
- **検証ステータス**:
  - **ソース確認済み**: 本章のパイプライン構造、マクロ展開規則、`$(dt_compat_enabled,...)` 連動、および 3 ターゲットの DTS 記述は Zephyr v4.3.0 上流ソースおよび本リポジトリ実ファイルに基づきます。
  - **実測引用範囲**: 3 ターゲットのリンク成功・FLASH/RAM 消費量・FPB-RA4E2 の Devicetree 生成と DTC 警告（TRNG ノード由来）は [docs/validation.md](../validation.md) の記録を引用しています。
  - **未実測範囲**: 4.7 節の `grep` 調査レシピの具体的出力ログは、ソース根拠に基づく手順例（今回未実測）です。

---

[前章: 第3章 ブートプロセス徹底解剖 — リセットから main() まで](ch03-boot-process.md) | [目次](README.md) | [次章: 第5章 デバイスモデル・ドライバアーキテクチャと I/O サブシステム](ch05-device-model-drivers.md)
