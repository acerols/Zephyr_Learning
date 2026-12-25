# FPB-RA4E2の実機デバッグ

このリポジトリ独自のボード定義です。Zephyr v4.3.0のEK-RA4E2は参考にしていますが、FPBのピンやクロックを区別しています。

- MCU: R7FA4E2B93CFM、Cortex-M33、128 KB code flash、40 KB SRAM。
- デバッグ: 基板のJ-Link OB、SWD、デバイス名 R7FA4E2B9。
- コンソール: SEGGER RTT（チャネル0）。SCI0、P411 TX／P410 RX、115200 8N1（J-Link VCOM）はUARTとして利用可能だが、デフォルトコンソールには使用しない。
- LED1 P207、LED2 P206、ユーザースイッチ P304。
- デフォルトのハードウェアでは24 MHz水晶への接続ジャンパは開放。HOCO 20 MHzを利用するボード定義。PLL 200 MHz、ICLK 100 MHzを意図している。
- UART/GPIO以外のボード固有デバイスはこの初期版の対象外。

出典: [FPB-RA4E2 v1ユーザーズマニュアル](https://www.renesas.com/ja/document/mat/fpb-ra4e2-v1-users-manual) §4.3、§5.3、§5.4、[RenesasのSCI0 VCOM例](https://github.com/renesas/i2c-control-interrupt-driven)、[Zephyr EK-RA4E2定義](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0/boards/renesas/ek_ra4e2)、[FPB-RA4E1のクロック定義](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0/boards/renesas/fpb_ra4e1)。

## USBとデバッグ

macOSでのUSB接続・J-Link設定は [macOSセットアップ手順](03-macos-setup.md#6-fpb-ra4e2実機) を参照してください。Macではusbipdは不要です。

WSL2でのビルドはUSB不要。実機書き込みには [SEGGER J-Link Software](https://www.segger.com/downloads/jlink/) をWSL/Linuxにインストールし、WindowsのUSBデバイスを[usbipd-win](https://learn.microsoft.com/windows/wsl/connect-usb)でWSLへ接続する必要がある。

Windows PowerShellの管理者権限で、接続するJ-LinkのBUSIDを確認する。
```powershell
usbipd list
usbipd bind --busid <BUSID>
usbipd attach --wsl --busid <BUSID>
```
Ubuntu側で `lsusb` を確認する。J-Linkデバイスのアクセス権が必要なら、SEGGERのudevルールを導入する。USB分離でWindows側VCOMが一時的に利用できなくなる点にも注意。

```bash
bash scripts/lab.sh build ra4e2
bash scripts/lab.sh flash ra4e2
bash scripts/lab.sh debug ra4e2
```

GDBで `break main`、`continue`。書き込み前にJ-Linkが正しいMCUに接続され、既存ファームウェアが不要なことを確認する。J-Linkの接続ダイアログでデバイスの解除・全消去を要求された場合は、内容を理解するまで承認しない。

WindowsでJ-Linkをそのまま使う場合はSEGGER Ozoneで `build/ra4e2/zephyr/zephyr.elf` を開く方法もある。Windows側からELFを開けるパスを指定し、デバイス R7FA4E2B9、SWD、USBを選択する。ビルド元ソースパスはWSLなのでソース検索パスの設定が必要になる場合がある。

実機で未確認な場合は、リセットハンドラ、`main`到達、RTT出力の順で確認する。書き込みが成功しただけでボード移植が成功したとは判断しない。[YAML駆動HIL/RTT](05-hil-rtt.md) で自動評価できます。


## VS Code から直接デバッグ

WindowsではWSL拡張で開き、Cortex-DebugをWSL側にインストールする。macOSではローカルにインストールする。SEGGERのLinux用GDB Server（通常は `JLinkGDBServerCLExe`）がPATHにあることを確認する。PATHにない場合は `.vscode/launch.json` のFPB設定へ `"serverpath": "/実際のパス/JLinkGDBServerCLExe"` を追加する。

Run and Debugから **FPB-RA4E2: J-Link (flash and debug)** を選びF5。preLaunchTaskがビルドを実行し、Cortex-DebugがJ-Linkに接続してフラッシュを書き込み、mainにブレークする。起動処理を追う場合は runToEntryPoint を削除し、リセット時の停止状態から観察する。これは実機に書き込む操作であり、既存のコード・設定領域のバックアップが必要な場合は先に保存する。
