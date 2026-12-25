# 検証記録

Zephyr v4.3.0 (3568e1b6d5cdd51a6b964a2a1d6d29200fea2056)、SDK 0.17.4、GNU GCC 12.2.0、GDB 12.1をLinux x86_64で使用。SDKリリースの3アーカイブは公式SHA-256値と一致した。

| 対象 | ELFリンク | QEMUログ | GDB |
|---|---|---|---|
| qemu_riscv64 | 成功 (RAM 51,104 B) | main/workerの反復出力 | reset→z_prep_c→z_cstart→main |
| mps2/an521/cpu0 | 成功 (FLASH 26,944 B、RAM 7,400 B) | main/workerの反復出力 | z_arm_reset→z_prep_c→z_cstart→main |
| fpb_ra4e2 | 成功 (FLASH 32,776 B、RAM 6,040 B) | 対象外 | 未実施（ハードウェア未接続） |

両QEMUで `west build -t run` の起動バナーとセマフォの反復出力を確認した。debugserverにSDKのGDBで接続し、ソースコード上のブレークポイントで停止することを確認した。

- RV64: GDBの接続時PC 0x1000、__reset 0x80000018、main 0x800003f8。ビルドによってアドレスは変わる。
- CM33: 接続時はz_arm_resetに停止、main 0x100001e0。最初からリセットハンドラにいるため、不要な4回目のcontinueを行わない。
- FPB-RA4E2: Devicetreeの生成、J-Link runnerの生成、ELF/HEX生成を確認。クロック、VCOM、GPIO、書き込み、実機ブレークポイントは未検証。
- RV64の標準ボードdefconfigでユーザースタック設定が無効というKconfig警告、FPBのSoC定義に由来するTRNGノードのDTC警告、ASSERT有効の警告があるが、3つともリンク成功した。M33 QEMUの未接続NIC警告は今回の実習に影響しない。

初回の [Ubuntu GitHub Actions](https://github.com/acerols/Zephyr_Learning/actions/runs/51730377493) でもクリーン環境からbootstrapと3ターゲットのビルドが成功した。

注意: WSL2上の初回bootstrap全工程、VS CodeのGUIでのF5実行、macOSの実機接続は未検証。macOSはApple SiliconとIntelのCIを追加して検証する（結果はActionsを参照）。CLIでのQEMU/GDBは実行済み。FPBの実機定義は試作状態であり、書き込み前に設定領域と既存ファームウェアの扱いを確認する。
