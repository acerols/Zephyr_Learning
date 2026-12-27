# 01 ハードウェア構成

## 機材と役割

| 機材 | 役割 |
|---|---|
| FPB-RA4E2 | Cortex-M33、200 MHzのCPUクロック、128 KiBコードフラッシュ、40 KiB RAM |
| ILI9341 TFT (240×320) | SPI/MIPI DBI接続のグラフィックLCD |
| Raspberry Pi 5 | Linux上でFFmpegによる動画変換、PythonによるUART送信、J-Linkで書き込み |
| 外付けFT232R USB-UART | USBから3.3V UARTへの変換、最大3 Mbaudで試験 |
| オンボードJ-Link | USBからSWD経由で書き込み・GDB、コードフラッシュ読み戻し |
| MacまたはWindows/WSL2 | Zephyrのビルド、ソース解析・デバッグ |

構成図：

```text
ビルドPC -- ELF/コードフラッシュ画像 --> Raspberry Pi 5
                                             | USB
                                             +-- オンボードJ-Link -- SWD --> RA4E2
                                             |
                                             +-- FT232R -- UART SCI0 <----> RA4E2
                                                                             | SPI0
                                                                             | CS/DC/RESET
                                                                             v
                                                                      ILI9341 240×320
```

SDカードやハードウェア動画デコーダ、外部RAMは不要です。動画デコードはPi側で行い、MCUの役割を通信と描画に限定します。

## 配線

電源を切ってから配線してください。信号は3.3Vレベルです。

| ILI9341端子 | RA4E2端子 | Arduino端子 | 意味 |
|---|---|---|---|
| SCK | P111 | D13 (J1-6) | SPIクロック |
| SDI/MOSI | P109 | D11 (J1-4) | MCU→LCDシリアルデータ |
| CS | P301 | D10 (J1-3) | LowでLCDを選択 |
| DC/RS | P006 | D8 (J1-1) | Low=コマンド、High=データ |
| RESET | P008 | D7 (J5-8) | LowでLCDリセット |
| GND | GND | J1-7 または J2-6/7 | 信号基準 |
| SDO/MISO | 未接続（P110/D12はSPI設定済み） | — | 今回は書き込み専用 |
| VCC | 3.3V対応モジュールなら3.3V | J2-4 | LCD/モジュール電源 |
| LED/BL | 3.3Vかつ電流制限内蔵のモジュールなら3.3V | J2-4 | バックライト |

LED/BLの点灯とLCDの描画は別物です。バックライトが点灯しない場合はVCC、GND、LED端子や電流制限抵抗の有無を確認してください。裸のLEDをGPIOや電源に直結しないでください。モジュールによって電源・バックライトの定格が異なるため、製品資料を優先します。

| USB-UART端子 | RA4E2端子 | 意味 |
|---|---|---|
| TX | P410 (SCI0 RXD) | Pi→MCU |
| RX | P411 (SCI0 TXD) | MCU→Pi |
| GND | GND | 共通の信号基準 |
| VCC | 接続しない（FPBはUSBから給電） | 二重給電を避ける |

外付けUARTとオンボードJ-Link VCOMがSCI0に接続されている場合は、双方のTX出力の電気的競合を避けます。実機ではVCOMを一時的に無効化し、試験終了後に復元しました。[再生手順](04-playback.md)参照。

## UARTとSPI

UARTは非同期シリアル通信です。3 Mbaud、8N1では1バイトの送信にスタート1 bit + データ8 bit + ストップ1 bit = 10 bit必要なため、最大データ速度は300,000 byte/sです。ハードウェアフロー制御は使用せず、ACKで次フレームの送信を制御します。

SPIはMCU側がSCKを供給する同期シリアル通信です。今回の表示データはRGB565（R:5 bit、G:6 bit、B:5 bit）を16 bit/pixelでLCDへ送ります。

SPI0のクロックはRA4E2のPCLKAから分周されます。

```text
SCK = PCLKA / (2 × (SPBR + 1) × 2^BRDV)
    = 100 MHz / (2 × (0 + 1) × 1)
    = 50 MHz
```

SPBRはビットレートレジスタ、BRDVはSPCMD（コマンドレジスタ）中の分周選択です。評価ログではPCLKA=100,000,000、SPBR=0、BRDV=0を読み出しました。これはレジスタに基づく設定値であり、オシロスコープ測定値ではありません。

ILI9341のデータシートのSPIタイミング規定に照らすと、50 MHzは定格外の実験設定です。40MHz/50MHz近辺で表示できても、すべての個体・配線長・温度で動くとは限りません。量産設計や不安定時はデータシートに従って周波数を下げ、信号品質を実測してください。PCLKA=100MHzでは60MHzを設定してもハードウェアの最小分周比2があるため、50MHzを超えることはできません。

## DTC（Data Transfer Controller）

CPUが1ワードずつレジスタを操作する代わりに、SPIの送信イベントに応じてDTCがRAMからSPIデータレジスタへ転送します。今回使用したのはRAのDTCであり、汎用DMAコントローラによる処理と同一ではありません。ZephyrのRA SPIドライバとRenesas FSPの転送機構を利用します。

参照資料：
- [FPB-RA4E2ユーザーズマニュアル（表8 Arduinoコネクタ）](https://www.renesas.com/ja/document/mat/fpb-ra4e2-v1-users-manual#page=20)
- [RA4E2製品ページおよびハードウェアマニュアル](https://www.renesas.com/en/products/ra4e2)
- [ボードのDevicetreeピン設定](../../boards/renesas/fpb_ra4e2/fpb_ra4e2-pinctrl.dtsi)
