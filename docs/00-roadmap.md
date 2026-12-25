# 解析ロードマップ

同じアプリを反復実行し、OSが提供するAPIとCPU固有処理の境界を確認します。アプリを変えるのは、機能ごとの観察に必要になってからです。下表はテーマ別の全体ロードマップです。カーネル・アーキテクチャの実習教材（全9章）は [こちら](architecture/README.md) にまとめました。章番号は教材の新しい構成と異なります。

| 章 | テーマ | 共通層 | RISC-V | Cortex-M33 |
|---|---|---|---|---|
| 0 | ビルドの構造 | west, CMake, Kconfig, DTS, ELF | rv64の生成物 | M33の生成物 |
| 1 | 起動 | kernel/init.c | reset.S, z_prep_c | reset.S, vector_table.S |
| 2 | 割込み・例外 | IRQ API, ISR | mtvec, mcause, mepc, mie | NVIC, VTOR, IPSR, EXC_RETURN |
| 3 | タイマと時間 | timeout, tick, k_sleep | RISC-V machine timer | SysTick |
| 4 | スレッド | k_thread, 優先度, ready queue | arch_new_thread | arch_new_thread |
| 5 | コンテキストスイッチ | scheduler, z_reschedule | switch.S, isr.S | PendSV, swap_helper.S |
| 6 | 同期 | k_sem, k_mutex, wait queue | 割込みマスク | BASEPRI / PRIMASK |
| 7 | ユーザーモード | syscall, memory domain | U-mode、PMP | Thread mode、MPU、SVC |
| 8 | ドライバモデル | device, init levels, devicetree | QEMU UART/PLIC | MPS2 UART / FPB SCI0/ICU |
| 9 | セキュリティ | 権限制御の整理 | PMP、後にM/S/U-mode | TrustZone-M、後にSecure/NS |
| 10 | ポーティング | SoCとボードの責務 | VisionFive 2 Lite（別作業） | FPB-RA4E2のボード定義 |

最初は単一CPU、SMPなし。QEMU RV64の標準構成はM-modeであり、Linux/xv6のS-modeと同じではありません。M33のQEMUはSecureビルドを使用します。TrustZoneのSecure/Non-secure分割を最初から有効にするわけではありません。

## 解析時の記録テンプレート

1. 今回の観察目的・API呼び出し
2. ブレークポイントとアセンブリ
3. CPUレジスタ/スタックの前後の値
4. 共通層とCPU依存層が切り替わる箇所
5. QEMUと実機の差分及び原因
