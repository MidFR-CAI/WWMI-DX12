#include "thumbs.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "common.h"
#include "descriptors.h"

namespace wwmi12::thumbs {
namespace {

constexpr int kTiles = 32;  // Per row of the render target.
constexpr int kMaxJobs = kTiles * kTiles;
constexpr UINT kKeptMax = 8192;
constexpr int S = hashfix::kThumbSize;

const char kShader[] = R"(
cbuffer C : register(b0) { float2 origin; float lod; float pad; float4 rect; };
Texture2D t : register(t0);
SamplerState s : register(s0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
// 8x8 samples a pixel: mod textures often have one mip only, and one sample of a 2048
// texture per thumbnail pixel would be noise.
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 cell = floor(pos.xy - origin);
    float3 sum = 0;
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            float2 local = (cell + (float2(i, j) + 0.5) / 8.0) / 32.0;
            sum += t.SampleLevel(s, rect.xy + local * (rect.zw - rect.xy), lod).rgb;
        }
    }
    return float4(sum / 64.0, 1);
}
)";

struct State {
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    ID3D12DescriptorHeap* srvHeap = nullptr;  // Shader-visible, one entry a job.
    ID3D12DescriptorHeap* kept = nullptr;     // CPU-only copies of the game's descriptors.
    UINT keptCount = 0;
    ID3D12Resource* target = nullptr;
    ID3D12Resource* readback = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    UINT64 fenceValue = 0;
    UINT srvStep = 0;
    bool failed = false;
};
State* g = new State();
std::mutex g_mu;

using CompileFn = decltype(&D3DCompile);

ID3DBlob* Compile(CompileFn compile, const char* entry, const char* target) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = compile(kShader, sizeof(kShader) - 1, "thumbs", nullptr, nullptr, entry, target, 0, 0, &code, &errors);
    if (FAILED(hr)) {
        LogError("thumbnail shader %s: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "failed");
        if (code) code->Release();
        code = nullptr;
    }
    if (errors) errors->Release();
    return code;
}

bool Init(ID3D12Device* device) {
    if (g->device == device && g->pso) return true;
    if (g->failed) return false;
    g->failed = true;  // Until everything below worked.
    g->device = device;
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    const auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!compile) {
        LogError("thumbnails: d3dcompiler_47.dll not found");
        return false;
    }
    ID3DBlob* vs = Compile(compile, "vs", "vs_5_0");
    ID3DBlob* ps = Compile(compile, "ps", "ps_5_0");
    if (!vs || !ps) return false;

    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 8};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g->root)))) {
        LogError("thumbnails: root signature failed");
        return false;
    }
    blob->Release();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g->root;
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g->pso)))) {
        LogError("thumbnails: pipeline failed");
        return false;
    }
    vs->Release();
    ps->Release();

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMaxJobs, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC kd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kKeptMax, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    descriptors::OwnHeaps own;  // Ours: not tracked as the game's.
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g->rtvHeap))) || FAILED(device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g->srvHeap))) ||
        (!g->kept && FAILED(device->CreateDescriptorHeap(&kd, IID_PPV_ARGS(&g->kept))))) {
        LogError("thumbnails: descriptor heaps failed");
        return false;
    }
    g->srvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kTiles * S;
    td.Height = kTiles * S;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear{DXGI_FORMAT_R8G8B8A8_UNORM, {0, 0, 0, 1}};
    if (FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(&g->target)))) {
        LogError("thumbnails: render target failed");
        return false;
    }
    device->CreateRenderTargetView(g->target, nullptr, g->rtvHeap->GetCPUDescriptorHandleForHeapStart());
    D3D12_HEAP_PROPERTIES cpu{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = uint64_t(kTiles * S * 4) * kTiles * S;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g->readback)))) {
        LogError("thumbnails: readback buffer failed");
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g->queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g->allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g->allocator, nullptr, IID_PPV_ARGS(&g->list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g->fence)))) {
        LogError("thumbnails: command objects failed");
        return false;
    }
    g->list->Close();
    g->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g->failed = false;
    return true;
}

}  // namespace

uint64_t Keep(ID3D12Device* device, uint64_t srcCpu) {
    std::lock_guard lock(g_mu);
    if (!srcCpu) return 0;
    if (!g->kept) {
        D3D12_DESCRIPTOR_HEAP_DESC kd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kKeptMax, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        descriptors::OwnHeaps own;
        if (FAILED(device->CreateDescriptorHeap(&kd, IID_PPV_ARGS(&g->kept)))) return 0;
        g->srvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (g->keptCount >= kKeptMax) return 0;
    const D3D12_CPU_DESCRIPTOR_HANDLE to{g->kept->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(g->keptCount++) * g->srvStep};
    device->CopyDescriptorsSimple(1, to, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(srcCpu)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return to.ptr;
}

void Forget() {
    std::lock_guard lock(g_mu);
    g->keptCount = 0;
}

float LodFor(uint32_t width, uint32_t height, uint32_t mips) {
    const float size = static_cast<float>(std::max<uint32_t>(1, std::min(width, height)));
    const float lod = std::floor(std::log2(size / S));
    return std::clamp(lod, 0.0f, static_cast<float>(std::max<uint32_t>(1, mips) - 1));
}

bool Render(ID3D12Device* device, const std::vector<Job>& jobs, std::vector<hashfix::Thumb>* out) {
    std::lock_guard lock(g_mu);
    out->assign(jobs.size(), hashfix::Thumb{});
    if (!Init(device)) return false;
    for (size_t base = 0; base < jobs.size(); base += kMaxJobs) {
        const size_t n = std::min<size_t>(kMaxJobs, jobs.size() - base);
        if (FAILED(g->allocator->Reset()) || FAILED(g->list->Reset(g->allocator, g->pso))) return false;
        ID3D12GraphicsCommandList* l = g->list;
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g->rtvHeap->GetCPUDescriptorHandleForHeapStart();
        const float black[4] = {0, 0, 0, 1};
        l->ClearRenderTargetView(rtv, black, 0, nullptr);
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        l->SetGraphicsRootSignature(g->root);
        l->SetDescriptorHeaps(1, &g->srvHeap);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = g->srvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = g->srvHeap->GetGPUDescriptorHandleForHeapStart();
        for (size_t i = 0; i < n; ++i) {
            const Job& job = jobs[base + i];
            if (!job.srv) continue;
            device->CopyDescriptorsSimple(1, D3D12_CPU_DESCRIPTOR_HANDLE{cpuBase.ptr + i * g->srvStep}, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(job.srv)},
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const float x = static_cast<float>((i % kTiles) * S), y = static_cast<float>((i / kTiles) * S);
            const float constants[8] = {x, y, job.lod, 0, job.rect[0], job.rect[1], job.rect[2], job.rect[3]};
            const D3D12_VIEWPORT viewport{x, y, static_cast<float>(S), static_cast<float>(S), 0, 1};
            const D3D12_RECT scissor{static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(x) + S, static_cast<LONG>(y) + S};
            l->RSSetViewports(1, &viewport);
            l->RSSetScissorRects(1, &scissor);
            l->SetGraphicsRoot32BitConstants(0, 8, constants, 0);
            l->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{gpuBase.ptr + i * g->srvStep});
            l->DrawInstanced(3, 1, 0, 0);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {g->target, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        l->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION from{g->target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION to{g->readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kTiles * S, kTiles * S, 1, kTiles * S * 4};
        l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        b.Transition = {g->target, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
        l->ResourceBarrier(1, &b);
        if (FAILED(l->Close())) return false;
        ID3D12CommandList* lists[] = {l};
        g->queue->ExecuteCommandLists(1, lists);
        ++g->fenceValue;
        g->queue->Signal(g->fence, g->fenceValue);
        if (g->fence->GetCompletedValue() < g->fenceValue) {
            g->fence->SetEventOnCompletion(g->fenceValue, g->event);
            if (WaitForSingleObject(g->event, 10000) != WAIT_OBJECT_0) {
                LogError("thumbnails: the GPU did not finish");
                g->failed = true;  // Its objects may still be in use: never again this session.
                return false;
            }
        }
        void* mapped = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(uint64_t(kTiles * S * 4) * kTiles * S)};
        if (FAILED(g->readback->Map(0, &all, &mapped))) return false;
        const uint8_t* pixels = static_cast<const uint8_t*>(mapped);
        for (size_t i = 0; i < n; ++i) {
            const size_t x = (i % kTiles) * S, y = (i / kTiles) * S;
            hashfix::Thumb& t = (*out)[base + i];
            for (int row = 0; row < S; ++row) std::memcpy(t.data() + row * S * 4, pixels + ((y + row) * kTiles * S + x) * 4, S * 4);
        }
        const D3D12_RANGE none{0, 0};
        g->readback->Unmap(0, &none);
    }
    return true;
}

}  // namespace wwmi12::thumbs
