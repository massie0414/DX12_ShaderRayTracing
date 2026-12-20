# DX12_ShaderRayTracing

DirectX 12 の **DirectX Raytracing (DXR)** を使った、最小構成のレイトレーシングサンプルです。
レイトレーシング用シェーダー（Ray Generation / Closest Hit / Miss）で、鏡面反射・影・空の描画を行います。

![screenshot](docs/screenshot.png)

解説記事: [DirectX 12でレイトレーシング（DXR）を実装する（RayGen・ClosestHit・Missで鏡面反射を描く）](https://massie0414.com/index.php/game_production/directx/directx12/18480/)

## 仕組み

```
RayGen ──TraceRay──▶ 何かに当たった？
                        ├─ Yes ▶ ClosestHit : 表面を評価（ライティング）
                        │          ├─ 影レイ  ──▶ 遮られなければ ShadowMiss（光が届く）
                        │          └─ 反射レイ ──▶ 再び ClosestHit / Miss（再帰）
                        └─ No  ▶ Miss : 空の色を返す
```

| シェーダー | 種類 | 役割 |
|---|---|---|
| `RayGen` | Ray Generation | ピクセルごとにカメラから一次レイを生成し、結果を出力テクスチャへ書き込む |
| `ClosestHit` | Closest Hit | 最も近い交差点で法線を補間し、拡散光・ハイライト・影を計算。反射する材質なら反射方向 (`reflect`) へレイを再帰的に飛ばし、Schlick 近似のフレネルで合成する |
| `Miss` | Miss | 何にも当たらなかったレイに空のグラデーションと太陽の色を返す |
| `ShadowMiss` | Miss | 影レイがライトまで遮られずに届いたことを記録する |

反射は最大 3 回まで（一次レイを含めて 4 段, `MAX_RAY_DEPTH`）。パイプラインの `MaxTraceRecursionDepth` は影レイの分を足して 5 にしています。

### シーン

- 市松模様の床（少しだけ反射）
- 中央の大きな鏡の球と小さな鏡の球
- 赤・緑・青の球（拡散反射）
- 金色の金属の立方体（反射色を着色）

カメラはシーンの周りをゆっくり周回します。

## 動作環境

- Windows 10 (1809 以降) / Windows 11
- DXR (Raytracing Tier 1.0 以上) 対応 GPU
  - NVIDIA GeForce RTX 20 シリーズ以降 / AMD Radeon RX 6000 シリーズ以降 / Intel Arc など
- Visual Studio 2026（「C++ によるデスクトップ開発」ワークロード, プラットフォームツールセット v145）
- Windows 10 SDK (10.0.19041) 以降（シェーダーは SDK 付属の `dxc` でコンパイルされます）

## ビルドと実行

1. `DX12_ShaderRayTracing.sln` を Visual Studio 2026 で開く
2. 構成 `Debug` または `Release`、プラットフォーム `x64` を選択
3. ビルドして実行（F5）

コマンドラインからビルドする場合:

```powershell
msbuild DX12_ShaderRayTracing.sln -p:Configuration=Release -p:Platform=x64
```

実行ファイルは `bin\x64\<構成>\DX12_ShaderRayTracing.exe` に出力されます。

### 操作

| キー | 動作 |
|---|---|
| Space | カメラ回転の一時停止 / 再開 |
| Esc | 終了 |

## ファイル構成

```
DX12_ShaderRayTracing.sln
DX12_ShaderRayTracing/
├─ DX12_ShaderRayTracing.vcxproj
├─ src/main.cpp              # D3D12 / DXR のホスト側コード
└─ shaders/RayTracing.hlsl   # レイトレーシング用シェーダー (lib_6_3)
```

## 実装のポイント

- **シェーダーのコンパイル**: `RayTracing.hlsl` は MSBuild の FxCompile（シェーダーの種類: ライブラリ, シェーダーモデル 6.3）で `dxc` によりコンパイルされ、
  バイト配列 `g_RayTracingShader` としてヘッダー (`obj\...\RayTracing.hlsl.h`) に出力されて実行ファイルに埋め込まれます。
- **加速構造**: メッシュ（床・球・立方体）ごとに BLAS を作り、7 個のインスタンスを 1 つの TLAS にまとめています。
- **ルートシグネチャ**: ローカルルートシグネチャは使わず、グローバルルートシグネチャのみ。
  頂点・インデックス・インスタンス（材質）データは StructuredBuffer として渡し、`InstanceID()` と `PrimitiveIndex()` で参照します。
- **ステートオブジェクト**: DXIL ライブラリ / ヒットグループ / シェーダー設定 / グローバルルートシグネチャ / パイプライン設定 の 5 つのサブオブジェクトで構成。
- **シェーダーテーブル**: `RayGen`、`Miss`・`ShadowMiss`（ミスシェーダーインデックス 0 と 1）、`HitGroup` の 3 セクション。
- **描画**: `DispatchRays` で UAV テクスチャに描画し、バックバッファへ `CopyResource` して表示します。
  サンプルを単純にするため、毎フレーム GPU の完了を待っています。
