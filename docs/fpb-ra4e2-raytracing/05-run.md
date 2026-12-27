# 5. ビルド・テスト・発展

## PCテスト（Zephyr SDK不要）
リポジトリルートから以下を実行します。macOS/LinuxのCコンパイラで動作します。

```bash
APP=examples/fpb_ra4e2/raytracing
cc -std=c11 -Wall -Wextra -Werror -O2 -ffp-contract=off -I "$APP/src" \
  "$APP/src/raytrace.c" "$APP/tests/host_test.c" -lm -o /tmp/raytrace-test
/tmp/raytrace-test /tmp/raytrace.ppm
```

交差点、接線、球内、空振り、床、反射ベクトル、RGB565の値、全画面生成をテストします。P6 PPMはRGBのバイト列を保持するシンプルな画像形式です。[期待画像PNG](expected.png)の生成元と同じレンダラが使われます。Macの結果：76800画素、前の画素から色が変わった回数9101（最初の画素を初期値0と比較する。ユニークな色数ではない）、FNV-1a ce4cc8a1（-ffp-contract=off）。FNV-1aはピクセルの上位/下位バイトから順に計算する非暗号学的ハッシュで、ビルド間の画素差検出に使います。-ffp-contract=offは乗算と加算を1命令へ融合（FMA）する最適化を抑制します。コンパイラや浮動小数点演算の丸めに依存するため、ハッシュ不一致だけで異常と断定しません。

## MCUビルド（Zephyr v4.3.0、SDK 0.17.4）
既存の環境設定に従って実行します。macOSの環境構築は [macOS設定](../03-macos-setup.md)、遠隔実機の仕組みは [Remote HIL](../04-remote-hil.md) を参照。env.shはBash用なのでzshからはbashを起動してからsourceします。

```bash
bash   # zshの場合、Bashシェルへ移行
bash scripts/bootstrap.sh  # 初回のみ
source scripts/env.sh
APP=examples/fpb_ra4e2/raytracing
west build -p always -b fpb_ra4e2 -d build/examples/raytracing "$APP"
```

出力は build/examples/raytracing/zephyr/zephyr.elf と zephyr.hex。ビルドで出るFLASH/RAM使用量を確認してください。ELF・HEXにはオプション設定領域等が含まれるため、**生のzephyr.binを直接書かないでください**。コードフラッシュだけを抽出します。

```bash
python "$APP/extract_code_flash.py" \
  build/examples/raytracing/zephyr/zephyr.elf \
  build/examples/raytracing/code-flash.bin
```

J-Linkと接続したPiへcode-flash.binを転送して、新規作業ディレクトリに置きます。書き込み前に他のデバッグ・HILジョブが停止しているか確認し、既存ファームウェアを退避（必須）します。J-Link Commanderを起動：

```bash
JLinkExe -NoGui 1 -ExitOnError 1 -device R7FA4E2B9 -if SWD -speed 4000 -autoconnect 1
```

```text
h
savebin original.bin, 0x00000000, 0x20000
savebin original-second.bin, 0x00000000, 0x20000
exit
```

サイズが両方131072 Bであること、cmp original.bin original-second.bin が成功することを確認。違えば書き込みせず終了。既存バックアップを上書きしないこと。

下記は今回の実測ビルド（42524 B、16進0xA61C）の例です。自分でビルドしたサイズに変更します。J-Linkの数値は16進表記を明示して混同を防ぎます。

```text
h
loadbin code-flash.bin, 0x00000000
savebin programmed.bin, 0x00000000, 0xA61C
exit
```

cmp code-flash.bin programmed.bin が完全一致したことを確認してから、UARTモニタを開きます。別のCommanderで r、g、exit を入力することでリセット・実行・切断します。既存コードへの復旧は次のとおりです（デモを観察し終えてから）。

```text
h
loadbin original.bin, 0x00000000
savebin restored.bin, 0x00000000, 0x20000
exit
```

cmp original.bin restored.bin が成功したら r、g、exit で元のファームウェアを実行。データフラッシュやOFS等の設定領域は変更しません。

J-Link VCOMまたは外付けFTDIの115200 bps, 8N1で起動ログを監視します。基板はSPI配線済み・J-Link接続済みである必要があります。

```text
RA4E2 ray tracing start
Ray tracing PASS pixels=76800 render_ms=... transfer_ms=... total_ms=... fnv=...
```

上は期待ログ、測定値は実行環境で決まります。render_msはレイ計算/色変換/ハッシュ、transfer_msはSPI表示書き込み、total_msは描画ループ全体。write-only TFTのためPASSはドライバへの転送成功を意味するだけで、実際の表示は目視で確認します。

## 実機評価記録（2026-12-27）

- Mac Apple Silicon上でZephyr v4.3.0 / SDK 0.17.4によりビルド。
- FLASH: 42,524 B / 128 KiB (32.44%)、RAM: 10,112 B / 40 KiB (24.69%)。CONFIG_FPU=y をビルド設定で確認。
- J-Link SWD 4 MHzで既存コードフラッシュを131,072 Bずつ2回読み、完全一致を確認。抽出画像42,524 Bを書き込み、読み戻しとバイト単位で一致。設定・OFS領域は変更なし。
- UART（外付けFTDI 115200 bps）：

```text
RA4E2 ray tracing start
Ray tracing PASS pixels=76800 render_ms=2412 transfer_ms=431 total_ms=2844 fnv=ce4cc8a1
```

画像生成・LCD API転送完了まで2.844秒。描画計算が約85%、SPI転送が約15%（各ストライプのミリ秒差分を合算しているため総時間と完全には一致しない）。PC版を -ffp-contract=off でビルドすれば実機とFNV-1aが完全一致しました。Mac Clangで on/fast を指定すると FNV=3d6f860a、offで ce4cc8a1。両PC版の画像差は76,800画素のうち1画素で、演算融合の有無に依存することが確認できました。ただしハッシュ一致をもってLCDの物理表示を証明することはできません。LCD画素の読み戻しはできないため、ユーザーにLCD実表示を確認してもらい、正常表示の回答を得ました。確認後、元のコードフラッシュ131,072 Bを復元し読み戻しが元画像と完全一致（SHA-256 04a0383b4b2a1431e494acebcdbeaa02d4372ba3125ecb5603933c6e75b6f0b5）したことを確認してからリセット・実行再開しました。バックアップは保持しています。

## 理論と測定
SPI 4 MHzならRGB565全画面(153,600 B)を送る理論時間は 153600×8/4000000=0.3072秒。命令、割り込み、ドライバ処理、CS待ちで増えます。レイ計算はそれと独立してCPUを消費します。まず実測し、計算と転送のどちらが遅いか見てから最適化します。

| 改善案 | 効果 | 注意点 |
|---|---|---|
| 半分の解像度を2×2に拡大 | レイ数は1/4 | 画質低下、転送量は同じ |
| FPUを使う | 浮動小数点を効率化できる場合がある | Kconfig/コンパイルオプションと実測を照合 |
| ストライプ行数変更 | SPI命令数の削減 | バッファRAM増加 |
| DTC転送 | CPUによる転送処理を削減 | RAドライバの設定と動作検証が必要 |
| レイの対象物を空間分割 | 物体が増えた場合の交差判定削減 | 小規模シーンでは逆効果の場合 |
| 複数サンプル | アンチエイリアス改善 | レイ数と計算時間増加 |

拡張課題：球の数や色、反射率を変更して再描画。次に視点移動、アンチエイリアス、屈折、より高度な照明へ進みます。改善前後の render_ms/transfer_ms を記録し、何を減らしたか説明してください。

## 段階的に自作するためのチェックポイント

ソースを別の作業ブランチにコピーして、以下の順に変更・PCテストで画像を確認します。段階的に実装している最中は未実装の関数のassertが失敗するのは想定通りです。最終版では全assertが通るようにします。

練習中は次のプレビュー専用コマンドを使います。-Wno-unused-function は段階的に未使用のstatic関数を許容し、RAYTRACE_PREVIEW_ONLY は最終画像の色変化回数のassertだけを無効にします。ベクトル・交点等の数学テストは実行します。以下の段階別練習でtrace/shadeを変更する際は、数学関数を完全な正解版のまま保ってください。数学関数自体を自作する場合は実装に対応したテストを個別に実行します。完成時は上の厳格なコマンドに戻してください。

```bash
APP=examples/fpb_ra4e2/raytracing
cc -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O2 \
  -ffp-contract=off -DRAYTRACE_PREVIEW_ONLY -I "$APP/src" \
  "$APP/src/raytrace.c" "$APP/tests/host_test.c" -lm -o /tmp/raytrace-stage
/tmp/raytrace-stage /tmp/raytrace-stage.ppm
```

### ステージ1：空だけ（Sky only）

raytrace.cのtrace()本体だけを次に置き換えます。

```c
static vec3 trace(ray r)
{
    return sky(r.direction);
}
```

上のプレビューコマンドを実行。空のみの青いグラデーション。ホスト実測は76,800画素、色変化368回、FNV=97a9c031。

### ステージ2：交差と単色（Flat color）

trace()を以下に置き換えます。光線が最も手前で当たった材質色だけを返します。

```c
static vec3 trace(ray r)
{
    hit h;
    if (!hit_scene(r, EPSILON, FAR_LIMIT, &h)) {
        return sky(r.direction);
    }
    return h.color;
}
```

同じプレビューコマンドを実行。3球が平面的な円として現れ、床のチェックも見えます。まだ光沢と影・映り込みはありません。FNV=eb96e51c。

### ステージ3：環境光と拡散反射（Diffuse）

ステージ2のtrace()最後のreturn h.color;を次の3行に置き換えます（この段階ではshade()を呼ばない簡易形）。

```c
vec3 light = vec_normalize(vec_sub(light_position, h.point));
float diff = clamp01(vec_dot(h.normal, light));
return vec_scale(h.color, 0.14f + 0.72f * diff);
```

同じプレビューコマンドを実行。視点や光源を変えなくても法線で明暗が変わり、球が立体的になります。FNV=93cefc01。

### ステージ4：影（Hard shadow）

trace()を次に置き換えます。

```c
static vec3 trace(ray r)
{
    hit h;
    if (!hit_scene(r, EPSILON, FAR_LIMIT, &h)) {
        return sky(r.direction);
    }
    return shade(r, h);
}
```

shade()は正解コードと同じものを使い、鏡面ハイライトだけを0にします。実際のshade()のうち `specular = 0.35f * highlight;` を `specular = 0.0f;` に変更してください。光源への影レイによる遮蔽物判定は残します。

同じプレビューコマンドを実行。床に硬い影が見えます。FNV=92086ad5。

### ステージ5：鏡面ハイライト（Phong）

ステージ4から `specular = 0.35f * highlight;` に戻します。trace()はステージ4のままです。プレビューを実行すると、球に白いハイライトが出ます。FNV=7f06be99。

### ステージ6：周囲の反射（Reflection）

正解版のtrace()全体に戻します。一次交点でshadeを呼ぶだけでなく、反射レイを作ってhit_sceneし、第2の交点をshadeまたはskyで計算して直接色と混合する処理を戻します。

プレビューを実行し床と球に映り込みが出ることを確認。FNV=ce4cc8a1。最後に冒頭の厳格な完成版のテストを実行します。

以上の6段階の画像は [第3章の比較画像](rendering-stages.png) で順番に見られます。FNVはMacで -ffp-contract=off を指定して得た参照値です。変更したコードやコンパイラによる丸めの差等で別の値になった場合でも、画像の特徴を比較し学習を進めてください。

### MCUへ移行する
全ての正解コードを復元したあと、ファームウェアをビルド・書き込みします。最初は1ストライプを単色に置換して配線・色順を確認しても構いません。その後render_pixel()へ戻して再ビルドし、PASSと目視を確認します。

host_test.cのassert一覧：nearはfloatの誤差許容1e-4、最近接t=4/点/法線、空振り、球内t=1、区間外除外、接線t=5、ゼロ方向除外、床t=2/法線、平行光線除外、反射ベクトル、RGBの原色と範囲外クランプ、全画面の非一様性です。変更回数のassertは単色画像になっていないことを確かめる補助であり、画像の正しさを完全には保証しません。PASSと画像の目視・比較を組み合わせます。
