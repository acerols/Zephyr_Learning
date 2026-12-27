# 02 ソフトウェア構成

## 全体のデータフロー

```text
[Pi / 入力ファイル]
 FFmpeg: デコード → 30fps → 左90度回転 → 240×320 → グレースケール → 2値化
   |
 Python: 1bitフレーム 9,600 byte
   | 前フレーム比較 / dirty rectangle / PackBits形式RLE / ホスト側再構成検証
   | ZDELパケット生成
   v
 Linux tty / FT232R -- SCI0 (3Mbaud, 8N1) --> [RA4E2]
                                               uart_poll_in()
                                               ヘッダ / 長さ / FNV-1a検証
                                               矩形検証 / RLE展開
                                               LUTによるRGB565展開 (16行単位)
                                               8bit SPIコマンド
                                               32bit SPIデータ + DTC
                                                    |
                                         ILI9341のGRAMへ描画
                                               ACK: FRAME n PASS
   <-----------------------------------------------+
```

GRAMはLCD側に内蔵されたグラフィックRAMです。MCUはLCDのGRAMを全画面フレームバッファとして利用し、前フレームとの変更領域だけを上書きします。

## Pi側のモジュール

| ファイル | 内容 |
|---|---|
| [player.py](../../examples/fpb_ra4e2/spi_video_delta/player.py) | FFmpeg起動、フレーム入力、生成スレッドとキュー、ペーシング、ログ、CLI |
| [delta_stream.py](../../examples/fpb_ra4e2/spi_video_delta/delta_stream.py) | 変更領域検出、矩形候補選択、可逆圧縮、再構成検証 |
| [stream.py](../../examples/fpb_ra4e2/spi_video_delta/stream.py) | Linux termiosによるrawモード、3Mbaud設定、送受信、ACK検出、FNV-1a |
| [stream_mono.py](../../examples/fpb_ra4e2/spi_video_profile/stream_mono.py) | 比較用の全画面1bit/ZMON送信 |

FFmpegは1フレームを30 bytes/行×320行の連続データとして出力します。Pythonの生成スレッドが次のフレームの差分計算・検証を先行実行し、最大120パケットのキューへ格納します。送信スレッドはACKを待って1フレームずつ送ります。したがってホスト側では符号化と通信が重なりますが、採用したMCU側はUART受信とSPI描画を直列実行します。

## MCU側のモジュール

| ファイル | 内容 |
|---|---|
| [CMakeLists.txt](../../examples/fpb_ra4e2/spi_video_delta/CMakeLists.txt) | Zephyrアプリ登録、BOARD_ROOT、32bit SPI選択 |
| [prj.conf](../../examples/fpb_ra4e2/spi_video_delta/prj.conf) | UART/GPIO/SPI/DISPLAY、SPI割込み/DTC、高速化、スタック |
| [app.overlay](../../examples/fpb_ra4e2/spi_video_delta/app.overlay) | pinctrl、SPI0、CS/DC/RESET、MIPI DBI、ILI9341、UART速度 |
| [dtc.overlay](../../examples/fpb_ra4e2/spi_video_delta/dtc.overlay) | SPI送受信のDTC指定 |
| [src/main.c](../../examples/fpb_ra4e2/spi_video_delta/src/main.c) | 初期化、パケット受信、検証、RLE、LUT、領域描画、ACK |
| [src/unpack_lut.inc](../../examples/fpb_ra4e2/spi_video_delta/src/unpack_lut.inc) | 256種類の1bit→RGB565展開表（各8画素） |

Devicetreeの `chosen` はコンソールUARTとdisplayデバイスを選択します。 `DEVICE_DT_GET` で参照を取得し、`device_is_ready` で利用可能状態を確認します。LCDは `zephyr,deferred-init` が設定されているため、mainの `device_init(display)` で初期化します。

## Zephyrのドライバ呼び出しを追う

```text
main()
  read_exact()
    uart_poll_in()
      uart_ra_sci_poll_in()     (SCI0)
  checksum()
  draw_rect()
    set_window()
      mipi_dbi_command_write() (CASET, PASET, RAMWR)
        mipi_dbi SPI driver
          spi_* API → Renesas SPI driver → FSP → SPI0
    next_byte() + unpack_lut[]
    mipi_dbi_write_display()
      spi_write()
        Renesas SPI driver → R_SPI_Write() → DTC
        完了割込み → spi_contextの同期解除
  printk("FRAME n PASS ...")
```

| レイヤ | ソース（Zephyr v4.3.0） |
|---|---|
| シリアルAPI | [include/zephyr/drivers/uart.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/drivers/uart.h) |
| SCIドライバ | [uart_renesas_ra_sci.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_renesas_ra_sci.c) |
| SPI API | [include/zephyr/drivers/spi.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/drivers/spi.h) |
| SPI実装 | [spi_renesas_ra.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/spi/spi_renesas_ra.c) |
| SPI共通同期 | [spi_context.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/spi/spi_context.h) |
| MIPI DBI | [mipi_dbi_spi.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/mipi_dbi/mipi_dbi_spi.c) |
| LCD | [display_ili9xxx.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/display/display_ili9xxx.c) |

初期化にはZephyr標準のILI9xxxディスプレイドライバを使用します。高速な描画では通常の `display_write()` の代わりにMIPI DBI APIを直接呼び出し、自分で矩形アドレスウィンドウを設定します。SPIコマンドは8 bit、ピクセルデータは32 bit（RGB565 2画素/ワード）で転送します。

## RAMを節約する理由

| バッファ | サイズ |
|---|---:|
| RGB565全画面（格納しない） | 240×320×2 = 153,600 bytes |
| 1bit全画面 | 240×320÷8 = 9,600 bytes |
| 最大ZDEL payload | 9,800 bytes |
| 16行のRGB565ストライプ | 240×16×2 = 7,680 bytes |
| LUT（定数・コードフラッシュ側） | 256×4×4 = 4,096 bytes |

実用版のリンク結果はFLASH 48,448 bytes、RAM 26,200 bytesでした。これにはZephyr、各ドライバ、スタック等も含みます。GRAMに前フレームを保持するため、MCU内に前フレーム全体のコピーは不要です。初回は画面全体を送信し、以後は連続するACKを前提として差分を送ります。
