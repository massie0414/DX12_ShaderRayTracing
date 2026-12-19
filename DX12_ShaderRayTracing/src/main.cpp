//=============================================================================
// DX12_ShaderRayTracing
//
// DirectX 12 + DirectX Raytracing (DXR) による最小構成のレイトレーシングサンプル。
//
//   - Ray Generation シェーダーでカメラから一次レイを生成
//   - Closest Hit シェーダーで表面を評価し、鏡面反射なら反射方向へレイを再帰的に発射
//   - Miss シェーダーで空の色を返す
//   - 影レイ専用の Miss シェーダーでシャドウ判定
//
// 操作:  Space = カメラ回転の一時停止/再開,  Esc = 終了
//=============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <DirectXMath.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

// FxCompile (dxc, lib_6_3) が生成するシェーダーバイトコード: g_RayTracingShader
#include "RayTracing.hlsl.h"

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
//-----------------------------------------------------------------------------
// 定数
//-----------------------------------------------------------------------------
constexpr UINT kWidth      = 1280;
constexpr UINT kHeight     = 720;
constexpr UINT kFrameCount = 2;

// TraceRay の最大再帰段数。
// シェーダー側 MAX_RAY_DEPTH = 4 (一次レイ + 反射 3 回) に、最深部から飛ばす影レイ 1 段を足した値。
constexpr UINT kMaxTraceRecursionDepth = 5;

constexpr wchar_t kRayGenName[]     = L"RayGen";
constexpr wchar_t kMissName[]       = L"Miss";
constexpr wchar_t kShadowMissName[] = L"ShadowMiss";
constexpr wchar_t kClosestHitName[] = L"ClosestHit";
constexpr wchar_t kHitGroupName[]   = L"HitGroup";

constexpr UINT MATERIAL_CHECKER = 0x1;
constexpr UINT MATERIAL_METAL   = 0x2;

//-----------------------------------------------------------------------------
// シェーダーと共有するデータ構造 (HLSL 側と同じレイアウト)
//-----------------------------------------------------------------------------
struct Vertex
{
    XMFLOAT3 position;
    XMFLOAT3 normal;
};

struct InstanceData
{
    UINT     indexOffset;
    UINT     vertexOffset;
    float    reflectivity;
    UINT     flags;
    XMFLOAT3 albedo;
    float    specularPower;
};
static_assert(sizeof(InstanceData) == 32, "InstanceData layout mismatch");

struct SceneConstants
{
    XMFLOAT4 cameraPosition;
    XMFLOAT4 cameraRight;
    XMFLOAT4 cameraUp;
    XMFLOAT4 cameraForward;
    XMFLOAT4 lightDirection;
    XMFLOAT4 lightColor;
};

//-----------------------------------------------------------------------------
// ユーティリティ
//-----------------------------------------------------------------------------
void ThrowIfFailed(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        char buf[256];
        sprintf_s(buf, "%s (HRESULT = 0x%08X)", what, static_cast<unsigned>(hr));
        throw std::runtime_error(buf);
    }
}

constexpr UINT64 AlignUp(UINT64 value, UINT64 alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

D3D12_RESOURCE_BARRIER TransitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = resource;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter  = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* resource)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = resource;
    return b;
}

//-----------------------------------------------------------------------------
// メッシュ生成
//-----------------------------------------------------------------------------
struct Mesh
{
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
};

Mesh CreateSphere(UINT slices, UINT stacks)
{
    Mesh m;
    for (UINT y = 0; y <= stacks; ++y)
    {
        float v     = static_cast<float>(y) / stacks;
        float theta = v * XM_PI;
        for (UINT x = 0; x <= slices; ++x)
        {
            float u   = static_cast<float>(x) / slices;
            float phi = u * XM_2PI;
            XMFLOAT3 n(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
            m.vertices.push_back({ n, n });
        }
    }
    for (UINT y = 0; y < stacks; ++y)
    {
        for (UINT x = 0; x < slices; ++x)
        {
            uint32_t i0 = y * (slices + 1) + x;
            uint32_t i1 = i0 + 1;
            uint32_t i2 = i0 + (slices + 1);
            uint32_t i3 = i2 + 1;
            m.indices.insert(m.indices.end(), { i0, i1, i2, i1, i3, i2 });
        }
    }
    return m;
}

Mesh CreatePlane(float halfSize)
{
    Mesh m;
    XMFLOAT3 n(0, 1, 0);
    m.vertices = {
        { XMFLOAT3(-halfSize, 0, -halfSize), n },
        { XMFLOAT3(-halfSize, 0,  halfSize), n },
        { XMFLOAT3( halfSize, 0,  halfSize), n },
        { XMFLOAT3( halfSize, 0, -halfSize), n },
    };
    m.indices = { 0, 1, 2, 0, 2, 3 };
    return m;
}

Mesh CreateCube()
{
    Mesh m;
    const XMFLOAT3 normals[6] = { {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1} };
    for (const XMFLOAT3& nf : normals)
    {
        XMVECTOR n = XMLoadFloat3(&nf);
        XMVECTOR up = std::fabs(nf.y) > 0.5f ? XMVectorSet(0, 0, 1, 0) : XMVectorSet(0, 1, 0, 0);
        XMVECTOR t = XMVector3Cross(up, n);
        XMVECTOR b = XMVector3Cross(n, t);
        uint32_t base = static_cast<uint32_t>(m.vertices.size());
        const float corners[4][2] = { {-1,-1}, {-1,1}, {1,1}, {1,-1} };
        for (const auto& c : corners)
        {
            XMFLOAT3 p;
            XMStoreFloat3(&p, n + t * c[0] + b * c[1]);
            m.vertices.push_back({ p, nf });
        }
        m.indices.insert(m.indices.end(), { base, base + 1, base + 2, base, base + 2, base + 3 });
    }
    return m;
}

//-----------------------------------------------------------------------------
// アプリケーション
//-----------------------------------------------------------------------------
class RayTracingApp
{
public:
    void Initialize(HWND hwnd);
    void Render(float time);
    void Shutdown() { WaitForGpu(); }
    void TogglePause() { m_paused = !m_paused; }
    bool IsPaused() const { return m_paused; }

private:
    void CreateDevice();
    void CreateCommandObjects();
    void CreateSwapChain(HWND hwnd);
    void CreateRootSignature();
    void CreatePipelineStateObject();
    void CreateOutputTexture();
    void BuildScene();
    void BuildAccelerationStructures();
    void CreateShaderTable();
    void UpdateConstants(float time);
    void WaitForGpu();

    ComPtr<ID3D12Resource> CreateBuffer(UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                        D3D12_HEAP_TYPE heapType);
    ComPtr<ID3D12Resource> CreateUploadBuffer(const void* data, UINT64 size);

    // デバイスまわり
    ComPtr<IDXGIFactory6>              m_factory;
    ComPtr<ID3D12Device5>              m_device;
    ComPtr<ID3D12CommandQueue>         m_queue;
    ComPtr<ID3D12CommandAllocator>     m_allocator;
    ComPtr<ID3D12GraphicsCommandList4> m_commandList;
    ComPtr<IDXGISwapChain3>            m_swapChain;
    ComPtr<ID3D12Resource>             m_backBuffers[kFrameCount];
    ComPtr<ID3D12Fence>                m_fence;
    UINT64                             m_fenceValue = 0;
    HANDLE                             m_fenceEvent = nullptr;

    // レイトレーシング
    ComPtr<ID3D12RootSignature>         m_globalRootSignature;
    ComPtr<ID3D12StateObject>           m_stateObject;
    ComPtr<ID3D12StateObjectProperties> m_stateObjectProps;
    ComPtr<ID3D12DescriptorHeap>        m_descriptorHeap;
    ComPtr<ID3D12Resource>              m_outputTexture;
    ComPtr<ID3D12Resource>              m_shaderTable;
    D3D12_DISPATCH_RAYS_DESC            m_dispatchDesc = {};

    // シーン
    struct MeshRange
    {
        UINT vertexOffset, vertexCount, indexOffset, indexCount;
    };
    struct SceneInstance
    {
        UINT         meshIndex;
        XMMATRIX     world;
        InstanceData data;
    };
    std::vector<MeshRange>     m_meshRanges;
    std::vector<SceneInstance> m_sceneInstances;
    ComPtr<ID3D12Resource>     m_vertexBuffer;
    ComPtr<ID3D12Resource>     m_indexBuffer;
    ComPtr<ID3D12Resource>     m_instanceDataBuffer;
    ComPtr<ID3D12Resource>     m_constantBuffer;
    SceneConstants*            m_mappedConstants = nullptr;

    std::vector<ComPtr<ID3D12Resource>> m_blas;
    ComPtr<ID3D12Resource>              m_tlas;

    bool  m_paused      = false;
    float m_cameraAngle = 0.0f;
    float m_lastTime    = 0.0f;
};

ComPtr<ID3D12Resource> RayTracingApp::CreateBuffer(UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                                   D3D12_HEAP_TYPE heapType)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = heapType;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width            = size;
    desc.Height           = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels        = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags            = flags;

    ComPtr<ID3D12Resource> buffer;
    ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                    IID_PPV_ARGS(&buffer)),
                  "CreateCommittedResource (buffer)");
    return buffer;
}

ComPtr<ID3D12Resource> RayTracingApp::CreateUploadBuffer(const void* data, UINT64 size)
{
    auto buffer = CreateBuffer(size, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD);
    if (data)
    {
        void* mapped = nullptr;
        ThrowIfFailed(buffer->Map(0, nullptr, &mapped), "Map");
        std::memcpy(mapped, data, static_cast<size_t>(size));
        buffer->Unmap(0, nullptr);
    }
    return buffer;
}

void RayTracingApp::Initialize(HWND hwnd)
{
    CreateDevice();
    CreateCommandObjects();
    CreateSwapChain(hwnd);
    CreateRootSignature();
    CreatePipelineStateObject();
    CreateOutputTexture();
    BuildScene();
    BuildAccelerationStructures();
    CreateShaderTable();
}

//-----------------------------------------------------------------------------
// DXR に対応したアダプターでデバイスを作成
//-----------------------------------------------------------------------------
void RayTracingApp::CreateDevice()
{
    UINT factoryFlags = 0;
#if defined(_DEBUG)
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
    {
        debug->EnableDebugLayer();
        factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
    }
#endif
    ThrowIfFailed(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory)), "CreateDXGIFactory2");

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0;
         m_factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
         DXGI_ERROR_NOT_FOUND;
         ++i)
    {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;

        ComPtr<ID3D12Device5> device;
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
            continue;

        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))) &&
            options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0)
        {
            m_device = device;
            OutputDebugStringW((L"Using adapter: " + std::wstring(desc.Description) + L"\n").c_str());
            return;
        }
    }
    throw std::runtime_error("DirectX Raytracing (DXR) に対応した GPU が見つかりませんでした。");
}

void RayTracingApp::CreateCommandObjects()
{
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ThrowIfFailed(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)), "CreateCommandQueue");
    ThrowIfFailed(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocator)),
                  "CreateCommandAllocator");
    ThrowIfFailed(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&m_commandList)),
                  "CreateCommandList");
    ThrowIfFailed(m_commandList->Close(), "CommandList::Close");

    ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent)
        throw std::runtime_error("CreateEvent failed");
}

void RayTracingApp::CreateSwapChain(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width            = kWidth;
    desc.Height           = kHeight;
    desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount      = kFrameCount;
    desc.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapChain;
    ThrowIfFailed(m_factory->CreateSwapChainForHwnd(m_queue.Get(), hwnd, &desc, nullptr, nullptr, &swapChain),
                  "CreateSwapChainForHwnd");
    m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    ThrowIfFailed(swapChain.As(&m_swapChain), "IDXGISwapChain3");

    for (UINT i = 0; i < kFrameCount; ++i)
        ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])), "GetBuffer");
}

//-----------------------------------------------------------------------------
// グローバルルートシグネチャ
//   [0] DescriptorTable : u0 出力テクスチャ
//   [1] Root SRV        : t0 TLAS
//   [2] Root CBV        : b0 シーン定数
//   [3] Root SRV        : t1 頂点
//   [4] Root SRV        : t2 インデックス
//   [5] Root SRV        : t3 インスタンスデータ
//-----------------------------------------------------------------------------
void RayTracingApp::CreateRootSignature()
{
    D3D12_DESCRIPTOR_RANGE uavRange = {};
    uavRange.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors     = 1;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[6] = {};
    params[0].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges   = &uavRange;

    params[1].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;

    params[2].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor.ShaderRegister = 0;

    for (UINT i = 0; i < 3; ++i)
    {
        params[3 + i].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[3 + i].Descriptor.ShaderRegister = 1 + i;
    }
    for (auto& p : params)
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = _countof(params);
    desc.pParameters   = params;

    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    if (FAILED(hr) && error)
        OutputDebugStringA(static_cast<const char*>(error->GetBufferPointer()));
    ThrowIfFailed(hr, "D3D12SerializeRootSignature");
    ThrowIfFailed(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                IID_PPV_ARGS(&m_globalRootSignature)),
                  "CreateRootSignature");
}

//-----------------------------------------------------------------------------
// レイトレーシングパイプライン (State Object)
//-----------------------------------------------------------------------------
void RayTracingApp::CreatePipelineStateObject()
{
    // 1. DXIL ライブラリ (RayGen / Miss / ShadowMiss / ClosestHit をすべてエクスポート)
    D3D12_DXIL_LIBRARY_DESC libDesc = {};
    libDesc.DXILLibrary.pShaderBytecode = g_RayTracingShader;
    libDesc.DXILLibrary.BytecodeLength  = sizeof(g_RayTracingShader);

    // 2. ヒットグループ (三角形 + Closest Hit のみ)
    D3D12_HIT_GROUP_DESC hitGroup = {};
    hitGroup.HitGroupExport           = kHitGroupName;
    hitGroup.Type                     = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hitGroup.ClosestHitShaderImport   = kClosestHitName;

    // 3. シェーダー設定 (ペイロード / 属性サイズ)
    D3D12_RAYTRACING_SHADER_CONFIG shaderConfig = {};
    shaderConfig.MaxPayloadSizeInBytes   = sizeof(float) * 4; // RadiancePayload: float3 color + uint depth
    shaderConfig.MaxAttributeSizeInBytes = sizeof(float) * 2; // 重心座標

    // 4. グローバルルートシグネチャ
    D3D12_GLOBAL_ROOT_SIGNATURE globalRootSig = {};
    globalRootSig.pGlobalRootSignature = m_globalRootSignature.Get();

    // 5. パイプライン設定 (最大再帰段数)
    D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig = {};
    pipelineConfig.MaxTraceRecursionDepth = kMaxTraceRecursionDepth;

    D3D12_STATE_SUBOBJECT subobjects[] = {
        { D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &libDesc },
        { D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hitGroup },
        { D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shaderConfig },
        { D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &globalRootSig },
        { D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipelineConfig },
    };

    D3D12_STATE_OBJECT_DESC desc = {};
    desc.Type          = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    desc.NumSubobjects = _countof(subobjects);
    desc.pSubobjects   = subobjects;

    ThrowIfFailed(m_device->CreateStateObject(&desc, IID_PPV_ARGS(&m_stateObject)), "CreateStateObject");
    ThrowIfFailed(m_stateObject.As(&m_stateObjectProps), "ID3D12StateObjectProperties");
}

//-----------------------------------------------------------------------------
// レイトレーシング結果を書き込む UAV テクスチャ
//-----------------------------------------------------------------------------
void RayTracingApp::CreateOutputTexture()
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width            = kWidth;
    desc.Height           = kHeight;
    desc.DepthOrArraySize = 1;
    desc.MipLevels        = 1;
    desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                    D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                    IID_PPV_ARGS(&m_outputTexture)),
                  "CreateCommittedResource (output)");

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 1;
    heapDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_descriptorHeap)), "CreateDescriptorHeap");

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uavDesc.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
    m_device->CreateUnorderedAccessView(m_outputTexture.Get(), nullptr, &uavDesc,
                                        m_descriptorHeap->GetCPUDescriptorHandleForHeapStart());
}

//-----------------------------------------------------------------------------
// シーン (床 + 鏡の球 + 色付きの球 + 金属の立方体)
//-----------------------------------------------------------------------------
void RayTracingApp::BuildScene()
{
    const Mesh meshes[] = { CreatePlane(50.0f), CreateSphere(64, 32), CreateCube() };
    enum { MeshPlane, MeshSphere, MeshCube };

    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
    for (const Mesh& mesh : meshes)
    {
        MeshRange r;
        r.vertexOffset = static_cast<UINT>(vertices.size());
        r.vertexCount  = static_cast<UINT>(mesh.vertices.size());
        r.indexOffset  = static_cast<UINT>(indices.size());
        r.indexCount   = static_cast<UINT>(mesh.indices.size());
        m_meshRanges.push_back(r);
        vertices.insert(vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        indices.insert(indices.end(), mesh.indices.begin(), mesh.indices.end());
    }

    auto addInstance = [&](UINT mesh, XMMATRIX world, float reflectivity, UINT flags, XMFLOAT3 albedo, float specPower) {
        InstanceData d = {};
        d.indexOffset   = m_meshRanges[mesh].indexOffset;
        d.vertexOffset  = m_meshRanges[mesh].vertexOffset;
        d.reflectivity  = reflectivity;
        d.flags         = flags;
        d.albedo        = albedo;
        d.specularPower = specPower;
        m_sceneInstances.push_back({ mesh, world, d });
    };

    // 床 (市松模様, 少し反射)
    addInstance(MeshPlane, XMMatrixIdentity(), 0.25f, MATERIAL_CHECKER, XMFLOAT3(0.9f, 0.9f, 0.9f), 64.0f);
    // 中央の鏡の球
    addInstance(MeshSphere, XMMatrixScaling(1.6f, 1.6f, 1.6f) * XMMatrixTranslation(0.0f, 1.6f, 0.0f),
                0.95f, MATERIAL_METAL, XMFLOAT3(0.95f, 0.95f, 0.95f), 256.0f);
    // 赤い球
    addInstance(MeshSphere, XMMatrixTranslation(3.4f, 1.0f, 1.5f),
                0.04f, 0, XMFLOAT3(0.85f, 0.12f, 0.10f), 64.0f);
    // 緑の球
    addInstance(MeshSphere, XMMatrixScaling(0.8f, 0.8f, 0.8f) * XMMatrixTranslation(-3.0f, 0.8f, 2.2f),
                0.04f, 0, XMFLOAT3(0.15f, 0.75f, 0.20f), 64.0f);
    // 青い球
    addInstance(MeshSphere, XMMatrixScaling(0.6f, 0.6f, 0.6f) * XMMatrixTranslation(1.2f, 0.6f, 3.4f),
                0.04f, 0, XMFLOAT3(0.15f, 0.30f, 0.90f), 64.0f);
    // 金の立方体
    addInstance(MeshCube,
                XMMatrixScaling(0.9f, 0.9f, 0.9f) * XMMatrixRotationY(XMConvertToRadians(30.0f)) *
                    XMMatrixTranslation(-2.6f, 0.9f, -2.4f),
                0.8f, MATERIAL_METAL, XMFLOAT3(1.0f, 0.78f, 0.34f), 128.0f);
    // 小さな鏡の球
    addInstance(MeshSphere, XMMatrixScaling(0.7f, 0.7f, 0.7f) * XMMatrixTranslation(3.0f, 0.7f, -2.6f),
                0.9f, MATERIAL_METAL, XMFLOAT3(0.9f, 0.9f, 0.9f), 256.0f);

    std::vector<InstanceData> instanceData;
    for (const auto& inst : m_sceneInstances)
        instanceData.push_back(inst.data);

    // 簡単のため、ジオメトリはアップロードヒープに置いたまま使用する
    m_vertexBuffer       = CreateUploadBuffer(vertices.data(), vertices.size() * sizeof(Vertex));
    m_indexBuffer        = CreateUploadBuffer(indices.data(), indices.size() * sizeof(uint32_t));
    m_instanceDataBuffer = CreateUploadBuffer(instanceData.data(), instanceData.size() * sizeof(InstanceData));

    m_constantBuffer = CreateUploadBuffer(nullptr, AlignUp(sizeof(SceneConstants), 256));
    ThrowIfFailed(m_constantBuffer->Map(0, nullptr, reinterpret_cast<void**>(&m_mappedConstants)), "Map (constants)");
}

//-----------------------------------------------------------------------------
// 加速構造 (BLAS: メッシュごと, TLAS: インスタンス全体)
//-----------------------------------------------------------------------------
void RayTracingApp::BuildAccelerationStructures()
{
    ThrowIfFailed(m_allocator->Reset(), "Allocator::Reset");
    ThrowIfFailed(m_commandList->Reset(m_allocator.Get(), nullptr), "CommandList::Reset");

    std::vector<ComPtr<ID3D12Resource>> scratchBuffers;

    // ---- BLAS ----
    for (const MeshRange& range : m_meshRanges)
    {
        D3D12_RAYTRACING_GEOMETRY_DESC geom = {};
        geom.Type                                 = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geom.Flags                                = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geom.Triangles.VertexFormat               = DXGI_FORMAT_R32G32B32_FLOAT;
        geom.Triangles.VertexCount                = range.vertexCount;
        geom.Triangles.VertexBuffer.StartAddress  = m_vertexBuffer->GetGPUVirtualAddress() + range.vertexOffset * sizeof(Vertex);
        geom.Triangles.VertexBuffer.StrideInBytes = sizeof(Vertex);
        geom.Triangles.IndexFormat                = DXGI_FORMAT_R32_UINT;
        geom.Triangles.IndexCount                 = range.indexCount;
        geom.Triangles.IndexBuffer                = m_indexBuffer->GetGPUVirtualAddress() + range.indexOffset * sizeof(uint32_t);

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
        inputs.Type           = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags          = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs       = 1;
        inputs.DescsLayout    = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = &geom;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        m_device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

        auto scratch = CreateBuffer(AlignUp(info.ScratchDataSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                    D3D12_HEAP_TYPE_DEFAULT);
        auto blas = CreateBuffer(AlignUp(info.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_HEAP_TYPE_DEFAULT);

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
        build.Inputs                           = inputs;
        build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        build.DestAccelerationStructureData    = blas->GetGPUVirtualAddress();
        m_commandList->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

        scratchBuffers.push_back(scratch);
        m_blas.push_back(blas);
    }

    // BLAS のビルド完了を TLAS ビルド前に保証する
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    for (auto& blas : m_blas)
        barriers.push_back(UavBarrier(blas.Get()));
    m_commandList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

    // ---- TLAS ----
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instanceDescs;
    for (UINT i = 0; i < m_sceneInstances.size(); ++i)
    {
        const SceneInstance& inst = m_sceneInstances[i];
        D3D12_RAYTRACING_INSTANCE_DESC desc = {};

        // DXR の Transform は 3x4 の行列 (列ベクトル規約) なので DirectXMath の行列を転置して格納
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, XMMatrixTranspose(inst.world));
        std::memcpy(desc.Transform, &m, sizeof(desc.Transform));

        desc.InstanceID                          = i; // シェーダーで InstanceID() として参照
        desc.InstanceMask                        = 0xFF;
        desc.InstanceContributionToHitGroupIndex = 0;
        desc.Flags                               = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
        desc.AccelerationStructure               = m_blas[inst.meshIndex]->GetGPUVirtualAddress();
        instanceDescs.push_back(desc);
    }
    auto instanceBuffer =
        CreateUploadBuffer(instanceDescs.data(), instanceDescs.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
    inputs.Type          = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.Flags         = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    inputs.NumDescs      = static_cast<UINT>(instanceDescs.size());
    inputs.DescsLayout   = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.InstanceDescs = instanceBuffer->GetGPUVirtualAddress();

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    m_device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

    auto scratch = CreateBuffer(AlignUp(info.ScratchDataSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                D3D12_HEAP_TYPE_DEFAULT);
    m_tlas = CreateBuffer(AlignUp(info.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_HEAP_TYPE_DEFAULT);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
    build.Inputs                           = inputs;
    build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    build.DestAccelerationStructureData    = m_tlas->GetGPUVirtualAddress();
    m_commandList->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

    D3D12_RESOURCE_BARRIER tlasBarrier = UavBarrier(m_tlas.Get());
    m_commandList->ResourceBarrier(1, &tlasBarrier);

    ThrowIfFailed(m_commandList->Close(), "CommandList::Close");
    ID3D12CommandList* lists[] = { m_commandList.Get() };
    m_queue->ExecuteCommandLists(1, lists);

    // ビルド完了まで待ってから一時バッファを解放する
    WaitForGpu();
}

//-----------------------------------------------------------------------------
// シェーダーテーブル
//   [  0] RayGen
//   [256] Miss, ShadowMiss       (ミスシェーダーインデックス 0, 1)
//   [512] HitGroup
//-----------------------------------------------------------------------------
void RayTracingApp::CreateShaderTable()
{
    constexpr UINT64 recordSize = AlignUp(D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT);
    constexpr UINT64 sectionAlign = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;

    const UINT64 rayGenOffset = 0;
    const UINT64 missOffset   = AlignUp(rayGenOffset + recordSize, sectionAlign);
    const UINT64 hitOffset    = AlignUp(missOffset + recordSize * 2, sectionAlign);
    const UINT64 totalSize    = AlignUp(hitOffset + recordSize, sectionAlign);

    m_shaderTable = CreateUploadBuffer(nullptr, totalSize);

    uint8_t* mapped = nullptr;
    ThrowIfFailed(m_shaderTable->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map (shader table)");
    auto writeId = [&](UINT64 offset, const wchar_t* name) {
        void* id = m_stateObjectProps->GetShaderIdentifier(name);
        if (!id)
            throw std::runtime_error("GetShaderIdentifier failed");
        std::memcpy(mapped + offset, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    };
    writeId(rayGenOffset, kRayGenName);
    writeId(missOffset, kMissName);
    writeId(missOffset + recordSize, kShadowMissName);
    writeId(hitOffset, kHitGroupName);
    m_shaderTable->Unmap(0, nullptr);

    const D3D12_GPU_VIRTUAL_ADDRESS base = m_shaderTable->GetGPUVirtualAddress();
    m_dispatchDesc.RayGenerationShaderRecord.StartAddress = base + rayGenOffset;
    m_dispatchDesc.RayGenerationShaderRecord.SizeInBytes  = recordSize;
    m_dispatchDesc.MissShaderTable.StartAddress           = base + missOffset;
    m_dispatchDesc.MissShaderTable.SizeInBytes            = recordSize * 2;
    m_dispatchDesc.MissShaderTable.StrideInBytes          = recordSize;
    m_dispatchDesc.HitGroupTable.StartAddress             = base + hitOffset;
    m_dispatchDesc.HitGroupTable.SizeInBytes              = recordSize;
    m_dispatchDesc.HitGroupTable.StrideInBytes            = recordSize;
    m_dispatchDesc.Width                                  = kWidth;
    m_dispatchDesc.Height                                 = kHeight;
    m_dispatchDesc.Depth                                  = 1;
}

//-----------------------------------------------------------------------------
// カメラ (シーンの周りを周回) とライト
//-----------------------------------------------------------------------------
void RayTracingApp::UpdateConstants(float time)
{
    float dt   = time - m_lastTime;
    m_lastTime = time;
    if (!m_paused)
        m_cameraAngle += dt * 0.25f;

    const float radius = 10.0f;
    XMVECTOR eye    = XMVectorSet(std::cos(m_cameraAngle) * radius, 3.8f, std::sin(m_cameraAngle) * radius, 0.0f);
    XMVECTOR target = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    XMVECTOR forward = XMVector3Normalize(target - eye);
    XMVECTOR right   = XMVector3Normalize(XMVector3Cross(XMVectorSet(0, 1, 0, 0), forward));
    XMVECTOR up      = XMVector3Cross(forward, right);

    const float tanHalfFov = std::tan(XMConvertToRadians(55.0f) * 0.5f);
    const float aspect     = static_cast<float>(kWidth) / kHeight;

    SceneConstants c = {};
    XMStoreFloat4(&c.cameraPosition, eye);
    XMStoreFloat4(&c.cameraRight, right * (tanHalfFov * aspect));
    XMStoreFloat4(&c.cameraUp, up * tanHalfFov);
    XMStoreFloat4(&c.cameraForward, forward);
    XMStoreFloat4(&c.lightDirection, XMVector3Normalize(XMVectorSet(-0.5f, 0.8f, 0.35f, 0.0f)));
    c.lightColor = XMFLOAT4(1.0f, 0.96f, 0.88f, 1.0f);
    *m_mappedConstants = c;
}

//-----------------------------------------------------------------------------
// 1 フレームの描画: DispatchRays -> 出力テクスチャをバックバッファへコピー
//-----------------------------------------------------------------------------
void RayTracingApp::Render(float time)
{
    UpdateConstants(time);

    ThrowIfFailed(m_allocator->Reset(), "Allocator::Reset");
    ThrowIfFailed(m_commandList->Reset(m_allocator.Get(), nullptr), "CommandList::Reset");

    ID3D12Resource* backBuffer = m_backBuffers[m_swapChain->GetCurrentBackBufferIndex()].Get();

    auto toUav = TransitionBarrier(m_outputTexture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_commandList->ResourceBarrier(1, &toUav);

    ID3D12DescriptorHeap* heaps[] = { m_descriptorHeap.Get() };
    m_commandList->SetDescriptorHeaps(1, heaps);
    m_commandList->SetComputeRootSignature(m_globalRootSignature.Get());
    m_commandList->SetComputeRootDescriptorTable(0, m_descriptorHeap->GetGPUDescriptorHandleForHeapStart());
    m_commandList->SetComputeRootShaderResourceView(1, m_tlas->GetGPUVirtualAddress());
    m_commandList->SetComputeRootConstantBufferView(2, m_constantBuffer->GetGPUVirtualAddress());
    m_commandList->SetComputeRootShaderResourceView(3, m_vertexBuffer->GetGPUVirtualAddress());
    m_commandList->SetComputeRootShaderResourceView(4, m_indexBuffer->GetGPUVirtualAddress());
    m_commandList->SetComputeRootShaderResourceView(5, m_instanceDataBuffer->GetGPUVirtualAddress());
    m_commandList->SetPipelineState1(m_stateObject.Get());
    m_commandList->DispatchRays(&m_dispatchDesc);

    D3D12_RESOURCE_BARRIER toCopy[] = {
        TransitionBarrier(m_outputTexture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    m_commandList->ResourceBarrier(_countof(toCopy), toCopy);

    m_commandList->CopyResource(backBuffer, m_outputTexture.Get());

    auto toPresent = TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    m_commandList->ResourceBarrier(1, &toPresent);

    ThrowIfFailed(m_commandList->Close(), "CommandList::Close");
    ID3D12CommandList* lists[] = { m_commandList.Get() };
    m_queue->ExecuteCommandLists(1, lists);

    ThrowIfFailed(m_swapChain->Present(1, 0), "Present");

    // サンプルを単純にするため、毎フレーム GPU の完了を待つ
    WaitForGpu();
}

void RayTracingApp::WaitForGpu()
{
    if (!m_queue || !m_fence)
        return;
    const UINT64 value = ++m_fenceValue;
    ThrowIfFailed(m_queue->Signal(m_fence.Get(), value), "Signal");
    if (m_fence->GetCompletedValue() < value)
    {
        ThrowIfFailed(m_fence->SetEventOnCompletion(value, m_fenceEvent), "SetEventOnCompletion");
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
}

//-----------------------------------------------------------------------------
// ウィンドウ
//-----------------------------------------------------------------------------
RayTracingApp* g_app = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE)
            DestroyWindow(hwnd);
        else if (wParam == VK_SPACE && g_app)
            g_app->TogglePause();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    const wchar_t kTitle[] = L"DX12 Shader Ray Tracing (DXR)";

    WNDCLASSEXW wc   = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DX12ShaderRayTracingWindow";
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX); // サイズ変更不可
    RECT rect = { 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    AdjustWindowRect(&rect, style, FALSE);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                                rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, hInstance, nullptr);
    if (!hwnd)
        return 1;

    RayTracingApp app;
    try
    {
        app.Initialize(hwnd);
    }
    catch (const std::exception& e)
    {
        MessageBoxA(hwnd, e.what(), "Initialization error", MB_OK | MB_ICONERROR);
        return 1;
    }
    g_app = &app;
    ShowWindow(hwnd, nCmdShow);

    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    double fpsTimer   = 0.0;
    int    frameCount = 0;

    MSG msg = {};
    while (msg.message != WM_QUIT)
    {
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            continue;
        }

        QueryPerformanceCounter(&now);
        const double time = static_cast<double>(now.QuadPart - start.QuadPart) / freq.QuadPart;
        try
        {
            app.Render(static_cast<float>(time));
        }
        catch (const std::exception& e)
        {
            MessageBoxA(hwnd, e.what(), "Render error", MB_OK | MB_ICONERROR);
            break;
        }

        // タイトルバーに FPS を表示
        ++frameCount;
        if (time - fpsTimer >= 1.0)
        {
            wchar_t title[128];
            swprintf_s(title, L"%s - %d fps%s", kTitle, frameCount, app.IsPaused() ? L" [paused]" : L"");
            SetWindowTextW(hwnd, title);
            frameCount = 0;
            fpsTimer   = time;
        }
    }

    g_app = nullptr;
    app.Shutdown();
    return 0;
}
