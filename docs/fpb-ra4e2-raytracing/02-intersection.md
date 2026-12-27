# 2. 球との交差判定（intersection）

**この章のゴール**：光線が物体に当たるか、当たるならどの位置が最も手前かを計算できること。

## 2.1 円から球へ：位置が物体の中か外か

簡単にするためXY平面上の円を考えます。中心C=(0,0)、半径r=3、任意の点P=(x,y)。原点からの距離√(x²+y²)=3なら円周上です。両辺を二乗すると x²+y²=9。

```text
        +y
        ^     円周
      3 |    .---.
        |  /       \
        | |   C-----● P=(3,0), 距離3
        |  \       /
        |    '---'
        +------------------> +x
```

P=(1,1)なら距離²=2<9で内部、P=(3,0)なら9で表面、P=(4,0)なら16>9で外部。中心が(2,1)へ移動したら相対ベクトルP−Cを使って (x−2)²+(y−1)²=9 です。

3次元の球でも同じ原理で、z成分を加えると (Px−Cx)²+(Py−Cy)²+(Pz−Cz)²=r² です。表面は中心から半径rの距離にある点の集合です。vec_dot(P−C,P−C)で左辺が計算できます。

## 2.2 球の式から二次方程式へ
中心 C、半径 r の球の表面は |P−C|²=r² を満たす点 P。光線 R(t)=O+tD を代入します。L=O−C（カメラから中心Cへ向かう方向ではなく、Cを原点としたOの相対位置）とおくと、
(Lx+tDx)²+(Ly+tDy)²+(Lz+tDz)²=r²。各項を展開して t²、t、定数項をまとめると、

```text
dot(L+tD, L+tD) = r²
(Lx+tDx)²+(Ly+tDy)²+(Lz+tDz)²=r²

各項を展開する（(a+b)²=a²+2ab+b²）：
Lx²+2tLxDx+t²Dx²
+ Ly²+2tLyDy+t²Dy²
+ Lz²+2tLzDz+t²Dz² - r² = 0

t²の係数：Dx²+Dy²+Dz² = dot(D,D)
t の係数：2(LxDx+LyDy+LzDz) = 2dot(L,D)
定数項：Lx²+Ly²+Lz²-r² = dot(L,L)-r²

dot(D,D)t² + 2dot(L,D)t + dot(L,L) − r² = 0

a = dot(D,D)
half_b = dot(L,D)
c = dot(L,L) − r²
Δ = half_b² − ac
t = (-half_b ± sqrt(Δ)) / a
```

### 二次方程式の解の公式を適用する

一般に a t² + b t + c = 0 で a≠0 のとき、両辺をaで割り、平方完成（同じ式の二乗にする）します。

```text
t² + (b/a)t + c/a = 0
t² + (b/a)t = -c/a
t² + (b/a)t + (b/(2a))² = -c/a + (b/(2a))²
(t + b/(2a))² = (b² - 4ac) / (4a²)
```

平方根を両辺から求めると、本教材ではa>0なので t + b/(2a) = ±sqrt(b²−4ac)/(2a)。tだけを左側に残すと、

```text
t = (-b ± sqrt(b² - 4ac)) / (2a)
```

これが解の公式です。half_b = b/2 とすると b=2half_b なので、

```text
t = (-2half_b ± sqrt(4half_b²-4ac)) / (2a)
  = (-2half_b ± 2sqrt(half_b²-ac)) / (2a)
  = (-half_b ± sqrt(half_b²-ac)) / a
```

平方根の中身 Δ=half_b²−ac を判別式と呼びます。二乗の値は負になれないのでΔ<0なら実数解なし。Δ=0なら±の両方が0で1つの接点、Δ>0なら異なる2点です。それぞれをレイの前方かつ有効範囲内か判定します。Dが単位ベクトルならa=1ですが、一般化して計算します。

例：O=(0,0,0)、D=(0,0,1)、C=(0,0,5)、r=1。
L=(0,0,−5)、a=1、half_b=−5、c=24、Δ=1。t=4,6。手前の t=4 を採用します。

## 2.3 正の交点だけ採用
```text
camera z=0 -----> near z=4 -- center z=5 -- far z=6
                  t=4                       t=6
```

直線の t は負でも正でもよい一方、レイは始点から前方へ進むので t>0 です。この例の交点 P=(0,0,4)、法線 N=((0,0,4)−(0,0,5))/1=(0,0,−1)。

ゼロ方向や非正半径は不正な入力なので false。区間の端点そのものは除外します。例えば球の中心から出発すれば t=−1,+1 となり+1を採用。視線を−Zに向けた場合のt=−4,−6は両方背後で無効です。

小さい解が負なら、その交点はレイ始点の背後にあります。両方負なら両交点が背後、片方だけ正なら始点が球の内側にあります。大きい解を試し、t_min<t<t_max を満たす解だけ採用します。t_min=0.001 は浮動小数点誤差による自己交差を防ぐための小さな距離（後述）です。

交点 P=O+tD、球面法線 N=(P−C)/r。法線は表面に垂直な外向きの単位ベクトルで、照明計算に必要です。hit 構造体に交点、法線、材質色、反射率、t を保持します。

### 交差判定の分岐を整理する

```text
          calculate Δ
             |
        Δ < 0? ---- yes ---> miss
             no
             |
          near t
             |
       t_min < t < t_max? -- yes --> return hit
             no
             |
           far t
             |
       t_min < t < t_max? -- yes --> return hit
             no
             |
            miss
```

同じ球（C=(0,0,5),r=1）で次の具体例を比べます。t_min=0.001,t_max=100（最後の行だけt_max=3）。

| O | D | Δ | 解 | 結果 |
| --- | --- | ---: | --- | --- |
| (0,0,0) | (0,0,1) | 1 | 4,6 | 手前の4 |
| (2,0,0) | (0,0,1) | −3 | 実数解なし | miss |
| (1,0,0) | (0,0,1) | 0 | 5,5 | 接する1点 |
| (0,0,5) | (0,0,1) | 1 | −1,1 | 内部から脱出する1 |
| (0,0,0) | (0,0,−1) | 1 | −6,−4 | 背後なのでmiss |
| (0,0,0) | (0,0,1) | 1 | 4,6 | t_max=3なのでmiss |

### なぜ法線も求めるのか

法線 (normal) は表面の接線（接平面）に垂直な方向です。同じ球でも上面と側面では法線の向きが違うので、光源から見た向きが変わり、異なる明るさで描かれます。球では中心Cから交点Pへ引いたベクトルが表面に垂直となります。その長さは半径rなのでrで割れば単位ベクトルです。

```text
           ↑ N
 --------- ● P --------- 接線
         / | \
        /  |  \
       |   C   |
        \     /
         '---'
        N=(P-C)/r
```

### Cコードをブロックごとに読む

[hit_sphere()](../../examples/fpb_ra4e2/raytracing/src/raytrace.c) は次の流れです。rはレイ型、sは球型、t_min/t_maxは探索区間、outはヒット結果を書き込むポインタです。

```c
vec3 oc = vec_sub(r.origin, s.center);
float a = vec_dot(r.direction, r.direction);
float half_b = vec_dot(oc, r.direction);
float c = vec_dot(oc, oc) - s.radius * s.radius;
float discriminant = half_b * half_b - a * c;
```

変数ocは数学式のL。a,c,half_bは係数、discriminantはΔです。a<=0（ゼロ方向）、radius<=0（球として不正）、Δ<0なら以降の平方根・除算をせずfalseを返します。

```c
float root = sqrtf(discriminant);
float t = (-half_b - root) / a;
if (t <= t_min || t >= t_max) {
    t = (-half_b + root) / a;
    if (t <= t_min || t >= t_max) {
        return false;
    }
}
```

a>0なので先にマイナス側（近い解）を試します。失敗したらプラス側を試せば球内から出るときも正しい交点が得られます。比較は端点を含まないことに注意。

```c
out->t = t;
out->point = vec_add(r.origin, vec_scale(r.direction, t));
out->normal = vec_scale(vec_sub(out->point, s.center), 1.0f / s.radius);
out->color = s.color;
out->reflectivity = s.reflectivity;
return true;
```

`out->member` はポインタ先の構造体メンバへのアクセス。trueの時だけ t・点・法線・材質が全て有効です。falseなら結果を読まない契約です。例えばPCテストでは距離4を許容誤差で比較します。

## 2.4 床との交差
床は平面 y=−1。光線のY成分 O.y+tD.y=−1 を解くと t=(−1−O.y)/D.y。D.y>=−ε（上向き、水平、または浅い下向き）なら床との交差を無視します。上向きなら床の上面は視界に入らず、水平なら交点がありません。浅い下向き（−ε≤D.y<0）は、ほぼ平行で遠い交点になるため除外する簡略化です。例：O=(0,1,0), D=(0,−1,0) なら t=2、P=(0,−1,0)。床の法線は(0,1,0)。floor(P.x)+floor(P.z) の偶奇で色を変えます。floor は負値も小さい整数へ切り下げるので、整数キャストだけではありません。例：x=−0.2,z=1.5 なら floor(x)=−1,floor(z)=1、和=0（偶数）です。床は偶数0.70、奇数0.18の灰色で反射率0.18。

上から見たチェック模様は物理的なテクスチャ画像ではありません。交点で(x,z)がどのタイルに属するか計算します。

| x,z | floor(x),floor(z) | 和、偶奇 | 色（線形灰色） |
| --- | --- | --- | --- |
| (0.2,0.2) | 0,0 | 0 偶 | 0.70 |
| (1.2,0.2) | 1,0 | 1 奇 | 0.18 |
| (−0.2,0.2) | −1,0 | −1 奇 | 0.18 |
| (−0.2,1.2) | −1,1 | 0 偶 | 0.70 |

負数では単純な整数キャストは0の方向へ切り捨てるため、floorfで負の無限大の方向へ丸めなければ対称なタイルになりません。

Cコードの主要部分は以下です。負のy方向のレイのみ交差対象とし、tの範囲を検証後、床色を設定します。

```c
if (r.direction.y >= -EPSILON) {
    return false;
}
float t = (-1.0f - r.origin.y) / r.direction.y;
if (t <= t_min || t >= t_max) {
    return false;
}
out->point = vec_add(r.origin, vec_scale(r.direction, t));
out->normal = (vec3){0.0f, 1.0f, 0.0f};
int checker = (int)floorf(out->point.x) + (int)floorf(out->point.z);
float brightness = checker % 2 == 0 ? 0.70f : 0.18f;
```

元の関数にはさらにout->t、out->color、out->reflectivityの設定、trueのreturnがあります。他の交差関数と同様に、trueであれば結果が全て使えます。

## 2.5 最も手前の物体を探す

例えば一つのレイが床と3つの球を通るとします。手前に色の付いた球があれば、背後の球や床は遮られるので、順番ではなく最小のtを採用します。

```text
O ---- 球B ---- 球A ---- 球C -------- 床
t=0    t=4      t=5      t=6          t=8
```

探索順は床、球A、球B、球Cでも結果は球Bにする必要があります。

| 探索対象 | 交点候補 | t_maxの変化 | 結果 |
| --- | ---: | --- | --- |
| 床 | 8 | 100→8 | 床 |
| 球A | 5 | 8→5 | 球A |
| 球B | 4 | 5→4 | 球B |
| 球C | 6 | 4のまま（範囲外） | 球B |

最近接交点の探索（hit_scene）：

```text
closest = t_max (呼び出し側の上限)
if floor hits in (t_min, closest): closest = floor.t; result = floor
for each sphere:
    if sphere hits in (t_min, closest):
        closest = sphere.t; result = sphere
return whether any hit
```

正解コードのhit_scene()は以下の通りです。

```c
hit candidate;
bool found = hit_ground(r, t_min, t_max, out);
if (found) {
    t_max = out->t;
}
for (size_t i = 0; i < sizeof(spheres) / sizeof(spheres[0]); ++i) {
    if (hit_sphere(r, spheres[i], t_min, t_max, &candidate)) {
        *out = candidate;
        t_max = candidate.t;
        found = true;
    }
}
return found;
```

sizeof(spheres)/sizeof(spheres[0])は配列全体のバイト数を一要素のバイト数で割り、球の数を計算します。candidateに一時結果を保持し、hit_sphereがtrueの場合にだけ*outへ構造体をコピーします。最も近い交点でt_maxを縮める処理が、描画の前後関係を決定します。

## 確認問題

1. 中心C=(0,0,5)、r=2、O=(0,0,0),D=(0,0,1)の球の2解は？
2. 問1の手前の法線は？t_max=2なら？
3. O=(0,0.5,0),D=(0,−0.5,1) が床y=−1に当たるtとPは？（正規化前の方向）
4. 複数の球を配列順に調べて最初のhitを返すだけでは間違う理由は？

<details>
<summary>解答</summary>

1. a=1,half_b=−5,c=21,Δ=4。t=3,7。
2. P=(0,0,3)、N=(0,0,−1)。t_max=2なら両解が範囲外なのでmiss。
3. t=(−1−0.5)/−0.5=3、P=(0,−1,3)。Dの長さは1ではないので距離は3そのものではない。
4. 配列の順番とカメラからの距離は無関係です。全候補から最小tを選ぶ必要があります。

</details>

## 自作課題
- 数値例の t=4,6 をホストCプログラムで確認。
- 空振り、接線、球内からの光線をテスト。
- 3球・床のうち最近接 t を選ぶ。各候補が当たるたび t_max を更新すると遠い物体は無視できる。通常のレイと影レイで t_min/t_max が異なるので、呼び出し側の区間を守ること。
- 球の表面に単色を割り当て、円が重なったとき手前側が表示されるか確認。

対応関数は hit_sphere, hit_ground, hit_scene。[第5章の段階演習2](05-run.md#段階的に自作するためのチェックポイント) で単色の球を実際に出してください。次は [第3章：照明・影・反射](03-lighting.md) でこの hit を使って色を決定します。
