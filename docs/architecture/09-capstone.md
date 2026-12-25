# 第9章 総合実習：同じ処理を3つの環境で説明する

## ゴール

自分でソースを追い、予想→停止観察→原因説明までできるか確かめます。以前のHIL機能を使えるように、観察と自動評価の責任を分けます。

## 1. 実験前に合格条件を定義する

対象: [app/src/main.c](../../app/src/main.c)。mainが1秒程度のsleep後にgive、workerがtake成功後に出力します。前提: SMP無効、worker優先度5、mainは0と仮定（.configで確認）、セマフォ初期値0/上限1。標準構成以外なら予測を修正します。

| ID | 状況 | 期待 | 観察点 |
|---|---|---|---|
| A | reset | Cランタイムとカーネル準備後mainへ | z_prep_c, z_cstart, main |
| B | 初回sleep | mainが実行権を手放す | z_impl_k_sleep, z_tick_sleep |
| C | worker初回take | count 0で待機 | z_impl_k_sem_take, z_pend_curr |
| D | スレッドsleep期限 | mainがreadyへ戻る | sys_clock_announce, z_thread_timeout |
| E | give | workerがreadyになる | z_impl_k_sem_give、wait_q |
| F | 切替 | 次スレッドのレジスタ/SPに復元 | z_riscv_switch / z_arm_pendsv |
| G | worker到達 | take後の文字列が出る | app/src/main.c:19、console/RTT |

B～Fは何度も起きます。FがB→Cでも発生するので、この表を単一の厳密なブレークポイント順リストとして使わないこと。観察を目的別に分けて起動し直すと追いやすくなります。

## 2. QEMUで段階的に検証

[共通GDB手順](README.md) でrv64から開始。1回目は起動、2回目はタイマ、3回目は同期とスイッチという分け方がおすすめです。例えばmainからの1周期を追うとき:

```gdb
# main で停止してから
break z_impl_k_sleep
break z_impl_k_sem_take
break z_impl_k_sem_give
info breakpoints
continue
bt
p _kernel.cpus[0].current
continue
bt
p work_ready.count
```

必要ならタイマや切替関数のブレークポイントを途中追加し、頻繁に止まるものを `disable N`。 `info breakpoints` でNを確認。QEMU RV64とM33は同時に動かさず、ELFとGDBをターゲットに合わせます。

記録用表（実測欄は自分で書く）:

| 状態 | 理由/予測 | RV64実測 | M33実測 | RA4E2実測 |
|---|---|---|---|---|
| main優先度 | .configの値 | 未記入 | 未記入 | 未記入 |
| 初回worker takeのcount | 0のため待機 | 未記入 | 未記入 | 未記入 |
| main sleep時のcurrent | schedulerの結果 | 未記入 | 未記入 | 未記入 |
| タイマISR名と経過tick | driverと構成に依存 | 未記入 | 未記入 | 未記入 |
| 切替前後SP | 別スレッドのスタックへ | 未記入 | 未記入 | 未記入 |
| give後のcount | waiterに直接渡す場合0 | 未記入 | 未記入 | 未記入 |

## 3. FPB-RA4E2で到達検証

既存の [HIL設定](../../hil/fpb-ra4e2.yml) は次のように記述されています（設定方法は[RTTガイド](../05-hil-rtt.md)）。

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

`breakpoints` は指定順にハードウェアブレークポイントを設定して到達確認。timeoutは1箇所の最大待機秒数。RTT expectedは捕捉したchannel 0文字列のうち指定された断片を順番に検証する条件であって、他のログを捨てるフィルタではありません。4秒は最後のbreakpoint後に継続して捕捉する自由実行時間です。

1. Zephyr_Learningの評価対象コミットを決めます。
2. private caller側のworkflow参照とsource_shaを同じレビュー済みSHAに合わせます。**この章の追加だけでは既存callerは更新していません。**
3. 実機に既存ファームが必要ならバックアップを取り、他のデバッグ接続を終了。書き込みする場合に限り明示的にprogram_firmwareを選び、FLASHと入力して手動起動。
4. パイプラインログでbreakpointとRTT期待値のPASS、J-Linkの書き込み結果を別々に確認。ログartifactも保存します。

注意: ソースの行番号はアプリ変更で変わります。最適化のためその行の実際の命令位置が変わることもあります。再ビルドしたELFを使って確認します。GDBが停止中にUART/RTT出力が滞る場合があります。HILは期待箇所への到達を確認するもので、リアルタイム制約の性能測定や全分岐の網羅を保証しません。

## 4. 発展：仕様→テスト

QEMU上の別ブランチで次の3ケースの小さな検証を設計する。最初に期待値を書いてからコード変更し、戻り値・スレッド状態・ログを集める。

| 変更 | 正常/異常の期待 |
|---|---|
| workerの初回takeをK_NO_WAITへ | count=0なら`-EBUSY`。ビジーループ回避の待ちを設計する |
| 受け取り前に2回give（待機者なし） | limit=1なのでcount=1。2回とも通知を保持する設計ではない |
| workerの待機を有限時間に | mainより短いtimeoutを設定すると未通知の段階で-EAGAIN。give後の成功も別に確認 |

元サンプルのworkerはtake結果を表示せず無条件にprintkするため、上記の変更では戻り値を実際に分岐・記録しなければテストになりません。

## 5. 自分で説明できるか（回答は最後）

1. `K_THREAD_DEFINE` がmain開始前にスレッドを用意できるのはなぜか。
2. `k_sleep` と `k_sem_take(K_FOREVER)` がどのキューに関係するか。
3. 1秒後にmainが再実行されるまでのタイマ→共通カーネルの経路は？
4. なぜM33ではPendSVで追加レジスタを保存し、RV64では `z_riscv_switch` を使うか？
5. giveの前後でcount=0のままでも成功するのはなぜか？
6. RX/RAのBSP経験をZephyrドライバ開発にどう活かすか？

回答例（先に自力で答える）:

1. マクロが静的TCB・スタック・初期化情報をリンク時のセクションに作り、起動時カーネルが列挙して設定する。
2. sleepは実行可能キューから外れthread timeoutを登録し、semの無期限待機は実行可能キューから外れ当該semのwait queueに登録、期限なし。
3. HW割込み→タイマISR→sys_clock_announce→期限切れcallback→z_thread_timeout→ready→スケジューラ/CPU切替。
4. M33の例外entryは基本フレームをハードで保存し、PendSVで残りを保存。RISC-Vはtrap frameをソフトウェアで作成し、必要なレジスタをarch側で保存・復元する。
5. wait queueのスレッドを直接成功結果でreadyにするため。
6. クロック、ピン、IRQフラグ、MMIO、異常時挙動の要件を先に確認し、Zephyrのdevice/APIとSoC・board責務を分離して検証する。

ここまで説明できれば、単なるAPI利用からカーネルとCPUの内部解析へ進めています。
