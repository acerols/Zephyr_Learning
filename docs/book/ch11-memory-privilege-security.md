# 第11章 メモリ管理・スタック保護・特権分離とセキュリティ

これまでの章で、Zephyr RTOS の起動・デバイス管理・割込み・スケジューリング・コンテキストスイッチ・時間管理・同期機構という OS の骨格をすべて追い終えました。本章では、これらの機構を**安全かつ決定的に稼働させ続けるための防御層**——すなわちメモリ管理、スタックオーバーフロー保護、ユーザーモード（`CONFIG_USERSPACE`）による特権分離、そして Cortex-M33（Armv8-M Mainline）と RISC-V 64（RV64）のハードウェア保護機構（MPU / TrustZone-M / PMP）を解剖します。

**本章で学ぶことと BSP / 組み込み開発者にとっての意義**
組み込み MCU の多くは仮想記憶を行う MMU（Memory Management Unit）を持たず、カーネルもアプリケーションも同じ物理アドレス空間を共有します。この環境では、たった 1 つの配列外書き込みやスタックオーバーフローが、他スレッドの制御ブロックや割込みベクタ、さらにはペリフェラルレジスタを静かに破壊し、数時間後に原因不明のハングを引き起こします。本章を通じて、静的メモリ設計の原則からハードウェアによる即時フォルト検出、そして特権境界の設計までを一貫して理解することで、「壊れてからデバッグする」のではなく「壊れた瞬間に境界で止める」堅牢な組み込みアーキテクチャを設計できるようになります。

---

## 11.1 組み込み RTOS におけるメモリ管理哲学とアロケータ選定

Linux や Windows のような汎用 OS では `malloc()` による動的メモリ確保が日常的に使われますが、リアルタイム性と長期連続稼働が求められる組み込み RTOS では、**コンパイル時・リンク時の静的確保を第一選択とする**のが基本哲学です。動的メモリ確保（ヒープ）には、組み込みシステムにとって致命的になり得る 3 つの構造的リスクが存在します。

1. **外部フラグメンテーション（External Fragmentation）**: 可変長ブロックの確保と解放を繰り返すと、空きメモリの合計容量は十分あるのに、要求サイズを満たす連続領域が見つからず確保に失敗します。長期稼働する産業機器や車載 ECU では数週間後に突然枯渇する障害の原因になります。
2. **非決定的な実行時間（Non-deterministic Latency）**: 空きリストの探索や隣接ブロックの結合（coalescing）に要する時間はヒープの断片化状態に依存し、最悪実行時間（WCET: Worst-Case Execution Time）を見積もりにくくなります。
3. **リンク時検証の不可能性**: 静的配列であればリンカが RAM 容量超過をビルド時にエラーで止めてくれますが、ヒープ不足は実運用時のピーク負荷まで顕在化しません。

Zephyr では用途とリアルタイム要件に応じて、以下の 3 系統のカーネルアロケータ（および純粋な静的定義）を使い分けます。

| アロケータ | 定義・API | ブロック長 | 計算量・決定性 | 外部断片化 | ISR からの呼出し | 典型的な適用場面 |
|---|---|---|---|---|---|---|
| **静的確保** | `static` 配列、`K_THREAD_DEFINE`、`K_SEM_DEFINE` | 固定（リンク時確定） | 実行時コスト 0 | なし | 該当せず | スレッド・スタック・同期オブジェクト・リングバッファ |
| **Memory Slab** (`k_mem_slab`) | `K_MEM_SLAB_DEFINE` / `k_mem_slab_alloc` / `k_mem_slab_free` | **固定長**（全ブロック同一サイズ） | **`O(1)`（確定的）**（フリーリスト先頭操作のみ） | **なし** | 可（`K_NO_WAIT` 指定時） | 固定長パケットバッファ、センササンプル構造体、メッセージ要素 |
| **Kernel Heap** (`k_heap`) | `K_HEAP_DEFINE` / `k_heap_alloc` / `k_heap_free` | **可変長**（内部実装は `sys_heap`） | バケット探索・結合を伴う（非決定的傾向） | 発生し得る | 可（`K_NO_WAIT` のみ。内部スピンロック使用） | サイズ可変の通信フレーム、初期化時の一時バッファ、サブシステム専用ヒープ |
| **System Heap** (`k_malloc`) | `CONFIG_HEAP_MEM_POOL_SIZE` / `k_malloc` / `k_free` | **可変長**（内部で単一システム `k_heap` を共有） | `k_heap` と同等＋全スレッド間ロック競合 | 発生し得る | 可（非推奨：`K_NO_WAIT` 相当でブロックしないが、非決定的探索時間・断片化・共有ヒープ競合による割込み遅延リスクあり） | 外部ライブラリ移植、初期化フェーズ限定の可変長確保 |

ここで**コンパイル時と実行時の責務分離**に注目してください。`K_MEM_SLAB_DEFINE(my_slab, 64, 16, 4)` と記述すると、コンパイル時に 64 バイト × 16 ブロック（4 バイトアライン）の連続領域が `.bss` 相当の静的バッファとして確保され、リンク時に RAM 上の配置が確定します。実行時の `k_mem_slab_alloc(&my_slab, &ptr, K_NO_WAIT)` は、あらかじめ構築された単方向フリーリストの先頭ポインタを取り出すだけなので、分岐が少なく常に定数時間 `O(1)` で完了します。さらに `k_mem_slab_alloc()` はタイムアウト引数（`k_timeout_t`）を受け取るため、空きブロックがない場合に呼び出しスレッドを待機キュー（`wait_q`）でブロックさせる同期機能も兼ね備えています。

```text
選定フロー:
  データサイズと最大同時個数が設計時に確定しているか？
   ├─ Yes ─▶ 所有者が固定か？ ─▶ Yes: 静的変数 / 配列（実行時確保なし）
   │                          └─ No : k_mem_slab（固定長・O(1)・断片化ゼロ）
   └─ No  ─▶ サブシステム単位で障害隔離したいか？
              ├─ Yes: 専用の k_heap（K_HEAP_DEFINE で上限を封じ込める）
              └─ No : k_malloc（CONFIG_HEAP_MEM_POOL_SIZE、起動時限定を推奨）
```

---

## 11.2 スレッドスタック設計とオーバーフロー保護機構

第7章・第8章で見た通り、各スレッドは固有のスタックを持ちます。しかし Zephyr でスレッドスタックを定義する際は、通常の C 配列 `uint8_t stack[1024];` を渡してはならず、必ず `K_THREAD_STACK_DEFINE(sym, size)`（または配列版 `K_THREAD_STACK_ARRAY_DEFINE`）を使わなければなりません。

### `K_THREAD_STACK_DEFINE` が単なる `uint8_t[]` ではない理由

`K_THREAD_STACK_DEFINE` は、`include/zephyr/kernel/thread_stack.h` および各アーキテクチャの `arch/*/include/kernel_arch_thread.h` によって、単なる要求サイズ `size` に以下の要素を**コンパイル時に自動付加・アラインメント調整**したメモリオブジェクトを生成します。

1. **アーキテクチャ固有のアラインメント**: Cortex-M の ABI（AAPCS）は例外エントリ時の 8 バイトアラインメントを要求します。さらに MPU 保護（Armv8-M では 32 バイト境界）や PMP NAPOT 保護（サイズと同じ 2 のべき乗境界）を有効にした場合、スタック全体の先頭アドレスとサイズが厳しい境界条件を満たすよう `ARCH_STACK_PTR_ALIGN` や `Z_THREAD_STACK_OBJ_ALIGN()` が適用されます。
2. **先頭予約領域（`K_THREAD_STACK_RESERVED`）**: スタック底（低位アドレス側）に、ハードウェアガード領域（MPU/PMP ガードページ）や、必要に応じた特権スタック・メタデータ領域が確保されます。
3. **サイズ丸め（`Z_THREAD_STACK_SIZE_ADJUST(size)`）**: ハードウェア保護の粒度に合わせて要求サイズが切り上げられます。
4. **ユーザーモード時の特権スタック分離**: `CONFIG_USERSPACE=y` 有効時、ユーザースレッドがシステムコールでカーネルへ遷移した際に使う専用の特権スタック（`z_priv_stacks`）が、ユーザースタックとは分離されたカーネル専用領域に自動生成されます。ユーザースレッドが自スタックを意図的に壊しても、カーネルの戻り先アドレスが汚染されないための設計です。

一般的な下方成長（高位アドレスから低位アドレスへ伸びる）スタックにおける物理レイアウトを次の ASCII 図に示します。

```text
低位アドレス (Low Address)
+-------------------------------------------------------------------+  <-- stack_obj 先頭 (MPU/PMP アライン済)
| [保護ガード領域 / 予約領域: K_THREAD_STACK_RESERVED]               |
|  - CONFIG_MPU_STACK_GUARD / CONFIG_PMP_STACK_GUARD 有効時:        |
|    非書込(Read-Only または No-Access)ガードページ (例: 32B 以上)  |
|  - Cortex-M33 HW_STACK_PROTECTION (SPLIM) 使用時:                 |
|    PSPLIM レジスタが指す下限境界の直下に位置                      |
+-------------------------------------------------------------------+  <-- スタック実効下限 (stack_info.start)
| [CONFIG_STACK_SENTINEL 有効時: センチネル値 (4 bytes)]            |      ← PSPLIM がここを指す
|   先頭ワードにマジック値 (STACK_SENTINEL = 0xF0F0F0F0) を配置      |
+-------------------------------------------------------------------+
|                                                                   |
|                  スレッド実効スタック領域                          |
|                    (要求サイズ: size bytes)                       |
|                                                                   |
|        ▲                                                          |
|        │  関数呼出し・ローカル変数・例外フレームで低位側へ成長     |
|        │                                                          |
|  SP ──▶+---------------------------------------------------------+|
|        | 現在のスタックフレーム (使用済み領域)                    |
+-------------------------------------------------------------------+  <-- スタック頂点 (初期 SP, 高位側)
高位アドレス (High Address)
```

### 3種類のスタックオーバーフロー保護機構の徹底比較

Zephyr はターゲット CPU のハードウェア能力に応じて、3 種類のスタックオーバーフロー検出・防止機構を提供します。

| 保護機構 | 主な Kconfig | 検出主体・仕組み | 検出タイミング | 検出時の挙動 | 長所・短所 |
|---|---|---|---|---|---|
| **1. ソフトウェアセンチネル** | `CONFIG_STACK_SENTINEL` | スタック底の特定ワードに既知パターン（`0xF0F0F0F0`）を書き込み、コンテキストスイッチ時・ISR 出口等で破壊有無をソフトウェア検査 | **事後検出**（破壊後に次の切替・割込みが来るまで気付かない） | `z_check_stack_sentinel()` が致命的エラー（`K_ERR_STACK_CHK_FAIL`）を発行 | ハードウェア支援不要で全アーキテクチャ対応。ただし巨大な配列を飛び越えて隣接メモリを壊した場合は検出漏れが起きる |
| **2. ハードウェアスタックリミットレジスタ** | `CONFIG_HW_STACK_PROTECTION` + `CONFIG_CPU_CORTEX_M_HAS_SPLIM` | Cortex-M33（Armv8-M Mainline）固有の `MSPLIM` / `PSPLIM` レジスタにスタック下限アドレスを設定。`SP` が下限を下回る命令実行・例外退避の瞬間に CPU が検出 | **即時検出**（メモリ書込みを発生させる前に CPU が捕捉） | 同期 `UsageFault`（`UFSR.STKOF` = 1、UFSR bit4 / CFSR bit20 = `0x0010_0000`）が発生し、`z_arm_fault()` へ遷移 | MPU リージョンを消費せず、ガード用 RAM も最小限。Cortex-M33 の最大の強みの 1 つ。RV64 には相当レジスタなし |
| **3. ハードウェアガード領域（MPU / PMP）** | `CONFIG_MPU_STACK_GUARD` / `CONFIG_PMP_STACK_GUARD` | スレッド切替時に、スタック底のガード領域（例: 32 バイト）を MPU または PMP で書込禁止（またはアクセス禁止）に設定 | **即時検出**（ガード領域へのストア/ロード実行瞬間） | M33 は `MemManage` Fault、RV64 は Store/Load Access Fault（`mcause`=7/5） | CPU 共通の保護機構で動作。ただしガード領域サイズを超える大きなフレーム一括減算（例: `char buf[2048]`）でガードを「飛び越える」危険がある |

実務設計の鉄則として、Cortex-M33 では `PSPLIM`/`MSPLIM`（`CONFIG_HW_STACK_PROTECTION=y`）を最優先で有効にすべきです。`PSPLIM` は「スタックポインタの値そのもの」を下限レジスタと比較するため、2 KiB のローカル配列を確保してガード領域を一気に飛び越えようとしても、`sub sp, sp, #2048` 後の最初のスタック参照や例外プッシュの瞬間に確実に `STKOF` で捕捉できます。一方、RV64 には `PSPLIM` に相当する標準 CSR が存在しないため、PMP ガード領域（`CONFIG_PMP_STACK_GUARD`）と静的スタック解析・センチネルを組み合わせて防御します。

---

## 11.3 Zephyr ユーザーモード（`CONFIG_USERSPACE`）とシステムコールアーキテクチャ

既定の最小構成（本書の `app/prj.conf` を含む）では、すべてのスレッドはカーネルと同じ特権レベルで動作します。しかし、通信プロトコルスタックやサードパーティ製アプリロジックのバグからカーネル本体を隔離したい場合、Zephyr は **`CONFIG_USERSPACE=y`** による**ユーザーモード（非特権スレッド）**をサポートします。

### `__syscall` 宣言から実行までのコンパイル時・実行時パイプライン

Zephyr の公開カーネル API（例: `k_sem_take()`, `k_sem_give()`, `k_sleep()`）のヘッダ宣言には `__syscall` という修飾子が付いています。ここで**コンパイル時**と**実行時**の役割を明確に切り分けましょう。

- **コンパイル時（ビルドシステム）**: CMake ビルド中に `scripts/build/parse_syscalls.py` が全公開ヘッダから `__syscall` 宣言を抽出し、`scripts/build/gen_syscalls.py` が各 API に対応するインラインラッパー関数を `include/generated/zephyr/syscalls/*.h` へ自動生成します。さらに全システムコール番号の列挙型とハンドラテーブル（`_k_syscall_table`）が生成されます。
- **実行時（インラインラッパーによる分岐）**: 生成されたラッパー関数（例: `k_sem_take()`）は、まず `z_syscall_trap()`（内部で `arch_is_user_context()` を評価）で現在のスレッドが特権か非特権かを高速判定します。
  - **特権スレッド（Supervisor / Privileged）**: 例外を発生させず、カーネル内部実装 `z_impl_k_sem_take()` を**通常の C 関数呼び出しとして直接実行**します（システムコールオーバーヘッドゼロ）。
  - **ユーザースレッド（`K_USER` フラグ付き）**: `arch_syscall_invoke*()` を呼び出し、CPU 固有のトラップ命令（Cortex-M33 は `SVC`、RV64 は `ECALL`）でカーネル特権へ遷移します。なお、既定の `CONFIG_TIMEOUT_64BIT=y` 環境では 64-bit の `k_timeout_t` 引数が 32-bit アーキテクチャの Cortex-M33 では 2 本の 32-bit 引数に分割されるため `k_sem_take(sem, timeout)` は **`arch_syscall_invoke3()`** を呼び出す一方、64-bit レジスタを持つ RV64 では 1 レジスタに収まるため **`arch_syscall_invoke2()`** を呼び出します。カーネルはシステムコール番号から対応する検証関数 **`z_vrfy_k_sem_take()`** を呼び出し、引数のポインタ安全性とカーネルオブジェクト権限を検証した後、合格した場合のみ共通実装 **`z_impl_k_sem_take()`** を実行して非特権モードへ復帰します。

この 2 経路の違いを次の Mermaid シーケンス図で整理します。

```mermaid
sequenceDiagram
    participant App as アプリコード (k_sem_take 呼出し)
    participant Wrap as 生成ラッパー (syscalls/kernel.h)
    participant Arch as Arch 例外入口 (SVC / ECALL)
    participant Vrfy as 検証ハンドラ (z_vrfy_k_sem_take)
    participant Impl as カーネル実装 (z_impl_k_sem_take)

    Note over App,Impl: パス A: 特権スレッド (CONFIG_USERSPACE=n または非 K_USER スレッド)
    App->>Wrap: k_sem_take(&work_ready, K_FOREVER)
    Wrap->>Impl: z_syscall_trap() == false -> 直接呼出し
    Impl-->>App: 戻り値返却 (例外遷移なし)

    Note over App,Impl: パス B: ユーザースレッド (CONFIG_USERSPACE=y かつ K_USER)
    App->>Wrap: k_sem_take(&work_ready, K_FOREVER)
    Wrap->>Arch: z_syscall_trap() == true -> arch_syscall_invoke2/3()
    Note over Arch: 特権昇格 & カーネル特権スタック (z_priv_stacks) へ切替
    Arch->>Vrfy: _k_syscall_table[K_SYSCALL_K_SEM_TAKE] 経由で呼出し
    Vrfy->>Vrfy: K_OOPS(K_SYSCALL_OBJ(sem, K_OBJ_SEM)) で種別・初期化・権限を検証
    Vrfy->>Impl: 検証合格 -> z_impl_k_sem_take(sem, timeout)
    Impl-->>Vrfy: 戻り値
    Vrfy-->>Arch: 戻り値
    Note over Arch: 非特権モード & ユーザースタックへ復元して例外復帰
    Arch-->>App: 戻り値返却
```

### カーネルオブジェクト権限テーブルとメモリドメイン

ユーザースレッドはカーネルオブジェクト（セマフォやミューテックス等）のポインタを引数に渡しますが、悪意やバグによって「偽造したアドレス」や「他スレッド専用のセマフォアドレス」を渡す可能性があります。Zephyr はこれを次の 2 つの仕組みで防ぎます。

1. **カーネルオブジェクト権限テーブル（`struct k_object` / gperf 完全ハッシュ）**:
   - リンクの第 1 パス後に `scripts/build/gen_kobject_list.py` が ELF の DWARF デバッグ情報から全カーネルオブジェクトのアドレスと型を抽出し、**gperf** を使って実行時 `O(1)` で引ける完全ハッシュテーブル（`z_object_lookup()`）を C コードとして生成し、最終 ELF にリンクします。
   - 各エントリ（`struct k_object`）は、オブジェクトの型（例: `K_OBJ_SEM`）、状態フラグ（`K_OBJ_FLAG_INITIALIZED`、`K_OBJ_FLAG_PUBLIC`）、およびスレッドごとのアクセス許可ビットマップ（`perms`）を保持します。
   - `z_vrfy_k_sem_take()` 内の `K_SYSCALL_OBJ(sem, K_OBJ_SEM)` は、(a) `sem` が正当な登録済みアドレスか、(b) 型が `K_OBJ_SEM` か、(c) 初期化済みか、(d) 呼出し元スレッドに権限が付与されているか（`k_object_access_grant()` または `K_INHERIT_PERMS`）をすべて検証します。1 つでも違反すれば `K_OOPS()` により呼び出し元のユーザースレッドだけが強制終了（Fatal Error）され、カーネル本体は生き残ります。

2. **メモリドメイン（`k_mem_domain` / `k_mem_partition`）**:
   - ユーザースレッドは既定では「自分自身のスタック」「コード領域（実行可能・読取専用）」「明示的に許可されたパーティション」以外の RAM にアクセスできません。
   - アプリケーション間で共有したいグローバル変数は、`K_APP_DMEM(part)`（初期値あり）または `K_APP_BMEM(part)`（BSS）属性を付けて `struct k_mem_partition` にまとめ、`k_mem_domain_init()` / `k_mem_domain_add_thread()` でスレッドをドメインへ所属させます。
   - コンテキストスイッチ時、アーキテクチャ層（`arch/arm/core/mpu/` や `arch/riscv/core/pmp.c`）は次に実行するユーザースレッドのメモリドメイン情報とスタック範囲をハードウェアの MPU/PMP レジスタへ動的に再プログラムします。

---

## 11.4 Cortex-M33（Armv8-M Mainline）の 3 軸権限・保護モデル

Arm Cortex-M33 を正しく理解する最大の鍵は、**互いに独立した 3 つの制御軸**を絶対に混同しないことです。

1. **実行コンテキスト軸（Thread mode vs Handler mode）**: 通常スレッドを実行中か（Thread mode）、割込み・例外ハンドラを実行中か（Handler mode、`xPSR.IPSR != 0`）。
2. **アクセス特権軸（Privileged vs Unprivileged）**: `CONTROL` レジスタの **bit 0 (`nPRIV`)** で制御されます（`0` = Privileged、`1` = Unprivileged）。なお、**Handler mode は常に Privileged** で動作し、`CONTROL.nPRIV` は Thread mode にのみ効きます。
3. **セキュリティ状態軸（Secure vs Non-secure）**: TrustZone-M（Armv8-M Security Extension）によるハードウェア分離状態。メモリ・ペリフェラル・割込み・システムレジスタの多くが Secure 側と Non-secure 側で隔離されます。

### なぜ「Secure ＝ Privileged」ではないのか（2×2 マトリクス）

組み込み開発で最も多い誤解が「Secure 状態なら何でもできる（特権モードと同じ）」という混同です。実際には、特権軸とセキュリティ軸は直交しており、Thread mode には 4 通りの組み合わせが存在します。

| | **Privileged (`CONTROL.nPRIV = 0`)** | **Unprivileged (`CONTROL.nPRIV = 1`)** |
|---|---|---|
| **Secure 状態** | **Secure Privileged**: セキュア OS / ブートローダ / 暗号鍵管理カーネル。Secure 側システムレジスタ（SAU・MPU_S・SCB_S 等）と全メモリへアクセス可能 | **Secure Unprivileged**: セキュア側で動く非特権ユーザースレッド（例: 署名検証サービス）。Secure 領域の許可パーティションには触れられるが、SAU や `CONTROL` 等の特権レジスタは操作不可 |
| **Non-secure 状態** | **Non-secure Privileged**: 非セキュア側の Zephyr カーネル（`CONFIG_TRUSTED_EXECUTION_NONSECURE=y`）。Non-secure 側 NVIC/MPU_NS/SysTick_NS を操作できるが、Secure メモリへは直接アクセス不可（フォルト発生） | **Non-secure Unprivileged**: 非セキュア側のユーザースレッド（`K_USER`）。Non-secure MPU で許可された領域のみアクセス可。カーネルへは `SVC`、セキュア機能へはカーネルまたは NSC 経由で要求 |

### Armv8-M MPU（`arch/arm/core/mpu/arm_mpu.c`）：ベース・リミット方式への進化

従来の Armv7-M（Cortex-M3/M4/M7）の MPU は「リージョンサイズは 2 のべき乗限定、かつ開始アドレスはサイズ境界にアライン必須」という厳しい制約があり、リンカ配置で大量のパディング（メモリ浪費）が発生していました。

Cortex-M33 が採用する **Armv8-M PMSAv8 MPU** はこれを刷新し、**開始アドレス（Base）と終了アドレス（Limit）を 32 バイト粒度で直接指定する方式**になっています。Zephyr の `arch/arm/core/mpu/arm_mpu.c` は、各リージョン番号 `RNR` に対して以下の `MPU_RBAR`・`MPU_RLAR` ペアと属性テーブル `MPU_MAIR0` / `MPU_MAIR1` を設定します。

```text
MPU_RBAR (Region Base Address Register, 32-bit):
 31                                            5  4   3  2   1   0
+-----------------------------------------------+------+------+----+
|              BASE [31:5] (32B 境界)           |  SH  |  AP  | XN |
+-----------------------------------------------+------+------+----+
  SH [4:3]: Shareability (00=Non-shareable, 10=Outer, 11=Inner)
  AP [2:1]: Access Permission (00=RW Priv only, 01=RW All, 10=RO Priv only, 11=RO All)
  XN [0]  : Execute Never (1=命令フェッチ禁止, 0=実行許可)

MPU_RLAR (Region Limit Address Register, 32-bit):
 31                                            5  4  3      1   0
+-----------------------------------------------+---+--------+----+
|             LIMIT [31:5] (上位27bit)          |Res|AttrIndx| EN |
+-----------------------------------------------+---+--------+----+
  実効上限アドレス = (LIMIT[31:5] << 5) | 0x1F  (両端含む, 32B 単位の任意長!)
  AttrIndx [3:1]  : MPU_MAIR0 / MPU_MAIR1 内の 8-bit メモリ属性(0..7)を参照
  EN [0]          : リージョン有効ビット (1=有効, 0=無効)
```

この設計により、例えば「`0x2000_1000` から 96 バイト（32 バイト × 3）」という 2 のべき乗ではないメモリパーティションも、パディングなしで 1 リージョンに収まります。ただし Armv8-M MPU では**有効リージョン同士のアドレス重複（オーバーラップ）が原則禁止**（重複アクセス時は `MemManage` Fault）であるため、`arm_mpu.c` は静的領域（Flash/RAM）と動的領域（スレッドスタック・ガード・メモリドメイン）が重複しないよう慎重に分割・再配置します。

### TrustZone-M の概要：SAU / IDAU / NSC / `SG` とバンク化レジスタ

TrustZone-M では物理アドレス空間の各領域を **Secure (S)**、**Non-Secure (NS)**、**Non-Secure Callable (NSC)** の 3 属性に分類します。

- **IDAU（Implementation Defined Attribution Unit）と SAU（Security Attribution Unit）**: IDAU は SoC 設計者がハードウェア固定で決めるセキュリティ属性回路、SAU は Secure ソフトウェアが実行時に最大 8 領域程度を設定できるレジスタ群です。両者が異なる属性を返した場合、**より厳格な属性（S > NSC > NS）が優先**されます。
- **NSC 領域と `SG`（Secure Gateway）命令**: Non-secure コードが Secure 側の関数を直接 `BL` すると `SecureFault` が発生します。正当な呼び出しには、NSC 属性が付与されたベニア（entry stub）領域の先頭命令として必ず **`SG`（Secure Gateway）** を配置し、Non-secure 側はその入口を通常の分岐命令で呼び出します。CPU は NSC 領域の `SG` 命令を実行した瞬間にのみ Secure 状態へ安全に遷移します。Secure 側から Non-secure 側へ戻る際は、汎用レジスタの機密情報をゼロクリアしたうえで **`BXNS`** 命令を実行します。
- **バンク化システムレジスタ**: `MSP_S`/`MSP_NS`、`PSP_S`/`PSP_NS`、`MSPLIM_S`/`MSPLIM_NS`、`PSPLIM_S`/`PSPLIM_NS`、`VTOR_S`/`VTOR_NS`、`CONTROL_S`/`CONTROL_NS`、さらに MPU 自体も `MPU_S` と `MPU_NS` が完全に独立して存在します。
- **`SVC` と TrustZone 遷移の決定的違い**: `SVC` は**同一セキュリティ状態内での特権昇格**（例: NS Unprivileged → NS Privileged の Zephyr システムコール）であり、セキュリティ状態は変わりません。一方、`SG` / `BXNS` は**セキュリティ状態の横断**（NS ↔ S）であり、特権レベルは原則維持されます。

なお、本リポジトリの参照ターゲットである `mps2/an521/cpu0` の既定 defconfig は `CONFIG_TRUSTED_EXECUTION_SECURE` 相当の Secure 単一イメージ構成ですが、Non-secure イメージや NSC サービスは実装していません。Renesas RA4E2（`fpb_ra4e2`）も Cortex-M33 コアと TrustZone を搭載しますが、実機評価ではフラッシュ上のオプション設定領域（IDAU 境界設定）を不用意に書き換えない運用ルールとしています。

---

## 11.5 RISC-V 64（RV64）の特権・PMP 保護モデル

### 特権レベル（M / S / U）と `mstatus.MPP` の正しい解釈

RISC-V 特権仕様は最大 3 つの特権レベルを定義します。

| 特権レベル | エンコード値 | 略称 | 典型的な役割 |
|---|---|---|---|
| **Machine Mode** | `3` (`0b11`) | M-mode | 最高特権。リセット直後の開始モード。Zephyr の `qemu_riscv64`（MMU なし構成）ではカーネル本体が M-mode で動作 |
| **Supervisor Mode** | `1` (`0b01`) | S-mode | 仮想記憶（Sv39/Sv48 MMU）を持つ OS カーネル（Linux や MMU 有効時の Zephyr）向け。小型組み込みコアでは未実装のことも多い |
| **User Mode** | `0` (`0b00`) | U-mode | 最小特権。Zephyr で `CONFIG_USERSPACE=y` を有効にした際の `K_USER` スレッドが動作 |

ここで極めて重要な RISC-V 固有の注意点があります。**RISC-V ISA には「現在の特権モードをソフトウェアから直接読み出す CSR」が存在しません**（仮想化透過性のため意図的に省略されています）。デバッグ時によく参照する `mstatus.MPP`（bits[12:11]）は「現在の実行モード」ではなく、**直近の M-mode トラップ発生元の特権レベルであり、次の `mret` 命令で復帰する先の特権レベル**を保持します。したがって、M-mode 内の `main()` で停止して `MPP == 3`（M-mode）が見えたとしても、それは「直前の例外復帰先設定が M-mode である」ことを示しているに過ぎず、コンテキストによっては `MPP == 0`（U-mode からのトラップ直後で現在 M-mode 実行中）にもなり得ます。

### PMP（Physical Memory Protection、`arch/riscv/core/pmp.c`）のビット構造

RISC-V で Cortex-M の MPU に相当する物理メモリ保護機構が **PMP（Physical Memory Protection）** です。M-mode から設定する制御 CSR 群（`pmpcfgN`）とアドレス CSR 群（`pmpaddrN`）で構成されます。**RV64（64-bit RISC-V）では `pmpcfg1` や `pmpcfg3` などの奇数番号 CSR は存在せず**、64-bit 幅の偶数番号 CSR（`pmpcfg0` がエントリ 0〜7、`pmpcfg2` がエントリ 8〜15）に各 8 ビットの属性がパックされます。

```text
pmpcfg0 (RV64: 64-bit, エントリ 0..7 を格納):
 63       56 55       48             15        8 7         0
+-----------+-----------+--- ... ---+-----------+-----------+
|  pmp7cfg  |  pmp6cfg  |           |  pmp1cfg  |  pmp0cfg  |
+-----------+-----------+--- ... ---+-----------+-----------+

各 pmpNcfg (8-bit):
   7    6   5   4   3    2    1    0
+-----+-------+-------+----+----+----+
|  L  |  Res  |   A   |  X |  W |  R |
+-----+-------+-------+----+----+----+
  L [7]  : Lock (1=リセットまで変更不可、かつ M-mode アクセスにも本エントリを強制適用!)
           ※ L=0 のとき、PMP 制限は S/U-mode にのみ効き、M-mode は素通りできる
  A [4:3]: Address-matching mode (00=OFF, 01=TOR, 10=NA4, 11=NAPOT)
  X [2]  : Execute 許可,  W [1]: Write 許可,  R [0]: Read 許可
           ※ R=0 かつ W=1 の組み合わせは予約 (無効)
```

アドレスレジスタ `pmpaddrN` には、**物理アドレスを右に 2 ビットシフトした値（`phys_addr >> 2`、すなわち 4 バイト粒度）**を格納します。そして `A` フィールド（bits[4:3]）によって範囲の解釈が 4 通りに切り替わります。

| `A` ビット | モード名 | アドレス範囲の解釈 | 特徴と Zephyr での使われ方 |
|---|---|---|---|
| `00` | **OFF** | 無効（マッチしない） | 未使用エントリ |
| `01` | **TOR** (Top of Range) | `pmpaddr[i-1] << 2 <= addr < pmpaddr[i] << 2`（`i=0` 時は下限 `0`） | 2 のべき乗制約なしで任意長（4 バイト単位）を指定可能。ただし 1 領域に原則 2 エントリ消費（隣接領域で共有可能） |
| `10` | **NA4** (Naturally Aligned 4-byte) | `[pmpaddr[i] << 2, (pmpaddr[i] << 2) + 4)` | 4 バイト固定。スタックガード用途には小さすぎることが多い |
| `11` | **NAPOT** (Naturally Aligned Power-Of-Two) | `pmpaddr[i]` の最下位から連続する `1` の個数を `k` とすると、サイズ `2^(k+3)` バイトの自然アライン領域 | **1 エントリで 1 領域**を表現でき効率的。例えば `pmpaddr[i]` の下位が `...011`（連続 `1` が `k=2` 個）なら `2^5 = 32` バイト領域 |

PMP は**小さい番号のエントリが最優先（ファーストマッチ）**で評価されます。Zephyr の `arch/riscv/core/pmp.c` は、起動時にカーネル全体の固定領域（ROM/RAM のベース設定）を構成し、スレッド切替時にアクティブなユーザースレッドのスタックとメモリドメインのパーティションを動的に PMP エントリへ反映します。また、M-mode 自身のスタックオーバーフローを `CONFIG_PMP_STACK_GUARD` で検出する際には重要な制約があります。`L=1` を立てたエントリはリセットまで永久にロックされて再書換え不可となるため、`L=1` は割込みスタック等の静的・不変ガードにしか適用できません。スレッド切替ごとに位置が変わる M-mode 動的スタックガードには、`mstatus.MPRV=1` を用いた権限適用や、拡張仕様 **Smepmp**（Machine-mode Memory Access and Execution Prevention、`mseccfg` CSR）が利用されます。

### `ECALL` と `arch/riscv/core/isr.S` によるシステムコール遷移

RV64 でスレッドがユーザーモード（U-mode）へ移行する際は、`arch/riscv/core/thread.c` の `arch_user_mode_enter()` が PMP 領域と `mstatus.MPP = 0` を設定して `mret` で非特権へ降格します。U-mode スレッドがシステムコールを発行すると、`include/zephyr/arch/riscv/syscall.h` の `arch_syscall_invoke*()` が引数（最大 6 個）をレジスタ `a0`〜`a5` に、システムコール番号を `t0`（ABI 規約に従い Zephyr RV ポートで規定）へ格納したうえで `ecall` 命令を実行します。

1. `ecall` により同期例外（`mcause = 8`: Environment call from U-mode）が発生し、CPU は M-mode へ昇格して `mtvec`（`_isr_wrapper`）へジャンプします。
2. `arch/riscv/core/isr.S` は `mcause == 8` を判定すると、同ファイル内の ECALL システムコールディスパッチ経路へ制御を渡します。
3. `mepc` には `ecall` 命令自身のアドレスが入っているため、復帰後に無限再実行しないよう **`mepc + 4`** を復帰先として保存します（RV64 の `ecall` は 32-bit 非圧縮命令）。
4. スレッドの特権スタック（`z_priv_stacks`）へ切り替えたうえで、`_k_syscall_table[call_id]` の検証関数（`z_vrfy_*`）を呼び出します。
5. 完了後、戻り値を `a0` にセットし、ユーザースタックと `mstatus.MPP = 0`（U-mode）を復元して `mret` 命令で U-mode へ復帰します。

---

## 11.6 Cortex-M33 vs RV64 メモリ保護・特権分離徹底比較

| 比較項目 | Cortex-M33 (Armv8-M Mainline) | RISC-V 64 (RV64GC, M/U-mode 構成) |
|---|---|---|
| **特権レベル構造** | Thread (Priv / Unpriv) + Handler (常に Priv) | M-mode / (S-mode) / U-mode |
| **セキュリティ状態の分離** | **TrustZone-M**（Secure / Non-secure、SAU + IDAU、独立バンク） | 基本特権仕様には別軸なし（PMP / Smepmp や実装固有の WorldGuard 等で対応） |
| **物理メモリ保護 HW** | **MPU**（`RBAR` / `RLAR` / `MAIR`、`arch/arm/core/mpu/arm_mpu.c`） | **PMP**（`pmpcfgN` / `pmpaddrN`、`arch/riscv/core/pmp.c`） |
| **領域サイズ制約** | **32 バイト粒度の任意長**（ベース・リミット方式、重複原則禁止） | **NAPOT**（2 のべき乗・自然アライン・1 エントリ）または **TOR**（4 バイト粒度任意長・2 エントリ）、小番号優先 |
| **専用スタック下限 HW** | **`MSPLIM` / `PSPLIM`**（下限超過で即時 `UsageFault.STKOF`） | 標準 CSR なし（PMP ガード領域＋センチネルで代替） |
| **システムコール命令** | **`SVC`**（同期例外、ハードウェア 8-word 退避、`z_arm_svc`） | **`ECALL`**（`mcause=8`、ソフトウェア退避、`mepc += 4`、`arch/riscv/core/isr.S` / `syscall.h`） |
| **保護違反時の例外** | `MemManage` Fault（`MMFAR` に違反アドレス）、`SecureFault` | Instruction(1) / Load(5) / Store(7) Access Fault（`mtval` に違反アドレス） |
| **仮想記憶（MMU）との関係** | MMU なし（単一物理アドレス空間） | QEMU `virt` 自体は Sv39/Sv48 MMU を持つが、本構成（`CONFIG_MMU=n`）では未使用で単一物理アドレス空間 |

### Before / After 状態遷移表：ユーザースレッドのシステムコール突入（ソース確認済み）

`CONFIG_USERSPACE=y` 環境で、`K_USER` スレッドが `k_sem_give()` を呼び出し、トラップ命令の直前からカーネル検証関数（`z_vrfy_k_sem_give`）へ到達した瞬間の CPU 状態変化を比較します（本リポジトリ既定の `app/prj.conf` は `CONFIG_USERSPACE=n` のため、以下は Zephyr v4.3.0 ソース根拠に基づく遷移整理です）。

| 状態項目 | Cortex-M33 Before（ユーザースレッド） | Cortex-M33 After（`z_vrfy_*` 実行中） | RV64 Before（ユーザースレッド） | RV64 After（`z_vrfy_*` 実行中） |
|---|---|---|---|---|
| **実行モード / 特権** | Thread mode, Unprivileged (`nPRIV=1`) | Thread mode, Privileged (`nPRIV=0`, `IPSR=0`)（SVC Handler で権限昇格・特権スタック切替・PC 書換え後に Thread mode へ復帰して実行） | U-mode（非特権） | M-mode（特権） |
| **スタックポインタ** | ユーザースタック（`PSP`） | 特権スタック（`z_priv_stacks`） | ユーザースタック（`sp`） | 特権スタック（`z_priv_stacks`） |
| **例外・制御レジスタ** | `xPSR.IPSR = 0`, `CONTROL.nPRIV = 1` | `SVC` 経由で特権昇格し検証実行 | U-mode 実行中（仕様上 M-mode 割込みは `mstatus.MIE` の値によらず常時有効） | `mcause = 8`, `mstatus.MPP = 0`（U-mode）, `mepc` は `ecall + 4` へ更新 |
| **メモリ保護効果** | MPU でユーザースタック＋所属ドメインのみ許可 | 特権用権限によりカーネルオブジェクト表へアクセス可能 | PMP が U-mode 領域のみ許可 | `L=0` エントリは M-mode に非適用となりカーネル RAM へアクセス可能 |

---

## 11.7 よくあるセキュリティ・保護の誤解と落とし穴

1. **誤解 1：「MPU / PMP を有効にすれば全アプリスレッドが自動的に非特権で隔離される」**
   - **事実**: `CONFIG_ARM_MPU=y` や `CONFIG_RISCV_PMP=y` を有効にしただけでは、既定で作成されるスレッド（`main` や `K_THREAD_DEFINE` でオプション `0` のスレッド）は**特権モードのまま**動作します。ユーザーモード隔離を得るには、`CONFIG_USERSPACE=y` を有効にしたうえで、スレッド生成オプションに **`K_USER`**（または実行時に `k_thread_user_mode_enter()`）を指定し、さらにメモリドメインとカーネルオブジェクト権限を明示的に設計する必要があります。
2. **誤解 2：「ユーザースレッドから通常のグローバル変数をそのまま参照できる」**
   - **事実**: `K_USER` スレッドは既定で一般の `.data` / `.bss` へのアクセス権限を持ちません。`K_APP_DMEM` / `K_APP_BMEM` でパーティションへ配置し、`k_mem_domain_add_thread()` でスレッドを登録し忘れると、最初の 1 回の変数読み書きで即座に `MemManage` または Load/Store Access Fault が発生します。
3. **誤解 3：「MPU / PMP があるなら Linux と同じようにプロセスごとに仮想アドレス空間を分離できる」**
   - **事実**: MPU と PMP は**物理アドレスに対するアクセス許可フィルタ**であり、アドレス変換（ページテーブル）を行いません。同じ物理 RAM 上で複数スレッドが動作するため、ポインタ値は全スレッドで同じ物理アドレス空間を指します。
4. **誤解 4：「Cortex-M33 の `Secure` 状態なら特権モードである」「RV64 の `mstatus.MPP` が現在の実行モードを示す」**
   - **事実**: 前者はセキュリティ軸と特権軸の混同、後者は `MPP`（Previous Privilege：直前のトラップ元／次の `mret` 復帰先）の仕様誤認です。デバッグ時は他のレジスタや実行アドレス（PC）と併せて文脈から確認する必要があります。

---

## 11.8 `.config` と GDB による保護設定・特権状態の観察レシピ

現在の 3 ターゲット（`rv64`, `cm33`, `ra4e2`）で、実際にどの保護機能が有効化されているかは、ソースを読むのではなく必ず生成された `.config` で確認します。

```bash
# 3 ターゲットの保護・特権・セキュリティ関連 Kconfig を一括確認
for t in rv64 cm33 ra4e2; do
    echo "=== $t ==="
    grep -E '^CONFIG_(USERSPACE|RISCV_PMP|ARM_MPU|HW_STACK_PROTECTION|MPU_STACK_GUARD|PMP_STACK_GUARD|STACK_SENTINEL|ARM_TRUSTZONE_M|TRUSTED_EXECUTION_SECURE|TRUSTED_EXECUTION_NONSECURE|MMU)=' \
        "build/$t/zephyr/.config" || true
done
```

続けて、`scripts/lab.sh debugserver` と `scripts/lab.sh gdb` で `main()` に停止した状態（読み取り専用の安全観察）で制御レジスタを確認します。以下はいずれも**ソース根拠に基づく予測値（本リポジトリの保護レジスタ実測値は未取得）**です。

```gdb
# --- RV64 (qemu_riscv64) : main() 停止時 ---
p/x $mstatus
# ソース根拠に基づく予測:
#   M-mode 実行中。MPP (bits[12:11]) は直前遷移経路に依存するため、MPP 単体で現在モードを断定しない。
#   MIE (bit3) = 1 (割込み許可状態)。
p/x $pmpcfg0
# ソース根拠に基づく予測:
#   CONFIG_RISCV_PMP=n の場合は 0 またはデバッガ未公開。PMP 有効構成では設定済みエントリが非ゼロ。

# --- Cortex-M33 (mps2/an521/cpu0) : main() 停止時 ---
p/x $control
# ソース根拠に基づく予測:
#   bit0 (nPRIV) = 0 (Privileged)
#   bit1 (SPSEL) = 1 (スレッド実行中なので PSP を使用)
p/x $xpsr
# ソース根拠に基づく予測:
#   bits[8:0] (IPSR) = 0 (Thread mode)
#   bit24 (T) = 1 (Thumb 状態)
p/x $psplim
# ソース根拠に基づく予測 (GDB が Armv8-M SPLIM を公開し CONFIG_HW_STACK_PROTECTION=y の場合):
#   main スレッドスタックの下限アドレス (0 以外の SRAM アドレス) を保持。
```

> [!NOTE]
> GDB のターゲット記述（Target Description XML）やデバッグプローブ（QEMU / J-Link）のバージョンによっては、`$pmpcfg0` や `$psplim` が直接公開されない場合があります。また、TrustZone 有効チップではデバッガが参照しているのが Secure バンクか Non-secure バンクかを意識する必要があります。

---

## 11.9 章末演習問題と解答・解説

### 問題

1. **アロケータ選定**: 1 ミリ秒周期のタイマ ISR または高優先度スレッドから、固定長 48 バイトの CAN フレーム構造体を頻繁に確保・解放し、別スレッドへ渡したいとします。`k_malloc` ではなく `k_mem_slab` を選ぶべき理由を 2 点挙げてください。
2. **スタック保護の境界ケース**: あるスレッドが `void foo(void) { uint8_t tmp[512]; tmp[0] = 1; }` のように大きなローカル配列を確保したとします。ガード領域サイズ 32 バイトの MPU ガード（`CONFIG_MPU_STACK_GUARD`）と、Cortex-M33 の `PSPLIM`（`CONFIG_HW_STACK_PROTECTION`）では、検出確実性にどのような違いが生じますか？
3. **Arm 3 軸と TrustZone**: 「Cortex-M33 で Non-secure 側のユーザースレッドが `SVC` を実行すると、Secure 状態へ遷移する」という記述は正しいですか？ 誤りであれば正確に訂正してください。
4. **RISC-V PMP NAPOT**: RV64 のある PMP エントリで `A = 0b11`（NAPOT）が設定されており、`pmpaddr0 = 0x2000_0407`（最下位 4 ビットが `0b0111`）だったとします。このエントリが保護する領域のバイトサイズを求めてください。また、`pmp0cfg.L = 0` のとき M-mode からの書き込みは制限されますか？

### 解答・解説

1. **解答**: (1) `k_mem_slab` は固定長フリーリストから取り出すため実行時間が `O(1)` で確定的であり、外部フラグメンテーションが一切起きない。(2) `k_mem_slab_alloc(..., K_NO_WAIT)` は ISR コンテキストからも安全に呼び出せる。
2. **解答**: 32 バイトの MPU ガードでは、SP が一気に 512 バイト減算されることで 32 バイトのガード領域を飛び越え、隣接する他スレッドのスタックやグローバル変数を破壊してしまう危険（ガード飛び越し）があります。一方、`PSPLIM` はアドレス範囲ではなく「SP の値が下限を下回ったか」をハードウェアが直接比較するため、512 バイト一括減算であっても即座に `UsageFault`（`STKOF`）で確実に捕捉できます。
3. **解答**: **誤り**です。`SVC` は同一セキュリティ状態（この場合は Non-secure 状態）のまま Non-secure Privileged（Handler mode）へ特権昇格するための命令であり、セキュリティ状態は変わりません。Non-secure から Secure 状態へ遷移するには、SAU/IDAU で NSC 属性に設定された領域の先頭にある `SG`（Secure Gateway）命令へ分岐する必要があります。
4. **解答**: `0x2000_0407` を 2 進表記すると下位 4 ビットは `0111` で、最下位から連続する `1` の個数は `k = 3` です。NAPOT のサイズは `2^(k+3)` バイトなので `2^6 = 64` バイトとなります。また、`pmp0cfg.L = 0` の場合、基本 PMP 仕様では S-mode と U-mode にのみルールが適用され、M-mode からのアクセスは制限されません。

---

## 11.10 参照ソース（Zephyr v4.3.0）と検証ステータス

- **メモリ管理・スタック定義**:
  - [include/zephyr/kernel/thread_stack.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/kernel/thread_stack.h)
  - [kernel/mem_slab.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/mem_slab.c) / [kernel/kheap.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/kheap.c)
- **ユーザーモード・システムコール**:
  - [kernel/userspace.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/userspace.c) / [kernel/userspace_handler.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/userspace_handler.c)
  - [kernel/sem.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sem.c)（`z_vrfy_k_sem_take` / `z_impl_k_sem_take`）
  - [scripts/build/gen_syscalls.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/build/gen_syscalls.py) / [scripts/build/gen_kobject_list.py](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/scripts/build/gen_kobject_list.py)
- **Cortex-M33 MPU / TrustZone / SPLIM**:
  - [arch/arm/core/mpu/arm_mpu.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/mpu/arm_mpu.c) / [arch/arm/core/mpu/arm_mpu_v8_internal.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/mpu/arm_mpu_v8_internal.h)
  - [arch/arm/core/cortex_m/swap_helper.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S) / [arch/arm/core/cortex_m/reset.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/reset.S)
  - [boards/arm/mps2/mps2_an521_cpu0_defconfig](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/boards/arm/mps2/mps2_an521_cpu0_defconfig)
- **RV64 PMP / ユーザーモード**:
  - [arch/riscv/core/pmp.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/pmp.c) / [arch/riscv/core/isr.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S) / [arch/riscv/core/thread.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/thread.c) / [include/zephyr/arch/riscv/syscall.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/arch/riscv/syscall.h)
- **検証ステータス**:
  - **ソース確認済み（Zephyr v4.3.0）**: 上記カーネル・アーキテクチャ層の実装構造および Armv8-M / RISC-V 特権仕様のレジスタ定義。
  - **未実測**: `CONFIG_USERSPACE=y` を有効化したユーザースレッドの実行ログ、実機 `fpb_ra4e2` の IDAU/SAU 設定値、および MPU/PMP レジスタの GDB 実測ダンプ（[docs/validation.md](../validation.md) 参照）。

---

[前章: 第10章 同期・排他・スレッド間通信（IPC）と並行性設計](ch10-synchronization-ipc.md) | [目次](README.md) | [次章: 第12章 ポーティング設計・GDB/QEMU/HIL 検証とトラブルシューティング](ch12-porting-debugging-verification.md)
