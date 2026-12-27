# FPB-RA4E2 + ILI9341 で学ぶレイトレーシング

目標は、PCから画像を送り込まず、MCU自身がカメラからレイ（光線）を飛ばして3次元シーンを描画することです。LCDは240×320、RGB565、SPI 4 MHz（公称仕様内）で動かします。最初の実装ではリアルタイム化より数学とアルゴリズムの理解を優先します。

![PCで同じ計算コードから生成した期待画像](expected.png)

※これはPC版の期待画像であり、実機撮影ではありません。赤・青・緑の球、チェック柄の床、影と反射を持つシーンです。

前提：C言語の構造体・関数・配列・for/ifを知っていること。3次元CGやベクトルの予備知識は不要です。初めての方は入門A・Bから読み、各章の計算例と確認問題を解きながら進めてください。数式の記号は各章で定義します。

## 進め方

| 章 | 学ぶ内容 | 自作コードのゴール |
| --- | --- | --- |
| [入門A. レイトレーシングとは](00-introduction.md) | 光・目・レンダリング・ラスタライズとの違い | 1画素の計算手順を説明する |
| [入門B. 3次元座標とベクトル](00-vector.md) | 座標、ベクトル演算、長さ、内積 | vec3 と数学関数を実装する |
| [1. カメラ・レイ・透視投影](01-ray-camera.md) | ベクトルと透視投影 | 空のグラデーションを出す |
| [2. 球との交差判定](02-intersection.md) | 二次方程式と最近接交点 | 球を単色で描画する |
| [3. 照明・影・反射](03-lighting.md) | 法線、内積、反射光線 | 立体感、遮蔽、鏡面反射を描く |
| [実習. 1画素を最後まで追う](03b-one-pixel.md) | 交差から色・RGB565まで通し計算 | 1画素を手計算しCで確認する |
| [4. LCDへの転送](04-lcd.md) | RGB565、Zephyr Device API、ストライプ | 全画面をMCUで描画する |
| [5. ビルド・評価・発展](05-run.md) | テストと測定 | 期待画像とUARTログを確認する |

正解コードは [examples/fpb_ra4e2/raytracing](../../examples/fpb_ra4e2/raytracing) にあります。入門から実習まではまずPCで試し、関数単位で正解コードと比較してください。MCUのビルド・書き込みは数学とPC上での動作を確認した後に行います。

これは幾何光学の**レイトレーシング（Whitted型の簡略化）**です。物理的に厳密なパストレーシング（確率的な多数光線による積分）ではありません。反射は1回、光源は1点、影は二値で、屈折・拡散間接光・アンチエイリアスは未実装です。

### データ経路
```text
MCU (Cortex-M33)
    camera ray → closest hit → lighting / shadow / reflection
    → RGB565 → stripe buffer (1,920 B)
    → Zephyr ILI9341 + SPI driver → LCD GRAM
```

画像、レイ、交点はすべてMCUで計算します。PCはビルドとフラッシュ、テスト用の参照画像生成にのみ使います。

## ソースコードの読み方

```text
main()
 ├─ render_pixel(x,y,width,height)
 │   ├─ trace(primary)
 │   │   ├─ hit_scene() → hit_ground(), hit_sphere()
 │   │   ├─ shade() → shadow ray → hit_scene()
 │   │   └─ reflection ray → hit_scene() → shade() または sky()
 │   └─ rgb565()
 ├─ sys_put_be16() → stripe[]
 └─ display_write()
```

raytrace.h が公開API、raytrace.c の static 関数はファイル内専用の実装詳細です。main.c はZephyr依存の転送部分であり、PCテストは同じraytrace.cを直接呼びます。

| 型/関数 | 引数と戻り値 |
|---|---|
| vec3 | x,y,z の3成分。位置・方向・色に使う |
| ray | originとdirection。方向は通常単位ベクトル |
| sphere | center（中心）、radius（半径>0）、color（線形RGB）、reflectivity（0〜1） |
| hit | t、point、normal、color、reflectivity。交差結果 |
| hit_sphere(r,s,t_min,t_max,out) | 非ゼロ方向、球、探索区間、結果格納先（NULL不可）。交差しt_min<t<t_maxならtrueでoutを書き込む。それ以外はfalseでoutは使わない |
| hit_ground(r,t_min,t_max,out) | 床との交差判定、上と同じ契約 |
| vec_reflect(incoming,normal) | 入射方向と単位法線、反射ベクトル |
| rgb565(linear_color) | 線形RGB→16bit画素 |
| render_pixel(x,y,width,height) | width,heightは正、x<width,y<height。指定座標のRGB565画素を返す |

### シーン定数
単位は任意の世界座標単位です。球の色は線形RGB（0〜1）、床はy=−1・反射率0.18、光源(-3,5,0)、探索距離100、ε=0.001です。

| 球 | 中心 (X,Y,Z) | 半径 | RGB | 反射率 |
|---|---|---:|---|---:|
| 赤 | (-0.85,-0.20,4.0) | 0.80 | (0.85,0.15,0.06) | 0.15 |
| 青 | (0.85,-0.35,4.8) | 0.65 | (0.08,0.35,0.90) | 0.55 |
| 緑 | (0.15,0.65,6.1) | 0.75 | (0.10,0.80,0.25) | 0.10 |
