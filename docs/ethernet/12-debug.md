# 12　割り込みからスレッドへ移った証拠を取る

ケーブルを挿しただけでもブロードキャストは来る。受信割り込みが起きた、という事実から自分の Echo が届いたと結論できるだろうか。ここでは CPU の実行状態、フレームの同一性、通信の成否を分けて観察する。

## まず紙の上でトレースする

GDB のバックトレースは停止中の関数から呼び出し元へ遡る表示。`#0` が現在位置で、番号の大きい方から読むと呼び出し順になる。ISR は割り込みサービスルーチン、HAL は ST の周辺回路操作ライブラリ。次は Echo 単体版の実測を短縮したもの。[ドライバの受信処理](09-driver.md) と左右に並べて読もう。

```text
#3 _isr_wrapper → #2 eth_isr → #1 HAL_ETH_IRQHandler
                                       ↓
                       #0 HAL_ETH_RxCpltCallback    0x7a
                              ↓ セマフォで通知
#2 z_thread_entry → #1 rx_thread → #0 net_recv_data    0
```

セマフォは通知の残数を持ち、待ち手を実行可能にできる。通知で下の関数が直接呼ばれるなら、下のスタックにも上の呼び出し元が残るはずだ。実際には待っていたスレッドが自分のスタックで走り出す。いつ走るかはスケジューラが決める。複数枚の受信が一度の起床にまとまる可能性もある。

Cortex-M33 の xPSR は演算結果のフラグや実行状態などを合わせて読めるレジスタ。下位 9 bit は現在の例外番号 IPSR。`511 = 2^9 − 1 = 0x1ff` との AND で上位の状態を除く。0 は Thread mode、16 からは外部割り込み。`0x7a = 7×16 + 10 = 122`、従って IRQ は 106。番号は優先度を表さない。[CMSIS の IPSR](https://arm-software.github.io/CMSIS_6/latest/Core/group__Core__Register__gr.html) と [第6章](06-mac.md) の割り込み番号を突き合わせよう。

## 実機を止めずに準備する

ELF は実行コードとシンボル（名前と位置の対応）を収めたファイル。書き込んだ版を生成した ELF を保存しておく。同じ版番号でも再ビルドでアドレスは変わり得る。以下は Ethernet 更新機能付き（OTA）版の例。Echo 単体版の場合は netbuild/zephyr/zephyr.elf を参照する。Pi の以下の操作はファイルだけを読む。

```sh
cd ~/h563-lab
elf=ota/app/zephyr/zephyr.elf
gdb-multiarch -nx -batch "$elf" \
  -ex 'info address HAL_ETH_RxCpltCallback' \
  -ex 'info address net_recv_data' \
  -ex 'p sizeof(dma_rx_buffer)' -ex 'p sizeof(dma_rx_buffer[0])'
```

`-nx` は初期設定ファイルを読み込まない。両方の名前を解決できなければ中止する。Echo 単体の実測は配列全体 6112 B、一要素 1528 B。商は 4 で、同時に処理できる TCP 接続数は求められない。OTA 版は再計算する。デバッグ情報がなければ型や配列長も取り出せない。

## 実機で再現する場合に限る

[server.sh](../../hil/h563/server.sh) は OpenOCD（デバッガとプローブを仲介するサーバ）に ST-LINK のシリアルを渡し、2 線式のデバッグ接続 SWD を選ぶ。[trace-net.sh](../../hil/h563/trace-net.sh) は作業ディレクトリ直下の server.sh とネットワーク更新（OTA）用 ELF を使う。以下は既にその版を導入した専用環境で、停止の許可があるときだけ実行する。更新、書き込み、性能測定や他のデバッガと併用しない。停止中は応答が途絶え、監視タイマが働く構成ではリセットも起こり得る。

1. Pi に [実習環境](../../hil/h563/README.md) と同じ配置で Zephyr_Learning を用意する。Pi 上で `cd ~/h563-lab`。`ls -l /dev/serial/by-id/*STLINK*` と基板の対応を確認。`read -r SN` に対象の 24 桁の16進シリアルだけを入力し `export SN`。不明なら接続しない。
2. `cmp server.sh Zephyr_Learning/hil/h563/server.sh` が一致し、`ss -ltn 'sport = :5633'` に待受がなく、既存 netserver.log を保存済みであることを確認。スクリプトはログを上書きする。別のプローブや USB バスは操作しない。
3. 別端末で現在のアドレスを `read -r BOARD` に入れ、`ping -c 20 "$BOARD"`。すぐに元の端末で `bash Zephyr_Learning/hil/h563/trace-net.sh`。停止中の Ping 損失を通常時の成績に含めない。
4. `thbreak` は一度止まると外れるハードウェアブレークポイント。`continue` のたびに次のイベントまで進む。二つの `p/x $xpsr & 511` と `bt` を対で読む。最後のカウンタ読出しは設定次第で読出しクリアの影響を受け得る。正常時は resume、detach 後に Ping と Echo を再確認する。[GDB の停止点](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Set-Breaks.html)

**止まったままなら**　22 秒の制限は GDB プロセスに対するもの。途中終了時に CPU の再開までは保証しない。ログと 5633 の使用者を調べる。元のサーバが終了している場合に限り、同じ SN で `bash server.sh` を前景起動し、別端末から同じ ELF で `gdb-multiarch -nx ota/app/zephyr/zephyr.elf`。`target remote 127.0.0.1:5633` で対象を再確認後、`monitor resume`、`detach`、`quit`、自分のサーバだけ Ctrl+C。対象を特定できなければ操作を止める。消去や再書き込みは不要。

## 解釈の演習

**問**　二つの停止で同じパケットを追えたか。**解**　上段は受信完了の通知で、この情報だけではペイロードを特定できない。下段に別の ARP が来ても同じ結果になる。照合には、別実験で連番を入れ、受信バッファの所有権が CPU にある間の内容とキャプチャを比較する必要がある。今回そこまでは未確認。スタック末尾の `0xaaaaaaaa in ??` だけで破損とも断定できない。最適化や巻き戻し情報の限界があるため、確実に復元できた呼び出し元までを根拠にする。

---

[← 前章](11-capture.md)　｜　[目次](README.md)　｜　[次章 →](13-speed.md)
