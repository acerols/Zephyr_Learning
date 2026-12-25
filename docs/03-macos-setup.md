# macOSでのZephyr開発環境構築

この手順はApple Silicon（M1以降、arm64）とIntel Mac（x86_64）向けです。Windows版と同じZephyr v4.3.0 / SDK 0.17.4、同じwest manifestとVS Code設定を使用します。macOS 15をCIの対象とします。古いmacOSやRosettaでの実行は対象外です。

## 1. 必要なツール

まずターミナルを開き、CPUアーキテクチャとXcode Command Line Toolsを確認します。

```bash
uname -m
sw_vers
xcode-select -p
```

`arm64` はApple Silicon、`x86_64` はIntel Mac（またはRosetta上のシェル）です。Apple SiliconではターミナルとVS Codeをネイティブで起動してください。Command Line Toolsがなければ `xcode-select --install` を実行し、インストール完了を待ちます。

[Homebrew公式サイト](https://brew.sh/) の手順でHomebrewをインストールします（既に導入済みなら不要）。案内に従い、Apple Siliconでは `/opt/homebrew/bin/brew shellenv`、Intelでは `/usr/local/bin/brew shellenv` を現在のシェルと `~/.zprofile` に設定します。例えばApple Siliconでは次のように実行します。

```bash
eval "$(/opt/homebrew/bin/brew shellenv)"
```

続いて必要なツールを導入します。

```bash
brew install cmake ninja gperf ccache qemu dtc libmagic wget python@3.12
cmake --version
ninja --version
dtc --version
python3.12 --version
qemu-system-riscv64 --version
qemu-system-arm --version
```

Zephyr SDKはクロスコンパイラとGDBを提供しますが、SDK 0.17.4のmacOS版にはQEMUのホストツールが同梱されません。QEMUはHomebrewから導入します。この違いにより、MacのQEMUのバージョンはLinux用SDK同梱版と異なります。

## 2. リポジトリとSDKのセットアップ

既存のPico SDK等のwestワークスペースと分けるため、専用ディレクトリにcloneします。

```bash
mkdir -p ~/dev/zephyr-lab
cd ~/dev/zephyr-lab
git clone https://github.com/acerols/Zephyr_Learning.git zephyr-architecture-lab
cd zephyr-architecture-lab
PYTHON3=python3.12 bash scripts/bootstrap.sh
```

bootstrapが次を自動実行します。

1. Python 3.12の仮想環境 `.venv` とwestの作成。
2. Zephyr v4.3.0・必要なHAL等の取得とPython依存関係の導入。
3. ホストCPUを検出し、Apple Siliconなら `macos-aarch64`、Intelなら `macos-x86_64` のSDK 0.17.4とARM/RISC-Vツールチェーンだけを公式リリースから取得。
4. 各アーカイブのSHA-256を検証後、親ディレクトリの `sdk-0.17.4` に展開。

`scripts/env.sh` が仮想環境、SDKのパス、Homebrew QEMUのパスを設定します。通常のビルドでは手動で環境変数を設定する必要はありません。SDKはホスト専用のバイナリなので、MacとWindows/WSL間でコピーしないでください。

すでにリポジトリをcloneしている場合は、別途cloneせず `git pull --ff-only` で更新してからbootstrapを再実行します。古い・異なるホスト用SDKを持っている場合は、ディレクトリを退避してから再実行します。既存のビルドがある場合も、ホストやQEMUを変更した際にはbuildディレクトリを退避し再ビルドしてください。

## 3. 3ターゲットのビルド

```bash
bash scripts/lab.sh build rv64
bash scripts/lab.sh build cm33
bash scripts/lab.sh build ra4e2
```

生成されたELFは、それぞれ `build/rv64/zephyr/zephyr.elf`、`build/cm33/zephyr/zephyr.elf`、`build/ra4e2/zephyr/zephyr.elf` にあります。RA4E2のビルドに実機の接続は不要です。

## 4. QEMUとGDB

```bash
bash scripts/lab.sh run rv64
# Ctrl+A、続いてXで終了
bash scripts/lab.sh run cm33
```

出力の `architecture lab: main`、`main: give semaphore`、`worker: received semaphore` を確認します。

起動処理のデバッグは、次の2つのターミナルを使用します。

ターミナル1：

```bash
bash scripts/lab.sh debugserver rv64
```

ターミナル2：

```bash
bash scripts/lab.sh gdb rv64
```

GDBで `continue`、`stepi`、`info registers`、`bt` を実行できます。Cortex-M33は両コマンドの `rv64` を `cm33` に変更します。両方ともTCPポート1234を使うため同時起動しないでください。

このGDBはMacのアプリ自体ではなく QEMUのゲストCPUをリモートデバッグします。macOSのネイティブプロセスをGDBでデバッグするためのコード署名設定はこの手順には不要です。

## 5. VS Codeでデバッグ

[VS CodeのmacOS版](https://code.visualstudio.com/docs/setup/mac) をインストールします。Apple SiliconではArm64版、Intelではx64版（またはUniversal版）を使用してください。

1. VS CodeのCommand Palette（Cmd+Shift+P）で `Shell Command: Install 'code' command in PATH` を実行。
2. ターミナルでリポジトリへ移動し、`code .` を実行。
3. C/C++（Microsoft）とCortex-Debugをインストール。WSL拡張機能は不要。
4. Terminal > Run Taskから `build: rv64`、続けて `debugserver: rv64` を実行。
5. Run and Debugから **QEMU GDB: rv64 (start debugserver first)** を選び、F5（Macのキーボード設定によってはfn+F5）で接続。
6. ブレークポイントを設定し、Continue・Step Over・Step Intoで解析。終了したらQEMU側も停止してから、CM33の対応タスク・設定に切り替える。

リポジトリの `.vscode/launch.json` は親ディレクトリのSDK内にあるクロスGDBを指定しています。Mac側でもディレクトリ構成は同じです。VS CodeのデバッグアダプターとクロスGDBの組み合わせが動作しない場合は、まず手順4のCLIで切り分けてください。CLIが動いてGUIだけ失敗する場合は、VS CodeのDebug Consoleに出たエラーを確認します。GUIについてはMac実機でのF5操作は未検証です。

IntelliSenseは初期状態でRV64用です。CM33やRA4E2のソースを正しく表示させるには、`.vscode/settings.json` の `compileCommands` を該当ターゲットの `build/<target>/compile_commands.json` に変更してください。

## 6. FPB-RA4E2実機

[SEGGER J-Link Software](https://www.segger.com/downloads/jlink/) のmacOS版をインストールし、FPB-RA4E2のオンボードJ-LinkをMacにデータ通信対応USBケーブルで直接接続します。Windows用のusbipdは不要です。Apple Siliconでは対応版のJ-Linkを選んでください。

```bash
command -v JLinkExe
command -v JLinkGDBServer
```

コマンドが見つからない場合、インストーラーで導入した実際のJ-LinkディレクトリをPATHへ追加します。例えば `/Applications/SEGGER/JLink` にCLIが存在する場合：

```bash
export PATH="/Applications/SEGGER/JLink:$PATH"
```

この行を必要に応じて `~/.zprofile` に追記し、VS Codeは設定を反映したターミナルから起動します。J-Linkの配置やファイル名は配布版によって異なるため、実際のファイルを確認してください。

書き込みは [FPB-RA4E2実機ガイド](02-fpb-ra4e2.md) の注意事項を確認してから行います。既存ファームウェアや設定領域を変更する操作です。

```bash
bash scripts/lab.sh build ra4e2
bash scripts/lab.sh flash ra4e2
bash scripts/lab.sh debug ra4e2
```

VS Codeでは **FPB-RA4E2: J-Link (flash and debug)** を選択。Cortex-DebugでGDB Serverが見つからない場合、`.vscode/launch.json` のFPB設定に `"serverpath": "/実際のパス/JLinkGDBServer"` を追加します。MCUはR7FA4E2B9、SWDを使用します。

UARTログは `ls /dev/cu.usbmodem* /dev/cu.usbserial* 2>/dev/null` 等でポートを確認し、実際のデバイスを指定（例：`screen /dev/cu.usbmodemXXXX 115200`）。screenの終了はCtrl+A、続いてK、確認でYです。

FPB-RA4E2のボード定義は試作状態のため、Mac実機上での書き込み・UART・J-Linkデバッグは未検証です。

## 7. トラブルシューティング

| 症状 | 確認すること |
|---|---|
| SDKが実行できない / Bad CPU type | `uname -m` とSDKのホストアーキテクチャを確認。Apple SiliconではRosettaを避ける。 |
| Python依存関係が導入できない | `python3.12 --version` を確認し、必要なら既存の `.venv` を退避してbootstrapを再実行。 |
| QEMUが見つからない | `brew install qemu` と `command -v qemu-system-arm` / `qemu-system-riscv64` を確認。QEMU導入後に再ビルド。 |
| GDB接続に失敗 | debugserverが起動中か、ポート1234が別プロセスに使われていないか `lsof -nP -iTCP:1234 -sTCP:LISTEN` で確認。 |
| J-Linkを認識しない | USBデータケーブル、Mac用J-Linkのインストール、接続先を確認。`system_profiler SPUSBDataType` でUSB認識状態を確認。 |

参考: [Zephyr v4.3.0 Getting Started](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/doc/develop/getting_started/index.rst)、[SDK 0.17.4](https://github.com/zephyrproject-rtos/sdk-ng/releases/tag/v0.17.4)、[VS Code macOS](https://code.visualstudio.com/docs/setup/mac)、[SEGGER J-Link GDB Server](https://kb.segger.com/J-Link_GDB_Server)。
