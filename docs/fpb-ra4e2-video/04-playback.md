# 04 ビルド・書き込み・再生

## 1. 環境

- ビルドPC：MacまたはWindowsのWSL2 (Ubuntu)。[macOS手順](../03-macos-setup.md)、[リポジトリの準備手順](../../README.md)。
- ビルド対象：Zephyr v4.3.0、Zephyr SDK 0.17.4、カスタムボード `fpb_ra4e2`。
- 再生ホスト：Raspberry Pi 5（Linux、Python3、FFmpeg、J-Link Software）。
- 3.3V対応外付けUSB-UART（FT232Rを実測）。USBデバイス名は自分の環境に置き換えます。

Piに必要なパッケージの例：

```bash
sudo apt update
sudo apt install python3 ffmpeg usbutils
ffmpeg -version
ls -l /dev/serial/by-id/
lsusb
```

J-Link Softwareは[SEGGER公式サイト](https://www.segger.com/downloads/jlink/)からPiのOS・CPUに合う版を導入します。USB-UARTの利用権限はディストリビューションの設定を確認してください。例えばDebian系ではdialoutグループが一般的です。別のデバッグプローブやUARTを操作しないよう、機器の識別を必ず行います。

## 2. 実用版のビルド

リポジトリのルートでBashを起動し、既存のZephyrワークスペースを使います。

```bash
bash scripts/bootstrap.sh  # 初回のみ
source scripts/env.sh
APP=examples/fpb_ra4e2/spi_video_delta
west build -p always -b fpb_ra4e2 -d build/examples/spi_video_delta "$APP" -- \
  -DEXTRA_DTC_OVERLAY_FILE="$PWD/$APP/dtc.overlay" \
  -DVIDEO_WIDE=ON
python3 examples/fpb_ra4e2/extract_code_flash.py \
  build/examples/spi_video_delta/zephyr/zephyr.elf \
  build/examples/spi_video_delta/code-flash.bin
```

このコマンドは8bitコマンド・32bit描画データ、DTC転送を有効にします。実機評価時のコードフラッシュ画像は48,448 bytes、SHA-256は `d305e9121fb4dda986914a38a559d8647b235aeb17a59bb0c574ddc8884df4ad` でした。コンパイラ、ソースパス、ビルド環境が異なるとハッシュが変化する場合があります。再評価では自分のビルド画像と書き込み読み戻しを比較します。

使用するのは抽出した `code-flash.bin` です。ZephyrのELFにはoption-setting memory等の領域が含まれる場合があり、距離の離れたアドレスを含む通常のバイナリを0番地から書き込まないでください。

## 3. Piに転送

```bash
# 以下の Pi ホスト名とユーザーを環境に合わせて変更
ssh user@raspberrypi5.local 'mkdir -p ~/ra4e2-video'
scp build/examples/spi_video_delta/code-flash.bin user@raspberrypi5.local:~/ra4e2-video/
scp "$APP"/{player,delta_stream,stream}.py user@raspberrypi5.local:~/ra4e2-video/
```

動画は自分で利用できるローカルのファイルを使います。必要なら同じディレクトリへコピーしてください。音声は変換・再生しません。

## 4. 既存ファームウェアを保存

**この手順は既存ファームウェアを上書きします。** RA4E2のHIL、GDB、他の書き込みジョブが停止していること、選択されたJ-LinkがRA4E2専用であることを確認します。新しい作業ディレクトリで行い、既存のoriginal.binを上書きしないでください。

Pi側でJ-Link Commanderを起動：

```bash
cd ~/ra4e2-video
JLinkExe -NoGui 1 -ExitOnError 1 -device R7FA4E2B9 -if SWD -speed 4000 -autoconnect 1
```

Commanderのプロンプト内：

```text
h
savebin original.bin, 0x00000000, 0x20000
exit
```

```bash
wc -c original.bin
sha256sum original.bin code-flash.bin
```

コードフラッシュ全体は131,072 bytes（0x20000）。サイズが一致しなければ書き込みを中止します。コードフラッシュのみを扱い、データフラッシュ・OFS・セキュリティ設定・保護領域には変更を加えません。バックアップを大切に保持します。

外付けUSB-UARTのTXがオンボードVCOMのTXと競合しないようにします。今回のJ-LinkプローブではCommanderの非ターゲット接続で `VCOM disable`、別セッションで `Reboot` を実行しました。

```text
J-Link> VCOM disable
J-Link> exit
J-Link> Reboot
```

Rebootはデバッグプローブ自体の再起動です。USBデバイスが再認識されたことを `lsusb` で確認してからSWD再接続します（実測のUSB IDはVCOM無効時1366:1020、有効時1366:1024）。別プローブでは操作・IDが異なるので、一般化しないでください。

## 5. 書き込みと読み戻し

J-Link Commanderで：

```text
h
loadbin code-flash.bin, 0x00000000
savebin programmed.bin, 0x00000000, <code-flash.binのバイト数>
exit
```

`<...>` は実際のファイルサイズに置き換えます。今回の画像なら0xBD40（48,448 bytes）です。

```bash
cmp code-flash.bin programmed.bin
sha256sum code-flash.bin programmed.bin
```

完全一致した場合のみ再生に進みます。書き込みエラー時は後述の復元手順へ進みます。

## 6. FTDI latency timerの変更（任意）

LinuxのFTDIドライバの latency_timer は受信USB転送がホストに届くまでの待ち時間に影響します。今回、16msから1msへ変更してACK待ちを短縮しました。

実際のFTDIポートが `/dev/ttyUSB0` であることを確認したうえで：

```bash
TIMER=/sys/bus/usb-serial/devices/ttyUSB0/latency_timer
cat "$TIMER"
original_latency=$(cat "$TIMER")
printf '1\n' | sudo tee "$TIMER"
cat "$TIMER"
```

sysfsが存在しないアダプタではこの手順を省略してください。試験が終わったら `printf '%s\n' "$original_latency" | sudo tee "$TIMER"` で元に戻します。設定はFTDI専用で、他のUSBデバイスには適用しません。

## 7. 動画の検証と再生

Pi側の動画ファイル名を `video.mp4` と仮定します。まずポートに触れず検証できます。

```bash
python3 player.py --video video.mp4 --fps 30 --frames 120 --verify-only
```

成功例は `ENCODE PASS frames=120 wire_bytes=...`。これは各2値フレームの可逆圧縮検証であり、実機評価ではありません。

実機再生：

```bash
python3 player.py --video video.mp4 --port /dev/ttyUSB0 --fps 30
```

別ターミナルのJ-Link Commanderで `r`、`g` を実行してMCUを再起動します。ホストが先にポートを開き、起動メッセージ `VIDEO READY` を受信できるようにします。画面は左90度回転して表示するようにFFmpegで変換しています。再生は映像ストリームのみです。

| 引数 | 意味 |
|---|---|
| `--video` | 実際に利用できるローカル動画 |
| `--port` | Linuxシリアルデバイス |
| `--fps 30` | FFmpegの出力FPS・再生速度の上限 |
| `--seek 35` | 35秒から再生 |
| `--frames 120` | 120フレームに限定 |
| `--unpaced` | 速度制限をせず最大スループットを測る |
| `--verify-only` | シリアルに接続せず符号化、再構成結果を検証 |

`--unpaced` の例：

```bash
python3 player.py --video video.mp4 --port /dev/ttyUSB0 \
   --fps 30 --seek 35 --frames 120 --unpaced
```

公開コードのCLIは、実験時のスクリプトを汎用化したものです。再生のロジックは同一ですが、CLIの実装・入力準備やタイミングを計測した範囲は[評価](06-validation.md)で区別します。

## 8. 比較用ビルド

全画面1bit・CPUポーリング：

```bash
APP=examples/fpb_ra4e2/spi_video_profile
west build -p always -b fpb_ra4e2 -d build/examples/video_poll "$APP"
```

同じ全画面1bit・SPI DTC：

```bash
west build -p always -b fpb_ra4e2 -d build/examples/video_dtc "$APP" -- \
  -DEXTRA_DTC_OVERLAY_FILE="$PWD/$APP/dtc.overlay" \
  -DEXTRA_CONF_FILE="$PWD/$APP/dtc.conf"
```

LUTと32bit SPI：

```bash
APP=examples/fpb_ra4e2/spi_video_opt
west build -p always -b fpb_ra4e2 -d build/examples/video_wide "$APP" -- \
  -DEXTRA_DTC_OVERLAY_FILE="$PWD/$APP/dtc.overlay" -DVIDEO_WIDE=ON
```

各アプリのELFから前述の抽出スクリプトで画像を作り、同じバックアップ/書き込み手順を踏みます。比較用ホストは `spi_video_profile/stream_mono.py` と同フォルダの `stream.py` をPiへコピーし、`python3 stream_mono.py --port /dev/ttyUSB0 --video video.mp4 --frames 120` を実行します。これは35秒から30fpsの120フレームを最大速度で送ります。

実験のIRQパイプライン設定は `spi_video_opt` の `-DVIDEO_PIPELINE=ON` と `-DEXTRA_CONF_FILE=.../pipeline.conf` です。ただし2フレーム同時送信クレジットが必要で、受信オーバーランを確認したため実用版としては採用しません。

## 9. 試験終了後の復旧

先に再生スクリプトを停止してシリアルポートを閉じます。J-Link Commanderで次を実行します。

```text
h
loadbin original.bin, 0x00000000
savebin restored.bin, 0x00000000, 0x20000
exit
```

```bash
cmp original.bin restored.bin
sha256sum original.bin restored.bin
```

一致したらCommanderで `r`、`g` を実行します。VCOM状態を変更した場合は当初の状態に戻します。今回の試験では `VCOM enable` → `Reboot` → USB再認識、latency_timer=16を確認しました。手順6で変更した値は元の値へ戻します。

評価スクリプトでflashバックアップ・復旧を自動化した場合も、finallyでの復旧、読み戻し比較、VCOM復元を確認してください。SIGKILLやPiの電源断ではfinallyは実行されないため、original.binを残して手動復旧できるようにします。
