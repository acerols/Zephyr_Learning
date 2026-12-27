# 第5章 デバイスモデル・ドライバアーキテクチャと I/O サブシステム

## 本章で学ぶこと

第4章では、Devicetree（DTS）とバインディング（YAML）がビルド時に C マクロ（`devicetree_generated.h`）へと展開される仕組みを追跡しました。しかし、マクロの羅列だけでは実行時の周辺機器制御は行えません。本章では、Devicetree の静的記述を「実行時に操作可能なドライバインスタンス（`const struct device`）」へと変換し、アプリケーションから統一された I/O API で制御するための **Zephyr デバイスモデルとドライバアーキテクチャ**を徹底解剖します。

組み込み BSP（Board Support Package）や HAL（Hardware Abstraction Layer）開発者にとって、本章の知識は実務の根幹に直結します。「DTS に `status = "okay"` と書いたのに UART から1文字も出ない」「ドライバの初期化で BusFault が起きる」「実機だけコンソールを SEGGER RTT に切り替えたい」といった現場の課題を、ソースコードとリンカマップのレベルで論理的に切り分けられるようになることが本章の到達目標です。

---

## 5.1 Zephyr デバイスモデルの設計思想

Linux などの汎用 OS に慣れた開発者が Zephyr のドライバコードを読むと、最初に驚くのは「`malloc` がない」「`probe()` の動的マッチングが見当たらない」という点です。Zephyr はフラッシュ容量数十 KiB〜数 MiB、SRAM 数 KiB〜数百 KiB という厳格な資源制約下のマイクロコントローラ（MCU）を主戦場としています。実際、本リポジトリのサンプルアプリケーション（`app/src/main.c`）のリンク結果（[docs/validation.md](../validation.md) 実測値）を見ても、`mps2/an521/cpu0` は RAM 7,400 B、`fpb_ra4e2` は RAM 6,040 B という極めて小さいフットプリントに収まっています。

この省メモリ性と決定論的な起動時間を両立するため、Zephyr は **コンパイル時・リンク時確定（Static Instantiation）** と **ROM / RAM の厳格な分離** を設計思想の中核に据えています。

| 設計観点 | Linux 動的デバイスモデル | Zephyr 静的デバイスモデル（v4.3.0） |
|---|---|---|
| デバイス発見タイミング | 実行時（DTB パース、PCI/USB 列挙、`bus_type.match`） | コンパイル時（DTS → `devicetree_generated.h` → マクロ展開） |
| メモリ確保方式 | 動的確保（`kmalloc` / `devm_kzalloc`） | 静的確保（グローバル変数＋専用リンカセクション配置） |
| `struct device` の配置 | RAM（可変オブジェクト） | **ROM（`const` 不変デスクリプタ）**＋最小限の RAM 状態へ分離 |
| ドライバ結合・検索 | `driver_register()`＋実行時文字列・テーブル照合 | `DEVICE_DT_GET()` によるコンパイル時シンボル直接参照（O(1)） |
| 初期化順序の制御 | 実行時 `EPROBE_DEFER` による再試行 | リンカセクション整列（`init level`＋`init priority`） |
| 着脱・アンロード | ホットプラグ・`rmmod` を標準サポート | 組み込み固定構成が基本（`CONFIG_DEVICE_DEINIT_SUPPORT` は任意） |

また、Zephyr の I/O スタックは以下の 5 層に責務が明確に分離されています。ドライバの不具合を追う際は、常に「今見ているコードはどの層の責務か」を意識してください。

1. **アプリケーション層**（例: [app/src/main.c](../../app/src/main.c)）：`printk()` や `uart_poll_out()`、`gpio_pin_set_dt()` などのサブシステム公開 API を呼び出す。レジスタアドレスやボード固有のピン番号は直接書かない。
2. **サブシステム公開 API 層**（例: `include/zephyr/drivers/uart.h`, `include/zephyr/drivers/gpio.h`）：全ドライバ共通の関数シグネチャ、Vtable 構造体（`struct uart_driver_api` 等）、および `__syscall` ラッパーを定義する。
3. **共通デバイスフレームワーク層**（`include/zephyr/device.h`, `kernel/device.c`, `kernel/init.c`）：`struct device` の型定義、リンカセクション収集マクロ、起動時の自動初期化ループ（`z_sys_init_run_level` → `do_device_init`）、準備完了確認（`device_is_ready`）を担う。
4. **個別デバイスドライバ層**（例: `drivers/serial/uart_ns16550.c`, `drivers/serial/uart_cmsdk_apb.c`, `drivers/serial/uart_renesas_ra_sci.c`, `drivers/console/rtt_console.c`）：特定のハードウェア IP（NS16550、CMSDK APB UART、Renesas SCI 等）のレジスタ操作を実装し、サブシステム Vtable に適合させる。
5. **SoC / ボード定義層**（`dts/`, `soc/`, `boards/`）：どのアドレスに、どの割込み番号・クロック・ピン設定（`pinctrl`）でデバイスが存在するかを DTS / Kconfig で宣言する。

---

## 5.2 `struct device` の完全解剖

Zephyr におけるすべてのデバイスインスタンスは、[`include/zephyr/device.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/device.h) に定義される **`const struct device`** によって表現されます（ソース確認済み：Zephyr v4.3.0）。最も重要なポイントは、**`struct device` 本体自体は `const` として ROM（Flash）に配置され、実行時に書き換わる領域だけをポインタ経由で RAM へ切り出している**ことです。

### 主要メンバの役割と配置領域

| メンバ名 | 型 | 配置先 | 役割と技術的意味 |
|---|---|---|---|
| `name` | `const char *` | ROM (`.rodata`) | デバイスの識別名文字列（例: `"serial@10000000"`）。`device_get_binding()` やログ・シェル表示で使用。 |
| `config` | `const void *` | ROM (`.rodata`) | インスタンス固有の不変設定構造体へのポインタ（MMIO ベースアドレス、割込み設定関数、クロック指定、`pinctrl` 設定、初期ボーレート等）。 |
| `api` | `const void *` | ROM (`.rodata`) | サブシステム共通の関数ポインタテーブル（Vtable、`const struct uart_driver_api *` 等）。同一ドライバの複数インスタンス（UART0/UART1 等）で 1 つの Vtable を共有可能。 |
| `state` | `struct device_state *` | **RAM** (`.bss`/`.data`) | カーネルが管理する最小限の初期化状態構造体。`uint8_t init_res`（`init` が非ゼロを返した場合の正のエラーコード、`UINT8_MAX` で飽和。成功時・未実行時は 0）と `bool initialized : 1`（初期化成功フラグ。`do_device_init()` で `rc == 0` のときにのみ `true`、失敗時は `false` のまま維持）を保持。 |
| `data` | `void *` | **RAM** (`.bss`/`.data`) | ドライバ固有の可変ランタイム状態構造体へのポインタ（現在ボーレート、送受信コールバック、FIFO/リングバッファ、同期プリミティブ等）。状態を持たないデバイスでは `NULL` も許容。 |
| `ops` | `struct device_ops` | ROM (構造体埋込) | デバイス自体のライフサイクル操作。`int (*init)(const struct device *dev)` を保持し、`CONFIG_DEVICE_DEINIT_SUPPORT=y` の場合は `int (*deinit)(const struct device *dev)` も含む。 |
| `flags` | `device_flags_t` | ROM (構造体埋込) | デバイスの動作属性ビットフラグ（例: `DEVICE_FLAG_INIT_DEFERRED` が立つと起動時の自動初期化をスキップし、後段で明示的に `device_init()` を呼ぶまで未初期化のまま維持）。 |
| `deps` | `const device_handle_t *` | ROM (`.rodata`) | `CONFIG_DEVICE_DEPS=y` 時に有効。Devicetree の依存グラフ（親バス、クロック、割込みコントローラ等）から自動生成される依存デバイスハンドル配列。電源管理（PM）順序制御や `device_required_foreach()` に利用。 |

> **補足（Kconfig 条件付きメンバ）**: `CONFIG_PM_DEVICE=y` 有効時にはデバイス電源管理用の `struct pm_device_base *pm_base`、`CONFIG_DEVICE_DT_METADATA=y` 有効時には Devicetree メタデータ参照用の `const struct device_dt_metadata *dt_meta` が `struct device` に追加されます。不要な機能を Kconfig で無効化すれば、`struct device` のサイズ自体が自動的に縮小されます。

### ROM と RAM のポインタ関係（ASCII メモリレイアウト図）

同じドライバ（例: `uart_ns16550`）で 2 つのインスタンス（UART0 と UART1）が存在する場合のメモリ配置イメージを以下に示します。ROM 側の `api` テーブルは両インスタンスで共有され、RAM を消費するのは `device_state`（通常 2 バイト程度）と `data` のみです。

```text
+=======================================================================+
|  ROM / Flash 領域 (.rodata / iterable device セクション) ── 書換不可  |
+=======================================================================+
|                                                                       |
|  __device_start                                                       |
|  +---------------------------------+                                  |
|  | __device_dts_ord_12 (UART0)     |                                  |
|  |   .name   -----------------------+---> "serial@10000000" (.rodata) |
|  |   .config -----------------------+---> uart0_cfg { base=0x10000000,|
|  |   .api    ------------------+    |       irq_cfg_fn, clk_freq }    |
|  |   .ops    = { uart_init }   |    |                                 |
|  |   .flags  = 0               |    |                                 |
|  |   .state  ==================+====+========================+        |
|  |   .data   ==================+====+=============+          |        |
|  +-----------------------------+----+             |          |        |
|                                |                  |          |        |
|  +-----------------------------+----+             |          |        |
|  | __device_dts_ord_13 (UART1) |    |             |          |        |
|  |   .api    ------------------+    |             |          |        |
|  |   .config -----------------------+---> uart1_cfg { base=... }      |
|  |   .state  ==================+====+========================+====+   |
|  |   .data   ==================+====+=============+====+     |    |   |
|  +-----------------------------+----+             |    |     |    |   |
|  __device_end                  |                  |    |     |    |   |
|                                v                  |    |     |    |   |
|  +--------------------------------------+         |    |     |    |   |
|  | uart_ns16550_driver_api (共有Vtable)  |         |    |     |    |   |
|  |   .poll_in  = &uart_ns16550_poll_in  |         |    |     |    |   |
|  |   .poll_out = &uart_ns16550_poll_out |         |    |     |    |   |
|  |   .err_check = &...                  |         |    |     |    |   |
|  +--------------------------------------+         |    |     |    |   |
+===================================================|====|=====|====|===+
                                                    |    |     |    |
+===================================================v====v=====v====v===+
|  RAM / SRAM 領域 (.bss / .data)  ── 実行時可変状態のみ配置             |
+=======================================================================+
|  uart0_data { baud=115200, cb=NULL, ... }  <------+    |     |    |   |
|  uart1_data { baud=115200, cb=NULL, ... }  <-----------+     |    |   |
|  __devstate_dts_ord_12 { init_res=0, initialized=1 } <-------+    |   |
|  __devstate_dts_ord_13 { init_res=0, initialized=1 } <------------+   |
+=======================================================================+
```

このように「不変情報（ROM）から可変情報（RAM）への一方向ポインタ参照」を徹底することで、RAM 消費量を最小限に抑えつつ、MPU/PMP による `.rodata` の書き込み保護とも自然に整合します。

---

## 5.3 ドライバインスタンス生成とライフサイクル

Devicetree ノードから `struct device` が生成され、起動時に初期化され、アプリケーションから安全に利用されるまでのライフサイクルは、**コンパイル時・リンク時**と**実行時**の 2 フェーズに分けて理解する必要があります。

### コンパイル時・リンク時の仕組み

ドライバソースコードの末尾では、一般に次のようなイディオムを使って Devicetree で `status = "okay"` になっている全インスタンス分の構造体を自動展開します。

```c
#define DT_DRV_COMPAT ns16550

#define UART_NS16550_INIT(inst)                                                \
    static const struct uart_ns16550_dev_config uart_cfg_##inst = { ... };     \
    static struct uart_ns16550_dev_data uart_data_##inst = { ... };            \
    DEVICE_DT_INST_DEFINE(inst,                                                \
                          uart_ns16550_init,                                   \
                          NULL,                                                \
                          &uart_data_##inst,                                   \
                          &uart_cfg_##inst,                                    \
                          PRE_KERNEL_1,                                        \
                          CONFIG_SERIAL_INIT_PRIORITY,                         \
                          &uart_ns16550_driver_api);

DT_INST_FOREACH_STATUS_OKAY(UART_NS16550_INIT)
```

ここで `DEVICE_DT_INST_DEFINE(inst, ...)` は内部で `DEVICE_DT_DEFINE(DT_DRV_INST(inst), ...)` を展開し、さらに以下の 3 つの静的オブジェクトを生成します（`include/zephyr/device.h`）。

1. **状態変数（RAM）**: `struct device_state __devstate_dts_ord_<N>`（`<N>` は Devicetree 全体のノード通し番号である ordinal 番号）。
2. **デバイス本体（ROM）**: `const struct device __device_dts_ord_<N>`。`Z_DEVICE_SECTION_NAME` マクロが展開する専用 iterable セクション（構成に応じて `._device.static.*` 等）へ配置され、リンカスクリプトによって `__device_start` 〜 `__device_end` の連続配列として集約されます。
3. **初期化エントリ（ROM）**: `const struct init_entry __init___device_dts_ord_<N>`。`init_fn` ではなく `entry.dev = &__device_dts_ord_<N>` を保持し、`Z_INIT_ENTRY_SECTION` マクロにより `.z_init_<LEVEL>_P_<prio>_SUB_<sub_prio>_` 形式のセクションへ配置されます（第2章・第3章参照。構成ごとの正確なセクション名はリンク後の `zephyr.map` で直接確認できます）。リンカはセクション名を辞書順にソートするため、`level` と `prio` の数値（00〜99）に従った厳密な配列がリンク時に確定します。

アプリケーションや他ドライバが `const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(uart0));` と書くと、プリプロセッサがコンパイル時に `(&__device_dts_ord_<N>)` へ直接置換します。実行時の文字列比較やリンクリスト探索は一切発生しません。

### 実行時の初期化シーケンス

リセット後に `z_cstart()`（[`kernel/init.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c)）へ到達すると、以下の手順でデバイスが段階的に初期化されます。

```mermaid
flowchart TD
    A["コンパイル時: DEVICE_DT_INST_DEFINE"] --> B["リンク時: __device_start..__device_end と __init_* 配列を整列配置"]
    B --> C["実行時 z_cstart: INIT_LEVEL_EARLY 実行 (.bss ゼロクリアで device_state は 0 初期化済み)"]
    C --> D["arch_kernel_init / z_dummy_thread_init"]
    D --> E["z_device_state_init (各 dev へ k_object_init を実行)"]
    E --> F["z_sys_init_run_level (PRE_KERNEL_1 / PRE_KERNEL_2)"]
    F --> G{"DEVICE_FLAG_INIT_DEFERRED が立っているか (kernel/init.c)"}
    G -- "はい" --> H["起動時スキップ (後で device_init を明示呼出し)"]
    G -- "いいえ" --> I["do_device_init (kernel/device.c)"]
    I --> J{"dev->ops.init != NULL か"}
    J -- "はい" --> K["rc = dev->ops.init (dev)"]
    J -- "いいえ" --> L["rc = 0"]
    K --> M{"rc == 0 か"}
    L --> M
    M -- "はい (成功)" --> N["state->initialized = true を設定"]
    M -- "いいえ (失敗)" --> O["state->init_res に正のエラーコード記録 (UINT8_MAX 飽和) / initialized は false のまま"]
    N --> P["prepare_multithreading -> bg_thread_main"]
    O --> P
    H --> P
    P --> Q["z_sys_init_run_level (POST_KERNEL / APPLICATION)"]
    Q --> R["main スレッド: device_is_ready (dev) で利用可否を検査"]
```

`z_cstart()` では、まず `INIT_LEVEL_EARLY` を実行し、`arch_kernel_init()` および `z_dummy_thread_init()` を経て `z_device_state_init()` を呼び出します。各デバイスの `struct device_state` は `.bss` 領域に置かれているため C ランタイム起動時の `.bss` ゼロクリアの時点で既に `initialized = false`, `init_res = 0` に初期化されており、`z_device_state_init()` は主にカーネルオブジェクト管理用の `k_object_init(dev)` 登録を行います。続いて `z_sys_init_run_level()`（`kernel/init.c`）が `PRE_KERNEL_1` / `PRE_KERNEL_2` の各エントリを走査し、`DEVICE_FLAG_INIT_DEFERRED` が立っているデバイスは `do_device_init()` を呼ぶ前に起動時自動初期化をスキップします。

[`kernel/device.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/device.c) の `do_device_init(const struct device *dev)` は、`dev->ops.init(dev)` を実行した結果が **`rc == 0`（成功）のときにのみ `dev->state->initialized = true` を設定**します。一方、`rc != 0`（例: `-EIO`, `-EINVAL`, `-ENODEV`）が返った場合でもシステム全体を即座にはパニックさせず、`dev->state->init_res` に正のエラーコード（絶対値を `UINT8_MAX` で飽和）を記録し、**`dev->state->initialized` は `false` のまま**次のデバイスへ進みます。

そして利用側が呼ぶ `device_is_ready(dev)` は、次の 3 条件をすべて満たすときだけ `true` を返します。

- `dev != NULL` である
- `dev->state->initialized == true` である（未初期化、`DEFERRED` 待機中、または初期化失敗のいずれでもない）
- `dev->state->init_res == 0U` である（初期化関数がエラーを記録していない）

### Init Level と Init Priority の設計ルール

リンカが並べる `init level` には実行環境の制約が対応しています。ドライバ設計時は依存関係を満たす正しいレベルと優先度（0〜99、数値が小さいほど先に実行）を選定しなければなりません。

| Init Level | 実行コンテキスト（第3章参照） | 利用可能なカーネル機能 | 代表的な配置対象 |
|---|---|---|---|
| `EARLY` | シングル実行（`z_cstart` 初期） | 極最小限（マルチスレッド前・割込み前） | SoC 初期バス設定・超早期フック |
| `PRE_KERNEL_1` | シングル実行（`EARLY` 完了後・割込み未開始） | 同期オブジェクト不可・ブロッキング不可 | クロック制御、Pinctrl、割込みコントローラ（PLIC/NVIC）、システムコンソール UART |
| `PRE_KERNEL_2` | シングル実行（`PRE_KERNEL_1` 完了後） | 同期オブジェクト不可・ブロッキング不可 | システムタイマ（SysTick / RISC-V Machine Timer）、`PRE_KERNEL_1` デバイス依存の周辺機器 |
| `POST_KERNEL` | `main` スレッドコンテキスト（マルチスレッド開始後） | `k_mutex` / `k_sem` / `k_sleep` / 割込みすべて利用可 | I2C/SPI バス上の外部センサ、DMA 駆動ドライバ、ネットワーク、ファイルシステム |
| `APPLICATION` | `main` スレッドコンテキスト（`POST_KERNEL` 完了後） | 全カーネル機能利用可 | アプリケーション固有の初期化・サブシステム起動 |

> **設計の鉄則**: 例えば I2C 接続の加速度センサドライバは、初期化中に I2C バスへ通信し完了割込みを `k_sem_take()` で待ちます。このようなドライバを誤って `PRE_KERNEL_2` に置くと、スケジューラ起動前かつ割込み未稼働の状態でブロックしようとして即座にハングまたはアサート失敗を起こします。バス通信やスリープを伴うドライバは必ず `POST_KERNEL`（かつ親バスコントローラより大きい優先度数値）に配置します。

---

## 5.4 サブシステム共通 API（Vtable パターン）と `__syscall` ラッパー

アプリケーションコードは `uart_ns16550_poll_out()` のようなドライバ固有関数を直接呼び出しません。代わりにサブシステム共通 API である `uart_poll_out(dev, c)` や `gpio_pin_configure_dt(&led, GPIO_OUTPUT_ACTIVE)` を呼び出します。

### Vtable パターンによる多態性の実現

C 言語でオブジェクト指向のインターフェースを実現する古典的かつ最速の手法が **Vtable（関数ポインタテーブル）パターン**です。`include/zephyr/drivers/uart.h` では `__subsystem struct uart_driver_api` が次のように定義されています（抜粋・概念構成）。

```c
__subsystem struct uart_driver_api {
    int (*poll_in)(const struct device *dev, unsigned char *p_char);
    void (*poll_out)(const struct device *dev, unsigned char out_char);
    int (*err_check)(const struct device *dev);
    /* CONFIG_UART_USE_RUNTIME_CONFIGURE / CONFIG_UART_INTERRUPT_DRIVEN 用の関数ポインタ群 */
};
```

各 UART ドライバは自前の関数群を `static DEVICE_API(uart, ...)`（v4.3.0 の推奨マクロ。旧来の `static const struct uart_driver_api` をラップし型・リンカ配置を統一）として ROM に定義し、`struct device` の `.api` メンバへ渡します。

共通 API 側の実体（`z_impl_uart_poll_out`）は極めて単純です。

```c
static inline void z_impl_uart_poll_out(const struct device *dev,
                                        unsigned char out_char)
{
    const struct uart_driver_api *api =
        (const struct uart_driver_api *)dev->api;

    api->poll_out(dev, out_char);
}
```

同様に GPIO サブシステムの `gpio_pin_configure_dt(const struct gpio_dt_spec *spec, gpio_flags_t extra_flags)` は、Devicetree から生成された `struct gpio_dt_spec`（`port` デバイスポインタ、`pin` 番号、`dt_flags` である `GPIO_ACTIVE_LOW` や `GPIO_PULL_UP` を保持）を受け取り、`dt_flags | extra_flags` を合成してから `gpio_pin_configure(spec->port, spec->pin, ...)` 経由で `api->pin_configure()` を呼び出します。これにより、Active-High / Active-Low の回路差がボードの DTS 側に完全に吸収されます。

### `__syscall` によるビルド構成別のゼロコスト最適化とユーザスペース分離

Zephyr の多くのドライバ API 宣言には `__syscall` という修飾子が付いています（例: `__syscall void uart_poll_out(const struct device *dev, unsigned char out_char);`）。ビルド時に `scripts/build/gen_syscalls.py` がヘッダを解析し、各 API に対応するラッパー関数を `include/generated/zephyr/syscalls/uart.h` へ自動生成します。

- **`CONFIG_USERSPACE=n` の場合（本リポジトリの既定構成）**:
  自動生成される `uart_poll_out()` は、単なる `static inline` ラッパーとして `z_impl_uart_poll_out(dev, out_char)` を直接呼び出すだけに展開されます。最適化有効時には追加の関数呼出しフレームすら消滅し、「`dev->api` をロードして間接分岐（`blx`/`jalr`）する」という最小限のオーバーヘッド（ゼロコスト抽象化）になります。
- **`CONFIG_USERSPACE=y` の場合（第11章で詳述）**:
  生成されたラッパー内で `z_syscall_trap()` 判定が入ります。特権（カーネル）スレッドからの呼出しならそのまま `z_impl_uart_poll_out()` へ進みますが、非特権（ユーザ）スレッドからの呼出しの場合は `arch_syscall_invoke2()` を通じてシステムコール命令（Cortex-M33 では `SVC`、RV64 では `ECALL`）を発行します。カーネル側ではまず検証関数 `z_vrfy_uart_poll_out()` が呼び出され、`K_OOPS(K_SYSCALL_DRIVER_UART(dev, poll_out))` によって「引数 `dev` が正当な UART デバイスオブジェクトであり、このスレッドにアクセス権限が付与されているか」を検査してから `z_impl_uart_poll_out()` を実行します。

同じアプリケーションソースコードのまま、Kconfig 1 つで「極限の軽量直結実行」と「MPU/PMP による特権分離実行」を切り替えられる点が Zephyr デバイスモデルの強みです。

---

## 5.5 周辺リソース統合：Pinctrl・クロック・割込み・MMIO バリア

現実の MCU ペリフェラルは、UART 自身のレジスタを設定するだけでは動作しません。ピン多重化、クロック供給、割込みコントローラへの接続、そして安全な MMIO アクセスという 4 つの周辺リソースを統合する必要があります。

### 1. Pinctrl（ピン多重化と電気的特性の抽象化）

SoC の物理ピンは GPIO・UART・SPI・I2C などで共有されています。Zephyr では `pinctrl` サブシステムにより、ボードの DTSI（例: [boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi](../../boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi)）にピン割当を宣言します。

```dts
&pinctrl {
    sci0_default: sci0_default {
        group1 {
            /* SCI0 TX: P411, RX: P410 (J-Link virtual COM). */
            psels = <RA_PSEL(RA_PSEL_SCI_0, 4, 11)>,
                    <RA_PSEL(RA_PSEL_SCI_0, 4, 10)>;
        };
    };
};
```

ドライバ側では `PINCTRL_DT_INST_DEFINE(inst)` で設定配列を ROM に生成し、`init` 関数内で `pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT)` を呼び出します。これにより、ドライバコードに特定ボードのピン番号をハードコードせずに済みます。

### 2. クロック制御（`clock_control`）

多くの実機 MCU（Renesas RA4E2 や STM32 等）では、消費電力削減のためリセット直後は周辺機器のクロックがゲート停止（Module Stop）されています。クロック未供給の状態でペリフェラルレジスタへアクセスすると、値が書き込めないばかりか BusFault が発生することもあります。ドライバは `config` に保持したクロックデバイスに対し、`clock_control_on(cfg->clock_dev, cfg->clock_subsys)` でクロック供給を開始し、`clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys, &rate)` で実動作周波数（RA4E2 では内蔵 20 MHz HOCO＋PLL 200 MHz から分周された周辺クロック）を取得してボーレート分周レジスタを算出します。

### 3. 割込み接続（`IRQ_CONNECT` と `DT_INST_IRQN`）

割込み駆動 UART やタイマドライバは、Devicetree の `interrupts` プロパティから割込み番号（`DT_INST_IRQN(inst)`）と優先度（`DT_INST_IRQ(inst, priority)`）をコンパイル時に取得します。典型的にはインスタンスごとの静的設定関数 `irq_config_func` 内で以下を実行します。

- `IRQ_CONNECT(irq_p, priority_p, isr_p, isr_param_p, flags_p)`: 責務は 2 段階に分かれます。**コンパイル時・リンク時**には割込み登録メタデータを専用セクション（`.intList`）へ出力し、ビルドツール `gen_isr_tables.py` がソフトウェア割込みテーブル（`_sw_isr_table`）へハンドラ関数と引数（`DEVICE_DT_INST_GET(inst)`）を静的配置します。一方、**実行時**には展開された構成コードが割込みコントローラ（NVIC/PLIC）に対して割込み優先度およびトリガフラグを設定します。
- `irq_enable(DT_INST_IRQN(inst))`: 実行時に割込みコントローラ（NVIC の `ISER` や PLIC の Enable レジスタ）で該当割込みラインを許可します。

割込みコントローラの詳細なハードウェア機構は第6章で徹底解説します。

### 4. MMIO レジスタアクセス（`sys_read32` / `sys_write32`）とメモリバリア

メモリマップド I/O（MMIO）レジスタへのアクセスには、単なるポインタ逆参照ではなく `include/zephyr/sys/sys_io.h` が提供する `sys_read32(addr)` / `sys_write32(data, addr)`（および 8/16 bit 版）を使用します。内部では `volatile` 修飾によるコンパイラのキャッシュ・削除抑止が行われます。

さらに、現代のアウトオブオーダバスやライトバッファを持つ CPU（Cortex-M33 や RV64）では、**コンパイラ順序だけでなくハードウェア実行順序の保証（メモリバリア）**が不可欠です。例えば、ISR の末尾で周辺機器の割込みステータスフラグをクリアする `sys_write32()` を発行した直後に割込みから復帰すると、ライトバッファに溜まった書込みが周辺機器に到達する前に CPU が復帰し、同じ割込みが二重発生する（Spurious Interrupt）ことがあります。これを防ぐため、重要箇所では `barrier_dsync_fence_full()`（Cortex-M33 では `DSB`、RV64 では `fence iorw, iorw`）や、クリア直後のダミーリードによって書込み完了を同期します。

---

## 5.6 3ターゲットの UART / コンソール / SEGGER RTT 徹底比較

本リポジトリが対象とする 3 つのターゲット（RV64 QEMU、Cortex-M33 QEMU、FPB-RA4E2 実機）は、すべて同一のアプリケーション [`app/src/main.c`](../../app/src/main.c) で `printk()` を呼び出していますが、その背後で動く UART ハードウェア・ドライバ・コンソール出力経路は大きく異なります。

### 3ターゲット比較表（Zephyr v4.3.0 ソース確認済み）

| 比較項目 | RV64 QEMU (`qemu_riscv64`) | Cortex-M33 QEMU (`mps2/an521/cpu0`) | Cortex-M33 実機 (`fpb_ra4e2`) |
|---|---|---|---|
| UART IP | NS16550 互換 | Arm CMSDK APB UART | Renesas RA SCI0 |
| ドライバソース | `drivers/serial/uart_ns16550.c` | `drivers/serial/uart_cmsdk_apb.c` | `drivers/serial/uart_renesas_ra_sci.c` |
| ボード DTS / DTSI | `dts/riscv/qemu/virt-riscv.dtsi` | `boards/arm/mps2/mps2_an521-common.dtsi` | [fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) |
| DTS の `chosen` | `zephyr,console = &uart0` | `zephyr,console = &uart0` | `zephyr,console = &uart0`（SCI0 配下） |
| 本 lab の有効コンソール | **UART コンソール** | **UART コンソール** | **SEGGER RTT コンソール** |
| コンソール切替元 | `app/prj.conf` 既定 | `app/prj.conf` 既定 | [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf) で上書き |
| 実機ピン / 物理経路 | QEMU 標準出力へ仮想接続 | QEMU 標準出力へ仮想接続 | SWD 経由 RAM 読取り（UART ピン不使用） |

### `printk()` から UART / SEGGER RTT への処理フロー

`printk()`（[`lib/os/printk.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/printk.c)）は `printf` よりも軽量で、ISR や起動初期（`PRE_KERNEL_1` 以降）からも呼び出せるカーネル標準出力 API です。内部では `vprintk()` が書式文字列を 1 文字ずつ展開し、コンソールバックエンドが `__printk_hook_install()` で登録した出力フック関数（`_char_out`）を呼び出します（※ `CONFIG_LOG_PRINTK=y` の場合はロギングサブシステム側へ分岐します。本リポジトリでは無効のため直接フック経路を通ります）。

```mermaid
flowchart TD
    A["app/src/main.c: printk"] --> B["lib/os/printk.c: vprintk"]
    B --> C["char_out -> _char_out 関数ポインタ"]
    C -- "QEMU RV64 / M33 (CONFIG_UART_CONSOLE=y)" --> D["drivers/console/uart_console.c: console_out"]
    D --> E["uart_poll_out (Vtable 経由ディスパッチ)"]
    E -- "RV64 QEMU" --> F["uart_ns16550_poll_out -> MMIO THR 書込"]
    E -- "M33 QEMU" --> G["uart_cmsdk_apb_poll_out -> MMIO DATA 書込"]
    C -- "FPB-RA4E2 (CONFIG_RTT_CONSOLE=y)" --> H["drivers/console/rtt_console.c: rtt_console_out"]
    H --> I["SEGGER_RTT_Write (0, &c, 1)"]
    I --> J["SRAM 上の _SEGGER_RTT 制御ブロック & 4KiB バッファ"]
    J --> K["J-Link SWD デバッグプローブ -> TCP 19021 -> HIL"]
```

### `app/boards/fpb_ra4e2.conf` によるコンソール切替メカニズム

注目すべきは、[`boards/renesas/fpb_ra4e2/fpb_ra4e2.dts`](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) の `chosen` ノードに `zephyr,console = &uart0;` が書かれており、さらにボード既定の `fpb_ra4e2_defconfig` にも `CONFIG_UART_CONSOLE=y` が含まれているにもかかわらず、本リポジトリの実機ビルドでは `printk()` が UART ではなく SEGGER RTT へ出力される点です。

これは、CMake の Kconfig マージ順序において **`app/boards/<board>.conf` が `board_defconfig` および `app/prj.conf` の後に適用され、値を上書きする**ためです。[`app/boards/fpb_ra4e2.conf`](../../app/boards/fpb_ra4e2.conf) の中身を確認しましょう。

```ini
CONFIG_UART_CONSOLE=n
CONFIG_USE_SEGGER_RTT=y
CONFIG_RTT_CONSOLE=y
CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096
CONFIG_SEGGER_RTT_SECTION_NONE=y
CONFIG_SEGGER_RTT_INIT_MODE_ALWAYS=y
```

各オプションの役割は以下の通りです。

- `CONFIG_UART_CONSOLE=n`: `drivers/console/uart_console.c` のビルドと `__printk_hook_install` 登録を無効化します。DTS に `chosen { zephyr,console = &uart0; }` が残っていても、Kconfig が無効なら UART コンソールは接続されません。
- `CONFIG_USE_SEGGER_RTT=y` / `CONFIG_RTT_CONSOLE=y`: SEGGER RTT ライブラリと `drivers/console/rtt_console.c` を有効化し、`rtt_console_out()` を `printk` フックへ登録します。
- `CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=4096`: ターゲット→ホスト方向（Channel 0）のリングバッファを 4 KiB に拡張し、起動直後のバナーや連続ログの取りこぼしを抑えます。
- `CONFIG_SEGGER_RTT_SECTION_NONE=y`: RTT 制御ブロック（`_SEGGER_RTT`）を専用セクションではなく通常の RAM セクションへ配置します。
- `CONFIG_SEGGER_RTT_INIT_MODE_ALWAYS=y`: 起動時に必ず RTT 制御ブロックを初期化し、リセット前の RAM 残骸による誤認識を防ぎます。

SEGGER RTT は UART と異なりボーレート設定や TX/RX 物理配線が不要で、デバッグ用の SWD 2 線だけで高速にログを回収できます（[docs/05-hil-rtt.md](../05-hil-rtt.md) 参照）。一方でホスト側が読み出す速度を上回って 4 KiB バッファが満杯になると、既定の非ブロッキングモード（`NO_BLOCK_SKIP` 等）では新規文字が破棄される点に注意が必要です。

---

## 5.7 BSP エンジニアのためのドライバ設計パターンと落とし穴

実務の BSP 開発・ボード立ち上げで頻発する 4 つの典型的な落とし穴と対策を整理します。

### 落とし穴 1：`device_is_ready()` の確認漏れ

`DEVICE_DT_GET()` はリンク時に確定した有効な非 NULL ポインタを常に返します。そのため、`if (dev != NULL)` だけのチェックでは「初期化関数が `-EIO` や `-ENODEV` で失敗したデバイス」を素通りしてしまいます。初期化失敗後のデバイスに対して `api` 関数を呼ぶと、未設定のレジスタや未初期化のミューテックスに触れて未定義動作やクラッシュを引き起こします。**利用前には必ず `if (!device_is_ready(dev))` を検査する**のが鉄則です。

### 落とし穴 2：Init Priority 逆転によるクロック・バス未初期化アクセス

新しいボードで独自ドライバを追加した際、クロックドライバや `pinctrl`、親バス（I2C/SPI コントローラ）よりも早い `init level` / 小さい `init priority` で子ドライバが実行されると、電源・クロック未投入のペリフェラルへアクセスして即座に BusFault（Cortex-M33）や Load/Store Access Fault（RV64）が発生します。対策として、親デバイスと子デバイスの `CONFIG_*_INIT_PRIORITY` を `.config` で確認し、さらに `zephyr.map` の `.z_init_*` セクション順序を目視検証してください。

### 落とし穴 3：ISR からのブロッキング API 呼出し

UART 受信 ISR や GPIO 割込みコールバックの中から、内部で `k_mutex_lock(..., K_FOREVER)` や `k_sleep()` を呼ぶドライバ API（例：同期 I2C 転送 `i2c_write()`）を呼び出すと、ISR コンテキストはスケジューリング待機主体になれないため、`CONFIG_ASSERT=y` 環境では即座にカーネルアサート失敗（`!k_is_in_isr()` 等）で停止します。ISR 内ではフラグ設定、`k_sem_give()`、`k_msgq_put(..., K_NO_WAIT)`、または `k_work_submit()` に留め、実際の重い I/O 処理はワーカースレッド（ボトムハーフ）へ委譲してください。

### 落とし穴 4：RTT バッファ溢れと UART ボーレート不一致

- **RTT バッファ溢れ**: ホスト側 J-Link が未接続、または大量の `printk` を短時間に吐き出した場合、4 KiB のアップバッファから溢れたログは静かに欠落します。「RTT ログに文字列がない＝そのコードに未到達」と早合点せず、ブレークポイントやカウンタ変数と併用して切り分けます。
- **UART の文字化け・無出力**: DTS の `current-speed = <115200>` が正しくても、①実クロック周波数（HOCO/PLL 分周比）と DTS 記述の不一致、②`pinctrl-0` のピン割当漏れ、③`CONFIG_UART_CONSOLE=n` で別バックエンド（RTT 等）に奪われている、の 3 点を確認してください。

---

## 5.8 GDB・`zephyr.map` によるデバイス初期化観察レシピ

> **検証ステータス注記**: 以下の手順および出力の解説は、Zephyr v4.3.0 のソースコードと本リポジトリの構成（`app/prj.conf`, `app/boards/fpb_ra4e2.conf`）に基づく**ソース根拠の観察レシピ・予測動作（今回未実測）**です。実機や QEMU でのビルド・実行時には、実際のシンボルアドレスがコンパイラや構成により変化します。

### レシピ 1：`.config` と `zephyr.map` で有効ドライバと初期化順序を確定する

「ソースツリーにファイルがあるから使われているはず」という推測は禁物です。3 ターゲットをビルド（`./scripts/lab.sh build rv64` 等）した後、以下で実際にリンクされたドライバと `init` エントリを確認します。

```bash
for t in rv64 cm33 ra4e2; do
    echo "=== $t ==="
    grep -E 'CONFIG_(UART_CONSOLE|RTT_CONSOLE|USE_SEGGER_RTT|LOG_PRINTK|SERIAL)=' \
        "build/$t/zephyr/.config"
    grep -E 'uart_ns16550|uart_cmsdk_apb|uart_renesas_ra_sci|rtt_console|SEGGER_RTT' \
        "build/$t/zephyr/zephyr.map" | head -n 20
done
```

- **予測される結果**: `rv64` では `uart_ns16550` と `uart_console`、`cm33` では `uart_cmsdk_apb` と `uart_console`、`ra4e2` では `rtt_console` と `_SEGGER_RTT` がリンクされ、`CONFIG_UART_CONSOLE` は `ra4e2` のみ未設定（`# CONFIG_UART_CONSOLE is not set`）になります。
- さらに `grep -E '__init_|__device_dts_ord_' build/cm33/zephyr/zephyr.map` を実行すると、リンカが並べた初期化エントリの実行順そのものをアドレス昇順で確認できます。

### レシピ 2：GDB で `do_device_init` の実行前後の `struct device` を観察する

QEMU デバッグサーバを起動（`./scripts/lab.sh debugserver cm33` または `rv64`）し、別ターミナルから `./scripts/lab.sh gdb cm33`（または `rv64`）で接続します。接続直後（`main` に到達する前）に以下を実行します。

```gdb
break do_device_init
continue
# デバイス名と初期化前の state を確認
p dev->name
p *dev->state
p dev->ops.init
# init 関数を抜けて戻り値と state の変化を確認
finish
p *dev->state
```

- **予測される Before/After 状態変化**:
  - **Before（`do_device_init` 入口）**: `dev->state->initialized == 0`、`dev->state->init_res == 0`。`dev->ops.init` には `uart_cmsdk_apb_init` や `uart_ns16550_init` などの個別ドライバ関数アドレスが入っている。
  - **After（`finish` 実行後）**: 初期化成功（`rc == 0`）なら `dev->state->initialized == 1`、`dev->state->init_res == 0` へ遷移する。失敗（`rc != 0`）時は `dev->state->init_res` に非ゼロの正のエラーコード（`UINT8_MAX` で飽和）が格納され、`dev->state->initialized` は `0`（`false`）のまま維持される。

### レシピ 3：`printk()` からコンソール出力フックへの到達を確認する

`main` に到達した後、`break console_out`（QEMU ターゲット）を設定して `continue` します。`bt` を実行すると、`main()` → `printk()` → `vprintk()` → `char_out()` → `console_out()` → `uart_poll_out()` のコールスタックを 1 文字出力の瞬間に確認できます（1 文字ごとに停止するため、確認後は直ちに `delete` でブレークポイントを解除してください）。

---

## 5.9 章末演習問題

### 問題 1（ROM/RAM 分離と `struct device`）
Zephyr の `const struct device` が `state` と `data` を別構造体へのポインタとして分離している理由を、メモリ配置（ROM/RAM）および複数インスタンス時のフットプリントの観点から説明してください。

### 問題 2（`DEVICE_DT_GET` と `device_is_ready`）
次のアプリケーションコードには重大なバグが潜んでいます。問題点と正しい修正方法を答えてください。

```c
const struct device *uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
if (uart == NULL) {
    return -ENODEV;
}
uart_poll_out(uart, 'A');
```

### 問題 3（コンソール切替のトラブルシューティング）
FPB-RA4E2 実機向けに `fpb_ra4e2.dts` の `chosen { zephyr,console = &uart0; }` を確認し、J-Link の仮想 COM ポート（SCI0: P411/P410）をシリアルターミナルで開いたところ、起動ログが一切表示されませんでした。本リポジトリの構成を踏まえ、確認すべき項目を優先順に 3 つ以上挙げてください。

### 問題 4（Init Level の選定）
SPI バス経由で外部フラッシュメモリと通信し、初期化時に JEDEC ID を読み出すドライバを作成します。SPI ドライバは転送完了を割込みとセマフォで待機する実装です。この外部フラッシュドライバの `DEVICE_DT_INST_DEFINE()` に指定すべき `init level` は `PRE_KERNEL_2` と `POST_KERNEL` のどちらが適切か、理由とともに答えてください。

---

### 解答・解説

- **解答 1**: `struct device` 本体（`name`, `config`, `api`, `ops`, `flags`, `deps`）は実行時に変化しないため、`const` として安価で大容量な ROM（Flash）に配置できます。実行時に書き換わる `state`（初期化成否）と `data`（ランタイム状態）だけをポインタ経由で RAM へ切り出すことで、貴重な SRAM 消費を最小限に抑えます。さらに、同一ドライバの複数インスタンスは ROM 上の 1 つの `api`（Vtable）を共有できるため、インスタンス追加時の ROM 増加も抑えられます。
- **解答 2**: `DEVICE_DT_GET()` はコンパイル時に静的デバイス構造体のアドレス（`&__device_dts_ord_<N>`）へ展開されるため、`uart == NULL` になることはありません。たとえ起動時の `do_device_init()` で初期化関数がエラーを返していても `NULL` チェックを通過してしまい、未初期化デバイスへアクセスしてしまいます。正しくは `if (!device_is_ready(uart))` で `initialized == true` かつ `init_res == 0` であることを検証します。
- **解答 3**: ① `build/ra4e2/zephyr/.config` で `CONFIG_UART_CONSOLE` と `CONFIG_RTT_CONSOLE` の有効状態を確認する（本リポジトリでは `app/boards/fpb_ra4e2.conf` により `CONFIG_UART_CONSOLE=n`, `CONFIG_RTT_CONSOLE=y` へ上書きされており、`printk` は UART ではなく SEGGER RTT へ出力される）。② `zephyr.map` で `uart_renesas_ra_sci` がリンクされているか確認する。③ UART 出力を有効化している場合でも、`pinctrl` 設定（`sci0_default`）、クロック・モジュールストップ解除、`do_device_init()` の `init_res`（0 かどうか）、およびボーレート設定（115200 bps）を順に検証する。
- **解答 4**: **`POST_KERNEL`** が適切です。`PRE_KERNEL_2` の段階ではまだ `prepare_multithreading()` が実行されておらず、スケジューラも通常スレッドのコンテキストスイッチも稼働していないため、セマフォでブロッキング待機する SPI 転送を行うとハングやアサート失敗を起こします。さらに、`POST_KERNEL` 内でも親である SPI バスコントローラより大きい優先度数値（後に初期化される設定）を指定する必要があります。

---

## 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- **参照ソース（Zephyr v4.3.0 / commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）**:
  - [include/zephyr/device.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/device.h)（`struct device`, `struct device_state`, `struct device_ops`, `DEVICE_DT_DEFINE`, `device_is_ready`）
  - [kernel/device.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/device.c)（`do_device_init`）
  - [kernel/init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c)（`z_cstart`, `z_sys_init_run_level`, `z_device_state_init`）
  - [include/zephyr/drivers/uart.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/drivers/uart.h) / [include/zephyr/drivers/gpio.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/drivers/gpio.h)
  - [drivers/serial/uart_ns16550.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_ns16550.c) / [drivers/serial/uart_cmsdk_apb.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_cmsdk_apb.c) / [drivers/serial/uart_renesas_ra_sci.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_renesas_ra_sci.c)
  - [lib/os/printk.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/printk.c) / [drivers/console/uart_console.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/console/uart_console.c) / [drivers/console/rtt_console.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/console/rtt_console.c)
  - リポジトリ内設定: [app/prj.conf](../../app/prj.conf), [app/boards/fpb_ra4e2.conf](../../app/boards/fpb_ra4e2.conf), [boards/renesas/fpb_ra4e2/fpb_ra4e2.dts](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts), [boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi](../../boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi)
- **検証ステータス**:
  - 構造体定義・マクロ展開・初期化フロー・コンソール分岐は **Zephyr v4.3.0 ソース確認済み**。
  - 3 ターゲットのリンクフットプリント（`mps2/an521/cpu0` RAM 7,400 B、`fpb_ra4e2` RAM 6,040 B 等）は [docs/validation.md](../validation.md) 記録済みの実測値を引用。
  - 5.8 節の GDB ブレークポイント観察レシピ（`do_device_init`, `console_out`）および出力変化は **ソース根拠に基づく予測値（今回未実測）**。

---

[前章: 第4章 Devicetree の仕組みとコンパイル時ハードウェア抽象化](ch04-devicetree-internals.md) | [目次](README.md) | [次章: 第6章 例外・割込みアーキテクチャ — NVIC と RISC-V Trap 徹底比較](ch06-exceptions-interrupts.md)
