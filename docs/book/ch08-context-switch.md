# 第8章 タスクスイッチ（コンテキストスイッチ）完全解説

前章で見たスケジューラが「次に実行すべきスレッド」を決定した後、実際に CPU の実行主体をスレッド A からスレッド B へ物理的に差し替える処理が**タスクスイッチ（コンテキストスイッチ：Context Switch）**です。ここは RTOS の中で最もハードウェア（命令セットアーキテクチャ、ABI、スタックポインタ、例外機構、FPU、スタック保護レジスタ）と密結合する心臓部であり、まさに **アーキテクチャポート層（`arch/riscv/` vs `arch/arm/`）の設計哲学の違いが最も鮮明に現れる場所**でもあります。

> **本章で学ぶこと・BSP / 組み込み開発者にとっての意義**
>
> - **「なぜそのレジスタだけを保存すれば壊れないのか」を ABI から証明できる**: 協調的切替と割込み起因プリエンプションで退避対象レジスタ集合が異なる理由を、RISC-V LP64D ABI と Arm AAPCS の契約から完全に理解します。
> - **2 大アーキテクチャの対照的な実装を命令レベルで読み切る**: ソフトウェア主導で同期的に切り替える RV64（`CONFIG_USE_SWITCH=y`, `z_riscv_switch`）と、ハードウェア自動スタッキング＋最低優先度 PendSV 例外で遅延切替する Cortex-M33（`CONFIG_USE_SWITCH=n`, `z_arm_pendsv`）を、1 命令ずつオペランドの意味まで解剖します。
> - **初回起動のトリックと Armv8-M 固有機能（`PSPLIM` / Lazy Stacking / `EXC_RETURN`）を自在にデバッグできる**: 新規スレッドが最初の 1 回だけ例外復帰経路で立ち上がる仕組みや、ハードフォルト・スタック保護違反の根本原因を GDB のレジスタダンプから特定できるようになります。

---

## 8.1 コンテキストスイッチの本質と ABI 契約

CPU の視点から見れば、「スレッド」という実体は存在しません。CPU が知っているのは、プログラムカウンタ（PC）、汎用レジスタ群、スタックポインタ（SP）、ステータスレジスタ（`mstatus` / `xPSR`）、浮動小数点レジスタ群、およびメモリ保護設定という**有限個のハードウェア状態（コンテキスト）**だけです。スレッド A を中断してスレッド B を再開し、あとで再び A へ戻っても A の C コードが何事もなかったかのように動き続けるための必要十分条件は、**「A が次に参照し得るすべてのレジスタ値とスタック内容を、再開時点で元の値どおりに復元すること」**に尽きます。

では、毎回すべてのレジスタを無条件に保存すべきでしょうか？ 答えは「いいえ」です。C コンパイラ（GCC / Clang）が従う **ABI（Application Binary Interface：関数呼出し規約）** によって、レジスタは次の 2 種類に厳密に分類されているからです。

- **caller-saved（呼出し元保存 / スクラッチレジスタ）**: 関数を呼ぶ側（caller）が「呼んだ関数の中で値が上書きされてよい」と合意しているレジスタ。関数呼出しを跨いで値を保持したければ、コンパイラが呼出し元のスタックに事前退避するコードを生成します。
- **callee-saved（呼出し先保存レジスタ）**: 呼ばれた関数（callee）が「自分が使うなら入口で退避し、戻る前に必ず元の値へ戻す」と約束しているレジスタ。

### RISC-V LP64D ABI vs Arm AAPCS / AAPCS-VFP 完全対比表

| 分類 | RISC-V 64（LP64D ABI：`qemu_riscv64`） | Arm Cortex-M33（AAPCS / AAPCS-VFP：`mps2/an521/cpu0`, `fpb_ra4e2`） |
|---|---|---|
| 引数・戻り値（caller-saved） | `a0`–`a7` (`x10`–`x17`)、戻り値 `a0`–`a1` | `r0`–`r3`（引数・戻り値） |
| 一時レジスタ（caller-saved） | `t0`–`t6` (`x5`–`x7`, `x28`–`x31`) | `r12` (`ip`：手続き間スクラッチ) |
| 戻りアドレス | `ra` (`x1`)（通常呼出し時は caller 側が保存、Zephyr `switch.S` では TCB へ保存） | `lr` (`r14`)（例外入口で HW が自動退避） |
| **callee-saved（汎用）** | **`s0`/`fp` (`x8`), `s1` (`x9`), `s2`–`s11` (`x18`–`x27`)**（計 12 本 × 8 B） | **`r4`–`r11`**（別名 `v1`–`v8`、計 8 本 × 4 B） |
| スタックポインタ | `sp` (`x2`)（スレッド・割込みは SW で `mscratch` 等を使い切替） | **`PSP`**（Thread mode 用）と **`MSP`**（Handler mode 用）を HW が自動分離 |
| 特殊・グローバルポインタ | `gp` (`x3`：不変)、`tp` (`x4`：TLS ポインタ)、`zero` (`x0`：常時 0) | `xPSR`（状態フラグ・T-bit・例外番号）、`CONTROL`、`PRIMASK`、`BASEPRI`、`PSPLIM` |
| FPU レジスタ（caller-saved） | `ft0`–`ft11`, `fa0`–`fa7`（倍精度 64bit × 20 本） | `s0`–`s15` + `FPSCR`（単精度 32bit × 16 本：HW 拡張フレーム対象） |
| FPU レジスタ（callee-saved） | `fs0`–`fs11`（倍精度 64bit × 12 本） | `s16`–`s31`（単精度 32bit × 16 本：SW で `vstmia`/`vldmia` 退避） |
| スタックアラインメント | **16 バイト境界** | **8 バイト境界**（例外入口で `CCR.STKALIGN=1` により HW 自動整列） |

### なぜ「自発的スイッチ」と「割込み起因プリエンプション」で保存集合が異なるのか

ここがコンテキストスイッチ理解の最大の分岐点です。

1. **自発的スイッチ（協調的切替：例 `k_sleep()`, `k_sem_take()`, `k_yield()`）**:
   スレッド A が自らカーネル関数を呼び出し、その奥でコンテキストスイッチ関数（例：`z_riscv_switch()`）が「通常の C 関数呼出し」として呼ばれます。この瞬間、コンパイラは **caller-saved レジスタの値は消えてもよい前提でコードを生成している**ため、OS が退避・復元すべき最小限のレジスタは **callee-saved レジスタと `sp`、`ra`（戻り先）だけ**で足ります（Cortex-M33 は PendSV 例外を経由するため、例外入口で HW が caller-saved を自動退避する点が異なります）。
2. **割込み起因プリエンプション（非同期切替：例 1000 ms 経過時のタイマ割込み）**:
   ハードウェア割込みは、スレッド A が `a0` や `t0`（Cortex-M では `r0`–`r3`, `r12`）の途中で計算している**任意の 1 命令の境界**に予告なく飛び込みます。コンパイラは割込みの発生位置を知らないため、caller-saved レジスタにも生きた計算途中値が詰まっています。したがって、割込み経由で別スレッドへ切り替える場合は、**caller-saved レジスタ群＋中断時点の PC（`mepc` / スタック上の `PC`）＋ステータス（`mstatus` / `xPSR`）を例外フレームとして退避し、さらに切替先へ移る際に callee-saved レジスタも退避する**という 2 段構えが不可欠になります。

---

## 8.2 共通カーネルの切替抽象化層（`kernel/include/kswap.h`）

共通カーネル（`kernel/sched.c` 等）は CPU アーキテクチャを一切意識せず、[`kernel/include/kswap.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/kswap.h) が提供する切替抽象化を呼び出します。Zephyr v4.3.0 には歴史的経緯とハードウェア特性の違いから、**`CONFIG_USE_SWITCH`** Kconfig シンボルで切り替える **2 つの方式**が存在します。

```mermaid
flowchart LR
    K["共通カーネル: z_reschedule() / z_pend_curr()"] --> SW{"CONFIG_USE_SWITCH"}
    SW -->|"y: RV64 (新方式)"| A1["z_swap_irqlock() -> arch_switch(new, old)"]
    A1 --> A2["z_riscv_switch() で即座に同期レジスタ切替"]
    A2 --> A3["switch_handle 書き込み完了後 ret で新スレッドへ"]

    SW -->|"n: Cortex-M33 (v4.3.0 標準)"| B1["z_swap_irqlock() -> arch_swap(key)"]
    B1 --> B2["SCB->ICSR に PENDSVSET 書込み -> 割込みマスク解除"]
    B2 --> B3["CPU が PendSV 例外へ突入 -> z_arm_pendsv() で遅延切替"]
```

| 比較項目 | 方式 A：`CONFIG_USE_SWITCH=y`（RV64 採用） | 方式 B：`CONFIG_USE_SWITCH=n`（Cortex-M33 v4.3.0 標準） |
|---|---|---|
| 共通層から呼ぶ Arch API | `arch_switch(void *switch_to, void **switched_from)` | `int arch_swap(unsigned int key)` |
| 切替タイミング | **同期的**（関数呼出しの中で即座に SP とレジスタを差し替える） | **遅延（非同期例外）**（`PENDSVSET` を立て、割込み解除直後に PendSV 例外で切替） |
| 割込みロックの解放者 | 切替先スレッドへ戻った後、共通カーネル側が `_sched_spinlock` / IRQ を解除 | `arch_swap()` が `BASEPRI`/`PRIMASK` を解除した瞬間に PendSV が発火 |
| SMP 対応の親和性 | **極めて高い**（`switch_handle` 書き込みで「旧スタック退避完了」を他コアへ原子的に通知可能） | 単一コア（UP）向け設計（Cortex-M で SMP を行う場合は `USE_SWITCH` 等別設計が必要） |
| 戻り値（`swap_data`）の伝達 | `z_swap_irqlock()` が切替復帰後に `current->base.swap_data` を返却 | `z_arm_pendsv` は例外フレームを無改変で復帰し、`arch_swap()`（`swap.c`）の C コード側が `_current->arch.swap_return_value` を返却 |
| 割込み出口からの切替 | `_isr_wrapper` が `z_get_next_switch_handle()` を呼び、必要なら同じ `z_riscv_switch` を再利用 | `z_arm_int_exit` が `PENDSVSET` を立て、NVIC Tail-Chaining で同じ `z_arm_pendsv` を再利用 |

どちらの方式も、**「協調的スイッチと割込みプリエンプションの双方で、最終的なレジスタ切替ルーチンを 1 本（RV64=`z_riscv_switch`、M33=`z_arm_pendsv`）に統一する」**という美しい設計思想を共有しています。

---

## 8.3 RISC-V 64（RV64）のタスクスイッチ完全命令トレース

ここからは `qemu_riscv64`（RV64GC、M-mode、`CONFIG_USE_SWITCH=y`）を対象に、3 つの全経路（協調的スイッチ、割込み起因プリエンプション、初回起動フレーム）をソースとアセンブリ命令レベルで追跡します。

### 8.3.1 協調的スイッチ経路：`z_riscv_switch`（`arch/riscv/core/switch.S`）

スレッド A（例：`main`）が `k_sleep(K_MSEC(1000))` を呼ぶと、共通カーネルの `z_swap_irqlock()` は次スレッド B（例：`worker`）を `next_up()` で選び、`_kernel.cpus[0].current = B` と更新したうえで、[`arch/riscv/include/kernel_arch_func.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/include/kernel_arch_func.h) の `arch_switch(void *switch_to, void **switched_from)` を呼び出します。`arch_switch()` は第 2 引数 `void **switched_from`（`&A->switch_handle`）から `CONTAINER_OF` 相当の変換（または `_current` 参照）によって旧スレッドの TCB ポインタ `struct k_thread *`（`A`）を取り出し、アセンブリ関数 **`z_riscv_switch(struct k_thread *switch_to, struct k_thread *switch_from)`**（[`arch/riscv/core/switch.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/switch.S)）へ橋渡しします（M-mode 単一特権構成 `CONFIG_USERSPACE=n` では追加トラップなしの直接関数呼出しです）。

したがって `z_riscv_switch` 入口時点のレジスタ契約は LP64D ABI どおり、**`a0` = 新スレッド `switch_to`（`struct k_thread *`）**、**`a1` = 旧スレッド `switch_from`（`struct k_thread *`）**、**`ra` = 旧スレッドの `z_swap_irqlock()` 内の戻り先アドレス**です（割込みはすでに `mstatus.MIE=0` で禁止されています）。

以下は Zephyr v4.3.0 `arch/riscv/core/switch.S` の核心部（構成条件マクロを整理した代表シーケンス）です。

```asm
/* void z_riscv_switch(struct k_thread *switch_to [a0], struct k_thread *switch_from [a1]) */
SECTION_FUNC(TEXT, z_riscv_switch)
    /* 1. 旧スレッド (a1) の callee-saved レジスタ (ra, s0..s11) を TCB 内へ保存 */
    DO_CALLEE_SAVED(sr, a1)

    /* 2. 旧スレッドのスタックポインタ sp を TCB->callee_saved.sp へ保存 */
    sr sp, _thread_offset_to_sp(a1)

    /* 3. 旧スレッドの switch_handle へ自身のアドレスを書き込み「退避完了」を確定 */
    sr a1, ___thread_t_switch_handle_OFFSET(a1)

    /* 4. (条件付き) FPU 共有時 (CONFIG_FPU_SHARING): 遅延保存/復元処理へ分岐 */
    /*    (条件付き) PMP 保護時 (CONFIG_PMP_STACK_GUARD / USERSPACE): PMP CSR 更新 */
    /*    (条件付き) TLS 有効時 (CONFIG_THREAD_LOCAL_STORAGE): tp = a0->tls へ更新 */

    /* 5. 新スレッド (a0) の TCB からスタックポインタ sp を復元 */
    lr sp, _thread_offset_to_sp(a0)

    /* 6. 新スレッド (a0) の callee-saved レジスタ (ra, s0..s11) を復元 */
    DO_CALLEE_SAVED(lr, a0)

    /* 7. 新スレッドの ra へジャンプ (実質 jalr x0, ra, 0) */
    ret
```

各命令とマクロの意味を 1 つずつ分解します。

| 命令 / マクロ | RV64 での実命令展開・オペランド解説 | 役割と設計上の深い意味 |
|---|---|---|
| `sr` / `lr` マクロ | RV64 では **`sd`（Store Doubleword: 64bit 書込み）** / **`ld`（Load Doubleword: 64bit 読出し）** に展開（RV32 では `sw`/`lw`） | 32bit/64bit 共用ソースを保つための Zephyr 独自 ASM マクロ（`arch/riscv/include/offsets_short_arch.h` 等で定義） |
| `DO_CALLEE_SAVED(sr, a1)` | `sd ra, _thread_offset_to_ra(a1)` および `sd s0..s11, _thread_offset_to_s0..s11(a1)` の 13 命令展開 | 旧スレッドの戻り先 `ra` と全 callee-saved レジスタを旧 TCB の `callee_saved` 構造体へ退避。オフセット値はビルド時に `gen_offset_header.py` が C 構造体から自動生成するため、手書き定数のズレが起きない |
| `sr sp, _thread_offset_to_sp(a1)` | `sd sp, off(a1)` | 旧スレッドが今使っているスタック先端位置を保存。以降 `sp` を書き換えても旧スタック上のローカル変数や呼出し履歴は完全に保全される |
| `sr a1, ___thread_t_switch_handle_OFFSET(a1)` | `sd a1, off(a1)`（`a1` は旧スレッドの TCB ポインタ `struct k_thread *`） | **極めて重要な同期バリア的役割**。SMP 構成では、他コアが旧スレッドを再びスケジュールしようとしても `switch_handle` が非 `NULL` になるまでスピン待機する（`arch_spin_until_switch_handle`）。すなわち「旧スレッドのレジスタ・スタック退避が完全に終わった」というハンドオフ完了宣言を兼ねる |
| FPU / PMP / TLS 条件処理 | `CONFIG_FPU_SHARING=y` 時は `mstatus.FS` を確認し `z_riscv_fpu_swap` 相当で `fs0-fs11`/`fcsr` を切替。`CONFIG_PMP_STACK_GUARD=y` 時は `pmpcfg*`/`pmpaddr*` を更新。`CONFIG_THREAD_LOCAL_STORAGE=y` 時は `ld tp, _thread_offset_to_tls(a0)` | 必要な機能だけ Kconfig でコンパイル時組込みし、不要なシステムの切替レイテンシを最小化 |
| `lr sp, _thread_offset_to_sp(a0)` | `ld sp, off(a0)` | **この 1 命令を実行した瞬間に、CPU のスタック空間が旧スレッド A から新スレッド B へ切り替わる** |
| `DO_CALLEE_SAVED(lr, a0)` | `ld ra, ...` および `ld s0..s11, ...` の 13 命令展開 | 新スレッド B が前回中断したときの `ra` と `s0`–`s11` をすべて CPU レジスタへ復元 |
| `ret` | 疑似命令 **`jalr x0, ra, 0`**（リンクを捨てて `ra` のアドレスへ無条件ジャンプ） | **新スレッド B の `ra` へ飛び、B の実行を再開する**。B が過去に協調スイッチで眠っていたなら B の `z_swap_irqlock()` 戻り先へ、B が割込みで中断されていたなら `_isr_wrapper` の復帰コードへ、B が初回起動なら `z_riscv_thread_start` へ着地する |

`z_riscv_switch` が驚くほど短い（基本パスはわずか約 30 命令）ことに注目してください。通常の関数呼出しとまったく同じ `ret` 命令でありながら、直前で `sp` と `ra` が別スレッドのものへすり替わっているため、**「A として呼び出した `z_riscv_switch` から、B として戻ってくる」**という魔法のような現象が起きます。

### 8.3.2 割込み起因プリエンプション経路：`_isr_wrapper`（`arch/riscv/core/isr.S`）

次に、スレッド A（例：`idle`）の実行中に CLINT タイマ割込み（1000 ms タイムアウト満了）が発生し、より高優先度のスレッド B（例：`main`）へプリエンプションする経路を追います。

```mermaid
sequenceDiagram
    participant A as スレッド A (idle)
    participant HW as RV64 CPU (Trap HW)
    participant ISR as _isr_wrapper (isr.S)
    participant C as sys_clock_isr / sched.c
    participant SW as z_riscv_switch (switch.S)
    participant B as スレッド B (main)

    A->>HW: 通常命令実行中に MTI 割込み発生
    HW->>ISR: mepc=PC, MPIE=MIE, MIE=0, PC=mtvec
    ISR->>ISR: A のスタックへ ESF (caller-saved + mepc + mstatus) を退避
    ISR->>ISR: nested++ / sp を z_interrupt_stacks へ切替
    ISR->>C: __soc_handle_irq -> sys_clock_announce -> z_ready_thread(B)
    C-->>ISR: ISR 終了 (切替はまだしない)
    ISR->>ISR: nested-- (最外側割込み出口を確認) / sp を A のスタックへ戻す
    ISR->>C: z_get_next_switch_handle(A) で次スレッド B を取得
    ISR->>SW: B != A なので call z_riscv_switch(a0=B, a1=A)
    SW->>SW: A の ra(_isr_wrapper内) と s0-s11, sp を A の TCB へ保存
    SW->>SW: B の sp, ra, s0-s11 を復元 -> ret
    SW-->>ISR: B が前回割込み中断していた場合: _isr_wrapper 出口へ着地
    ISR->>ISR: B のスタックから B の ESF (caller-saved + mepc + mstatus) を復元
    ISR->>B: mret (PC=B の mepc, MIE=MPIE で B 再開)
```

この経路の巧妙な点は、**`_isr_wrapper`（[`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S)）の中で `z_riscv_switch` を通常の関数として `call` している**ことです。

1. 割込み入口で `_isr_wrapper` は、旧スレッド A のスタック上に **ESF（Exception Stack Frame：`struct arch_esf`）** を確保し、すべての caller-saved レジスタ（`ra`, `t0-t6`, `a0-a7`）と CSR（`mepc`, `mstatus`）を `sd` で退避します。
2. 割込みスタック（`z_interrupt_stacks`）へ切り替えて C 言語の ISR を実行し、ネスト深度カウンタ（`_kernel.cpus[0].nested`）をデクリメントします。ネスト割込み（`nested > 0`）であれば再スケジュールは行わず、そのまま外側の ISR へ戻ります。
3. 最外側割込み（`nested == 0`）の出口で、スレッド A のスタックポインタへ戻した状態で **`z_get_next_switch_handle(interrupted_thread)`**（`kernel/sched.c`）を呼びます。戻り値 `a0` が `NULL` または現在スレッドと同じであれば切替不要としてそのまま ESF 復元→`mret` へ進みます。
4. 切替が必要（`a0 == B`）であれば、そのまま `z_riscv_switch(a0=B, a1=A)` を呼び出します。このとき `A` の `callee_saved.ra` に保存されるのは「`_isr_wrapper` の ESF 復元＋`mret` 直前のアドレス」です。つまり将来また A に順番が回ってきたとき、`z_riscv_switch` の `ret` で `_isr_wrapper` の出口に戻り、A のスタックから ESF をポップして `mret` で中断命令のど真ん中へ完全復帰できるのです。

この 2 段退避によって、**caller-saved（スタック上の ESF）と callee-saved（TCB 内の `callee_saved`）が重複なく完全に分担される**様子をメモリ配置図で確認しましょう。

```text
[割込みプリエンプションで中断された RV64 スレッド A のメモリ状態]

  A の専用スタック (RAM)                      A の TCB (struct k_thread)
+------------------------------------+      +------------------------------------+
| 高位: 中断前 A の通常関数フレーム   |      | callee_saved:                      |
+------------------------------------+      |   .ra  = _isr_wrapper 復帰ラベル   |
| ESF (struct arch_esf: _isr_wrapper |      |   .s0  = (中断時の s0/fp)          |
|  が割込み入口で sd により積む):    |      |   ...                              |
|   ra (中断時点の A の ra)          |      |   .s11 = (中断時の s11)            |
|   t0..t6 (7本: caller-saved)       |      |   .sp  ---------------------+      |
|   a0..a7 (8本: caller-saved)       |      +-----------------------------|------+
|   mepc   (中断時点の A の PC)      |                                    |
|   mstatus (MPP, MPIE 等)           |                                    |
+------------------------------------+ <--- A->callee_saved.sp が指す位置 +
| 低位: 未使用スタック領域           |
+------------------------------------+

※ 割込み実行中だけ使われた z_interrupt_stacks は nested==0 で完全に空に戻っている。
※ 再開時: z_riscv_switch が s0-s11, sp, ra を復元 -> ret で _isr_wrapper 出口へ
         -> ESF から a0-a7, t0-t6, ra, mepc, mstatus を復元 -> mret で中断命令を再開!
```

### 8.3.3 初回起動フレームの仕掛け（`arch/riscv/core/thread.c` `arch_new_thread`）

まだ一度も実行されたことがない新規スレッド（例：`worker`）に対して初めて `z_riscv_switch(a0=worker, a1=main)` が呼ばれたとき、どうやって `z_thread_entry(worker, NULL, NULL, NULL)` が始まり、しかも割込み（`mstatus.MIE=1`）が有効になった状態で走り出せるのでしょうか？ その答えが [`arch/riscv/core/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/thread.c) の **`arch_new_thread()`** が仕込む「偽の割込み退避フレーム」です。

```text
  [TCB: worker (struct k_thread)]          [worker 専用スタック (高位アドレス側)]
+---------------------------------+      +----------------------------------------+ 高位アドレス
| callee_saved:                   |      | (スタック底: stack_info.start + size)  |
|   .ra = z_riscv_thread_start    |      +----------------------------------------+
|   .sp --------------------------+----->| 初期 ESF (struct arch_esf):            |
|   .s0..s11 = 0                  |      |   esf->mepc    = z_thread_entry        |
| switch_handle = &worker         |      |   esf->mstatus = MSTATUS_DEF_RESTORE   |
+---------------------------------+      |                  (MPP=M-mode, MPIE=1)  |
                                         |   esf->a0      = entry (worker 関数)   |
  初回ディスパッチ時の実行遷移:          |   esf->a1      = p1    (NULL)          |
  1) z_riscv_switch:                     |   esf->a2      = p2    (NULL)          |
       sp = worker->callee_saved.sp      |   esf->a3      = p3    (NULL)          |
       ra = z_riscv_thread_start         |   esf->ra, t0..t6, a4..a7 = 0          |
       ret  ---> z_riscv_thread_start    +----------------------------------------+ <-- 初期 sp
  2) z_riscv_thread_start (isr.S):       |   ... 未使用スタック領域 (約 1 KB) ...  |
       ESF から a0..a3, mepc, mstatus 復元                                        | 低位アドレス
       mret ---> PC=z_thread_entry,      +----------------------------------------+
                 MIE=MPIE(1) で開始!
```

`z_riscv_switch` の末尾の `ret` 命令は、新規スレッドを特別扱いする分岐を一切持ちません。通常どおり `worker->callee_saved.ra` へジャンプすると、そこには [`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S) 内のトランポリン **`z_riscv_thread_start`**（実質的には割込み出口の ESF 復元＋`mret` ルーチンへの合流点）が待ち構えています。そこから `sp` が指す偽の初期 ESF を読み込み、`mepc = z_thread_entry`、`mstatus.MPIE = 1`、`a0..a3 = (worker, NULL, NULL, NULL)` を復元して **`mret`** を実行することで、**① 引数セット、② `z_thread_entry` への分岐、③ 割込み有効化（`MIE ← MPIE`）および特権レベル設定（`MPP`）** の 3 つを 1 命令で原子的に完了させます。

---

## 8.4 Cortex-M33（Armv8-M Mainline）のタスクスイッチ完全命令トレース

続いて `mps2/an521/cpu0` および `fpb_ra4e2`（ともに Arm Cortex-M33 / Armv8-M Mainline、Zephyr v4.3.0 標準 `CONFIG_USE_SWITCH=n`）のコンテキストスイッチを解剖します。RV64 が「すべてをソフトウェアで明示的に行う」のに対し、Cortex-M33 は**ハードウェアが例外入口・出口で自動スタッキング／アンスタッキングを行い、最低優先度の PendSV 例外へすべてのスレッド切替を集約する**という、まったく異なる設計美学を貫いています。

### 8.4.1 2 つの突入経路と NVIC Tail-Chaining

Cortex-M33 においてスレッド切替が起動される経路は次の 2 通りです。

1. **協調的スイッチ経路（スレッドからの自発的ブロック）**:
   スレッド A が `k_sleep()` 等を呼び、共通カーネルの `z_swap()` → [`arch/arm/core/cortex_m/swap.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap.c)（および `arch/arm/include/cortex_m/kernel_arch_func.h`）の **`arch_swap(key)`** へ入ります。`arch_swap()` はシステム制御ブロック **SCB->ICSR（アドレス `0xE000ED04`）の `PENDSVSET`（bit 28）に `1` を書き込み**、PendSV 例外（例外番号 14）を保留状態（Pending）にします。この時点では `BASEPRI`（または `PRIMASK`）で割込みがマスクされているため PendSV はまだ発火しません。続く命令で割込みマスクを解除した直後に、ハードウェアが自動的に PendSV 例外へ突入し、ハンドラ **`z_arm_pendsv`** が実行されます（なお、`arch_swap` 実行前に呼び出し元の割込みロック状態 `key` は旧 TCB の `arch.basepri` へ退避されています）。
2. **割込み起因プリエンプション経路（ISR 終了時の遅延切替）**:
   SysTick 割込み（`sys_clock_isr`）や外部割込みが発生すると、`z_arm_isr_wrapper` 経由で ISR が走り、`z_ready_thread()` が `_kernel.ready_q.cache` を高優先度スレッド B へ更新します。ISR の出口処理 **`z_arm_int_exit`**（[`arch/arm/core/cortex_m/exc_exit.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/exc_exit.c)）は `_kernel.ready_q.cache != current` を検知すると、同様に **`SCB->ICSR = PENDSVSET (bit 28)`** を書き込んで通常の例外復帰（`bx lr`）を行います。

```mermaid
sequenceDiagram
    participant A as スレッド A (Thread mode / PSP)
    participant NVIC as Cortex-M33 NVIC / SCB
    participant ST as SysTick ISR (Handler / MSP)
    participant PSV as z_arm_pendsv (Handler / MSP)
    participant B as スレッド B (Thread mode / PSP)

    A->>NVIC: 通常命令実行中に SysTick 割込み発生
    NVIC->>ST: HW 自動スタッキング: A の PSP へ 8ワード退避 -> MSP で ISR 開始
    ST->>ST: sys_clock_announce() -> z_ready_thread(B) -> cache = B
    ST->>NVIC: z_arm_int_exit: SCB->ICSR = PENDSVSET (bit28) 書込み -> bx lr
    Note over NVIC,PSV: Tail-Chaining: A の PSP を復元せず MSP のまま直接 PendSV へ連鎖遷移!
    NVIC->>PSV: PendSV 開始 (LR = EXC_RETURN, MSP 使用中)
    PSV->>PSV: A の r4-r11, PSP を A の TCB へ保存 / current = B
    PSV->>PSV: B の r4-r11, PSP, PSPLIM, FPU(必要時) を復元
    PSV->>NVIC: bx lr (EXC_RETURN = 0xFFFFFFFD 等)
    NVIC->>B: HW 自動アンスタッキング: B の PSP から 8ワード復元 -> Thread mode 再開
```

ここで光るのが Cortex-M ハードウェアの **Tail-Chaining（テールチェイニング）** 機能です。SysTick ISR の終了時に PendSV が Pending になっていると、CPU は「いったん A の 8 ワードを PSP からアンスタッキングして Thread mode に戻り、直後にまた PendSV 用に同じ 8 ワードを PSP へスタッキングする」という無駄なメモリアクセスを**完全に省略**し、数サイクルで Handler mode のまま直接 `z_arm_pendsv` へ飛び込みます。

### 8.4.2 なぜ PendSV の優先度を最低に設定するのか

Zephyr の初期化（`arch/arm/core/cortex_m/prep_c.c`）は、例外番号 14 の **PendSV 優先度を NVIC 上の最低優先度（数値最大）**に設定します。これには 3 つの決定的な理由があります。

1. **高優先度 ISR の割込みレイテンシを絶対に阻害しない**: リアルタイム性が厳しい通信・モーター制御・タイマ ISR が実行中、あるいはネストしている最中は、最低優先度の PendSV は決して割り込めません。
2. **ネスト割込みがすべて終わってから 1 回だけ安全に切替える**: ISR1 の最中に高優先度の ISR2 が割り込み、両方が `PENDSVSET` を立てても、ISR2 → ISR1 の順にすべて処理し終えて最後に Thread mode へ戻ろうとする瞬間まで PendSV は保留されます。したがって、**ISR の途中のスタック（MSP）を残したままスレッドを切り替えてしまう事故がハードウェア仕様上 100% 起きません**（もし ISR の途中で Thread mode へ無理に復帰しようとすると、Cortex-M は `UsageFault (INVPC)` を発生させます）。
3. **複数要因の切替要求を 1 回のコンテキストスイッチへ合流できる**: 短時間に複数割込みが別々のスレッドを起こしても、PendSV が走る時点で `_kernel.ready_q.cache` に残っている最終的な最優先スレッドへ 1 回だけ切り替わります。

### 8.4.3 `z_arm_pendsv`（`arch/arm/core/cortex_m/swap_helper.S`）の命令レベル完全解説

`z_arm_pendsv`（[`arch/arm/core/cortex_m/swap_helper.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S)）に入った瞬間、CPU の状態は次のようになっています。

- **実行モード**: Handler mode（特権状態）、アクティブスタックポインタは **MSP**（割込みスタック）。
- **旧スレッド A の基本例外フレーム**: ハードウェアがすでに旧スレッド A の **PSP** 上へ 8 ワード（`R0, R1, R2, R3, R12, LR, ReturnAddress(PC), xPSR`、計 32 バイト）を自動退避済み。
- **`LR`（`r14`）**: CPU が自動生成した特殊な復帰コード **`EXC_RETURN`**（通常 `0xFFFFFFFD` または FPU 使用時 `0xFFFFFFED`）が入っている。

以下は `z_arm_pendsv` の主要命令シーケンス（Cortex-M33 / Armv8-M Mainline 構成の代表フロー）です。

```asm
SECTION_SUBSEC_FUNC(TEXT, _HandlerModeChecked, z_arm_pendsv)
    /* 1. スケジューラ保護のため BASEPRI_MAX で割込みをマスク */
    mov.w r0, #_EXC_IRQ_DEFAULT_PRIO
    msr BASEPRI_MAX, r0

    /* 2. _kernel のアドレスと現在実行中スレッド (current = A) を取得 */
    ldr r1, =_kernel
    ldr r2, [r1, #_kernel_offset_to_current]

    /* 3. 旧スレッド A の callee-saved (r4-r11) と PSP を TCB へ保存 */
    mrs ip, PSP                                 /* ip(r12) <- 旧 PSP */
    adds r0, r2, #_thread_offset_to_callee_saved
    stmia r0, {r4-r11, ip}                      /* 9 ワード (36 B) を連続格納 */

    /* 4. [Armv8-M 固有] EXC_RETURN / CONTROL(nPRIV) / FPU (s16-s31) を条件保存 */
    /*    - CONFIG_FPU_SHARING: tst lr, #0x10 (FType==0 なら拡張フレームあり) */
    /*      -> vstmia r3, {s16-s31} で callee-saved FP レジスタを退避             */
    /*    - arch.mode_exc_return へ lr の下位バイト等を保存                       */

    /* 5. 次スレッド B を _kernel.ready_q.cache からロードし current を更新 */
    ldr r2, [r1, #_kernel_offset_to_ready_q_cache]
    str r2, [r1, #_kernel_offset_to_current]

    /* 6. [Armv8-M 固有] 新スレッド B の PSPLIM / CONTROL / FPU (s16-s31) を復元 */
    /*    - CONFIG_BUILTIN_STACK_GUARD:                                          */
    /*        ldr r0, [r2, #_thread_offset_to_stack_info_start] (等)             */
    /*        msr PSPLIM, r0                                                     */
    /*    - CONFIG_FPU_SHARING: B の EXC_RETURN.FType==0 なら vldmia {s16-s31}  */
    /*    - 新スレッドの EXC_RETURN を lr へ復元                                 */

    /* 7. 新スレッド B の callee-saved (r4-r11) と PSP を TCB から復元 */
    adds r0, r2, #_thread_offset_to_callee_saved
    ldmia r0, {r4-r11, ip}                      /* 9 ワードを連続読出し */
    msr PSP, ip                                 /* 新スレッド B の PSP へ切替! */

    /* 8. 新スレッド B の BASEPRI (arch.basepri) を復元し割込みロック解除 */
    ldr r0, [r2, #_thread_offset_to_basepri]
    msr BASEPRI, r0
    /* ※ 実際の swap_helper.S は BASEPRI 復元後に new_thread->arch.basepri = 0 へリセット */

    /* 9. EXC_RETURN による例外復帰 (HW が新 PSP から 8 ワードを自動復元) */
    bx lr
```

重要命令と Armv8-M 固有の機構を掘り下げます。

| 命令 / 機構 | オペランドとハードウェア動作の詳細解説 |
|---|---|
| `msr BASEPRI_MAX, r0` | 特殊レジスタ `BASEPRI` の安全版書込み命令。現在の `BASEPRI` より**優先度制限を弱めない範囲でのみ**値を更新する（既にさらに厳しいマスクが掛かっていれば維持する）ため、優先度設定の巻き戻しバグを防ぐ |
| `mrs ip, PSP` | 特殊レジスタ読出し命令（Move to Register from Special register）。`ip`（`r12`）に旧スレッドのプロセススタックポインタ `PSP` をコピーする |
| `stmia r0, {r4-r11, ip}` | **Store Multiple Increment After**。`r0`（`&A->callee_saved`）から昇順アドレスへ `r4, r5, r6, r7, r8, r9, r10, r11, ip(PSP)` の計 9 ワード（36 バイト）を連続書込みする。`r0` の後ろに `!`（ライトバック指定）がないため `r0` 自身の値は変化しない |
| `ldmia r0, {r4-r11, ip}` / `msr PSP, ip` | **Load Multiple Increment After** で新スレッド B の `r4-r11` と `PSP` を復元し、`msr PSP, ip` で CPU の `PSP` レジスタを新スレッドの例外フレーム先端へ差し替える |
| **FPU Lazy Stacking** (`FPCCR`, `CONTROL.FPCA`, `vstmia`/`vldmia`) | Cortex-M33 の FPU 制御レジスタ `FPCCR`（`0xE000EF34`）では通常 **`ASPEN`（bit 31: 自動状態保存有効）** と **`LSPEN`（bit 30: 遅延保存有効）** が `1` に設定される。スレッドが FP 命令を実行すると `CONTROL.FPCA`（bit 2）が `1` になり、例外入口で HW は PSP 上に 18 ワードの拡張 FP フレーム空間（`S0-S15`, `FPSCR`, 予約）だけを予約し、`FPCCR.LSPACT`（bit 0）を立てて実際のレジスタ書込みを遅延する。`z_arm_pendsv` は **`EXC_RETURN.FType`（bit 4）が `0`**（拡張フレームあり）のときだけ `vstmia` / `vldmia` で残りの callee-saved 浮動小数点レジスタ **`s16-s31`** を TCB へ退避・復元する（この `vstmia` 実行が HW の遅延保存も自動トリガして `S0-S15` を PSP へ確定させる）。FP を使わないスレッド同士の切替では一切 FPU 命令を実行せず、レイテンシをゼロに抑える |
| **`PSPLIM` 更新と順序ルール** (`CONFIG_BUILTIN_STACK_GUARD`) | Armv8-M Mainline 固有のハードウェアスタック下限レジスタ `PSPLIM`（Process Stack Pointer Limit）は、PSP が下限を下回ってスタックアクセスした瞬間に **`UsageFault`（`CFSR.STKOF`）** を発生させる。もし Thread mode で PSP 自身がアクティブな状態で不用意に更新すると、`旧PSP < 新PSPLIM` のケースでは `PSPLIM` 先行更新で、`新PSP < 旧PSPLIM` のケースでは `PSP` 先行更新で直後のスタック操作が即座に `STKOF` を起こす。`z_arm_pendsv` では **Handler mode（MSP 使用中）かつ `BASEPRI_MAX` で割込みマスク済み**のため、`msr PSPLIM` と `msr PSP` の間に PSP へのスタックアクセスは一切発生しない。安全のため汎用ルーチン（起動時やスタック切替時）では「一時的に `PSPLIM=0` へクリア → `PSP` 更新 → 新 `PSPLIM` 設定」の順序を守るのが Armv8-M の鉄則である |
| `bx lr` | 通常の分岐命令だが、遷移先アドレスの上位 8 ビットが `0xFF`（`EXC_RETURN`）であることを CPU が検知すると、**例外復帰（Exception Return）シーケンス**を発動し、`PSP` から 8 ワード（FP 拡張時は 26 ワード）を自動アンスタッキングして Thread mode へ戻る |

Cortex-M33 における基本フレーム（32 バイト）と FPU 拡張フレーム（104 バイト）のスタック配置、および `z_arm_pendsv` が TCB へ退避する領域との分担は次の図のとおりです。なお、`z_arm_pendsv`（`swap_helper.S`）は例外フレーム上の **`R0` スロット（`+0x00`）を一切書き換えません**（もし書き換えてしまうと、割込みプリエンプションで中断されたスレッドの計算途中 `R0` が破壊されてしまうためです）。`arch_swap()`（[`arch/arm/core/cortex_m/swap.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap.c)）の戻り値（例：`k_sem_take()` の成功 `0` やタイムアウト `-EAGAIN`）は、PendSV が例外フレームをそのまま復元して `arch_swap()` 内へ戻った後に、C コード側が `_current->arch.swap_return_value` を読み出して返す仕組みになっています。

```text
  [基本 8 ワードフレーム (FType=1: 32 B)]       [FPU 拡張 26 ワードフレーム (FType=0: 104 B)]
+---------------------------------------+     +--------------------------------------------+ 高位アドレス
| +0x1C  xPSR  (bit24=T, bit9=align)    |     | +0x64  Reserved (アライン調整)             |
| +0x18  PC    (中断命令アドレス)       |     | +0x60  FPSCR  (FP ステータス制御)          |
| +0x14  LR    (r14)                    |     | +0x5C  S15                                 |
| +0x10  R12   (ip)                     |     |  ...   (S0..S15: HW が Lazy Stacking 予約) |
| +0x0C  R3                             |     | +0x20  S0                                  |
| +0x08  R2                             |     +--------------------------------------------+
| +0x04  R1                             |     | +0x1C  xPSR  \                             |
| +0x00  R0    (HW が無改変で復元)      |     |  ...          > 基本 8 ワードフレーム同一   |
+---------------------------------------+     | +0x00  R0    /                             |
  ^-- callee_saved.psp (HW 自動退避済)        +--------------------------------------------+
                                                ^-- callee_saved.psp
  [SW が TCB へ追加退避する領域]
  - callee_saved: r4..r11, psp (常時 36 B)    - arch.preempt_float: s16..s31 (FType=0 時 64 B)
```

また、Armv8-M で `PSPLIM` と `PSP` を安全に更新する順序の根拠を図で整理します。

```text
低位アドレス                                                              高位アドレス
  |----[ スレッド A スタック ]----|          |----[ スレッド B スタック ]----|
  ^PSPLIM_A               ^PSP_A             ^PSPLIM_B               ^PSP_B

  [NG 例 1] A -> B で PSPLIM_B を先に書き込むと、PSP_A < PSPLIM_B となり即違反域!
  [NG 例 2] B -> A で PSP_A を先に書き込むと、   PSP_A < PSPLIM_B となり即違反域!
  [安全策]  (1) Handler mode (MSP) + 割込みマスク下で PSPLIM と PSP を両方更新 (z_arm_pendsv)
            (2) または Thread mode / 初期化時は PSPLIM=0 -> PSP 更新 -> 新 PSPLIM 設定
```

### 8.4.4 `EXC_RETURN` 32 ビット全ビットフィールド詳細（Armv8-M Mainline）

`z_arm_pendsv` の最後で `bx lr` に渡す **`EXC_RETURN`** は、単なるマジックナンバーではなく、例外復帰後のセキュリティ状態・特権モード・使用スタック・FPU フレーム有無を 1 つの 32 ビット値にエンコードした制御語です。

```text
 31                24 23                       7  6   5     4     3     2    1   0
+--------------------+--------------------------+---+----+-----+-----+-----+---+---+
|  Prefix = 0xFF     |  Reserved (all 1s)       | S |DCRS|FType|Mode |SPSEL|Res|ES |
+--------------------+--------------------------+---+----+-----+-----+-----+---+---+
  (1111_1111)          (1111_1111_1111_1111_1)         ^    ^     ^     ^        ^
                                                       |    |     |     |        +-- 0:Non-Secure / 1:Secure 例外
                                                       |    |     |     +----------- 0:MSP / 1:PSP
                                                       |    |     +----------------- 0:Handler / 1:Thread
                                                       |    +----------------------- 0:FP拡張フレームあり / 1:基本8ワードのみ
                                                       +---------------------------- 0:拡張ルール / 1:デフォルトcallee-saved規則
```

| ビット位置 | フィールド名 | 値と意味（Armv8-M Mainline / Cortex-M33） |
|---|---|---|
| `bits[31:24]` | `Prefix` | 常に `0xFF`（CPU に通常の命令アドレスではなく例外復帰トリガであることを認識させる） |
| `bits[23:7]` | `Reserved` | 常にすべて `1`（`0x1FFFF`） |
| `bit 6` | **`S`**（Secure Stack） | `1`: Secure スタックを使用、`0`: Non-Secure スタックを使用（TrustZone 非実装時は `1` 相当） |
| `bit 5` | **`DCRS`**（Default Callee Register Stacking） | `1`: デフォルト規則（基本フレームのみ HW 退避）、`0`: Non-Secure→Secure 遷移時に HW が追加で `r4-r11` も退避済み |
| `bit 4` | **`FType`**（Frame Type） | **`1`: 基本 8 ワードフレームのみ（FPU なし）**、**`0`: 拡張 26 ワードフレーム（FPU `S0-S15` + `FPSCR` あり）** |
| `bit 3` | **`Mode`** | **`1`: Thread mode へ復帰**、`0`: Handler mode へ復帰（ネスト割込みからの復帰） |
| `bit 2` | **`SPSEL`**（Stack Pointer Select） | **`1`: PSP を使用してアンスタッキング・復帰**、`0`: MSP を使用 |
| `bit 1` | `Reserved` | 常に `0` |
| `bit 0` | **`ES`**（Exception Secure） | `1`: 例外が Secure 状態で処理された、`0`: Non-Secure 状態で処理された |

実務の GDB デバッグで頻繁に出会う具体値は次の 4 つです。

| `EXC_RETURN` 値 | 二進（下位 8bit） | 復帰先の意味 |
|---|---|---|
| **`0xFFFFFFFD`** | `1111_1101` (`S=1, DCRS=1, FType=1, Mode=1, SPSEL=1, ES=1`) | **最も標準的**: Secure / Thread mode / **PSP** / 基本 8 ワードフレーム（FPU 未使用スレッド） |
| **`0xFFFFFFED`** | `1110_1101` (`FType=0`, 他は上と同じ) | Secure / Thread mode / **PSP** / **FPU 拡張フレームあり**（浮動小数点使用スレッド） |
| **`0xFFFFFFF9`** | `1111_1001` (`Mode=1, SPSEL=0`) | Secure / Thread mode / **MSP** / 基本フレーム（起動初期など） |
| **`0xFFFFFFBC`** | `1011_1100` (`S=0, DCRS=1, FType=1, Mode=1, SPSEL=1, ES=0`) | Non-Secure / Thread mode / **PSP** / 基本フレーム（TF-M 等 Non-Secure アプリ動作時） |

### 8.4.5 初回起動フレームの仕掛け（`arch/arm/core/cortex_m/thread.c` `arch_new_thread`）

Cortex-M33 でも、新規スレッド（例：`worker`）の初回起動は「特別な分岐コード」を一切持たず、`z_arm_pendsv` の通常の例外復帰（`bx lr`）をそのまま利用します。[`arch/arm/core/cortex_m/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/thread.c) の **`arch_new_thread()`** が、新スレッドのスタック上端に **「CPU が例外入口で積んだのと寸分違わない偽の 8 ワード基本例外フレーム」** をソフトウェアで手組みしておくためです。

```text
  [TCB: worker (struct k_thread)]          [worker 専用スタック (高位アドレス側)]
+---------------------------------+      +----------------------------------------+ 高位アドレス (8B 整列)
| callee_saved:                   |      | +0x1C  xPSR = 0x01000000 (T-bit=bit24!) | <-- 必須! 0 だと UsageFault
|   .v1..v8 (r4..r11) = 0         |      | +0x18  PC   = z_thread_entry           | <-- 復帰先命令アドレス
|   .psp -------------------------+--+   | +0x14  LR   = 0x00000000               |
| arch:                           |  |   | +0x10  R12  = 0x00000000               |
|   .basepri         = 0          |  |   | +0x0C  R3   = p3     (NULL)            |
|   .mode_exc_return = 0xFD       |  |   | +0x08  R2   = p2     (NULL)            |
|     (-> EXC_RETURN 0xFFFFFFFD)  |  |   | +0x04  R1   = p1     (NULL)            |
+---------------------------------+  +-->| +0x00  R0   = entry  (worker 関数)     | <-- 初期 PSP
                                         +----------------------------------------+
  初回ディスパッチ時の実行遷移:          |   ... 未使用スタック領域 (約 1 KB) ...  |
  1) z_arm_pendsv: msr PSPLIM で新下限設定後、ldmia で r4-r11, ip を復元          | 低位アドレス
  2) msr PSP, ip -> msr BASEPRI, #0 -> bx lr (0xFFFFFFFD)                         |
  3) CPU HW が上記 8 ワードを自動アンスタッキングし、                              |
     R0..R3 に引数を載せて PC=z_thread_entry (Thumb 状態) を Thread mode で開始!  +
```

ここで絶対に見落としてはならないのが **`xPSR = 0x01000000`（`INITIAL_XPSR`：bit 24 の `T` ビット＝Thumb state bit）** です。Cortex-M プロセッサは Arm 命令セットを持たず Thumb/Thumb-2 命令のみを実行できるため、`xPSR.T` が `0` のフレームから `bx lr` で復帰すると、CPU は「無効な命令状態への遷移」と判定して最初の 1 命令すら実行できずに **`UsageFault（CFSR.INVSTATE）`** を引き起こします。

---

## 8.5 4 象限徹底比較マトリクス＆ Before/After 状態遷移表

ここまで見てきた RV64 と Cortex-M33 の 2 アーキテクチャ × 2 切替契機（協調／割込みプリエンプト）を **4 象限マトリクス**として総括します。

| 比較項目 | 象限 1：RV64 協調的スイッチ | 象限 2：RV64 割込みプリエンプト | 象限 3：M33 協調的スイッチ | 象限 4：M33 割込みプリエンプト |
|---|---|---|---|---|
| 発生契機 | `k_sleep()`, `k_sem_take()`, `k_yield()` | CLINT タイマ / PLIC 外部割込み | `k_sleep()`, `k_sem_take()`, `k_yield()` | SysTick / NVIC 外部割込み |
| 切替方式 (`kswap.h`) | `CONFIG_USE_SWITCH=y`（`arch_switch`） | 同左（`z_get_next_switch_handle`） | `CONFIG_USE_SWITCH=n`（`arch_swap`） | 同左（`z_arm_int_exit`） |
| caller-saved 退避 | **不要**（ABI 契約で呼出し元負担） | **SW が退避**（`_isr_wrapper` でスタックへ ESF） | **HW が自動退避**（PendSV 入口で PSP へ 8 ワード） | **HW が自動退避**（元 ISR 入口で PSP へ 8 ワード。Tail-Chaining で再利用） |
| callee-saved 退避 | **SW が TCB へ退避**（`z_riscv_switch`: `ra`, `s0-s11`, `sp`） | 同左（`_isr_wrapper` 内から `z_riscv_switch` を呼ぶ） | **SW が TCB へ退避**（`z_arm_pendsv`: `r4-r11`, `PSP`） | 同左（Tail-Chaining 後の `z_arm_pendsv`） |
| PC / 状態の復元命令 | **`ret`**（`jalr x0, ra, 0`） | `ret`（`_isr_wrapper` へ）→ **`mret`**（`mepc`/`mstatus` 復元） | **`bx lr`**（`EXC_RETURN` で HW 自動復元） | **`bx lr`**（`EXC_RETURN` で HW 自動復元） |
| 切替時の実行スタック | 旧スレッドスタック → 新スレッドスタック | 割込みスタック → 旧スタック → 新スタック | **MSP**（Handler mode 中）→ 復帰時に新 **PSP** | **MSP**（Handler mode 中）→ 復帰時に新 **PSP** |
| スタック保護更新 | `CONFIG_PMP_STACK_GUARD=y` 時に PMP CSR 更新 | 同左 | `CONFIG_BUILTIN_STACK_GUARD=y` 時に **`PSPLIM`** 更新 | 同左 |

### Before / After レジスタ・スタック状態遷移表（`main` → `worker` 初回切替）

[app/src/main.c](../../app/src/main.c) において、`main`（優先度 0）が最初の `k_sleep(K_MSEC(1000))` を呼び出し、まだ一度も動いていない `worker`（優先度 5）へ切り替わる瞬間のレジスタ・TCB 遷移を整理します（**ソース根拠に基づく予測遷移・今回未実測**）。

| 観察項目 | RV64: Before（`z_riscv_switch` 入口） | RV64: After（`z_riscv_thread_start` → `mret` 直後） | M33: Before（`z_arm_pendsv` 入口） | M33: After（`bx lr` 例外復帰直後） |
|---|---|---|---|---|
| 実行モード / 割込み状態 | M-mode / `mstatus.MIE = 0`（禁止中） | M-mode / **`mstatus.MIE = 1`**（`mret` で有効化） | Handler mode (MSP) / `BASEPRI` ロック予定 | Thread mode (**PSP**) / **`BASEPRI = 0`** |
| `_kernel.cpus[0].current` | `&worker`（`z_swap_irqlock` が更新済み） | `&worker` | `&main_thread`（PendSV 内で更新前） | **`&worker`**（`ready_q.cache` から更新済み） |
| スタックポインタ | `sp` = `main` スタック内（`z_swap_irqlock` フレーム） | **`sp` = `worker` スタック底**（初期 ESF 消費後） | `MSP` = 割込みスタック、`PSP` = `main` の 8 ワード枠 | **`PSP` = `worker` スタック底**（偽 8 ワード消費後） |
| プログラムカウンタ (PC) | `z_riscv_switch` 先頭 | **`z_thread_entry` 先頭** | `z_arm_pendsv` 先頭 | **`z_thread_entry` 先頭** |
| 引数レジスタ | `a0 = &worker`, `a1 = &main` | **`a0 = worker`, `a1..a3 = 0`**（初期 ESF から復元） | `r0..r3` = 任意（`main` の値は `main` の PSP 上） | **`r0 = worker`, `r1..r3 = 0`**（偽フレームから復元） |
| `main` 側 TCB の退避状態 | まだ未退避 | `callee_saved.{ra, s0-s11, sp}` 保存完了、`switch_handle = &main` | まだ未退避 | `callee_saved.{r4-r11, psp}` 保存完了（`main` の PSP 上に 8 ワード残存） |

---

## 8.6 よくある落とし穴と設計上の注意点

コンテキストスイッチ周辺は 1 ビットの誤りが即座に原因不明のクラッシュへ直結します。BSP 開発・ポーティング・カスタム低レイヤ実装で特に致命的な 5 つの落とし穴を挙げます。

1. **`xPSR.T` ビット（bit 24）欠落による `UsageFault (INVSTATE)`**:
   Cortex-M33 のカスタムブートコードや独自フレーム構築で `xPSR` を `0` にしてしまうと、`bx lr` による復帰直後に `INVSTATE` フォルトが発生します。必ず `0x01000000`（`T=1`）を設定し、さらに C 関数ポインタの下位ビット（Thumb interworking bit 0）の扱いに注意します（例外フレームの `PC` は bit 0 をクリアした偶数アドレス、`bx` の一般関数ジャンプは bit 0=1 ですが、`EXC_RETURN` は特殊コード）。
2. **RV64 の `ret` と `mret` の混同**:
   `ret`（`jalr x0, ra, 0`）は単なる PC ジャンプであり、**`mstatus.MIE` も特権モード（`MPP`）も一切変更しません**。逆に `mret` は `mepc` へ飛びつつ `mstatus.MIE ← MPIE` かつ特権モード遷移を行います。割込み出口や初回スレッド起動（`z_riscv_thread_start`）で誤って `ret` を使うと割込みが永遠に無効のまま（あるいはユーザモードへ遷移できず）固まります。
3. **Armv8-M `PSPLIM` と `PSP` の更新順序バグ**:
   独自のアセンブリコードや Thread mode でのスタック切替時に、`PSPLIM` をクリアせずに新しい高アドレスの `PSPLIM` を先に書き込んだり、逆に旧 `PSPLIM` より低いアドレスの `PSP` へ先に切り替えたりすると、次のスタックプッシュや割込み自動スタッキングで偽の `UsageFault (STKOF)` が発生します。切替時は「Handler mode (MSP) + 割込みマスク下で両方更新する」か、「`PSPLIM = 0` → `PSP = new_psp` → `PSPLIM = new_lim`」の 3 手順を厳守してください。
4. **FPU コンテキスト破壊（`K_FP_REGS` / `CONFIG_FPU_SHARING` 未設定と ISR での浮動小数点利用）**:
   FPU を複数スレッドで共有するにもかかわらず `CONFIG_FPU_SHARING=y`（および必要に応じた `K_FP_REGS` オプション）を有効にしていない場合、コンテキストスイッチ時に `s16-s31` や `fs0-fs11` が退避されず、あるスレッドの `float`/`double` 変数が別スレッドの計算結果で静かに書き換わります。また ISR 内で浮動小数点演算（例：`printf("%f")`）を行うと、Cortex-M の Lazy Stacking が発動して ISR レイテンシが急増し、割込みスタック消費量も大きく膨らみます。
5. **割込みロック保持中のブロッキング API 呼出しとマスク解除忘れ**:
   `irq_lock()` で割込みを止めたまま `k_sleep()` や `k_sem_take()` を呼ぶと、Zephyr の `z_swap()` は切替先スレッドの割込み状態を復元してしまうため、意図せずロック区間中に他スレッドや割込みが走り、排他制御が破綻します（`CONFIG_ASSERT=y` 下ではデバッグアサーションで検出されるケースもあります）。ブロッキング API は必ず割込みロック・スピンロックを外した通常スレッドコンテキストから呼び出します。

---

## 8.7 GDB によるコンテキストスイッチ命令ステップ観察レシピ

[scripts/lab.sh](../../scripts/lab.sh) を使用して、RV64 と Cortex-M33 の両方で「1 回のコンテキストスイッチで SP と PC が差し替わる瞬間」を 1 命令単位（`stepi`）で観察する手順を示します。

### RV64（`qemu_riscv64`）：`z_riscv_switch` の命令ステップ観察

端末 1 で `./scripts/lab.sh debugserver rv64`、端末 2 で `./scripts/lab.sh gdb rv64` を起動します。

```gdb
# main 入口に到達後、z_riscv_switch の先頭命令にブレークポイントを設定
continue
break *z_riscv_switch
continue

# 入口時点の引数と SP を記録 (a0=switch_to, a1=switch_from)
p/x $a0
p/x $a1
p/x $sp
p/x $ra
p ((struct k_thread *)$a0)->base.prio
p ((struct k_thread *)$a1)->base.prio

# 機械語とアセンブリを一覧表示
disassemble /r z_riscv_switch

# 1 命令ずつ進め、ld sp, off(a0) の前後で $sp が切り替わる瞬間を確認
stepi
# (複数回 stepi を繰り返し、sp ロード直後に確認)
p/x $sp
p/x $ra
# 最後に ret を stepi すると z_riscv_thread_start (初回) または復帰先へ着地
```

### Cortex-M33（`mps2/an521/cpu0`）：`z_arm_pendsv` の命令ステップ観察

端末 1 で `./scripts/lab.sh debugserver cm33`、端末 2 で `./scripts/lab.sh gdb cm33` を起動します（[docs/validation.md](../validation.md) 記載のとおり接続直後は `z_arm_reset` に停止しています）。

```gdb
# main に到達後、PendSV ハンドラ先頭にブレークポイントを設定
continue
break *z_arm_pendsv
continue

# 入口時点の EXC_RETURN, MSP, PSP, current, cache を確認
p/x $lr
p/x $msp
p/x $psp
p/x $psplim
p _kernel.cpus[0].current
p _kernel.ready_q.cache

# 旧スレッドの PSP 上に HW が自動退避した 8 ワード例外フレームを確認
# (R0, R1, R2, R3, R12, LR, PC, xPSR の順)
x/8wx $psp

# アセンブリ表示と命令ステップ実行
disassemble /r z_arm_pendsv
# msr PSP, ip と bx lr の前後で $psp, $pc, $xpsr の変化を観察
```

> **予測値と実測の区別（重要）**
>
> - **実測済み事実（[docs/validation.md](../validation.md) より）**: 両ターゲットで GDB 接続・`main` ブレークポイント停止・`main`/`worker` 間の協調反復動作を確認済みです。
> - **ソース根拠に基づく予測値（上記ステップ観察の期待値・今回未実測）**:
>   - RV64 初回 `z_riscv_switch`（`main` → `worker`）では、入口で `((struct k_thread *)$a0)->base.prio == 5`（`worker`）、`((struct k_thread *)$a1)->base.prio == 0`（`main`）となり、`ld ra` 後の `$ra` は `z_riscv_thread_start` のアドレスを指し、`ret` 後に ESF 復元→`mret` で `z_thread_entry` へ到達することが予測されます。
>   - Cortex-M33 初回 `z_arm_pendsv`（`main` → `worker`）では、入口で `$lr == 0xFFFFFFFD`（FPU 未使用時）、`_kernel.cpus[0].current` が `main`、`_kernel.ready_q.cache` が `worker_id` であり、`msr PSP, ip` 後の `x/8wx $psp` の第 7 ワード（`+0x18`）が `z_thread_entry`、第 8 ワード（`+0x1C`）が `0x01000000` であることが予測されます。
>   - なお、GDB でブレーク停止している間は実時間タイマ（QEMU 仮想クロック）との兼ね合いでタイミング挙動が変化するため、サイクル数やリアルタイム性能の計測は GDB 停止とは切り離して行ってください。

---

## 8.8 章末演習問題・参照ソース・検証ステータス

### 章末演習問題

1. **RV64 の `ret` と `mret` の使い分け**: `z_riscv_switch` の末尾が `mret` ではなく通常の `ret` である理由を説明してください。また、その設計のままで「初回起動スレッドの割込み有効化」や「割込みで中断されたスレッドへの完全復帰」が成立するのはなぜですか？
2. **Cortex-M33 で `r4`–`r11` だけを `stmia` する理由**: `z_arm_pendsv` の中で `r0`–`r3` や `r12` を TCB の `callee_saved` に保存せず、`{r4-r11, ip}`（ここで `ip` には `PSP` の値を入れている）だけを保存している理由を、ハードウェア例外機構と AAPCS の観点から説明してください。
3. **`EXC_RETURN` ビット解読**: GDB で `z_arm_pendsv` の入口に停止したとき、`$lr` の値が `0xFFFFFFED` でした。中断されたスレッドのスタック種別（MSP/PSP）、実行モード、および FPU の使用状況について何が読み取れますか？また、このとき `z_arm_pendsv` は追加でどのレジスタを退避する必要がありますか？
4. **`switch_handle` と SMP 安全性**: RV64 の `z_riscv_switch` で、旧スレッドの `sp` を保存した**直後**に `sr a1, ___thread_t_switch_handle_OFFSET(a1)` を実行しています。もしこの命令を `DO_CALLEE_SAVED(sr, a1)` の**前**に移動してしまった場合、SMP（マルチコア）環境ではどのような深刻なバグが起き得ますか？

<details>
<summary>演習問題の解答・解説（クリックして展開）</summary>

1. **解答・解説**:
   協調的スイッチ（スレッド A → スレッド B）では、A も B も通常の C 関数呼出し（`z_swap_irqlock` → `arch_switch` → `z_riscv_switch`）として切り替わるため、CSR（`mepc`, `mstatus`）を経由する `mret` を使う必要がなく、通常の `ret`（`jalr x0, ra, 0`）だけで最速に復帰できます。一方、割込みで中断されたスレッドは `callee_saved.ra` に「`_isr_wrapper` の ESF 復元＋`mret` 直前」が保存されており、初回起動スレッドは `callee_saved.ra` に「`z_riscv_thread_start`（初期 ESF 復元＋`mret`）」が設定されています。そのため、`z_riscv_switch` の `ret` が着地先を自動で振り分け、必要なケースだけ着地先の `mret` が `mepc` と `mstatus`（`MIE` 有効化等）を復元する二段構えが美しく成立します。
2. **解答・解説**:
   Cortex-M33 では、PendSV 例外へ突入した瞬間に**ハードウェアが旧スレッドの PSP 上へ 8 ワード基本例外フレーム（`r0, r1, r2, r3, r12, lr, PC, xPSR`）をすでに自動退避している**ため、ソフトウェアでそれらを再保存する必要がありません。したがってソフトウェアが追加で退避すべきなのは、ハードウェアが自動退避しない callee-saved レジスタ **`r4`–`r11`** と、その 8 ワードフレームの場所を指し示す **`PSP`**（`mrs ip, PSP` で取得）だけです。
3. **解答・解説**:
   `0xFFFFFFED` の下位 8 ビットは `1110_1101` です。`Mode`（bit 3）= `1`（Thread mode）、`SPSEL`（bit 2）= `1`（**PSP** 使用）、`S`（bit 6）= `1` / `ES`（bit 0）= `1`（Secure 状態）、そして **`FType`（bit 4）= `0`** であることから、**「中断されたスレッドは FPU を使用しており、PSP 上に 26 ワードの拡張 FP フレーム（`S0-S15` + `FPSCR` の領域）が確保されている」**ことが分かります。このとき `z_arm_pendsv` はハードウェアが自動退避しない callee-saved 浮動小数点レジスタ **`s16`–`s31`** を `vstmia` で旧 TCB へ追加退避する必要があります（同時にこの FP 命令実行により Lazy Stacking の遅延保存も完了します）。
4. **解答・解説**:
   SMP 環境では、コア 0 がスレッド A を切り離してスケジューラロックを解放（または他コアが A を再スケジュール可能に）した瞬間、コア 1 がスレッド A を実行対象に選ぶ可能性があります。コア 1 は A の `switch_handle` が非 `NULL` になるのを待ってから A のレジスタとスタックをロードします。もし `DO_CALLEE_SAVED(sr, a1)` や `sr sp` の**前**に `switch_handle` を書き込んでしまうと、コア 0 がまだ A の `s0-s11` や `sp` を保存し終えていないうちにコア 1 が古い `sp` や未保存のレジスタを読み出して A を再開してしまい、**同一スレッドのスタックを 2 コアが同時に破壊する致命的なデータ競合**が発生します。

</details>

### 本章の参照ソース（Zephyr v4.3.0）と検証ステータス

- 共通切替抽象化: [`kernel/include/kswap.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/include/kswap.h), [`kernel/sched.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sched.c)
- RV64 実装: [`arch/riscv/include/kernel_arch_func.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/include/kernel_arch_func.h), [`arch/riscv/core/switch.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/switch.S), [`arch/riscv/core/isr.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S), [`arch/riscv/core/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/thread.c)
- Cortex-M33 実装: [`arch/arm/include/cortex_m/kernel_arch_func.h`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/include/cortex_m/kernel_arch_func.h), [`arch/arm/core/cortex_m/swap.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap.c), [`arch/arm/core/cortex_m/swap_helper.S`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S), [`arch/arm/core/cortex_m/exc_exit.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/exc_exit.c), [`arch/arm/core/cortex_m/thread.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/thread.c)
- 共通スレッドエントリ: [`lib/os/thread_entry.c`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/thread_entry.c)
- **検証ステータス**: ABI 契約・アセンブリ命令・`EXC_RETURN` ビット仕様・`PSPLIM` / Lazy Stacking 動作・初回起動フレーム構造は **ソースおよび公式アーキテクチャ仕様確認済み（Zephyr v4.3.0）**。ビルド・起動・`main`/`worker` 反復出力は [docs/validation.md](../validation.md) にて実測済み。第 8.5 節の Before/After 遷移表および第 8.7 節の `z_riscv_switch` / `z_arm_pendsv` ステップ観察値は**ソース根拠に基づく予測値（今回未実測）**です。

---

[前章: 第7章 スレッドモデルとスケジューラ設計](ch07-threads-scheduler.md) | [目次](README.md) | [次章: 第9章 時間管理・システムタイマとタイムアウトキュー](ch09-time-timers-timeouts.md)
