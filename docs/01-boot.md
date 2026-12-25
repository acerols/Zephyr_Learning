# 第1章 起動処理

## ゴール

リセット相当の入口から main() まで、どの層のどの関数が実行され、Cランタイムとカーネルがどのように初期化されるかを説明できるようにする。

## 実行前に生成物を確認

両QEMUのビルド後に、`build/rv64/zephyr/` と `build/cm33/zephyr/` を開く。

- `zephyr.elf`: 実行コード、シンボル、デバッグ情報を含むELF。
- `zephyr.map`: リンカが配置したセクションとシンボルのアドレス。
- `.config`: Kconfigが解決した最終構成。ソースで定義されているだけで有効とは限らない。
- `zephyr.dts`: 解決済みDevicetree。メモリ領域と周辺機器を確認する。

## RISC-V

別ターミナルで `bash scripts/lab.sh debugserver rv64`、次に `bash scripts/lab.sh gdb rv64` を実行。

```gdb
info registers
x/10i $pc
break __reset
break z_prep_c
break z_cstart
continue
```

QEMU初期停止がリセット入口より前のファームウェア相当領域になる場合もある。上のブレークポイントは初回continueより前に設定する。各停止地点で `info registers`、`x/10i $pc`、`bt` を確認し、次の `continue` で進む。手元のELFでシンボルが確認できなければ `info functions z_prep_c` 等で検索する。

読むソース（すべて親ワークスペースの `zephyr/` 配下）:

- `arch/riscv/core/reset.S`: `__reset`／`__initialize`、SP等の初期化からCへの遷移。
- `arch/riscv/core/prep_c.c`: Cでの準備、BSSクリアとカーネル入口。
- `kernel/init.c`: `z_cstart`、init levelの実行、mainスレッドの準備。
- `soc/qemu/virt_riscv/`: QEMU virt SoC固有の設定。

## Cortex-M33（QEMU）

RV64のQEMUを停止してから同じ手順を `cm33` に変更。

```gdb
info registers
x/10i $pc
break z_prep_c
break z_cstart
continue
```

今回のQEMUでは接続時点で既に `z_arm_reset` に停止していることを確認したため、ここでPCやSPを記録してからcontinueする。

Cortex-Mでは初期SPとリセットハンドラアドレスがベクタテーブルの先頭2ワードにある。実際のテーブルの配置はELFのシンボル/マップで確認すること（実機とQEMUで位置が異なる場合がある）。各停止でSP、PC、xPSR、逆アセンブルを観察する。

- `arch/arm/core/cortex_m/vector_table.S`: 初期SP／リセット／例外ベクタ。
- `arch/arm/core/cortex_m/reset.S`: `z_arm_reset`、CPU初期化とCへの遷移。
- `arch/arm/core/cortex_m/prep_c.c`: C実行環境の初期化。
- `kernel/init.c`: RV64と同じ入口 `z_cstart` に至る。

## 比較

| 確認内容 | RV64 | Cortex-M33 |
|---|---|---|
| SPを決める処理 | reset.S | ベクタテーブル・reset.S |
| BSSのゼロクリア | z_prep_cから追う | z_prep_cから追う |
| カーネル開始 | z_cstart | z_cstart |
| main呼び出し | kernel/init.c | kernel/init.c |

BSSは初期値が0の静的記憶域、dataは初期値を持つ書き込み可能な静的記憶域。リセットからmainまでが単純なC関数呼び出しだけでない理由を確認する。

次に main の最初の `k_sleep()` で停止して、カーネルの時間管理とスレッドの待機を追跡する。
