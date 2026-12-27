# Zephyr RTOS アーキテクチャ解析教材

**対象:** Zephyr v4.3.0 / RV64 QEMU / Cortex-M33 QEMU / FPB-RA4E2。C言語とMCUのレジスタ操作・BSP開発の経験を前提に、OS内部を初めて読む人向け。

> 設計原理・リンカ/Devicetree 内部生成・アセンブリ命令レベルの網羅的解説が必要な場合は、姉妹ドキュメントの **[詳解 Zephyr RTOS ソフトウェアアーキテクチャ設計（全12章＋付録）](../book/README.md)** も併せて参照してください。

参照した upstream commit: [`3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`](https://github.com/zephyrproject-rtos/zephyr/commit/3568e1b6d5cdd51a6b964a2a1d6d29200fea2056)（v4.3.0タグの参照先）。

ここではAPIを覚えることよりも、例えば「なぜ `k_sleep()` が戻ってくるのか」を、カーネルのデータ構造からCPUのレジスタまで説明できることをゴールとします。Linuxのプロセスや仮想記憶の理解をそのまま適用せず、単一CPUの組み込みRTOSから始めます。

## 全体像

| 層 | 責務 | 入口 |
|---|---|---|
| アプリケーション | 要求する動作、スレッド間の連携 | [app/src/main.c](../../app/src/main.c) |
| 公開API | アプリとOS間の契約。引数・戻り値・呼び出し可能なコンテキスト | `include/zephyr/kernel.h` |
| 共通カーネル | 実行可能スレッド、待ち行列、時間、同期、デバイス初期化 | `kernel/` |
| アーキテクチャポート | CPU固有の例外入口、スタック構成、レジスタ退避復元 | `arch/riscv/` / `arch/arm/` |
| SoC/ボード/ドライバ | クロック、外部割込み、MMIO、ピン、周辺機器 | `soc/`, `boards/`, `drivers/`, `dts/` |

SoCはCPUコアと周辺回路を統合したチップ、ボードはそれを搭載する基板です。MMIO (Memory-Mapped I/O) はアドレス空間に周辺レジスタを割り当てる方式です。共通カーネルは原則として特定のUARTアドレスやクロック回路を知りません。

## 章構成

| 章 | 観察・学習ゴール |
|---|---|
| [01 ビルドと起動](01-build-and-boot.md) | CMake/Kconfig/DTS/ELF、リセットからmainまで |
| [02 割込み・例外](02-interrupts.md) | CSR・NVIC、例外フレーム、復帰命令 |
| [03 時間管理](03-timeouts.md) | k_sleep、tick、ハードウェアタイマ、timeoutキュー |
| [04 スレッドとスケジューラ](04-threads.md) | TCB、優先度、ready queue、待機状態 |
| [05 コンテキストスイッチ](05-context-switch.md) | RV64のレジスタ保存とCortex-M33のPendSV |
| [06 同期](06-synchronization.md) | セマフォ・mutex・spinlock、ISR間での連携 |
| [07 デバイスとドライバ](07-devices.md) | device model、初期化順序、UART/RTT、BSPの役割 |
| [08 権限・ポーティング](08-protection-porting.md) | privilege/TrustZone/PMP/MPU、実機への展開 |
| [09 総合実習](09-capstone.md) | 一連の実行をGDBとRTTで追い、説明できることを確認 |

本コースの中心はカーネル・CPUポートです。ネットワーク、ファイルシステム、電源管理、SMP、ユーザーモードの実装詳細は次の発展テーマです。

## 実習の共通手順

リポジトリのルートから実行します。未セットアップなら [README](../../README.md) を先に参照。

```bash
git -C ../zephyr rev-parse HEAD
git -C ../zephyr describe --tags --always
bash scripts/lab.sh build rv64
bash scripts/lab.sh build cm33
bash scripts/lab.sh build ra4e2
```

QEMUを1台ずつ実行し、2つのターミナルに分けます（ポート1234共有）。

```bash
# Terminal 1
bash scripts/lab.sh debugserver rv64
# Terminal 2
bash scripts/lab.sh gdb rv64
```

`cm33` でも同じ操作。gdbスクリプトは初期接続時にmainのブレークポイントを自動設定するため、起動処理を観察する場合は最初の `continue` より前に必要な入口も設定します。GDBの `info breakpoints` で番号を確認し、不要なものを `disable <番号>`。GDBでは `break 関数` で停止地点を追加、`continue` で再開、`next` でCの次行、`step` で関数内へ、`stepi` でCPU命令1個を実行。 `bt` は呼び出し履歴ですが、例外やコンテキスト切替では通常のCの履歴にならないことがあります。

静的関数・inline関数はシンボルが消える場合があります。 `info functions キーワード`、`info address シンボル`、`list ファイル:行`、`disassemble /r 関数` と `zephyr.map` で確認し、実際のELFにある位置へ置き換えてください。GDBで割込みやスリープ途中を止めると時間測定は変化します。実時間を測るときは自由実行ログを用います。

実機には[リモート接続](../04-remote-hil.md)・[HIL/RTT評価](../05-hil-rtt.md)を使用します。書き込み前にバックアップし、明示的なFLASH操作を行ってください。実機とELFを一致させることが前提です。QEMUとはメモリ配置、割込み経路、クロック、周辺回路が異なります。

## 検証レベル

- **ソース確認済み:** 各章の実装経路は [Zephyr v4.3.0 のソース](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0) を根拠にしています。
- **以前の環境検証:** Ubuntu/Apple Siliconで3ターゲットのビルドとQEMU GDB smoke test、旧版FPB-RA4E2でmainとworker到達を確認済み。詳細は [既存検証記録](../validation.md) と [RTTガイド](../05-hil-rtt.md)。
- **各章のGDB操作:** 教材内の状態値・停止順は予測であり、今回追加した全ブレークポイントを実行検証したログではありません。生成された設定が実際の有効分岐を決定します。新規RTT評価も別途必要です。

再利用Skill: [zephyr-architecture](../../.agents/skills/zephyr-architecture/SKILL.md)。Codexなど対応するツールで読み込むか、他のAIへ内容を渡して同様に解析できます。例えばリポジトリを開き、`zephyr-architecture Skillを使ってk_sleepからRV64とM33のコンテキストスイッチを比較し、各レジスタの前後とGDB手順を説明して` と指示してください。解析着手時は [仕様・検証記録テンプレート](../../.agents/skills/zephyr-architecture/references/analysis-template.md) を用います。
