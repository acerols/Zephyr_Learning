# Zephyr Architecture Lab

**[Ethernet を 4 バイトから学ぶ　全14章](docs/ethernet/README.md)**　ネットワーク未経験の方はここから。パケットの読み方、STM32 の回路と Zephyr ドライバ、実測と更新を順に扱います。

ZephyrのOS内部を、アプリ側からカーネル、アーキテクチャ固有層、SoC/ドライバまでGDBで追跡する学習用リポジトリです。

| ターゲット | westのBOARD | 実行・デバッグ |
|---|---|---|
| RV64 | qemu_riscv64 | QEMU virt / GDB |
| Cortex-M33 | mps2/an521/cpu0 | QEMU MPS2 / GDB |
| Cortex-M33実機 | fpb_ra4e2 | Renesas FPB-RA4E2 / J-Link SWD |
| Cortex-M33実機 | nucleo_h563zi | [STM32H563ZI Ethernet・MCUboot・OTA 実習](hil/h563/README.md) / ST-LINK SWD |

Zephyr **v4.3.0**、Zephyr SDK **0.17.4**に固定します。最新版mainを直接使わず、同じソースとツールで比較します。FPB-RA4E2はこの版の標準ボード一覧にないので、同じMCUを使うEK-RA4E2のSoC定義を利用した独自ボード定義（基本はUART/GPIO、ADC/AGTWはサンプルのoverlayで追加）を同梱します。EKボードそのものとして動かすのではありません。

## 1. 準備

- Windows：WSL2 Ubuntu 24.04（以下）
- macOS（Apple Silicon / Intel）：[macOSセットアップ手順](docs/03-macos-setup.md)

### Windows / WSL2 Ubuntu 24.04

PowerShellでWSL2を未導入なら、`wsl --install -d Ubuntu-24.04` を実行し、必要に応じて再起動します。
Ubuntuターミナルで以下を実行します。

```bash
sudo apt update
sudo apt install -y git cmake ninja-build gperf ccache \
    device-tree-compiler wget python3-dev python3-venv python3-pip \
    xz-utils file make gcc gcc-multilib g++-multilib libsdl2-dev libmagic1 \
    gdb-multiarch
```

専用の空の親ディレクトリを作り、その中にこのリポジトリをcloneまたはZIP展開します。
WSLのLinuxファイルシステム（`~/dev` など）を推奨します。既存のPico用westワークスペースの中には置かないでください。

```bash
mkdir -p ~/dev/zephyr-lab
cd ~/dev/zephyr-lab
git clone https://github.com/acerols/Zephyr_Learning.git zephyr-architecture-lab
cd zephyr-architecture-lab
bash scripts/bootstrap.sh
```

ZIPの場合は `git clone` の代わりに、`~/dev/zephyr-lab/zephyr-architecture-lab` に展開してから `git init -b main; git add .; git commit -m "Initial Zephyr architecture lab"` を実行してください。

bootstrapは親にwest workspaceを作成し、Zephyr、CMSIS、CMSIS_6、Renesas HAL、SEGGER RTTを取得します。SDKはARM/RISC-V用のみ取得します。初回は数GBの空き容量とネット接続が必要です。
SDKインストーラは [公式リリース](https://github.com/zephyrproject-rtos/sdk-ng/releases/tag/v0.17.4) の固定URLとSHA-256で検証して取得します。GitHub APIのレート制限に依存しません。対象ホストはx86_64 Linux/WSL2とmacOS（arm64 / x86_64）です。macOSではHomebrewのQEMUを使用します。

```text
zephyr-lab/                        # west workspace (Git管理外)
├── .west/
├── zephyr/                        # upstream v4.3.0
├── modules/
├── sdk-0.17.4/
└── zephyr-architecture-lab/       # GitHubにコミットするのはここ
    ├── west.yml
    ├── app/
    ├── boards/renesas/fpb_ra4e2/
    ├── scripts/
    ├── docs/
    ├── .vscode/
    ├── .github/workflows/
    └── build/                     # Git管理外
        ├── rv64/
        ├── cm33/
        └── ra4e2/
```

## 2. ビルド・実行

リポジトリのルートで以下を実行します。

```bash
bash scripts/lab.sh build rv64
bash scripts/lab.sh build cm33
bash scripts/lab.sh build ra4e2

bash scripts/lab.sh run rv64
# Ctrl+A、続けてXでQEMU終了
bash scripts/lab.sh run cm33
```

期待する出力（起動バナーは省略）:

```text
architecture lab: main
main: give semaphore
worker: received semaphore
main: give semaphore
worker: received semaphore
...
```

mainスレッドが1秒ごとにsleepから復帰してセマフォを渡し、workerスレッドが待機状態から復帰します。ブート、割込み、スケジュール、コンテキストスイッチを1つのプログラムで観察できます。

## 3. GDB

ターミナル1（両方のQEMUを同時にdebugserverで動かさない）:

```bash
bash scripts/lab.sh debugserver rv64
```

ターミナル2:

```bash
bash scripts/lab.sh gdb rv64
```

GDBで `continue`、`info registers`、`stepi`、`bt` を実行できます。初期停止位置から起動処理を調べる手順は [第1章](docs/01-boot.md)。
Cortex-M33 QEMUは両方とも `rv64` を `cm33` に変更して同じ手順を実行します。ビルドごとのELFを間違えないこと。

WindowsではVS CodeのWSL拡張機能を使い、Ubuntuターミナルからリポジトリで `code .` します。macOSでは通常のVS Codeで同じリポジトリを開きます。C/C++拡張・Cortex-Debug拡張（WindowsではWSL側、Macではローカル側）をインストールするとタスクで各ビルドやQEMUを実行できます。QEMU debugserverを別ターミナルで起動した後、Run and Debugで対応するQEMU GDB設定を選択します。初回は Terminal > Run Task > build: rv64（または cm33）、続けて debugserver: rv64（または cm33）を選択します。QEMUが停止待機になったらF5で該当設定に接続し、F10/F11でステップ実行できます。VS CodeのGUIが動かない場合も上記のGDB CLIが使用できます。
IntelliSenseのcompile_commands.jsonは初期設定でRV64を参照します。Cortex-M33解析時は `.vscode/settings.json` を該当するbuildに変更してください。

## 4. FPB-RA4E2実機

[実機の手順と注意事項](docs/02-fpb-ra4e2.md) を参照してください。別PCにGDB Serverを起動する場合は [リモートGDB接続](docs/04-remote-hil.md) を参照してください。YAMLで実機のブレークポイントとRTT期待値を指定する方法は [HIL/RTT自動評価](docs/05-hil-rtt.md) を参照してください。RA4E2のコンソールはRTT、QEMUはUARTです。
実機はUSB接続してJ-Linkが認識されるホストでの書き込み・デバッグが必要です。QEMUと違って書き込みによりフラッシュが更新されます。既存のファームウェアを必要とする場合は事前にバックアップしてください。

```bash
bash scripts/lab.sh flash ra4e2
bash scripts/lab.sh debug ra4e2
```

### 実機ペリフェラルサンプル

[UARTエコーバック・ADC・AGTW・k_timer実機評価](examples/fpb_ra4e2/README.md) に、
2026年12月26日に実機で確認したアプリ、ホスト用テスト、ビルド手順、実測ログを収録しています。
OSの解析用 `app/` とは独立したサンプルです。

## 5. 学習ロードマップ

**[Zephyr RTOSアーキテクチャ解析教材（全9章）](docs/architecture/README.md)** を追加しました。RISC-V / Cortex-M33の起動・割込み・タイマ・スケジューラ・コンテキストスイッチ・同期・ドライバ・権限管理を、同じアプリのGDB観察を通して比較します。分析用の再利用可能な [Skill](.agents/skills/zephyr-architecture/SKILL.md) も用意しています。

[解析ロードマップ](docs/00-roadmap.md) → [起動処理の比較実習](docs/01-boot.md) → 割込み・タイマ・スケジューラと順に進みます。各章は共通カーネルの処理とCPU依存処理を分けて記録します。

GitHub ActionsではUbuntuとmacOS (Apple Silicon / Intel) で3ターゲットのビルドを試します。実機での動作確認は別に必要です。現時点の確認内容は [検証記録](docs/validation.md) を参照してください。

公式参考: [Zephyr v4.3.0](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0) / [RV64 QEMU](https://docs.zephyrproject.org/latest/boards/qemu/riscv64/doc/index.html) / [MPS2](https://docs.zephyrproject.org/latest/boards/arm/mps2/doc/index.html) / [FPB-RA4E2](https://www.renesas.com/ja/design-resources/boards-kits/fpb-ra4e2).
