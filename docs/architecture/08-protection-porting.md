# 第8章 特権、メモリ保護とポーティング

## ゴール

RISC-VのM/U-mode、ArmのThread/Handler mode、特権、TrustZoneを混同せずに整理し、Zephyrポートの責任範囲を把握します。現在のサンプルはユーザーモード・Secure/Non-secure分割を実演する構成ではありません。

## 1. CPU権限の比較

| 観点 | RISC-V | Cortex-M33 (Armv8-M Mainline) |
|---|---|---|
| 実行特権 | M-mode (machine), S-mode (supervisor, 実装依存), U-mode (user) | privileged / unprivileged |
| 例外処理 | trapで適切な特権へ切替 | Handler mode（特権で実行） |
| 通常コード | 対象ファームウェアの設定による特権モード | Thread mode、特権/非特権どちらも可能 |
| メモリ保護 | PMP (Physical Memory Protection) | MPU (Memory Protection Unit) |
| OSへの要求 | ECALL等 | SVC等 |
| セキュリティ状態 | M/S/Uと別のISA拡張等に依存 | TrustZoneのSecure / Non-secure（実装・設定に依存） |

PMPは物理アドレス範囲にR/W/X（読込/書込/実行）権限を設定します。RISC-VのpmpaddrN、pmpcfgNはアドレス範囲とアクセス属性を設定するCSRで、通常M-modeソフトウェアが管理。MPUもメモリ範囲の権限を制限しますが、仮想→物理変換を行うMMU (Memory Management Unit) とは異なります。プロセスごとの仮想アドレスを前提としたLinux/xv6と、このlabのRTOSを分けて考えます。

Armでは次の3軸を区別します。

1. Thread/Handler mode: 通常実行か例外処理か。
2. CONTROL.nPRIV (bit0): Thread modeの特権（0=privileged, 1=unprivileged）。
3. Secure/Non-secure: TrustZone-Mで分離されたセキュリティ状態。Secureでも非特権threadはあり得ます。

SAU (Security Attribution Unit) とIDAU (Implementation Defined Attribution Unit) はセキュリティ属性を決定する仕組み。NSC (Non-Secure Callable) はNon-secure側から許可されたSecure入口へ呼び出すためのメモリ属性。Secure Gateway等の手続きが必要です。通常のSVCはTrustZoneを跨ぐ呼び出しと同義ではありません。

## 2. Zephyrのユーザーモードの概念

```text
通常の特権thread:  public API → implementation
ユーザーthread:    public API → syscall wrapper
                       → CPUの例外入口 → 検証 → implementation
                       → 例外復帰
```

syscall (system call: カーネルへのサービス要求) は特権側の処理を安全に呼ぶ境界です。API宣言の `__syscall` によって生成wrapperが作られ、設定・実行コンテキストに応じて直接実装呼出しまたはシステムコール経路を選びます。例えば `k_sem_take` のカーネル側 `z_impl_k_sem_take`、USERSPACE時の `z_vrfy_k_sem_take` は異なる責務です。検証側は引数のオブジェクト種別/アクセス権をチェックしてから共通実装へ渡します。メモリ保護とオブジェクトのアクセス許可は別の層です。

```bash
for t in rv64 cm33 ra4e2; do
    echo "=== $t ==="
    grep -E 'CONFIG_(USERSPACE|RISCV_PMP|ARM_MPU|ARM_TRUSTZONE_M|TRUSTED_EXECUTION_SECURE|TRUSTED_EXECUTION_NONSECURE|MMU)=' "build/$t/zephyr/.config" || true
done
```

PMP/MPUが設定されていても、自動的にすべてのアプリスレッドが非特権で動くとは限りません。K_USER、CONFIG_USERSPACE、メモリドメインやオブジェクト許可も確認します。M33 QEMUのボードdefconfigはSecure firmwareを選択していますが、現在のlabは別のNon-secureイメージやNSCサービスを実装していません。RA4E2については実際のビルド設定とハードウェアのセキュリティ設定を確認すること。

## 3. 新しいボード/SoCへ移すとき

同じCortex-M33でも、QEMUとRA4E2で異なるのはコアではなく周辺回路・アドレス・ブート条件等です。以下のチェックリストで問題箇所を先に分類します。

| 役割 | 確認項目 | 最小合格条件 |
|---|---|---|
| Architecture | CPUのISA、例外、スタック、スイッチ | main→worker→mainの復帰 |
| SoC | reset、クロック、IRQ controller、レジスタ、メモリ | PC/SP有効、C初期化、sys clock |
| Board | Flash/RAM、pinctrl、外部振動子、LED配線 | 正しいDTS、ボードでGPIO/UART |
| Drivers | UART/GPIO/timerのAPI・IRQ・状態 | 正常動作だけでなくtimeout/エラー |
| Build | toolchain、ABI、linker、Kconfig | ELF/mapのアドレス整合 |
| Verification | QEMU/実機の差と測定方法 | GDB到達・RTT出力・異常の証拠 |

FPB-RA4E2は既存Zephyr SoC定義を利用したカスタムボードです。[board DTS](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) では内蔵20MHz HOCO (High-speed On-Chip Oscillator) をPLLに接続、SCI0やLEDのピンを指定しています。PLL (Phase-Locked Loop) はクロックの周波数合成回路。実際の分周・各クロック速度はSoC定義・生成DTS・製品マニュアルで確認し、推定でレジスタを書き換えないこと。実機とQEMUでflashアドレスを共通固定値にしないでください。

VisionFive 2 Liteへの展開ではRISC-Vのカーネル共通部分は再利用できますが、QEMU virtとJH7110系SoCは別物です。実機のブートファームウェア、実行モード、メモリマップ、割込みコントローラ、タイマ、UART、クロック、デバッグ接続に対するポートをそれぞれ確認する必要があります。

## 4. 実習：変更せず確認する

RV64 GDBでmain停止時に `p/x $mstatus`、 `p/x $pmpcfg0`（GDBが公開する場合）を参照。MPPは現在モードそのものではなくtrap復帰先の特権情報なので、MPPだけで現在の特権を断定しないこと。M33は `p/x $control`（公開される場合）と `p/x $xpsr` を参照し、nPRIV とIPSRを読む。Secure/Non-secureバンクのどちらが観察対象かはデバッガの情報も必要です。保護レジスタへの書き込みや故障誘発は今回行いません。

Q: Secure=privilegedか？  
A: 別の軸です。Secure/Non-secureはセキュリティ属性、privileged/unprivilegedはアクセス特権です。

Q: 同じMCUを使う別ボードの定義をそのまま使えるか？  
A: SoC部分は共有可能ですが、基板固有のピン、発振器、メモリ、デバッグ回路などを確認してボード定義を分離します。

**出典:** [arch/riscv/core/pmp.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/pmp.c), [arch/riscv/core/userspace.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/userspace.S), [arch/riscv/core/isr.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/riscv/core/isr.S), [arch/arm/core/cortex_m/swap_helper.S](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/cortex_m/swap_helper.S), [arch/arm/core/mpu/arm_mpu.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/arch/arm/core/mpu/arm_mpu.c), [boards/arm/mps2/mps2_an521_cpu0_defconfig](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/boards/arm/mps2/mps2_an521_cpu0_defconfig), [kernel/sem.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/sem.c), [RISC-V Privileged Specification](https://docs.riscv.org/reference/isa/priv/machine.html)。実機セキュリティ状態、PMP/MPUの設定値は今回未測定。
