# 08 配線を C のデバイスに変換する

電源を入れてから LAN ケーブルを挿すまでの間、CPU は Ethernet について何を知っているだろうか。STM32 は自分の周辺回路のレジスタを読めるが、PB15 が外付け PHY まで導通しているかを初期化コードからは判定できない。LAN8742A の存在を調べるにも、先に管理信号をどのピンへ出すか決める必要がある。

本章のゴールは、`PHY (0) ID 7C131` という一行が出るまでの設定と、その後にリンクが上がる仕組みを説明できることだ。対象は Zephyr v4.3.0 の `nucleo_h563zi/stm32h563xx` と IPv4 Echo サーバー。後で使う性能試験や更新用アプリの設定とは区別する。

## 8.1 二つの入力と二つの答え合わせ

Devicetree はハードウェアの構成を木で記述する。個々の回路に対応する項目をノード、その中の値をプロパティと呼ぶ。Kconfig はソフトウェア機能の選択と、機能間の依存条件を記述する仕組みだ。例えば PB15 にどの信号を出すかは前者、IPv4 アドレスを DHCP で取得するかは後者が扱う。

```text
SoC の .dtsi ＋ ボードの .dts ＋ 適用された追加設定 (.overlay)
    ↓ 統合・検査                       ↓ 有効な compatible
zephyr.dts → 生成ヘッダ → C マクロ    Kconfig ← prj.conf ＋ net.conf
                          ↓               ↓ .config → ファイル選択・条件コンパイル
                          └──── ドライバの実体 ────┘
```

SoC は CPU と周辺回路を集積したチップを指す。チップ内で固定の情報は共通ファイルに置き、基板固有の結線はボード側から追記する。アプリがさらに設定を変更できるので、調査の起点はビルドの最終生成物に置こう。これなら、手元のソースに書かれていても今回の実行ファイルに入らなかった機能を区別できる。

[STM32H563 の共通定義](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/dts/arm/st/h5/stm32h563.dtsi#L23-L45) を開く。親の `ethernet@40028000` がメモリ上のレジスタ群を表し、その下に MAC と MDIO がある。子の `mac: ethernet` にある `mac` は別の場所からこのノードを参照するラベルだ。`interrupts = <106 0>` はこの構成で割り込み番号 106、優先度指定 0。後で GDB の例外番号と照合する。

[ボードの追記](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/boards/st/nucleo_h563zi/nucleo_h563zi.dts#L42-L65) を信号の向きで並べ直すとこうなる。矢印は MCU を基準にした。

|参照先|端子|意味|
|---|---|---|
|`&mac` 出力|PG11、PG13、PB15|送信有効、送信データ bit 0、bit 1|
|`&mac` 入力|PA7、PC4、PC5|キャリア検出兼受信有効、受信データ bit 0、bit 1|
|`&mac` 入力|PA1|RMII の基準クロック 50 MHz|
|`&mdio`|PC1 出力、PA2 双方向|管理クロック MDC と管理データ MDIO|

`pinctrl-0` は端子の機能をまとめた設定への参照で、`pinctrl-names` がこの組に `default` という名前を付ける。`phy-connection-type = "rmii"` は並列信号の方式を選ぶ。50 MHz で 1 周期 2 bit を送れば 100 Mbit/s。100 Mbit/s 接続で送信データの一方だけが断線すると、その線で 1 と 0 を区別できず、フレーム全体が壊れ得る。管理信号とは独立している点が JP6 の切り分けに効く。

## 8.2 「0 番」は何の番号か

```text
MAC の phy-handle ──参照──→ eth_phy: ethernet-phy@0
                                          ↑ reg = <0x00>
MDIO コントローラ ──管理バス上の子──────────┘
```

`phy-handle` に入る参照を phandle と呼ぶ。これは「この MAC の速度を決める相手はどれか」を表す。対して `reg` は親のバスで解釈するアドレスだ。Ethernet コントローラの親側ではメモリアドレス、MDIO 上の PHY では 5 bit の管理アドレスになる。例えば PHY 0 の基本状態レジスタを読むとき、管理フレームの PHYAD は `00000`、REGAD は `00001`。IP アドレス末尾の 4 とも MAC アドレスとも無関係だ。

`compatible` は処理可能な実装を探すための識別文字列。H563 の MAC には **`st,stm32h7-ethernet` と `st,stm32-ethernet` の両方** が書かれている。前者を使う条件分岐が H563 でも成立し得る。ただし CPU 系列を検査する `SOC_SERIES_STM32H7X` とは別条件だ。H7 のキャッシュ設定をそのまま移す根拠にはできない。

[ドライバの Kconfig](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/Kconfig.stm32_hal#L7-L49) を読むと、有効な STM32 Ethernet ノードが HAL ドライバの依存条件で、そのドライバが ST の Ethernet ライブラリ利用を選択する。HAL は Hardware Abstraction Layer の略で、レジスタ操作などを関数にまとめた層だ。H5 系列は API V2 の選択条件に含まれる。[CMake の選択](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/CMakeLists.txt#L55-L60) に従うと、共通部 `eth_stm32_hal_common.c` と V2 部 `eth_stm32_hal_v2.c` を追えばよい。V2 はこのドライバが呼ぶ HAL のインターフェース区分で、Ethernet の通信規格の世代を表さない。

## 8.3 デバイスが使えることと通信できること

[共通部の末尾](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L414-L464) から逆に読む。`ETH_NET_DEVICE_DT_INST_DEFINE` が先頭インスタンスの初期化関数や関数表を結び付ける。C の `struct device` を受け取る関数では次の三つを見分けよう。

- `dev->config` はクロック制御の指定や端子設定など、基板から決まる情報を指す。
- `dev->data` は HAL が使う状態構造体 `heth` や受信通知など、動作中に変化する情報を指す。
- API の関数表は上位の共通処理から STM32 固有の送信処理を呼び出す入口になる。

[周辺回路の初期化](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L169-L220) では親の Ethernet、送信、受信の各クロックを有効にし、端子を設定して [V2 の HAL 初期化](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L562-L610) へ進む。これはチップ内部でレジスタや回路を動かす準備だ。PA1 に物理的に 50 MHz が来ているかは別に確認する必要がある。

一方、汎用 PHY ドライバは [動的リンク初期化](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/phy/phy_mii.c#L493-L536) で MDIO を有効にし、設定に応じて PHY をリセットして ID を読む。[MDIO 実装](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/mdio/mdio_stm32_hal.c#L32-L84) まで下りると V2 の `HAL_ETH_ReadPHYRegister` に PHY 番号とレジスタ番号が渡る。`ethernet-phy` という汎用指定で LAN8742A を使えるのは、基本状態や能力を標準レジスタで交換できるためだ。固有の診断機能まで全てこの経路で利用するとは限らない。

[監視処理](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/phy/phy_mii.c#L240-L341) は遅延可能な仕事をカーネルの作業キューへ登録する。これは指定時刻以降に専用のワーカースレッドが順に処理を引き受ける仕組みだ。割り込みハンドラの中で交渉結果を待たずに済む。交渉中は 100 ms 間隔で再確認し、通常監視に入ると今回の設定で 500 ms 間隔になる。状態レジスタの二度読みも探そう。一度リンクが落ちた履歴が最初の値に残る場合に、現在の状態を得るためだ。監視間隔をそのまま交渉所要時間として扱うことはできない。

[インターフェース初期化と通知先](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_common.c#L276-L344) ではネットワーク上の出入口 `net_if` に MAC アドレスを登録し、PHY の準備を確認して状態通知関数を設定する。通知先は一度 HAL を停止する。リンクが上がっていれば [速度・二重方式を反映](https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/drivers/ethernet/eth_stm32_hal_v2.c#L630-L651) して割り込み動作を開始し、上位へ回線ありと知らせる。リンク断を挟まず速度が変わる場合にも再設定できる順序だ。

## 8.4 実習と解答

Pi に初回 Echo ビルドが残っていれば以下を実行する。再ビルドした場合は `D` をその生成先へ変更する。いずれも読み取りだけでよい。

```sh
D="$HOME/h563-lab/netbuild/zephyr"
grep -nE 'ethernet@40028000|phy-handle|phy-connection-type|ethernet-phy@0|eth_txd1_pb15' "$D/zephyr.dts"
grep -E '^CONFIG_(ETH_STM32_HAL|ETH_STM32_HAL_API_V2|PHY_GENERIC_MII|MDIO_ST_STM32_HAL|PHY_MONITOR_PERIOD|NET_DHCPV4)=' "$D/.config"
```

**問**　CONFIG_PHY_MONITOR_PERIOD 以外の 5 項目 が `y`、監視周期が `500` だった。さらに PHY ID と 100 Mbit/s 全二重が表示された。これで DHCP 成功を保証できるか。

**解答**　管理バスでの応答と相手 PHY との交渉までは確認できる。まだ MCU からの送信、戻りの受信、DHCP サーバーの応答という条件が残る。今回 JP6 が外れた状態で IP 取得が進まなかったときにもこの区別が必要だった。まず [Echo 追加設定](../../hil/h563/net.conf) で固定アドレスが空であることを確かめ、次に送信元で Discover が作られたか、観測可能な回線上に出たかを分けて調べる。次章では、この境界を割り込みとメモリの両側から追う。

---

[← 前章](07-dma.md)　｜　[目次](README.md)　｜　[次章 →](09-driver.md)
