# FPB-RA4E2 実機ペリフェラル評価

Zephyr v4.3.0（commit `3568e1b6d5cdd51a6b964a2a1d6d29200fea2056`）、
Zephyr SDK 0.17.4、FPB-RA4E2（R7FA4E2B93CFM）を使用します。
2026-12-26に実機で動作確認したCソースを収録しています。
OSアーキテクチャ学習用の `app/` は変更しません。

| サンプル | 内容 | 実機評価結果 |
|---|---|---|
| [uart_echo](uart_echo/src/main.c) | SCI0でポーリング式UARTエコー | 計61バイト一致、SWDで受信カウンタ0→61 |
| [peripheral_check](peripheral_check/src/main.c) | ADC0、32bit AGTW0、カーネルタイマー | ADC8回・AGTW0割込み5回・k_timer3回成功 |
| [spi_display](spi_display/src/main.c) | SPI0・ILI9341（240×320, RGB565） | 4MHzで転送成功・5色表示を目視確認 |

## 1. ビルド

Windows/WSL2またはmacOSで、[環境構築](../../README.md#1-準備)を完了し、
リポジトリのルートで実行します。Raspberry PiはJ-LinkとUARTの評価ホストとして使えます。

```bash
source scripts/env.sh
west build -p always -b fpb_ra4e2 -d build/examples/uart_echo examples/fpb_ra4e2/uart_echo
west build -p always -b fpb_ra4e2 -d build/examples/peripheral_check examples/fpb_ra4e2/peripheral_check

west build -p always -b fpb_ra4e2 -d build/examples/spi_display examples/fpb_ra4e2/spi_display

for app in uart_echo peripheral_check spi_display; do
    python3 examples/fpb_ra4e2/extract_code_flash.py \
        "build/examples/$app/zephyr/zephyr.elf" \
        "build/examples/$app/code-flash.bin"
done
```

それぞれ独立した `zephyr.elf` が生成されます。
このELFをGDBに読み込めばGDBでソースやシンボルを参照できます。

## 2. 実機への書き込み

**既存ファームウェアを上書きします。** J-Link接続ホストで他のHILジョブ・
デバッガーが動いていないことを確認し、まずコードフラッシュ全体（128KiB）を
新しい作業ディレクトリにバックアップしてください。
option-setting memory（OFS/OSIS等）やデータフラッシュは今回の試験対象外です。
Zephyrが生成する通常の `zephyr.bin` はこれらとのアドレス間の空白を含むことがあるため、
そのまま0番地に書き込まないでください。
上の抽出スクリプトはコードフラッシュのファイル-backed PT_LOADのみを抽出し、
初期SPとThumbリセットベクタを確認します。

J-Link Commander（`JLinkExe`）を使用する場合：

```bash
JLinkExe -NoGui 1 -ExitOnError 1 -device R7FA4E2B9 -if SWD -speed 4000 -autoconnect 1
```

Commanderのプロンプトで実行します。ファイル名はJ-Linkホスト上の実ファイルを指定します。

```text
savebin original.bin, 0x00000000, 0x20000
exit
```

バックアップが131072バイトであることを確認し、別途安全に保存します。
評価するアプリの `code-flash.bin` をJ-Linkホストの作業ディレクトリにコピーします。
再度Commanderを起動して次を実行します。

```text
loadbin code-flash.bin, 0x00000000
r
g
exit
```

書き込み失敗時は評価を中止してください。試験後はCommanderで
`loadbin original.bin, 0x00000000`、`savebin restored.bin, 0x00000000, 0x20000`
を実行して読み戻し、元のバックアップと `cmp original.bin restored.bin` で完全一致を確認します。
再度Commanderで `r`、`g` を実行し、既存アプリの起動を確認します。
マスイレースや保護設定変更は不要です。

## 3. UARTエコーバック

| 信号 | FPB-RA4E2 | 3.3V UART変換器 |
|---|---|---|
| TXD0 | P411 | RX |
| RXD0 | P410 | TX |
| GND | GND | GND |

通信条件は115200 baud、8 data bits、no parity、1 stop bit、フロー制御なしです。
RS-232電圧や5Vレベルを直接接続しないでください。
オンボードJ-Link VCOMの送信出力と外付け変換器TXが同じRXD0に接続される場合は、
双方を同時に駆動しないでください。実測ではJ-Link Commanderの
`VCOM disable` と `Reboot` で対応（試験後に `VCOM enable` と `Reboot` で復元）しました。
これらは当該デバッグプローブで確認済みの操作で、プローブ再起動後は再接続が必要です。
利用可能ならオンボードVCOM単独で試す方法もあります（外付けTXは外してください）。

シリアルポートを他アプリが開いていないことを確認し、UARTエコー用ファームウェアを起動後、
Linux/macOSの評価ホストで実行します。

```bash
python3 examples/fpb_ra4e2/uart_echo/serial_test.py /dev/ttyUSB0
```

ポート名は実際のデバイスに置き換えてください（macOSでは `/dev/cu.usbserial-...` 等）。
スクリプトはASCII 23バイト、制御文字を含むバイナリ6バイト、ランダム32バイトを
1バイトずつ送信し、受信内容を比較します。全成功時に `ALL ECHO TESTS PASS` を出力します。
`echo_count` はMCUが受信・エコーした回数であり、GDBの `p echo_count` で確認できます。
シリアル変換器だけのループバックと区別するため、実測ではSWDでもカウンタ変化を確認しました。
これは基本的なポーリング送受信試験で、通信速度の限界や割込み方式は未評価です。

## 4. ADCとハードウェアタイマー

ADC/AGTW用アプリを書き込み、UARTは受信専用にします。
評価ホストで以下を起動し、表示された案内に従いターゲットをリセットします。

```bash
python3 examples/fpb_ra4e2/peripheral_check/capture_test.py /dev/ttyUSB0
```

MCU側のPASSマーカーがすべて存在する場合に成功します。
[`app.overlay`](peripheral_check/app.overlay) がADC0のAN000/P000とAGTW0を有効にします。
ポートやクロック設定を実行中の別アプリと共有する場合は競合に注意してください。

- **ADC0**：`adc_channel_setup()`でチャネル0を指定し、`adc_read()`で8回変換。
  12bitなので生値の範囲は0〜4095です。実測は既知電圧を接続していないため、
  変換成功と範囲のみを確認し、電圧精度は評価していません。既知電圧で評価する場合は
  ボードのアナログ入力許容範囲・VREFHと共通GNDを確認してから接続します。
- **AGTW0**：PCLKB 50MHz、分周なし。100ms = 50,000,000 × 0.1 = 5,000,000 ticks。
  ダウンカウンタの減少を読み取り、`counter_set_top_value()`のコールバックが
  割込みコンテキストで5回実行されることを確認します。ISRではセマフォを渡すだけにし、
  UARTログはmainスレッドから出力します。
- **k_timer**：Zephyrカーネルの周期タイマーで3回の期限到達を待ちます。
  FPB-RA4E2ではSysTickがカーネルのシステムタイマーです。
  AGTWとは別の機能です。周期の合否範囲は95〜105msです。
  測定基準は `k_uptime_get_32()` であり、外部計測器による絶対精度測定ではありません。

各ドライバを追う入口（Zephyr v4.3.0）：
[ADC RAドライバ](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/adc/adc_renesas_ra.c)、
[AGT RAドライバ](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/counter/counter_renesas_ra_agt.c)、
[カーネルタイマー](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/timer.c)。

## 5. 実測記録（2026-12-26）

USB接続のJ-Link（SWD 4MHz）で書き込み、外付けFTDIからUARTを受信。
UARTエコー試験はASCII・バイナリ・ランダムの3ケース（総計61バイト）が一致し、
別途SWDで `echo_count: 0 → 61` を確認しました。

ADC・AGTW・k_timerのUARTログ（実測）：

```text
*** Booting Zephyr OS build 3568e1b6d5cd ***
RA4E2 PERIPHERAL TEST START
K_TIMER event=1 elapsed_ms=100 expirations=1
K_TIMER event=2 elapsed_ms=100 expirations=1
K_TIMER event=3 elapsed_ms=100 expirations=1
K_TIMER PASS
AGTW0 freq=50000000 period_ticks=5000000
AGTW0 downcounter first=4999934 second=4495874 ret=0,0
AGTW0 ISR event=2 interval_ms=100
AGTW0 ISR event=3 interval_ms=100
AGTW0 ISR event=4 interval_ms=100
AGTW0 ISR event=5 interval_ms=100
AGTW0 ISR count=5 interrupt_context=5 stop=0 PASS
ADC0 channel=AN000(P000) resolution=12 setup=0
ADC0 sample=1 raw=2518 ret=0
ADC0 sample=2 raw=2459 ret=0
ADC0 sample=3 raw=2348 ret=0
ADC0 sample=4 raw=2247 ret=0
ADC0 sample=5 raw=2160 ret=0
ADC0 sample=6 raw=2076 ret=0
ADC0 sample=7 raw=2008 ret=0
ADC0 sample=8 raw=1940 ret=0
ADC0 PASS
RA4E2 PERIPHERAL TEST PASS
```

試験後は128KiB全体をバックアップと照合して復元し、元のZephyrアプリが正常に起動したことを確認。
収録用に配置し直したサンプルはmacOS (Apple Silicon)で再ビルドし、
抽出したコードフラッシュ画像が実機試験時の画像とSHA-256で完全一致することを確認しました。

| サンプル | コードフラッシュ画像サイズ | SHA-256 |
|---|---:|---|
| uart_echo | 25,776 bytes | `b1d56044abefc0debf4e1e0c13a17c9c5b734e25f0babbccaf76b136e0b125c2` |
| peripheral_check | 35,492 bytes | `72657854d82edccf6ae2b8264fac6cdd753d2d7f6569450b226d7c2eda90ff6c` |

汎用ポート引数を追加したホストスクリプトと受信専用キャプチャスクリプトは、
疑似端末を使った確認（エコー成功、PASSマーカー成功、マーカーなしの失敗）を実施しました。
実機試験時のMCUソースは変更していません。
この記録は初回実機評価結果であり、CIのビルド成功とは区別します。
GPT/PWM・I2C・DMA・ADC電圧精度・SPI読み出し・SDカードは未評価です。

## 6. SPI0とILI9341

SDカード不要のSPI書き込み専用デモです。[app.overlay](spi_display/app.overlay) にSPI0（SPIA）とGPIO制御のCS/DC/RESET、Zephyr標準のMIPI DBI SPI/ILI9341ドライバを定義しています。

電源を切ってから接続してください。信号は3.3Vです。

| TFT端子 | FPB-RA4E2 | Arduinoコネクタ |
|---|---|---|
| SCK | P111 | D13 (J1-6) |
| SDI/MOSI | P109 | D11 (J1-4) |
| CS | P301 | D10 (J1-3) |
| DC/RS | P006 | D8 (J1-1) |
| RESET | P008 | D7 (J5-8) |
| GND | GND | J1-7 または J2-6/7 |
| SDO/MISO | 接続不要 | D12は未接続 |
| VCC | モジュールの定格に従う | 3.3V対応ならJ2-4 |
| LED/BL | モジュールの定格・電流制限に従う | 3.3V・電流制限抵抗内蔵のタイプではJ2-4 |

[FPB-RA4E2ユーザーズマニュアル 表8](https://www.renesas.com/ja/document/mat/fpb-ra4e2-v1-users-manual#page=20) を参照してください。バックライトの消費電流と電源容量を確認し、LEDをGPIOに直接駆動させないでください。VCC/LEDが3.3V対応か不明な場合はモジュール資料で確認してから通電します。

アプリはSPI 4MHz・8bit・ポーリング転送で初期化し、画面を8行ずつ描画します。RGB565の16bit色を上位バイトから送ります。全画面フレームバッファ（153,600 bytes）はRA4E2のRAM（40KiB）に収まらないため、240×8×2 = 3,840 bytesのバッファを繰り返し利用します。

左から赤 (0xF800)、緑 (0x07E0)、青 (0x001F)、白 (0xFFFF)、黒 (0x0000) の縦帯（幅48、高さ320ピクセル）が表示されます。UARTは115200 baud/8N1で受信専用として起動ログを取得します。初期化と転送が成功した場合の実測ログ：

```text
*** Booting Zephyr OS build 3568e1b6d5cd ***
RA4E2 SPI DISPLAY TEST START
[00:00:00.511,000] <inf> ra_spi: frequency: 4000000
ILI9341 init ret=0
ILI9341 color bars transfer ret=0 (visual check required)
ILI9341 SPI transfer PASS
```

2026-12-26にFPB-RA4E2実機で転送を確認し、カラーバーの表示も目視確認済みです。書き込み専用SPIではLCDの受信や描画の完了を読み戻せないため、UARTのPASSだけで表示成功と判定しないでください。コードフラッシュ43,112 bytes、RAM使用12,112 bytes。実機試験コードのSHA-256は `1661c40cdbffe5a303d1aac1e75c6020f3a5ab88c05e118f0ceb77de547a0520`。初回試験後は元の128KiBコードフラッシュを完全一致で復元しました。

追跡するドライバ（Zephyr v4.3.0）：[Renesas RA SPI](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/spi/spi_renesas_ra.c)、[ILI9xxx](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0/drivers/display)、[MIPI DBI](https://github.com/zephyrproject-rtos/zephyr/tree/v4.3.0/drivers/mipi_dbi)。

## 7. 動画再生・高速化の技術教材

[FPB-RA4E2 × ILI9341 動画再生（ハードウェア、通信仕様、性能検証）](../../docs/fpb-ra4e2-video/README.md) を参照してください。
