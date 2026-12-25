# FPB-RA4E2のリモートGDB接続

別のPC/Raspberry PiにFPB-RA4E2をUSB接続し、そこでGDB Server（J-Link GDB Serverまたは対応するOpenOCD）を起動しておけば、開発PCのVS Code・GDBからリモートデバッグできます。開発PC側にJ-Link本体をつなぐ必要はありません。

```text
開発PC (Mac/WSL)         Raspberry Pi等                  FPB-RA4E2
Zephyr SDK/GDB -------> GDB Server (TCP 2331) -------> J-Link OB / SWD
zephyr.elf              USB接続                            Cortex-M33
```

J-Linkの一般的なGDBポートは2331、OpenOCDの既定値は3333です。実際に起動しているサーバーのポートを使用してください。

## 1. 通信経路

GDBプロトコルには通常ユーザー認証・暗号化がありません。インターネットに直接ポートを公開せず、SSHトンネルまたはアクセス制御済みのVPNを使用します。

例：Raspberry Piのローカルポート2331にアクセスする場合、開発PCで以下を実行します。ユーザー名とホスト名はご自身の環境に置換してください。

```bash
ssh -N -L 127.0.0.1:2331:127.0.0.1:2331 user@raspberrypi
```

SSHセッションを維持し、別のターミナルで `nc -zv 127.0.0.1 2331` を確認します。サーバーでは可能なら `JLinkGDBServer -localhostonly 1`（その他の必要なデバイス・SWD設定も指定）として、SSH経由のみ利用します。既にサーバーが動作している場合は別のサーバーを同時起動しないでください。

## 2. CLIによる接続確認（フラッシュ書き込みなし）

リポジトリのルートからARM GDBを起動します。既存のファームウェアに接続するため、最初はELFを指定しなくても構いません。

```bash
../sdk-0.17.4/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb
```

```gdb
set architecture arm
target remote 127.0.0.1:2331
info registers
x/wx 0xe000ed00
detach
quit
```

CPUIDのPartNo（ビット15:4）が0xD21ならCortex-M33です。接続時にはCPUが停止することがあるため、他のデバッグ利用者や実行中の処理に注意してください。ここで `load` やresetは不要です。

## 3. Zephyr ELFを用いたVS Code接続

まず開発PCで `bash scripts/lab.sh build ra4e2` を実行します。既に同じELFのファームウェアが実機に書き込まれている場合に、VS CodeのRun and Debugから **FPB-RA4E2: external GDB server (attach only)** を選びF5。接続先を入力（SSHトンネルなら `127.0.0.1:2331`）します。これは既存GDB Serverへのattachで、ELFのロードやサーバー起動を行いません。ステップ実行やブレークポイントは対象CPUの状態を変えます。

実機上のファームウェアと開発PC側のELFが一致しない場合、ソース表示やブレークポイントは正しくありません。まずCLIによる接続確認を行い、書き込みが必要ならバックアップを取ったうえで別途明示的に書き込みます。既存のフラッシュやオプション設定領域を上書きする可能性があるため、本ガイドは自動書き込みをしません。

## 4. 自動実機評価（HIL）

GitHub-hosted runnerでELFをビルドし、接続済みボードを持つ専用のprivate self-hosted runnerでGDBを実行する構成が便利です。公開リポジトリから直接self-hosted runnerを呼び出さず、privateリポジトリに手動実行の実機評価ワークフローを置きます。ビルド対象のコミットを固定し、転送したELFのハッシュを検証してください。

評価は、(1) GDB接続とCPUID確認（書き込みなし）、(2) 許可とバックアップ後のELF書き込みとmain到達、(3) タイマー・セマフォ経由でworkerに到達、の順に行います。UART出力は別途確認します。

参考: [SEGGER GDB Server](https://kb.segger.com/J-Link_GDB_Server)、[Cortex-Debug external server](https://github.com/Marus/cortex-debug/wiki/External-gdb-server-configuration)、[GitHub self-hosted runner security](https://docs.github.com/en/actions/how-tos/manage-runners/self-hosted-runners/add-runners)。
