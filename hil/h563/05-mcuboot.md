# 05　MCUboot で試験起動、ロールバック、確定を追う

> これは初期導入時の記録。現在は [Ethernet 更新版](06-ethernet-ota.md) が稼働中。以下の SWD 書き込み例は現状に適用しない。debug.sh と VS Code のアプリ側 ELF は ota/app/zephyr/zephyr.elf に更新済み。

Pi の ~/h563-lab で実行。Zephyr v4.3.0 の [west.yml](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/west.yml) に合わせた [MCUboot 96576b34](https://github.com/zephyrproject-rtos/mcuboot/tree/96576b341ee19f1c3af6622256b0d4f3d408e1e3) を使用した。この章の完了時点では 1.0.1+0 が確定済み。1.0.0 と 1.0.1 は同じアプリを別バージョンで署名した実習用イメージ。機能差はない。

## 起動の流れ

|範囲|大きさ|役割|
|---|---:|---|
|0x08000000–0x0800FFFF|64 KiB|MCUboot。実測 32752 B|
|0x08010000–0x080FFFFF|960 KiB|Primary。ここから実行|
|0x08100000–0x081EFFFF|960 KiB|Secondary。候補または旧版|
|0x081F0000–0x081FFFFF|64 KiB|storage。実験前後で一致|

CPU は先頭の MCUboot を起動する。boot_go() がスロット末尾の状態情報を調べ、必要なら move 方式で内容を交換する。CONFIG_BOOT_VALIDATE_SLOT0=y で起動対象の署名を毎回検証する。アプリのベクタは Primary + 0x400。ヘッダの 0x400 は Zephyr が予約済み。imgtool で二重に足さない。セクタ 8192 B、書き込み単位 16 B、各スロット 120 セクタ。交換用の空きと末尾の状態領域を見込むため、全 960 KiB をペイロードに使用できるわけではない。

## まずは書き込みなしで確認

```bash
cd ~/h563-lab
probe/bin/python netuart.py 0 mcuboot 'net iface'
bash Zephyr_Learning/hil/h563/mcuboot/debug.sh
```

debug.sh は対象の ST-LINK のみを選ぶ server.sh を使ってリセットする。試験起動中に実行すると未確定版が戻るため、先に confirmed: 1 と swap type: none を確認する。実測は boot_go=0x08000F00 → main=0x080118AC、アプリの VTOR=0x08010400。二つの ELF はそれぞれ mc-lab/boot と mc-lab/app の zephyr/zephyr.elf。VS Code Remote-SSH では Pi 側で bash server.sh を起動して NUCLEO MCUboot の boot または app を選ぶ。CLI は実測済み。F5 は未検証。

## 実機で確認した状態遷移

|操作|起動版|confirmed|次回の swap type|
|---|---|---:|---|
|初期起動、Secondary へ 1.0.1 を SWD で配置|1.0.0|1|none|
|VCP で mcuboot request_upgrade 後に RESET|1.0.1|0|revert|
|未確定のまま RESET|1.0.0|1|none|
|再度要求して RESET|1.0.1|0|revert|
|正常性確認後に mcuboot confirm、RESET|1.0.1|1|none|

VCP で `mcuboot` を実行し、先頭の swap type を読む。各 area 内の swap type は過去の交換情報を含む。例えば確定後も primary 内に test と出る。試験起動は自動タイマーで戻らず、次のリセットで戻る。交換中は給電を維持する。現在の Secondary は旧版なので、そのまま更新要求を出すと旧版を試すことになる。

## ビルドと署名

既存の Pi 環境は準備済み。依存する mcuboot と mbedtls は Zephyr の manifest で固定。buildenv に bootloader/mcuboot/scripts/requirements.txt を導入済み。鍵は Pi の mc-lab/lab.pem（権限 600）にだけ保存。鍵を再生成すると、既存の MCUboot で新しい鍵の署名を検証できない。再ビルドは出力 ELF を更新するため、実機と一致する版を保存してから行う。

```bash
cd ~/h563-lab
d=Zephyr_Learning/hil/h563/mcuboot
bash "$d/build.sh" boot
bash "$d/build.sh" app
bash "$d/sign.sh" 1.0.3
```

署名済み mc-lab/1.0.2.signed.bin は予備として検証済みで未配置。今後の更新は署名済み bin を Secondary へ置き、検証後に試験起動を要求する。今回の転送は SWD。OTA、SMP、シリアルリカバリは未構成。通常の west flash や過去の先頭アドレス用フラッシュ手順は MCUboot を上書きし得る。特に mc-lab/first.sh と stage.sh は初回試験用で、現在のスロット状態では再実行しない。

署名鍵は実習用。書き込み保護・セキュリティ設定やオプションバイトは変更していない。ハードウェアによる改変防止やバージョン巻き戻し防止は保証しない。導入直前のバックアップは Pi の mc-lab/before.bin（2 MiB）。Mac に鍵とバックアップは含めない。

## 確定後の回帰試験

DHCP 成功。TCP・UDP Echo は各 6 件で一致。Pi → NUCLEO の TCP iPerf は 5 秒で 55.01 Mbps。ICACHE_CR と DCACHE1_CR は共に 0x1。実測ログでは initial、staged、test、revert、test2、confirm、final の順に追う。
