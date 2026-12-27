# 06 実機評価、デバッグ、残課題

## 検証項目

| 評価 | 結果 |
|---|---|
| 4MHzカラーバー | SPI転送成功・目視確認 |
| 高速化した映像・初期1bit版 | 転送および目視確認 |
| 長い120フレームの性能測定 | polling、DTC、32bit、差分圧縮で成功 |
| IRQ並列受信 | オーバーランにより不採用 |
| 360フレームの差分転送 | 全パケットACK、エラーなし |
| ホストの差分復元 | 各2値化フレームを再構成し入力と完全比較 |
| 全編30fps | 2回とも6962フレームACK、29.61/29.62fps |
| 公開用MCUソースの再ビルド | 実機評価時の48,448 bytesコードフラッシュとSHA-256完全一致 |
| 公開用ホストCLI | Piで自作テスト映像30フレームをencode/復元検証成功（実機への再転送は未実施） |
| Flashバックアップ・復旧 | 全128KiB読み戻し一致 |
| LCDからのGRAM読み出し | 未実施（MISO未接続） |
| SPI信号品質（オシロ/ロジアナ） | 未測定 |
| SDカード、音声出力、カラー連続動画 | 今回の最終版には含めない |

実測ログ抜粋（実験時のログ、公開CLIの新規実機実行とは区別）：

```text
SPI PCLKA=100000000 SPBR=0 BRDV=0 SCK=50000000 Hz
VIDEO READY 240x320 DELTA UART3000000
...
FRAME 6960 PASS rx_us=33223 verify_us=1 expand_us=0 draw_us=0 pixels=0 bytes=16
FRAME 6961 PASS rx_us=33234 verify_us=1 expand_us=0 draw_us=0 pixels=0 bytes=16
STREAM PASS frames=6962 elapsed=235.107s fps=29.61 wire_bytes=9447350 late=524
FLASH RESTORE PASS
VCOM RESTORE PASS
LATENCY RESTORED 16
```

`pixels=0 bytes=16` はフレームが前と完全に同じと判断し、画面転送をスキップしたことを示します。ACKログの所要時間は周期待ちを含むため、rx_usをそのまま実UART転送時間と見なさないでください。

## 公開用コードの再現検証

Macで掲載ソースをビルドし、実機試験時のコードフラッシュ画像とSHA-256が完全一致しました。Pi上で生成したテスト映像を公開CLIの `--verify-only` に入力し30フレームの符号化・再構成も確認しました。CLI引数を変更した版の実機評価は未実施です。

9パターンのcodec往復（黒、白、ランダム、変更なし、端画素の変更等）と誤った差分基準の検出を次のコマンドで再実行できます。

```bash
python3 examples/fpb_ra4e2/spi_video_delta/test_codec.py
```

## 障害解析

| 症状・ログ | 確認ポイント |
|---|---|
| バックライトが点かない | VCC/GND/BL、電流制限、モジュール定格 |
| 白画面・黒画面から変化なし | CS/DC/RESET/SCK/MOSI、電源、初期化の成功、目視カラーバー |
| `VIDEO INIT FAIL` | device readiness、deferred-init、overlay、電源や配線 |
| `VIDEO FORMAT FAIL` | 240×320、RGB565、rotation設定 |
| `VIDEO HEADER FAIL` | MCU起動直後にデータが来ない、ポート・ボーレート・ホスト起動順 |
| `VIDEO RX FAIL` | magic、sequence、payload長、UART overrun、RX/TX配線 |
| `VIDEO CHECKSUM FAIL` | パケット破損、信号品質、送信/受信実装一致 |
| `VIDEO RECT FAIL` / `VIDEO BOUNDS FAIL` | 矩形レコード長、座標・幅・高さ・符号化長の不一致 |
| `VIDEO DRAW FAIL` | DTC/SPIエラー、RLE展開量不一致、LCD制御 |
| ACKが来ない | ホストのREADY待ち、UARTポートの権限、VCOM競合、他の端末がポートを開いていないか |
| 画面の乱れ | SPI 50MHzは定格外、周波数を下げる、信号品質、32bit設定、CSとDC、アドレス境界 |
| 復旧不一致 | 試験中止、保存済みoriginal.binを保持、J-Link・ターゲットを確認して再復旧 |

失敗後は差分の基準画面が保証されません。エラー終了後にリセットし、最初の全画面フレームを再送します。最後のログだけで物理的な表示成功を主張せず、LCDを見てください。

## GDBを使った解析例

[ymlによるHIL/RTT](../05-hil-rtt.md) と同様に、J-Link GDB ServerはPi側で起動し、開発PCのGDBではビルドした `zephyr.elf` を参照します。動画再生中に停止ブレークポイントを使用するとACKタイムアウトや転送エラーが起こるため、1フレーム程度の短い試験か再生停止状態で行います。他のボードのGDB Serverとポートを共用しないでください。

```gdb
file build/examples/spi_video_delta/zephyr/zephyr.elf
target remote <Piのアドレス>:2331
break main
break read_exact
break draw_rect
break mipi_dbi_write_display
continue
```

速度最適化で小さな関数がインライン化され、関数名でブレークできない場合はソース行ブレークポイント、disassemble、またはデバッグ用に最適化を切り替えます。最適化を変更したバイナリの性能は今回の値と比較条件が違います。

観察する内容：
1. `read_exact` がUART APIを呼ぶ箇所と受信バイト列。
2. `draw_rect` のx/y/w/hと、矩形のRGB565変換結果。
3. SPIレジスタのSPBR、SPCMDのBRDV/SPB、転送終了割込みとスレッド復帰。
4. DTC設定の転送元RAM、転送先SPIデータレジスタ、転送サイズ。
5. `rx_us/verify_us/expand_us/draw_us` の実測。停止デバッグではタイミング比較を行わない。

## 次の改善候補（未検証）

- UART非同期DTC受信やハードウェアフロー制御：オーバーランを抑え安全な並列化を成立させる。
- 差分矩形とRLEのさらに細かな選択：実測を基にcost係数を調整。
- LCD側の読み出し・ロジックアナライザ：設定周波数と実信号の差、表示内容確認。高速SPIの品質を評価。
- SDカード：UARTを律速にしない構成（SDとLCDのSPI帯域共有、RAM、ブロック読み出しに注意）。今回SD基板未接続のため未評価。
- カラー化：RGB565やパレット方式、色深度・フレーム単位圧縮。一連のテストは白黒映像に限定。
- 画面差分の定期的な完全再描画、CRC/再同期：通信エラー後の復旧を自動化する。
- 定格内でのSPI性能確認：50MHzは実験値。安定性が必要ならモジュール定格内のSCKを使用する。

参考：[Zephyr v4.3.0 SPI](https://docs.zephyrproject.org/4.3.0/hardware/peripherals/spi.html)、[UART](https://docs.zephyrproject.org/4.3.0/hardware/peripherals/uart.html)、[Display](https://docs.zephyrproject.org/4.3.0/hardware/peripherals/display/index.html)、[Renesas RA4E2](https://www.renesas.com/en/products/ra4e2)。
