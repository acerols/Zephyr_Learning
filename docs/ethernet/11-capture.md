# 11　同じ 4 バイトを三つの位置から見る

「送ったのは 4 バイトなのに、なぜ画面に 60 と出るのか」。パケットキャプチャとはインターフェースを通る通信の写しを取ること。観測点で見える範囲を先に決めよう。以下の前半は合成データで、基板も管理者権限も不要。後半だけ実機を使う。

## ファイルと電線を区別する

[frame.py](frame.py) をリポジトリのルートから Python 3 で実行する。pcap は時刻と長さを添えてパケットを保存する形式。出力先は新しい一時ディレクトリに限定する。

```sh
dir=$(mktemp -d) && python3 docs/ethernet/frame.py "$dir/abcd.pcap" &&
tcpdump -nn -vv -XX -r "$dir/abcd.pcap"
printf "%s\n" "$dir/abcd.pcap"
```

`-r` はファイル入力、`-nn` はアドレスとポートの名前変換を抑え、`-XX` はリンク層も含めて16進数と文字を並べる。時刻は合成値のゼロ。期待する組は `192.168.100.25.49152 > 192.168.100.4.4242` と UDP 本文 4 B。Mac の tcpdump では 4242 番を BCM-LI-SHIM と解釈して `(invalid)` と表示した。これは上位形式の推定結果。直前の `[udp sum ok]` と Length から UDP 自体を独立に判定できる。末尾のドット以降はポート。ファイルの先頭から数える場合と画面のオフセットは異なる。オフセットとは先頭を 0 とするバイト位置である。

```text
pcap   [共通 24][記録 16][フレーム 60] = 100 B
画面   0          14           34        42      46           60
       |Ethernet  | IPv4       | UDP     | ABCD  | 00 × 14    |
媒体   [同期 8][       上と同じ 60       ][FCS 4] → 次までの間隔
```

`struct.pack` の `<` は小さい桁から格納する指定で、ここでは pcap の管理情報に使う。通信ヘッダの `!` は上位バイトから。共通ヘッダ末尾の 1 は Ethernet。記録ヘッダの長さは保存長と元の長さの二つで、取り込みを途中で切った場合には前者が小さくなる。この例は FCS を渡さないインターフェースを模した。CRC は出力だけにし、pcap に追記しない。[pcap-savefile(5) の File Header と Packet Header](https://www.tcpdump.org/manpages/pcap-savefile.5.html)

## Wireshark で検算する

1. File → Open で abcd.pcap を選び、表示フィルタ `ip.dst == 192.168.100.4 && udp.dstport == 4242` を適用する。残るのは 1 件。表示フィルタは保存済みのデータを捨てない。
2. 中央の Ethernet II で Type を選択し、下のバイト欄で 12–13 が `08 00` になることを見る。IPv4 の Total Length は `00 20`。十進で 32 なので、先頭 14 に足して最後の IP バイトは位置 45、46 はその直後になる。
3. UDP の Length を選び `00 0c` を読む。42 からの `41 42 43 44` が文字列。以降のゼロは UDP の外。ポート番号によって別の解析器が選ばれてもバイト欄で追える。
4. IPv4 と UDP の Checksum フィールドを別々に確認する。検証無効を表す Unverified は不一致という判定ではない。必要なら Preferences → Protocols の該当プロトコルで検証を有効にする。実際の送信端末ではネットワーク機器に計算を委ねるオフロードにより、計算前の値を採取することがある。対向側でも比較しよう。[Wireshark 表示フィルタ](https://www.wireshark.org/docs/wsug_html_chunked/ChWorkBuildDisplayFilterSection.html)・[チェックサム](https://www.wireshark.org/docs/wsug_html_chunked/ChAdvChecksums.html)

## 破壊実験をメモリ内だけで行う

```sh
cd docs/ethernet
python3 - <<'PY'
import frame, zlib
a = frame.frame()
for i in (42, 46):
    b = bytearray(a)
    b[i] ^= 1
    pseudo = b[26:34] + bytes.fromhex("0011000c")
    print(i, frame.checksum(b[14:34]), frame.checksum(pseudo+b[34:46]),
          zlib.crc32(a) == zlib.crc32(b))
PY
```

**問**　どちらで UDP の検算が失敗するか。**解**　42 は A の最下位ビットで、16 bit 語が 0x4142 から 0x4042 に減る。検算結果は 256。46 はパディングの先頭で UDP の検算は 0 のまま。IPv4 は両方 0、CRC の一致は両方 False。検査範囲の違いだけで説明できる。

## 実機へ移る

既に Echo が動く隔離 LAN と、採取の権限がある Pi だけで行う。VCP（USB 仮想シリアル）の `net iface` で現在の IPv4 を読み、Pi の二つの端末でそれぞれ `read -r BOARD` を実行してその値を入力する。`ip route get "$BOARD"` の dev が eth0、送信元が自分の実習用 IP であることを確認。違えば中止する。端末 A で次を開始し、端末 B で下段を実行する。

```sh
# A
timeout 20 tcpdump -p -i eth0 -nn -XX -s 0 -c 40 "host $BOARD and (icmp or udp port 4242 or tcp port 4242)"
# B（Pi のリポジトリ直下）
ping -c 5 "$BOARD"
python3 hil/h563/echo.py "$BOARD"
```

`-p` で無差別受信を要求せず、取得時のフィルタで対象を絞る。時間または件数で終了し、途中終了は Ctrl+C。権限不足なら管理者に採取権限を確認し、前半のファイルで練習する。ARP や DHCP はこの条件の範囲外。スイッチ越しの Pi で別端末宛のユニキャストを観測できる保証もない。[tcpdump オプション](https://www.tcpdump.org/manpages/tcpdump.1.html)

実機の [echo.py](../../hil/h563/echo.py) は合成例と異なるデータを作る。長さ 1 なら `01`、127 なら `7f 80 … fd`。キャプチャでは最初の UDP 本文を照合する。件数制限で TCP の途中でも採取は終わり得る。全件の成否は echo.py の出力で判定する。UDP は一往復ずつ、TCP は連続バイト列から必要な長さまで読む。12 件 OK は内容の一致を示す。キャプチャ件数が 12 になるという意味ではない。

**障害演習**　Pi の送信しか見えない。相手の故障と判定できるか。送信の写しはケーブルへの出力を保証しない。`ip neigh show to "$BOARD"` で近隣表を調べ、未解決なら [第2章](02-ip.md) の経路と ARP、[第5章](05-phy.md) の送信線へ戻る。静的な近隣登録で症状を隠さない。

---

[← 前章](10-stack.md)　｜　[目次](README.md)　｜　[次章 →](12-debug.md)
