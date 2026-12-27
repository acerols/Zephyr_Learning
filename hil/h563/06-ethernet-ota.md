# 06　Ethernet で署名済みアプリを更新する

**実機の現在値は Primary 1.1.1 確定済み、Secondary 1.1.0。** どちらも同じアプリに異なるバージョンを付けて署名した。初回の 1.1.0 導入時だけ SWD で Secondary を書き込んだ。1.1.1 への転送、試験起動の予約、再起動、確定はすべて Ethernet 経由。USB は更新受付の開始と観測に使用した。

## 1　仕組みと安全上の前提

```text
Pi  update.py ── SMP / CBOR / UDP 1337 ──→ Zephyr MCUmgr
                                           ├ Image group → Secondary
                                           └ OS reset → MCUboot
                                                         ↓ 署名検証、交換
                                     旧版 ← 未確定で RESET  ← 試験版 → confirm で保持
```

通常は閉じている。VCP の ota open または USER ボタン約 2 秒長押しで 120 秒間だけ受付。再起動後は再度開く。VCP の ota で状態表示、ota close で終了。ボタンは sw0 を 100 ms ごとに読む実装で、実機検証には VCP を使った。

**隔離した信頼できる実習 LAN だけで使用する。** この UDP 通信は暗号化も送信者認証も行わない。開いている間は同じネットワークの第三者も転送やリセットを要求できる。署名検証は未署名コードの起動を防ぐが、通信相手の認証や旧署名版への巻き戻し防止は別の機能。Pi の MAC 照合は宛先の取り違え対策。UDP 1337 を外部公開しない。

## 2　Pi で次の版を作る

既存環境は ~/h563-lab。Zephyr v4.3.0 の west.yml 指定の zcbor、既存の buildenv（cbor2、imgtool 依存関係）と probe（pyserial）を使用する。公開鍵 ota/public.pem は Pi 内の実習用鍵から抽出済み。秘密鍵 mc-lab/lab.pem をリポジトリや配布物に含めない。次の例では未使用の版番号 1.1.2 を使う。ビルド前に現在の ELF を保存しておく。

```bash
cd ~/h563-lab
d=Zephyr_Learning/hil/h563/ota
cp -n ota/app/zephyr/zephyr.elf ota/1.1.1.elf
bash "$d/build.sh"
bash "$d/sign.sh" 1.1.2
file=ota/1.1.2.signed.bin
probe/bin/python netuart.py 0 'net iface' mcuboot
```

書き込み用ファイルは署名済み bin。標準の bootloader とその公開鍵は維持する。初回導入用 ota/stage.sh は再実行しない。再署名時は新しい番号を使う。アプリ側の予約ヘッダは 0x400、書き込み単位は 16 B。

## 3　更新する

Pi 側の下記コマンドは同じシェルで実行する。IP は net iface の最新値に合わせる。Pi の eth0 とボードの MAC を照合するため、この個体専用。VCP をターミナルで開いている場合は閉じる。ボタンで受付を開始する場合は ota open の行を省略できる。

```bash
ip=192.168.100.4
probe/bin/python netuart.py 0 'ota open' ota
buildenv/bin/python "$d/update.py" "$ip" list
buildenv/bin/python "$d/update.py" "$ip" test "$file"
```

test は署名と版を検査し、1024 B ごとに送信。応答の off を次の開始位置とする。転送用 SHA-256 はファイル全体のハッシュ。試験起動指定は MCUboot イメージのダイジェストで、計算範囲が異なる。Secondary のダイジェストが一致したら pending を設定し、OS reset を要求する。交換中は電源を切らない。

## 4　動作確認してから確定する

起動と DHCP が完了するまで約 20 秒待つ。必要なら IP を更新する。未確定時に再リセットすると旧版へ戻る。

```bash
probe/bin/python netuart.py 0 mcuboot 'net iface'
python3 Zephyr_Learning/hil/h563/echo.py "$ip"
```

期待する版、confirmed: 0、swap type: revert、Echo 12 件 OK を確認してから次を実行する。失敗した場合は confirm を実行せず、実機の RESET で前の確定版に戻す。

```bash
probe/bin/python netuart.py 0 'ota open'
buildenv/bin/python "$d/update.py" "$ip" confirm "$file"
buildenv/bin/python "$d/update.py" "$ip" reboot
```

再起動後は mcuboot で confirmed: 1 と swap type: none、ota で closed を確認する。再起動しない場合は ota close で受付を閉じる。応答が途絶えたら再送前に list と mcuboot を読み、既に pending や試験起動になっていないか確認する。受付のタイムアウトだけではロールバックしない。

## 実測記録

- 初回導入前の 2 MiB を ota/before.bin に保存。OTA 版の ELF は ota/app/zephyr/zephyr.elf。FLASH 293932 B、RAM 181592 B。
- 1.1.0 → 1.1.1。294084 B、転送区間 0.86 秒。再起動や確定を含まない。試験起動で revert と confirmed: 0、確定と再起動後は none と confirmed: 1 を確認。
- 読み戻しで Primary の署名済みイメージ、元の MCUboot 領域、末尾 storage の一致を確認。オプションバイトの確認値も変化なし。
- DHCP bound、Echo は TCP・UDP 各 6 件一致。Pi → ボードの TCP iPerf は 5 秒で 55.91 Mbps。ICACHE_CR、DCACHE1_CR はともに 0x1。
- 実装を読む順序は ota/h563_ota/zephyr/window.c、ota/update.py、Zephyr の subsys/mgmt/mcumgr/grp/img_mgmt、MCUboot の boot_go。初回の SWD でのロールバック実験は [05](05-mcuboot.md) を参照。
- 更新受付の開始から 120 秒後に OTA closed を確認し、Pi からも UDP ポートが閉じたことを確認した。
