# FPB-RA4E2 × ILI9341：Zephyrによる動画再生と性能最適化

2026年12月26日の実機評価を、ハードウェア、Zephyrのモジュール、通信仕様、再現手順、性能改善の順に学べる教材にまとめたものです。C言語とMCUの基本的なレジスタ操作を理解していれば読めます。

## 到達点

- Cortex-M33搭載のFPB-RA4E2（コードフラッシュ128 KiB、RAM 40 KiB）に、SPI接続のILI9341を使用。
- Raspberry Pi 5を動画デコードとUART送信のホストとして使用。SDカード不要、音声なし。
- 表示は240×320画素、黒と白の2値（1 bit/pixel）。MCU内でRGB565に展開。
- SPIの実測レジスタ設定は50 MHz、UARTは3,000,000 baud、8N1。
- 全編6,962フレームの転送・描画API完了を確認。平均29.61 fps、235.107秒。
- 全画素をホスト側で再構成して入力の2値化フレームと比較し、可逆差分圧縮を確認。
- 既存ファームウェアのコードフラッシュをバックアップし、試験終了後に完全一致で復元。

**30 fpsは目標上限であり、全フレームが33.333 ms以内という保証ではありません。**
また、LCDは書き込み専用なので、UARTのPASSはSPIドライバの転送完了を意味し、LCDが正しい映像を表示したことの電気的・光学的な証明ではありません。カラーバーと初期1bit版は実機で目視確認済みです。

## 章構成

| 章 | 内容 |
|---|---|
| [01 ハードウェア](01-hardware.md) | 機材、ピン配置、電源、SCI、SPI、DTCとクロック |
| [02 ソフトウェア](02-modules.md) | ホストとMCUのモジュール、Zephyrのドライバ構造、メモリ配置、処理の流れ |
| [03 通信仕様](03-protocol.md) | ZMON/ZDEL、ビット順、差分矩形、圧縮、チェックサム、ACK |
| [04 ビルド・再生](04-playback.md) | Mac/WSL、Raspberry Pi、フラッシュ保存・書き込み・復元、30fps再生 |
| [05 最適化と実測](05-optimization.md) | 各改良の狙い、計算式、実測比較、CPU/UART/SPIのボトルネック |
| [06 評価・障害解析](06-validation.md) | 実測の判断根拠、ログ、エラー、GDB、今後の改善 |

## 対応するコード

- [spi_display](../../examples/fpb_ra4e2/spi_display/)：初期のカラーバー表示。
- [spi_video_profile](../../examples/fpb_ra4e2/spi_video_profile/)：全画面1bit転送、ポーリング/DTC比較。
- [spi_video_opt](../../examples/fpb_ra4e2/spi_video_opt/)：LUT、32bit SPI、全画面アドレスウィンドウ、実験用UART並列受信。
- [spi_video_delta](../../examples/fpb_ra4e2/spi_video_delta/)：実用版。可逆差分転送、矩形ごとのRLE、30 fpsペーシング。

本教材では動画ファイルをリポジトリに含めません。自分が利用できる動画をローカルに用意してください。FFmpegは映像ストリームのみを処理し、音声を利用しません。

Zephyr v4.3.0（3568e1b6d5cdd51a6b964a2a1d6d29200fea2056）とZephyr SDK 0.17.4を使用します。最新バージョンに置き換えるとKconfig、Devicetree、UART/SPI APIの互換性が変わることがあります。
