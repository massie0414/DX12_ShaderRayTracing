//=============================================================================
// RayTracing.hlsl
//
// DirectX Raytracing (DXR) 用シェーダーライブラリ (lib_6_3)
//
//   RayGen      : カメラからピクセルごとに一次レイを生成する
//   ClosestHit  : 最も近い交差点の表面を評価する (ライティング / 影 / 鏡面反射)
//                 反射する材質なら、反射方向へ再帰的にレイを飛ばす
//   Miss        : 何にも当たらなかったレイに空の色を返す
//   ShadowMiss  : 影レイが遮られずにライトへ届いたことを記録する
//=============================================================================

// 反射の最大段数 (一次レイ + 反射 3 回)。
// C++ 側の kMaxTraceRecursionDepth は「最大反射段数 + 影レイ 1 段」= 5 に設定している。
#define MAX_RAY_DEPTH 4

// 材質フラグ
#define MATERIAL_CHECKER 0x1 // 市松模様
#define MATERIAL_METAL   0x2 // 反射色を albedo で着色する (金属)

//-----------------------------------------------------------------------------
// リソース (グローバルルートシグネチャ)
//-----------------------------------------------------------------------------
struct Vertex
{
    float3 position;
    float3 normal;
};

struct InstanceData
{
    uint   indexOffset;   // インデックスバッファ内の先頭位置
    uint   vertexOffset;  // 頂点バッファ内の先頭位置
    float  reflectivity;  // 反射率 (0 = 反射なし, 1 = 完全な鏡)
    uint   flags;         // MATERIAL_xxx
    float3 albedo;        // 基本色
    float  specularPower; // ハイライトの鋭さ
};

cbuffer SceneConstants : register(b0)
{
    float4 gCameraPosition;
    float4 gCameraRight;   // tan(fov/2) * aspect でスケール済み
    float4 gCameraUp;      // tan(fov/2) でスケール済み
    float4 gCameraForward;
    float4 gLightDirection; // 表面からライトへ向かう方向 (正規化済み)
    float4 gLightColor;
};

RWTexture2D<float4>             gOutput    : register(u0);
RaytracingAccelerationStructure gScene     : register(t0);
StructuredBuffer<Vertex>        gVertices  : register(t1);
StructuredBuffer<uint>          gIndices   : register(t2);
StructuredBuffer<InstanceData>  gInstances : register(t3);

//-----------------------------------------------------------------------------
// ペイロード
//-----------------------------------------------------------------------------
struct RadiancePayload
{
    float3 color;
    uint   depth; // 何段目のレイか (一次レイ = 0)
};

struct ShadowPayload
{
    uint visible; // 1 ならライトが見えている
};

//-----------------------------------------------------------------------------
// 空の色
//-----------------------------------------------------------------------------
float3 SkyColor(float3 dir)
{
    const float3 zenith  = float3(0.18, 0.38, 0.80);
    const float3 horizon = float3(0.85, 0.90, 1.00);
    const float3 ground  = float3(0.25, 0.23, 0.22);

    float3 sky;
    if (dir.y >= 0.0)
    {
        sky = lerp(horizon, zenith, pow(saturate(dir.y), 0.5));
    }
    else
    {
        sky = lerp(horizon, ground, saturate(-dir.y * 4.0));
    }

    // 太陽
    float sun = saturate(dot(dir, gLightDirection.xyz));
    sky += gLightColor.rgb * (pow(sun, 1500.0) * 8.0 + pow(sun, 60.0) * 0.25);
    return sky;
}

//-----------------------------------------------------------------------------
// Ray Generation : ピクセルごとにカメラからレイを飛ばす
//-----------------------------------------------------------------------------
[shader("raygeneration")]
void RayGen()
{
    uint2  pixel = DispatchRaysIndex().xy;
    float2 size  = float2(DispatchRaysDimensions().xy);

    // ピクセル中心を [-1, 1] の NDC に変換 (y は上向き)
    float2 ndc = (float2(pixel) + 0.5) / size * 2.0 - 1.0;
    ndc.y = -ndc.y;

    RayDesc ray;
    ray.Origin    = gCameraPosition.xyz;
    ray.Direction = normalize(gCameraForward.xyz + ndc.x * gCameraRight.xyz + ndc.y * gCameraUp.xyz);
    ray.TMin      = 0.001;
    ray.TMax      = 10000.0;

    RadiancePayload payload;
    payload.color = float3(0, 0, 0);
    payload.depth = 0;

    // ヒットグループ 0 / ミスシェーダー 0 (Miss) を使用
    TraceRay(gScene, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, payload);

    // 簡易トーンマップ + ガンマ補正
    float3 color = payload.color / (1.0 + payload.color * 0.15);
    color = pow(saturate(color), 1.0 / 2.2);
    gOutput[pixel] = float4(color, 1.0);
}

//-----------------------------------------------------------------------------
// Miss : 何にも当たらなければ空の色を返す
//-----------------------------------------------------------------------------
[shader("miss")]
void Miss(inout RadiancePayload payload)
{
    payload.color = SkyColor(WorldRayDirection());
}

//-----------------------------------------------------------------------------
// ShadowMiss : 影レイが何にも当たらなかった = ライトが見えている
//-----------------------------------------------------------------------------
[shader("miss")]
void ShadowMiss(inout ShadowPayload payload)
{
    payload.visible = 1;
}

//-----------------------------------------------------------------------------
// Closest Hit : 最近接の交差点で表面を評価する
//-----------------------------------------------------------------------------
[shader("closesthit")]
void ClosestHit(inout RadiancePayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    InstanceData inst = gInstances[InstanceID()];

    // 当たった三角形の頂点法線を重心座標で補間する
    uint base = inst.indexOffset + PrimitiveIndex() * 3;
    uint i0 = gIndices[base + 0] + inst.vertexOffset;
    uint i1 = gIndices[base + 1] + inst.vertexOffset;
    uint i2 = gIndices[base + 2] + inst.vertexOffset;

    float3 bary = float3(1.0 - attr.barycentrics.x - attr.barycentrics.y,
                         attr.barycentrics.x,
                         attr.barycentrics.y);
    float3 objectNormal = gVertices[i0].normal * bary.x +
                          gVertices[i1].normal * bary.y +
                          gVertices[i2].normal * bary.z;

    // オブジェクト空間 -> ワールド空間 (一様スケールのみを想定)
    float3 N = normalize(mul((float3x3)ObjectToWorld3x4(), objectNormal));
    float3 V = WorldRayDirection();
    if (dot(N, V) > 0.0)
    {
        N = -N; // 裏面に当たった場合は法線を反転
    }

    float3 P = WorldRayOrigin() + V * RayTCurrent();

    // 材質の色
    float3 albedo = inst.albedo;
    if (inst.flags & MATERIAL_CHECKER)
    {
        int2 cell = int2(floor(P.xz));
        albedo *= ((cell.x + cell.y) & 1) ? 1.0 : 0.3;
    }

    // ---- 直接光 + 影 ----------------------------------------------------
    float3 L = gLightDirection.xyz;
    float  NdotL = saturate(dot(N, L));
    float  shadow = 0.0;
    if (NdotL > 0.0)
    {
        RayDesc shadowRay;
        shadowRay.Origin    = P + N * 0.001;
        shadowRay.Direction = L;
        shadowRay.TMin      = 0.001;
        shadowRay.TMax      = 10000.0;

        ShadowPayload shadowPayload;
        shadowPayload.visible = 0;

        // 何かに当たった時点で探索を終了し、ClosestHit は呼ばない。
        // 当たらなければ ShadowMiss (ミスシェーダー 1) が visible = 1 にする。
        TraceRay(gScene,
                 RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER | RAY_FLAG_FORCE_OPAQUE,
                 0xFF, 0, 0, 1, shadowRay, shadowPayload);
        shadow = (float)shadowPayload.visible;
    }

    float3 H = normalize(L - V);
    float  specular = pow(saturate(dot(N, H)), inst.specularPower) * shadow;
    float3 ambient  = SkyColor(N) * 0.2;

    float3 localColor = albedo * (gLightColor.rgb * NdotL * shadow + ambient)
                      + gLightColor.rgb * specular * 0.6;

    // ---- 鏡面反射 --------------------------------------------------------
    float3 color = localColor;
    if (inst.reflectivity > 0.0 && payload.depth + 1 < MAX_RAY_DEPTH)
    {
        RayDesc reflectRay;
        reflectRay.Origin    = P + N * 0.001;
        reflectRay.Direction = reflect(V, N);
        reflectRay.TMin      = 0.001;
        reflectRay.TMax      = 10000.0;

        RadiancePayload reflectPayload;
        reflectPayload.color = float3(0, 0, 0);
        reflectPayload.depth = payload.depth + 1;

        // 反射方向へレイを飛ばす。当たれば ClosestHit、外れれば Miss が呼ばれる
        TraceRay(gScene, RAY_FLAG_NONE, 0xFF, 0, 0, 0, reflectRay, reflectPayload);

        float3 reflected = reflectPayload.color;
        if (inst.flags & MATERIAL_METAL)
        {
            reflected *= albedo;
        }

        // Schlick の近似によるフレネル
        float cosTheta = saturate(dot(-V, N));
        float fresnel  = inst.reflectivity + (1.0 - inst.reflectivity) * pow(1.0 - cosTheta, 5.0);
        color = lerp(localColor, reflected, fresnel);
    }

    payload.color = color;
}
