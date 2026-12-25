# 第7章 デバイスモデルとUART/RTT

## ゴール

BSP/HAL開発者がZephyrのドライバを読む際に、どこがボード設定、どこが共通API、どこがドライバ実装かを判断できるようにします。

## 1. Devicetreeからdriver instanceまで

DTSはDevice Tree Source、DTSIはそのincludeファイル、bindingはYAML形式のノード/プロパティ契約です。v4.3.0のQEMU RV64は `boards/qemu/riscv64/qemu_riscv64.dts` からvirtのDTSIを含みます。

| 要素 | 意味 |
|---|---|
| node | デバイスなどを表す木構造の要素 |
| compatible | 例: ns16550。対応するbinding、およびドライバが識別する型 |
| reg | 親バスのアドレス/サイズ記述。rangesによる変換があり得る |
| interrupts | 割込みコントローラのbindingが規定する割込み情報 |
| status | okay等でインスタンスが有効かを示す |
| chosen | OSが特定の用途に選ぶノード（例: zephyr,console） |
| aliases | 短い別名。led0等の共通サンプルから利用 |
| pinctrl | ピン多重化や電気的設定（TX/RX、プルアップ等） |

```text
DTS + binding
  → generated devicetree macros (Cプリプロセッサ)
  → ドライバの DEVICE_DT_DEFINE / DEVICE_DT_INST_DEFINE
  → struct device とリンク時の init entry
  → z_sys_init_run_level → do_device_init(dev)
  → アプリが DEVICE_DT_GET と device_is_ready で利用
```

一般的な `struct device` は名前、config（インスタンス固有の静的設定）、data（ランタイム状態）、api（関数テーブル）、state（初期化状態など）、ops（初期化等の操作）を持ちます。configはレジスタ基底・クロック・ピン、dataは受信バッファやコールバック等に使われます。Cの関数ポインタによる間接呼び出しなので共通APIから個別ドライバへ移れます。 `do_device_init` はinitを呼び、失敗をstateに記録します。 `DEVICE_DT_GET` で参照を得るだけでは準備完了ではないので、利用時に `device_is_ready` を確認します。

## 2. 3ターゲットの違い

| | RV64 QEMU | M33 QEMU | FPB-RA4E2 |
|---|---|---|---|
| UART | NS16550 | CMSDK UART | SCI0 |
| 実装候補 | uart_ns16550.c | uart_cmsdk_apb.c | uart_renesas_ra_sci.c |
| ボード定義 | QEMU virt DTSI | MPS2 AN521 DTSI | [リポジトリのFPB DTS](../../boards/renesas/fpb_ra4e2/fpb_ra4e2.dts) |
| このlabのprintk | UART | UART | SEGGER RTT |

FPBにUARTノードが有効でも、このlabでは [ボード別conf](../../app/boards/fpb_ra4e2.conf) によりUARTコンソールを無効化しRTTコンソールを選択しています。DTSのchosenと実際の出力経路を混同しないこと。UARTドライバのビルド有無は.configとmapで判定します。

## 3. printkとRTT

`printk` はprintfに似た軽量出力API。引数の書式文字列から文字を生成します。通常のコンソールフック経路では `lib/os/printk.c` の `__printk_hook_install` で登録した出力関数へ1文字ずつ渡します。CONFIG_LOG_PRINTK等の場合はlogging側へ分岐するため、実際の構成を確認します。

```text
printk → vprintk → char_out → _char_out
                     |                  |
                 UART console        RTT console（RA4E2）
                     |                  |
                uart_poll_out     SEGGER_RTT_Write(0, &c, 1)
                                        |
                                  MCU上のRAMバッファ
                                        |
                                    J-Link SWD
                                        |
                               TCP RTT Telnet → HIL script
                                        |
                                  Actions log / artifact
```

RTT (Real-Time Transfer) はSEGGERのデバッグプローブがターゲットRAMのバッファと制御ブロックを読み書きする通信方式。UARTとは異なり、ボーレート・TX/RXピンを必要としません。channel 0は今回の上りコンソール出力、`&c` は1byte文字のアドレス、`1` は書く長さ。ホストが読み取る速度を超えればバッファ溢れ等で出力を失う可能性があります。ログに存在する文字列はそのコードの到達証拠になりますが、ログ欠落が必ず未到達を意味するとは限りません。

## 4. 実習

```bash
for t in rv64 cm33 ra4e2; do
    echo "=== $t ==="
    grep -E 'CONFIG_(UART_CONSOLE|RTT_CONSOLE|USE_SEGGER_RTT|LOG_PRINTK|SERIAL)=' "build/$t/zephyr/.config"
    grep -E 'uart_ns16550|uart_cmsdk_apb|uart_renesas_ra_sci|rtt_console|SEGGER_RTT' "build/$t/zephyr/zephyr.map" | head -20
done
```

QEMUの新規起動直後に `break uart_console_init` または `break do_device_init` を設定。有効なシンボルに到達したら `bt`。do_device_initでは `p dev->name` と `p dev->state->initialized` を確認し、前後でstateを見る。初期化の順はデバイスによって異なります。mainに到達後は `break console_out` でUART出力経路を確認（1文字ごとに停止し得るため、すぐ無効化）。

RA4E2は [RTT HILガイド](../05-hil-rtt.md) に従い、MCU側printkをRTTで受信してmain/give/workerの期待文字列が順番に到達したか確認します。新しいRTT対応実機ログの取得はまだ別作業です。

## 5. 確認問題

Q: DTでstatus="okay" のSCI0にデータが出ない。何を調べる？  
A: .configでUARTと該当ドライバの有効性、initの戻り値、chosen、pinctrl/モジュールストップ解除/クロック、実際のコンソールバックエンドを確認。RTTが選ばれていればprintkはUARTへ出ない。

**出典:** [include/zephyr/device.h](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/include/zephyr/device.h), [kernel/device.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/device.c#L31-L74), [kernel/init.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/kernel/init.c#L220-L249), [dts/riscv/qemu/virt-riscv.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/riscv/qemu/virt-riscv.dtsi), [boards/arm/mps2/mps2_an521-common.dtsi](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/boards/arm/mps2/mps2_an521-common.dtsi), [drivers/serial/uart_ns16550.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_ns16550.c), [drivers/serial/uart_cmsdk_apb.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_cmsdk_apb.c), [drivers/serial/uart_renesas_ra_sci.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/serial/uart_renesas_ra_sci.c), [lib/os/printk.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/lib/os/printk.c#L56-L135), [drivers/console/uart_console.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/console/uart_console.c#L591-L622), [drivers/console/rtt_console.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/console/rtt_console.c#L36-L89)。各ブレークポイントの今回実測は未実施。
