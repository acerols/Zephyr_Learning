# FPB-RA4E2: YAML駆動のHILとSEGGER RTT

## 構成

実機評価の本体はこのリポジトリに集約しています。

- `.github/workflows/fpb-ra4e2-hil.yml`: 再利用可能なActionsワークフロー
- `hil/fpb-ra4e2.yml`: ブレークポイント・RTT期待値
- `hil/runner.py`: GDB/MI・RTT受信・判定
- `app/boards/fpb_ra4e2.conf`: FPB-RA4E2だけRTTコンソールに切り替える設定

公開リポジトリへ自宅のself-hosted runnerを直接登録する必要はありません。
実機につながるrunnerはアクセス制限したprivateリポジトリに残し、そこから
`workflow_call` でこのワークフローを呼び出します。
ビルドはGitHub-hosted Ubuntu、書き込み・評価はprivate callerの専用runnerです。
GitHubの公開リポジトリ用self-hosted runnerに関する[注意事項](https://docs.github.com/en/actions/how-tos/manage-runners/self-hosted-runners/add-runners)を参照してください。

## YAMLによる評価条件

```yaml
breakpoints:
  - main
  - app/src/main.c:19
breakpoint_timeout_seconds: 20
rtt:
  capture_seconds: 4
  expected:
    - "architecture lab: main"
    - "main: give semaphore"
    - "worker: received semaphore"
```

- `breakpoints` は順番に設定・到達確認・削除します。関数名、または
  ソースファイル:行番号を指定できます。行番号はソース変更に合わせて更新します。
  ハードウェアブレークポイントを1個ずつ利用します。
- `breakpoints: []` とするとRTTの期待値のみを検証します。
- `breakpoint_timeout_seconds` は各ブレークポイントの最大待機秒数です。
- `capture_seconds` は最後のブレークポイント確認後にさらに動作させる秒数です。
- `expected` は正規表現ではなく、RTTチャネル0のテキストに現れる文字列を
  指定順序で検証します。期待していない行も破棄しません。
  期待値欠落、順序違い、ブレークポイント未到達、異常停止は失敗です。

## RTTデータ

MCUの `printk()` はRA4E2だけSEGGER RTTコンソールに出力します。
QEMUでは従来どおりUARTコンソールです。
RTTはSWD経由でJ-LinkがMCUのRAM上のバッファを読み取ります。
別途UARTケーブルは必要ありません。

スクリプトはELFの `_SEGGER_RTT` シンボルから制御ブロックのアドレスを取得し、
J-Link GDB ServerのRTT TCPポート19021へ接続してから実行を開始します。
GDBポート2331とRTTポート19021はいずれもlocalhost限定です。
RTTの受信データはすべて `RTT | ...` としてActionsの評価ステップに逐次出力し、
末尾に改行がなくても出力します。
同時に受信バイトを `rtt.log` に保存し、成功・失敗を問わず
`fpb-ra4e2-hil-logs` artifactにGDB・J-Linkログとともに格納します。
これはテストの捕捉期間内の受信データの全量であり、MCUの電源投入前後や
収集ウィンドウ外の出力を保証するものではありません。
RTTバッファ（4 KiB）を超える大量出力はMCU側で欠落することがあります。

## 実行手順

private caller側のActionsで手動実行してください。
初期値は `program_firmware=false`（CPUID・レジスタ読取だけ）です。
書き込みモードは既存コードフラッシュとオプション領域を上書きする可能性があるため、
必要なバックアップ後に `program_firmware=true`、`write_confirmation=FLASH` を指定します。

private callerでは参照先ワークフローと `source_sha` を同じレビュー済みの
40桁コミットSHAに固定してください。例えば次のように呼び出します。
`REVIEWED_COMMIT_SHA` とrunner名を環境に合わせて置換します。

```yaml
jobs:
  hil:
    uses: acerols/Zephyr_Learning/.github/workflows/fpb-ra4e2-hil.yml@REVIEWED_COMMIT_SHA
    with:
      source_sha: REVIEWED_COMMIT_SHA
      runner_name: raspberrypi5
      program_firmware: ${{ inputs.program_firmware }}
      write_confirmation: ${{ inputs.write_confirmation }}
```

テスト設定を更新したら、callerの両方のSHAを新しいレビュー済みコミットへ更新してください。
PR作成やpushだけで実機に書き込む構成にはしません。

Pi側にはJ-Linkソフトウェア、`gdb-multiarch`、Python 3が必要です。
PyYAMLはhosted buildでのみ必要で、Piには追加インストール不要です。
競合を避けるため既存のJ-Link GDB Serverを停止しておいてください。

## 参考

- [Zephyr v4.3.0 RTT設定](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/modules/segger/Kconfig)
- [SEGGER J-Link GDB Server](https://kb.segger.com/J-Link_GDB_Server)
- [SEGGER RTT TELNET Channel](https://kb.segger.com/J-Link_RTT_TELNET_Channel)
- [GitHub reusable workflowのrunner](https://docs.github.com/en/actions/reference/workflows-and-actions/reusing-workflow-configurations)
