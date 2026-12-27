# 4. LCDとZephyrの構成

## ハードウェア
FPB-RA4E2（Cortex-M33）からSPIでILI9341を駆動します。既存のSPI表示実験と同じArduinoヘッダーです。

| LCD端子 | FPB-RA4E2 | 意味 |
|---|---|---|
| SCK | D13 / P111 | ビット転送クロック |
| SDI (MOSI) | D11 / P109 | データ送信 |
| CS | D10 / P301 | 選択（Active Low） |
| DC/RS | D8 / P006 | 命令/データ選択 |
| RESET | D7 / P008 | リセット（Active Low） |
| GND | GND | 共通基準 |
| VCC/LED | 3.3 V（J2-4） | モジュールが3.3 V対応・LED電流制限ありの場合のみ |

MISOは表示専用なら未接続でもよく、D12/P110はSPIピンとして定義しています。電源OFFの状態で配線してください。LCDはwrite-only指定なので画素を読み戻しできません。

## RGB565
色は0〜1の線形RGBの3成分で計算します。LCDへ送る前に [0,1] にクランプ（範囲内に制限）し、sqrtで簡易的なガンマ変換（γ=2.0近似）を行います。最後に赤5ビット・緑6ビット・青5ビットへ丸めます。

```text
bit15..11 = R (0..31)
bit10..5  = G (0..63)
bit4..0   = B (0..31)
pixel = (R << 11) | (G << 5) | B
```

線形RGB=(0.25,0.25,0.25)はgamma変換で全成分0.5、丸めでR=16,G=32,B=16、(16<<11)|(32<<5)|16=0x8410となります。例：赤=0xF800、緑=0x07E0、青=0x001F。RAのメモリはリトルエンディアンですがILI9341のSPIでは上位バイトが先、赤は F8 00 の順。sys_put_be16() で変換します。

## ストライプ方式
全フレームメモリは 240×320×2=153,600 B でRA4E2のRAM容量40 KiB（40,960 B）を超えます。この実装は4行のストライプ（横長の帯）だけを保持します。240×4×2=1,920 B（RAM全体の約4.7%）。描画→送信→再利用を80回繰り返します。LCD側のGRAM（Graphic RAM）が画像を保持するためMCUに全画面バッファは不要です。

## Zephyrデバイス
- app.overlay: SPIピン、CS/DC/RESET、MIPI-DBI（SPI経由の表示インターフェイス）、ILI9341、4 MHz、解像度、deferred-init（明示的に初期化する）を宣言。
- prj.conf: GPIO、SPI、Display、UART、数学ライブラリ、4 KiB main stack、有効化した最適化。
- main.c: device_init→display_get_capabilities→display_blanking_off→display_write。Device APIはデバイスポインタを渡して下位ドライバへ処理を委譲。
- display_buffer_descriptor: width=240, height=4, pitch=240（1行のピクセル数）、buf_size=1920（バイト数）。
- display_write(lcd,0,y,&desc,stripe) が指定された矩形をLCDへ送ります。

## 描画ループの追跡
y=0 のストライプでは row=0..3（画面の0〜3行）、x=0..239。画素offset=(row×240+x)×2。最初の画素のoffset=0、最後の画素は (3×240+239)×2=1918（1918,1919バイト）。display_write完了後、y=4のストライプで同じバッファを上書きし4〜7行を送ります。LCD側はpitchが240なので次行は240画素先になります。最終回はy=316で316〜319行を送り完了します。

PCのPPMはRGB565の各チャンネルを8bitに復元してファイルに出力する参照画像で、LCD転送のF8 00のような2バイト列とは異なります。

## Devicetreeとビルド
pinctrlのpselsは各端子の周辺機能（SPIA）とポート番号を指定します。SPIはCSがLowの間にSCKとMOSIを使って転送し、DC=Lowで命令、Highで命令パラメータまたは画素データを表します。RESETはLowでLCDをリセット。mipi-max-frequencyはSPI転送に使う上限周波数。chosenのzephyr,displayはmain.cが取得する論理的な表示デバイスです。

CMakeLists.txtで BOARD_ROOT を本リポジトリルートに設定し、find_package(Zephyr) でビルドシステムを読み、target_sources() で main.c と raytrace.c をアプリへ組み込みます。prj.conf のCONFIG_NEWLIB_LIBCは sqrtf 等のC数学関数を利用するための設定です。CONFIG_MAIN_STACK_SIZE=4096はメインスレッドのスタック領域、CONFIG_SPEED_OPTIMIZATIONSは速度重視の最適化指定。コードと設定の変更後はpristineビルドを行います。

device_init() の結果が0かつdevice_is_ready()が真であることを確認します。capsから解像度とRGB565を検証し、不一致なら転送せず終了します。display_writeが0以外を返したら転送失敗として中断し、PASSは出しません。

## 自作課題
まず単色ストライプを表示し、赤青が逆ならRGB565とバイト順を確認する。render_pixelを呼び出すように変更し、全画面を描画する。

実際にMCUへ書き込み、表示とログを確認する手順は [第5章](05-run.md) へ進んでください。
