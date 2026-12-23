#include "replace.h"

#include <dxgi1_4.h>

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "capture.h"
#include "common.h"
#include "descriptors.h"
#include "dxil.h"
#include "hash.h"
#include "listtable.h"
#include "modindex.h"
#include "modobject.h"
#include "pso.h"
#include "rabbitfx.h"
#include "report.h"
#include "shapekeys.h"
#include "skeleton.h"
#include "tracker.h"
#include "hashfix.h"
#include "hooks.h"
#include "thumbs.h"

namespace wwmi12::replace {
namespace {

constexpr int kShapeKeySlot = 6;       // Per-vertex shape key deltas on DX12.
constexpr int kOffsetSlot = 5;         // Or per-vertex position offsets (float3), on some meshes.
constexpr uint32_t kShapeKeyStride = 24;
constexpr int kShapeKeyBuffers = 4;
// VRAM: the textures of a mod not drawn for this long may be scaled down, in auto mode
// once the game's usage passes kVramHigh of the budget Windows gives it, until it is
// under kVramTarget. Scaled down keeps the mips up to kSmallTextureSize resident.
constexpr uint64_t kIdleFramesBeforeEvict = 600;
constexpr uint32_t kSmallTextureSize = 512;
constexpr uint64_t kEvictAfterFrames = 8;  // The frames in flight when the small views went in.
constexpr double kVramHigh = 0.90, kVramTarget = 0.85;
constexpr uint64_t kRetireFrames = 300;  // Old mods from before a reload are freed after this.    // Rebuilt at most once a frame, so this outlasts frames in flight.
constexpr int kMaxShapeKeyWatches = 256;
constexpr int kMaxActiveAddresses = 32;
constexpr int kMaxDiagnosticDraws = 120;
constexpr int kTextureSlots = 16;
constexpr uint64_t kVisibleFrames = 3;  // A mod drawn this recently counts as on screen for its keys.
constexpr int kBindingReports = 2;
constexpr uint32_t kViewRingSize = 512 * 1024;   // Several frames of modded draws.
constexpr uint32_t kOfflineViews = 4096;
constexpr int kMaxTableEntries = 128;
constexpr int kBoneSlots = 2;          // Current bones in b4 (or b3), and the extra set in b3.
constexpr int kBoneProbeRows = 96;
constexpr uint32_t kRingSlotBytes = kMaxBonesPerDraw * kRowsPerBone * sizeof(Row);
constexpr uint32_t kRingSlots = 3000;  // Several frames' worth, so the GPU never reads a slot being rewritten.
constexpr int kBoneCacheSize = 16;
constexpr int kMaxRootParams = 32;
constexpr uint32_t kBindVbSrv = 0x9;   // Measured for vb0: usage 0, cpu 0, misc 0.

struct GpuBuffer {
    ID3D12Resource* resource = nullptr;  // Owned for the life of the process.
    uint64_t va = 0;
    uint32_t size = 0;
};

struct Runtime {
    ModObject object;
    GpuBuffer ib;
    GpuBuffer ibFlipped, colorOpaque;  // For the debug variants of the \ key.
    GpuBuffer vb[kModVbSlots];
    GpuBuffer zeroShapeKeys;
    GpuBuffer remapBlend[kMaxRemaps];
    std::vector<uint16_t> remapForward;
    // CPU-only SRV each draw copies, 0 if that DDS failed: the full texture's, or while the
    // VRAM budget has it out of video memory, its small copy's. Switched while drawing.
    std::unique_ptr<std::atomic<uint64_t>[]> textureViews;
    struct TextureShape {
        uint32_t width, height, format;
    };
    std::vector<TextureShape> textureShapes;
    std::atomic<bool> ready{false};
    std::atomic<bool> failed{false};

    // VRAM (ManageVram). Only textures are scaled: meshes are small next to them and a
    // mod must always be drawable. Scaled down, draws use the small copies; the full
    // textures are evicted (Windows pages them out, keeping their contents) and made
    // resident again in the background once the mod is drawn.
    struct ModTexture {
        ID3D12Resource* full = nullptr;   // Owned, as are the small copy and the GpuBuffers.
        ID3D12Resource* lowRes = nullptr;  // Made the first time it is scaled down.
        uint64_t fullView = 0, smallView = 0;
        uint64_t fullBytes = 0, smallBytes = 0;
    };
    std::vector<ModTexture> modTextures;  // Same order as object.textures.
    enum Residency : int { kResident, kScaling, kEvictPending, kEvicted, kRestoring };
    std::atomic<int> residency{kResident};
    uint64_t evictMarkFrame = 0;
    uint64_t bufferBytes = 0, fullTextureBytes = 0, smallTextureBytes = 0;
    // The next mod for the same mesh, as with a body mod and a face mod: on DX11 every
    // matching [TextureOverride] runs, so each one draws its own components.
    Runtime* next = nullptr;

    // Draw lists, replaced as a whole when a toggle changes them. A draw keeps the
    // list it started with, so it never sees half an update.
    std::atomic<std::shared_ptr<const std::vector<ModComponent>>> components;
    std::atomic<uint64_t> lastDrawFrame{0};
    std::wstring ini, userIni;
    std::mutex toggleMu;
    std::map<std::string, int> toggles;
    // Texture detectors (ModObject::varsByHash): the frame each detector texture was last seen
    // bound in this mod's draws, and the variables they set as the draw lists now have them.
    std::map<uint32_t, std::atomic<uint64_t>> detectorSeen;
    std::map<std::string, int> detected;  // Under toggleMu.
    std::atomic<uint64_t> detectorCheckFrame{0};
    std::vector<char> keyDown;  // Input thread only.

    // Merged skeletons. Like WWMI, the skeleton a frame draws with was completed in
    // the frame before, so all of a character's components share one pose.
    SRWLOCK skeletonLock = SRWLOCK_INIT;
    uint64_t frame = 0;
    uint32_t mergedThisFrame[kBoneSlots]{};  // Per skeleton, one bit per component.
    bool hasBones[kBoneSlots]{};
    Row rows[kBoneSlots][kMaxMergedBones * kRowsPerBone]{};
    uint64_t ringVa[kBoneSlots][kMaxRemaps + 1]{};
    struct BoneCheck {
        uint64_t va;
        bool bones;
    };
    BoneCheck boneChecks[kBoneCacheSize]{};
    int boneCheckCount = 0;

    // Shape keys (shapekeys.h). The game's weights arrive from any thread; vb6 is
    // rebuilt from them at most once a frame, into the next upload buffer.
    std::vector<uint32_t> keyOffsets, keyIds;
    std::vector<uint16_t> keyDeltas;
    uint32_t vertexCount = 0;
    SRWLOCK keyLock = SRWLOCK_INIT;
    std::vector<float> keyWeights;  // kKeysPerBatch per batch.
    std::vector<char> keySeen;      // Per batch.
    uint64_t keyVersion = 0, keyBuiltVersion = 0, keyBuiltFrame = ~0ull;
    GpuBuffer keyBuffers[kShapeKeyBuffers];
    uint8_t* keyCpu[kShapeKeyBuffers]{};
    int keyCurrent = -1;
    std::vector<float> keyScratch;
    uint32_t keyLogged = 0;  // One bit per batch.
};

// A constant buffer checksum the game's shape key pass may bind, and whose it is.
struct ShapeKeyWatch {
    uint32_t checksum;
    uint32_t firstEntry;
    bool checkFirst;  // Batched mods: the batch's first entry must match too.
    Runtime* rt;
    int batch;
};
ShapeKeyWatch g_keyWatches[kMaxShapeKeyWatches];
std::atomic<int> g_keyWatchCount{0};

// The bone buffers a replaced draw binds, and what to put back afterwards.
struct BoneBinding {
    int param[kBoneSlots]{-1, -1};
    uint64_t mod[kBoneSlots]{};
    uint64_t game[kBoneSlots]{};
};

struct ListState {
    IbView ib;
    VbView vb[kMaxVb];
    Runtime* armed = nullptr;
    void* pso = nullptr;
    void* rootSignature = nullptr;
    uint64_t rootCbv[kMaxRootParams]{};
    uint64_t rootTable[kMaxRootParams]{};
    ID3D12DescriptorHeap* heaps[2]{};
    UINT heapCount = 0;
    ID3D12DescriptorHeap* samplerHeap = nullptr;
};

ListTable<ListState>* g_lists = new ListTable<ListState>();
ID3D12Device* g_device = nullptr;
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_rabbitTextures{true};
std::unordered_map<uint64_t, rabbitfx::ShaderInfo>* g_shaders = new std::unordered_map<uint64_t, rabbitfx::ShaderInfo>();
std::set<uint64_t>* g_shadersPending = new std::set<uint64_t>();
std::atomic<int> g_hiddenComponent{-1};
// Debug: with a component picked by g_hiddenComponent, only its pass with this
// number is drawn with the game's mesh, and the rest with the mod's. -1: hide it.
std::atomic<int> g_originalPass{-1};
constexpr int kMaxDebugPasses = 12;
constexpr int kAllPasses = 100;
constexpr int kAllButPass = 200;  // 200 + N: every pass with the game mesh except pass N.
// Debug: the picked component drawn by the mod with one thing changed. 0: off.
enum Variant { kVariantOff, kVariantNoShapeKeys, kVariantFlipped, kVariantOpaqueColor, kVariantCount };
std::atomic<int> g_variant{0};  // Every pass with the game's mesh: the component as the game draws it.
// Pass numbers, in the order each (mod, component, PSO) was first drawn.
std::map<std::tuple<const void*, int, void*>, int>* g_passNumbers = new std::map<std::tuple<const void*, int, void*>, int>();
std::map<std::pair<const void*, int>, int>* g_passCounts = new std::map<std::pair<const void*, int>, int>();
ID3D12Resource* g_ring = nullptr;
uint8_t* g_ringCpu = nullptr;
uint64_t g_ringVa = 0;
std::atomic<uint32_t> g_ringNext{0};

// Views for modded draws. The game owns its shader-visible heap, so a draw with mod
// textures switches to this one, with copies of every table it uses.
ID3D12DescriptorHeap* g_viewHeap = nullptr;
uint64_t g_viewCpu = 0, g_viewGpu = 0;
uint32_t g_viewStep = 0;
std::atomic<uint32_t> g_viewNext{0};
ID3D12DescriptorHeap* g_offlineHeap = nullptr;
uint64_t g_offlineCpu = 0, g_nullView = 0;
std::atomic<uint32_t> g_offlineNext{1};  // 0 is the null view.
std::vector<uint32_t>* g_offlineFree = new std::vector<uint32_t>();  // Views of freed mods.
std::atomic<int> g_diagnosticDraws{0};

// Addresses of mod-matched vb0s. Read on every vertex buffer bind, so lock-free:
// a runtime is published before its address.
std::atomic<uint64_t> g_activeVa[kMaxActiveAddresses];
Runtime* g_activeRuntime[kMaxActiveAddresses];

std::mutex g_mu;
std::map<uint32_t, Runtime*>* g_runtimes = new std::map<uint32_t, Runtime*>();
int g_nextActive = 0;
std::set<std::pair<uint32_t, uint32_t>>* g_unmatchedLogged = new std::set<std::pair<uint32_t, uint32_t>>();
// Why a mod's draw went to the game instead, once per mod, reason and detail (cleared by a
// reload): these ways out logged nothing, or stopped logging after 8 for the whole run.
std::set<std::tuple<const void*, int, uint32_t>>* g_whyLogged = new std::set<std::tuple<const void*, int, uint32_t>>();
enum WhyNot { kNotLoaded = 1, kStride, kNoBones, kOffsets };
std::set<std::pair<void*, uint32_t>>* g_diagnosed = new std::set<std::pair<void*, uint32_t>>();
std::map<const void*, int>* g_diagnosedPerMod = new std::map<const void*, int>();
std::map<const Runtime*, std::set<uint64_t>>* g_placementLogged = new std::map<const Runtime*, std::set<uint64_t>>();

Runtime* FindRuntime(uint64_t va) {
    if (!va) return nullptr;
    for (int i = 0; i < kMaxActiveAddresses; ++i) {
        if (g_activeVa[i].load(std::memory_order_acquire) == va) return g_activeRuntime[i];
    }
    return nullptr;
}

ID3D12Resource* CreateBuffer(D3D12_HEAP_TYPE type, uint64_t size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* resource = nullptr;
    HRESULT hr = g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(hr)) LogError("buffer of %llu bytes failed: 0x%08lx", static_cast<unsigned long long>(size), static_cast<unsigned long>(hr));
    return resource;
}

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>* out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        LogError("cannot open %s", ToUtf8(path).c_str());
        return false;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    out->resize(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    const BOOL ok = ReadFile(f, out->data(), static_cast<DWORD>(out->size()), &got, nullptr);
    CloseHandle(f);
    return ok && got == out->size();
}

// Fills default-heap buffers from one upload buffer, on our own copy queue so the
// game's queues are never touched. Buffers decay to COMMON after the copy, and
// COMMON promotes implicitly to vertex and index buffer reads.
bool Upload(std::vector<std::pair<GpuBuffer*, std::vector<uint8_t>>>& items) {
    uint64_t total = 0;
    for (auto& [buffer, bytes] : items) total += (bytes.size() + 255) & ~uint64_t(255);

    ID3D12Resource* upload = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!upload) return false;
    uint8_t* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool ok = false;

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (SUCCEEDED(upload->Map(0, &noRead, reinterpret_cast<void**>(&mapped))) &&
        SUCCEEDED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
        SUCCEEDED(g_device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(g_device->CreateCommandList(0, qd.Type, allocator, nullptr, IID_PPV_ARGS(&list))) &&
        SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        ok = true;
        uint64_t offset = 0;
        for (auto& [buffer, bytes] : items) {
            buffer->resource = CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, bytes.size(), D3D12_RESOURCE_STATE_COMMON);
            if (!buffer->resource) {
                ok = false;
                break;
            }
            buffer->va = buffer->resource->GetGPUVirtualAddress();
            buffer->size = static_cast<uint32_t>(bytes.size());
            std::memcpy(mapped + offset, bytes.data(), bytes.size());
            list->CopyBufferRegion(buffer->resource, 0, upload, offset, bytes.size());
            offset += (bytes.size() + 255) & ~uint64_t(255);
        }
        ok = SUCCEEDED(list->Close()) && ok;
        if (ok) {
            ID3D12CommandList* lists[] = {list};
            queue->ExecuteCommandLists(1, lists);
            ok = SUCCEEDED(queue->Signal(fence, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event)) &&
                 WaitForSingleObject(event, 30000) == WAIT_OBJECT_0;
        }
    }
    if (fence) fence->Release();
    if (list) list->Release();
    if (allocator) allocator->Release();
    if (queue) queue->Release();
    CloseHandle(event);
    upload->Release();
    return ok;
}

bool EnsureRing() {
    if (g_ring) return true;
    ID3D12Resource* ring = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, uint64_t(kRingSlots) * kRingSlotBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!ring) return false;
    const D3D12_RANGE noRead{0, 0};
    if (FAILED(ring->Map(0, &noRead, reinterpret_cast<void**>(&g_ringCpu)))) return false;
    g_ringVa = ring->GetGPUVirtualAddress();
    g_ring = ring;
    return true;
}

std::vector<uint16_t> AsU16(const std::vector<uint8_t>& bytes) {
    std::vector<uint16_t> out(bytes.size() / 2);
    std::memcpy(out.data(), bytes.data(), out.size() * 2);
    return out;
}

bool EnsureViewHeaps() {
    if (g_viewHeap) return true;
    D3D12_DESCRIPTOR_HEAP_DESC visible{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewRingSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC offline{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kOfflineViews, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* view = nullptr;
    descriptors::OwnHeaps own;  // Ours: not tracked as the game's.
    if (FAILED(g_device->CreateDescriptorHeap(&visible, IID_PPV_ARGS(&view))) ||
        FAILED(g_device->CreateDescriptorHeap(&offline, IID_PPV_ARGS(&g_offlineHeap)))) {
        LogError("mod descriptor heaps failed");
        return false;
    }
    g_viewStep = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_viewCpu = view->GetCPUDescriptorHandleForHeapStart().ptr;
    g_viewGpu = view->GetGPUDescriptorHandleForHeapStart().ptr;
    g_offlineCpu = g_offlineHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    D3D12_SHADER_RESOURCE_VIEW_DESC null{};
    null.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    null.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null.Texture2D.MipLevels = 1;
    g_nullView = g_offlineCpu;
    g_device->CreateShaderResourceView(nullptr, &null, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(g_nullView)});
    g_viewHeap = view;
    return true;
}

struct DdsImage {
    std::vector<uint8_t> file;
    size_t dataOffset = 0;
    uint32_t width = 0, height = 0, mips = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t blockBytes = 0;  // 0: not block compressed, so not supported yet.
};

bool ParseDds(const std::wstring& path, DdsImage* out) {
    if (!ReadFileBytes(path, &out->file) || out->file.size() < 128) return false;
    const uint8_t* b = out->file.data();
    const auto u32 = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, b + at, 4);
        return v;
    };
    if (u32(0) != 0x20534444) return false;  // "DDS "
    out->height = u32(12);
    out->width = u32(16);
    out->mips = std::max(u32(28), 1u);
    const uint32_t fourcc = u32(84);
    out->dataOffset = 128;
    if (fourcc == 0x30315844 && out->file.size() >= 148) {  // "DX10"
        out->format = static_cast<DXGI_FORMAT>(u32(128));
        out->dataOffset = 148;
    } else if (fourcc == 0x31545844) {  // "DXT1"
        out->format = DXGI_FORMAT_BC1_UNORM;
    } else if (fourcc == 0x35545844) {  // "DXT5"
        out->format = DXGI_FORMAT_BC3_UNORM;
    }
    switch (out->format) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
            out->blockBytes = 8;
            break;
        case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
            out->blockBytes = 16;
            break;
        default:
            break;
    }
    return out->blockBytes != 0;
}

// Records copies on a copy queue of our own and waits for them. Job thread only.
template <class F>
bool RunCopy(F&& record) {
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    bool ok = SUCCEEDED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
              SUCCEEDED(g_device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) &&
              SUCCEEDED(g_device->CreateCommandList(0, qd.Type, allocator, nullptr, IID_PPV_ARGS(&list))) &&
              SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    if (ok) {
        record(list);
        ok = SUCCEEDED(list->Close());
    }
    if (ok) {
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        ok = SUCCEEDED(queue->Signal(fence, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event)) &&
             WaitForSingleObject(event, 30000) == WAIT_OBJECT_0;
    }
    if (fence) fence->Release();
    if (list) list->Release();
    if (allocator) allocator->Release();
    if (queue) queue->Release();
    CloseHandle(event);
    return ok;
}

uint64_t AllocationBytes(ID3D12Resource* resource) {
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    return g_device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
}

uint64_t NewOfflineView() {
    uint32_t index;
    {
        std::lock_guard lock(g_mu);
        if (!g_offlineFree->empty()) {
            index = g_offlineFree->back();
            g_offlineFree->pop_back();
        } else {
            index = g_offlineNext.fetch_add(1);
        }
    }
    return index < kOfflineViews ? g_offlineCpu + uint64_t(index) * g_viewStep : 0;
}

// Loads one DDS into a texture, on its own copy queue, like Upload. A texture ends
// in COMMON, which promotes implicitly to a shader read on the game's queue.
ID3D12Resource* LoadTexture(const std::wstring& path, Runtime::TextureShape* shape) {
    DdsImage image;
    if (!ParseDds(path, &image)) {
        LogError("texture not loaded (format not supported yet): %s", ToUtf8(path).c_str());
        return nullptr;
    }
    *shape = {image.width, image.height, static_cast<uint32_t>(image.format)};
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = image.width;
    desc.Height = image.height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = static_cast<UINT16>(image.mips);
    desc.Format = image.format;
    desc.SampleDesc.Count = 1;
    ID3D12Resource* texture = nullptr;
    if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)))) {
        LogError("texture resource failed: %s", ToUtf8(path).c_str());
        return nullptr;
    }
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(image.mips);
    std::vector<UINT> rowCounts(image.mips);
    std::vector<UINT64> rowSizes(image.mips);
    UINT64 total = 0;
    g_device->GetCopyableFootprints(&desc, 0, image.mips, 0, layouts.data(), rowCounts.data(), rowSizes.data(), &total);

    ID3D12Resource* upload = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!upload) {
        texture->Release();
        return nullptr;
    }
    uint8_t* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    bool ok = SUCCEEDED(upload->Map(0, &noRead, reinterpret_cast<void**>(&mapped)));
    size_t from = image.dataOffset;
    for (uint32_t m = 0; ok && m < image.mips; ++m) {
        for (UINT row = 0; row < rowCounts[m]; ++row) {
            if (from + rowSizes[m] > image.file.size()) {
                ok = false;
                break;
            }
            std::memcpy(mapped + layouts[m].Offset + uint64_t(row) * layouts[m].Footprint.RowPitch, image.file.data() + from, static_cast<size_t>(rowSizes[m]));
            from += static_cast<size_t>(rowSizes[m]);
        }
    }

    ok = ok && RunCopy([&](ID3D12GraphicsCommandList* list) {
        for (uint32_t m = 0; m < image.mips; ++m) {
            D3D12_TEXTURE_COPY_LOCATION to{}, src{};
            to.pResource = texture;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = m;
            src.pResource = upload;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = layouts[m];
            list->CopyTextureRegion(&to, 0, 0, 0, &src, nullptr);
        }
    });
    upload->Release();
    if (!ok) {
        LogError("texture upload failed: %s", ToUtf8(path).c_str());
        texture->Release();
        return nullptr;
    }
    return texture;
}

void LoadTextures(Runtime* rt) {
    const size_t count = rt->object.textures.size();
    rt->textureViews = std::make_unique<std::atomic<uint64_t>[]>(count);
    rt->modTextures.assign(count, {});
    rt->textureShapes.assign(count, {});
    if (!count || !EnsureViewHeaps()) return;
    size_t loaded = 0;
    for (size_t i = 0; i < count; ++i) {
        ID3D12Resource* texture = LoadTexture(rt->object.textures[i], &rt->textureShapes[i]);
        if (!texture) continue;
        Runtime::ModTexture& m = rt->modTextures[i];
        m.full = texture;
        m.fullBytes = AllocationBytes(texture);
        rt->fullTextureBytes += m.fullBytes;
        m.fullView = NewOfflineView();
        if (!m.fullView) continue;
        g_device->CreateShaderResourceView(texture, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(m.fullView)});
        rt->textureViews[i].store(m.fullView);
        ++loaded;
    }
    LogInfo("%s: %zu of %zu textures loaded", rt->object.name.c_str(), loaded, count);
}

std::vector<uint32_t> AsU32(const std::vector<uint8_t>& bytes) {
    std::vector<uint32_t> out(bytes.size() / 4);
    std::memcpy(out.data(), bytes.data(), out.size() * 4);
    return out;
}

// Without this, vb6 stays zero: the mod is drawn without the game's shape keys.
void LoadShapeKeys(Runtime* rt) {
    const ModShapeKeys& keys = rt->object.shapeKeys;
    if (keys.batches.empty()) return;
    std::vector<uint8_t> offsets, ids, deltas;
    if (!ReadFileBytes(keys.offsets.path, &offsets) || !ReadFileBytes(keys.vertexIds.path, &ids) ||
        !ReadFileBytes(keys.vertexOffsets.path, &deltas)) {
        LogError("%s: shape key buffers not readable", rt->object.name.c_str());
        return;
    }
    rt->keyOffsets = AsU32(offsets);
    rt->keyIds = AsU32(ids);
    rt->keyDeltas = AsU16(deltas);
    const size_t batches = keys.batches.size();
    if (rt->keyOffsets.size() < batches * shapekeys::kKeysPerBatch || rt->keyDeltas.size() < rt->keyIds.size() * shapekeys::kFloatsPerVertex) {
        LogError("%s: shape key buffers have the wrong size (%zu offsets, %zu ids, %zu deltas)", rt->object.name.c_str(),
                 rt->keyOffsets.size(), rt->keyIds.size(), rt->keyDeltas.size());
        return;
    }
    const uint32_t bytes = rt->vertexCount * kShapeKeyStride;
    for (int i = 0; i < kShapeKeyBuffers; ++i) {
        ID3D12Resource* buffer = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        const D3D12_RANGE noRead{0, 0};
        if (!buffer || FAILED(buffer->Map(0, &noRead, reinterpret_cast<void**>(&rt->keyCpu[i])))) {
            LogError("%s: no shape key buffer", rt->object.name.c_str());
            rt->keyBuffers[0] = {};
            return;
        }
        rt->keyBuffers[i] = {buffer, buffer->GetGPUVirtualAddress(), bytes};
    }
    rt->keyWeights.assign(batches * shapekeys::kKeysPerBatch, 0.0f);
    rt->keySeen.assign(batches, 0);
    std::lock_guard lock(g_mu);
    for (size_t b = 0; b < batches; ++b) {
        const int at = g_keyWatchCount.load(std::memory_order_relaxed);
        if (at >= kMaxShapeKeyWatches) break;
        g_keyWatches[at] = {keys.batches[b].checksum, keys.batches[b].originalOffset, batches > 1, rt, static_cast<int>(b)};
        g_keyWatchCount.store(at + 1, std::memory_order_release);
        LogInfo("%s: shape key batch %zu, checksum %u, entries from %u (game %u)", rt->object.name.c_str(), b,
                keys.batches[b].checksum, keys.batches[b].customOffset, keys.batches[b].originalOffset);
    }
}

void StoreShapeKeyWeights(Runtime* rt, int batch, const uint32_t* control) {
    if (batch < 0 || static_cast<size_t>(batch) >= rt->keySeen.size()) return;  // A watch from before a reload.
    const float* weights = shapekeys::Weights(control);
    float* to = rt->keyWeights.data() + size_t(batch) * shapekeys::kKeysPerBatch;
    bool log = false;
    AcquireSRWLockExclusive(&rt->keyLock);
    if (!rt->keySeen[batch] || std::memcmp(to, weights, shapekeys::kKeysPerBatch * sizeof(float)) != 0) {
        std::memcpy(to, weights, shapekeys::kKeysPerBatch * sizeof(float));
        rt->keySeen[batch] = 1;
        ++rt->keyVersion;
    }
    if (!(rt->keyLogged & (1u << batch))) {
        rt->keyLogged |= 1u << batch;
        log = true;
    }
    ReleaseSRWLockExclusive(&rt->keyLock);
    if (log) {
        int active = 0;
        for (int k = 0; k < shapekeys::kKeysPerBatch; ++k) active += weights[k] != 0.0f;
        const float* scale = reinterpret_cast<const float*>(control + 64 * 4);
        LogInfo("%s: shape key weights found for batch %d: %d active, scale %g %g %g %g, row 65 %u %u", rt->object.name.c_str(), batch,
                active, scale[0], scale[1], scale[2], scale[3], control[65 * 4], control[65 * 4 + 1]);
    }
}

// The mod's vb6 for this draw, rebuilt from the latest weights at most once a frame.
GpuBuffer CurrentShapeKeys(Runtime* rt) {
    if (!rt->keyBuffers[0].resource) return rt->zeroShapeKeys;
    const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&rt->keyLock);
    if (rt->keyVersion != rt->keyBuiltVersion && rt->keyBuiltFrame != frame) {
        const auto& batches = rt->object.shapeKeys.batches;
        std::vector<shapekeys::Batch> weights;
        for (size_t b = 0; b < batches.size(); ++b) {
            weights.push_back({batches[b].customOffset, rt->keySeen[b] ? rt->keyWeights.data() + b * shapekeys::kKeysPerBatch : nullptr});
        }
        shapekeys::Apply(rt->keyOffsets.data(), rt->keyOffsets.size(), rt->keyIds.data(), rt->keyDeltas.data(), rt->keyIds.size(),
                         weights.data(), weights.size(), rt->vertexCount, &rt->keyScratch);
        const int slot = (rt->keyCurrent + 1) % kShapeKeyBuffers;
        std::memcpy(rt->keyCpu[slot], rt->keyScratch.data(), rt->keyScratch.size() * sizeof(float));
        rt->keyCurrent = slot;
        rt->keyBuiltVersion = rt->keyVersion;
        rt->keyBuiltFrame = frame;
    }
    const GpuBuffer current = rt->keyCurrent >= 0 ? rt->keyBuffers[rt->keyCurrent] : rt->zeroShapeKeys;
    ReleaseSRWLockExclusive(&rt->keyLock);
    return current;
}

// The mod's meshes in video memory: all but its upload-heap shape key buffers.
std::vector<ID3D12Pageable*> BufferResources(const Runtime& rt) {
    std::vector<ID3D12Pageable*> out;
    const auto add = [&](const GpuBuffer& b) {
        if (b.resource) out.push_back(b.resource);
    };
    add(rt.ib);
    add(rt.ibFlipped);
    add(rt.colorOpaque);
    add(rt.zeroShapeKeys);
    for (const GpuBuffer& b : rt.vb) add(b);
    for (const GpuBuffer& b : rt.remapBlend) add(b);
    return out;
}

// The full textures that have a small copy: what scaling down takes out of VRAM.
std::vector<ID3D12Pageable*> ScaledTextures(const Runtime& rt) {
    std::vector<ID3D12Pageable*> out;
    for (const Runtime::ModTexture& m : rt.modTextures) {
        if (m.full && m.lowRes) out.push_back(m.full);
    }
    return out;
}

void Load(Runtime* rt) {
    std::vector<std::pair<GpuBuffer*, std::vector<uint8_t>>> items;
    const auto add = [&](GpuBuffer* buffer, const std::wstring& path) {
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(path, &bytes)) return false;
        items.emplace_back(buffer, std::move(bytes));
        return true;
    };
    bool ok = add(&rt->ib, rt->object.ib.path);
    for (int i = 0; ok && i < kModVbSlots; ++i) {
        if (!rt->object.vb[i].path.empty()) ok = add(&rt->vb[i], rt->object.vb[i].path);
    }
    const ModObject& o = rt->object;
    if (ok && o.mergedSkeleton) ok = EnsureRing();
    if (ok && o.remapCount > 0) {
        std::vector<uint8_t> forward, reverse, vertexVg;
        ok = ReadFileBytes(o.remapForward.path, &forward) && ReadFileBytes(o.remapReverse.path, &reverse) &&
             ReadFileBytes(o.remapVertexVg.path, &vertexVg);
        for (auto it = items.begin(); ok && it != items.end(); ++it) {
            if (it->first != &rt->vb[kBlendSlot]) continue;
            rt->remapForward = AsU16(forward);
            const std::vector<uint16_t> reverseIds = AsU16(reverse), vertexIds = AsU16(vertexVg);
            const std::vector<uint8_t> blend = it->second;  // items grows below.
            for (int id = 0; id < o.remapCount; ++id) {
                std::vector<uint8_t> remapped = blend;
                RemapBlend(remapped.data(), remapped.size(), o.vb[kBlendSlot].stride, vertexIds.data(), vertexIds.size(),
                           reverseIds.data(), reverseIds.size(), id, o.remapBoneCount);
                items.emplace_back(&rt->remapBlend[id], std::move(remapped));
            }
            break;
        }
    }
    if (ok) {
        const uint32_t stride = rt->object.vb[0].stride ? rt->object.vb[0].stride : 12;
        const uint64_t vertices = items[1].second.size() / stride;
        items.emplace_back(&rt->zeroShapeKeys, std::vector<uint8_t>(vertices * kShapeKeyStride, 0));
        // Debug variants: the triangles turned round, and the vertex colours opaque.
        std::vector<uint8_t> flipped = items[0].second;
        for (size_t at = 0; at + 12 <= flipped.size(); at += 12) std::swap_ranges(flipped.begin() + at + 4, flipped.begin() + at + 8, flipped.begin() + at + 8);
        std::vector<uint8_t> opaque;
        for (const auto& item : items) {
            if (item.first == &rt->vb[3]) opaque = item.second;
        }
        for (size_t at = 3; at < opaque.size(); at += 4) opaque[at] = 255;
        items.emplace_back(&rt->ibFlipped, std::move(flipped));
        if (!opaque.empty()) items.emplace_back(&rt->colorOpaque, std::move(opaque));
        ok = Upload(items);
    }
    if (!ok) {
        rt->failed.store(true);
        LogError("mod %s failed to load", rt->object.name.c_str());
        return;
    }
    rt->vertexCount = rt->vb[0].size / (rt->object.vb[0].stride ? rt->object.vb[0].stride : 12);
    LoadShapeKeys(rt);
    LoadTextures(rt);
    for (ID3D12Pageable* p : BufferResources(*rt)) rt->bufferBytes += AllocationBytes(static_cast<ID3D12Resource*>(p));
    rt->ready.store(true, std::memory_order_release);
    size_t drawCount = 0;
    for (const auto& c : rt->object.components) drawCount += c.draws.size();
    LogInfo("mod loaded: %s, %zu components, %zu draws, %u vertices", rt->object.name.c_str(),
            rt->object.components.size(), drawCount, rt->vb[0].size / (rt->object.vb[0].stride ? rt->object.vb[0].stride : 12));
}

void Activate(uint64_t va, Runtime* rt) {
    std::lock_guard lock(g_mu);
    const int i = g_nextActive;
    g_nextActive = (g_nextActive + 1) % kMaxActiveAddresses;
    g_activeVa[i].store(0, std::memory_order_release);
    g_activeRuntime[i] = rt;
    g_activeVa[i].store(va, std::memory_order_release);
}

// Toggle values survive restarts here, as 3DMigoto keeps them in d3dx_user.ini.
// One line per variable: <mod ini below Mods>|<$variable>=<value>.
std::map<std::string, std::map<std::string, int>>* g_savedToggles = nullptr;

std::wstring TogglesFile() { return LogDir() + L"\\toggles.ini"; }

std::map<std::string, int> SavedToggles(const std::string& relative) {
    std::lock_guard lock(g_mu);
    if (!g_savedToggles) {
        g_savedToggles = new std::map<std::string, std::map<std::string, int>>();
        std::ifstream f(TogglesFile());
        std::string line;
        while (std::getline(f, line)) {
            const size_t bar = line.find('|'), eq = line.rfind('=');
            if (bar == std::string::npos || eq == std::string::npos || eq < bar) continue;
            (*g_savedToggles)[line.substr(0, bar)][line.substr(bar + 1, eq - bar - 1)] = std::atoi(line.c_str() + eq + 1);
        }
    }
    const auto it = g_savedToggles->find(relative);
    return it == g_savedToggles->end() ? std::map<std::string, int>() : it->second;
}

void SaveToggles(const std::string& relative, const std::map<std::string, int>& toggles) {
    std::lock_guard lock(g_mu);
    if (!g_savedToggles) return;
    (*g_savedToggles)[relative] = toggles;
    std::ofstream f(TogglesFile(), std::ios::trunc);
    for (const auto& [mod, vars] : *g_savedToggles) {
        for (const auto& [name, value] : vars) f << mod << '|' << name << '=' << value << '\n';
    }
}

// Parses the ini again with the new values, then publishes the new draw lists.
void ApplyToggles(Runtime* rt, const std::map<std::string, int>& toggles) {
    std::map<std::string, int> vars = toggles;
    {
        std::lock_guard lock(rt->toggleMu);
        for (const auto& [name, value] : rt->detected) vars[name] = value;
    }
    std::optional<ModObject> object = ParseModObject(rt->ini, rt->object.name, rt->userIni, rt->object.hash, &vars);
    if (!object || object->components.size() != rt->object.components.size() || object->textures.size() != rt->object.textures.size()) {
        LogError("%s: toggle changed the mod's structure; ignored", rt->object.name.c_str());
        return;
    }
    rt->components.store(std::make_shared<const std::vector<ModComponent>>(std::move(object->components)));
    SaveToggles(rt->object.name, toggles);
}

void Press(Runtime* rt, size_t k) {
    const ModKey& key = rt->object.keys[k];
    const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);
    if (key.whenVisible && frame - rt->lastDrawFrame.load(std::memory_order_relaxed) > kVisibleFrames) return;
    std::map<std::string, int> toggles;
    {
        std::lock_guard lock(rt->toggleMu);
        int& value = rt->toggles[key.var];
        const auto at = std::find(key.values.begin(), key.values.end(), value);
        value = at == key.values.end() || at + 1 == key.values.end() ? key.values.front() : *(at + 1);
        toggles = rt->toggles;
        LogInfo("%s: %s = %d", rt->object.name.c_str(), key.var.c_str(), value);
    }
    PostJob([rt, toggles] { Guard("ApplyToggles", [&] { ApplyToggles(rt, toggles); }); });
}

std::vector<Runtime*> ReadyRuntimes() {
    std::vector<Runtime*> out;
    std::lock_guard lock(g_mu);
    for (const auto& [hash, head] : *g_runtimes) {
        for (Runtime* rt = head; rt; rt = rt->next) {
            if (rt->ready.load(std::memory_order_acquire)) out.push_back(rt);
        }
    }
    return out;
}

// Meshes the game uploaded whose hash some mod mentions: where each is, and the frame it was
// last bound as vb0. For detectors keyed on a mesh ("[TextureOverride<mesh hash>]" with a
// "$var = N" line), which on DX11 fire whenever that mesh is bound, for any draw.
constexpr int kKnownMeshes = 256;
struct KnownMesh {
    std::atomic<uint64_t> va{0};
    std::atomic<uint32_t> hash{0};
    std::atomic<uint64_t> seen{0};
};
KnownMesh* g_knownMeshes = new KnownMesh[kKnownMeshes];
std::atomic<int> g_knownMeshCount{0};

void RememberMesh(uint64_t va, uint32_t hash) {
    const int n = std::min(g_knownMeshCount.load(std::memory_order_acquire), kKnownMeshes);
    for (int i = 0; i < n; ++i) {
        if (g_knownMeshes[i].va.load(std::memory_order_relaxed) == va && g_knownMeshes[i].hash.load(std::memory_order_relaxed) == hash) return;
    }
    // A free entry (its range overwritten), else a new one; when full, the oldest is reused.
    int at = -1;
    for (int i = 0; i < n && at < 0; ++i) {
        if (!g_knownMeshes[i].va.load(std::memory_order_relaxed)) at = i;
    }
    if (at < 0) at = g_knownMeshCount.fetch_add(1) % kKnownMeshes;
    g_knownMeshes[at].va.store(0, std::memory_order_release);
    g_knownMeshes[at].hash.store(hash, std::memory_order_relaxed);
    g_knownMeshes[at].seen.store(0, std::memory_order_relaxed);
    g_knownMeshes[at].va.store(va, std::memory_order_release);
}

void MeshBound(uint64_t va) {
    const int n = std::min(g_knownMeshCount.load(std::memory_order_acquire), kKnownMeshes);
    for (int i = 0; i < n; ++i) {
        if (g_knownMeshes[i].va.load(std::memory_order_relaxed) == va) {
            g_knownMeshes[i].seen.store(g_stats.presents.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
    }
}

uint64_t MeshSeen(uint32_t hash) {
    uint64_t seen = 0;
    const int n = std::min(g_knownMeshCount.load(std::memory_order_acquire), kKnownMeshes);
    for (int i = 0; i < n; ++i) {
        if (g_knownMeshes[i].va.load(std::memory_order_relaxed) && g_knownMeshes[i].hash.load(std::memory_order_relaxed) == hash) {
            seen = std::max(seen, g_knownMeshes[i].seen.load(std::memory_order_relaxed));
        }
    }
    return seen;
}

Runtime* RuntimeForHash(uint32_t hash, const ModIndex& mods) {
    {
        std::lock_guard lock(g_mu);
        auto it = g_runtimes->find(hash);
        if (it != g_runtimes->end()) return it->second;
    }
    const std::wstring dir = mods.Dir();
    const std::wstring userIni = dir.substr(0, dir.find_last_of(L'\\')) + L"\\d3dx_user.ini";
    struct Parsed {
        ModObject object;
        std::wstring ini;
    };
    std::vector<Parsed> parsed;
    std::set<std::string> files;
    for (const ModEntry& e : mods.Entries(hash)) {
        if (!e.matchFirstIndex || !files.insert(e.file).second) continue;
        std::wstring relative(e.file.size(), L'\0');
        relative.resize(MultiByteToWideChar(CP_UTF8, 0, e.file.data(), static_cast<int>(e.file.size()), relative.data(),
                                            static_cast<int>(relative.size())));
        for (auto& c : relative) {
            if (c == L'/') c = L'\\';
        }
        const std::wstring ini = dir + L"\\" + relative;
        const std::map<std::string, int> saved = SavedToggles(e.file);
        if (std::optional<ModObject> object = ParseModObject(ini, e.file, userIni, hash, &saved)) {
            parsed.push_back({std::move(*object), ini});
        }
    }
    std::lock_guard lock(g_mu);
    auto [it, inserted] = g_runtimes->try_emplace(hash, nullptr);
    if (!inserted) return it->second;
    Runtime** link = &it->second;
    for (Parsed& p : parsed) {
        Runtime* rt = new Runtime();
        rt->object = std::move(p.object);
        rt->components.store(std::make_shared<const std::vector<ModComponent>>(rt->object.components));
        rt->ini = p.ini;
        rt->userIni = userIni;
        rt->toggles = rt->object.toggles;
        for (const auto& [hash, sets] : rt->object.varsByHash) rt->detectorSeen[hash];  // Fixed before any draw reads it.
        if (!rt->object.varsByHash.empty()) {
            std::string list;
            for (const auto& [hash, sets] : rt->object.varsByHash) {
                char h[16];
                snprintf(h, sizeof(h), " %08x:", hash);
                list += h;
                for (const auto& [name, value] : sets) list += " " + name + "=" + std::to_string(value);
            }
            LogInfo("%s: %zu detectors (texture or mesh hash: variables):%s", rt->object.name.c_str(), rt->object.varsByHash.size(), list.c_str());
        }
        rt->keyDown.assign(rt->object.keys.size(), 0);
        *link = rt;  // Published whole: the loader finishes before ready is set.
        link = &rt->next;
        PostJob([rt] { Guard("LoadMod", [&] { Load(rt); }); });
    }
    if (parsed.size() > 1) LogInfo("%08x: %zu mods draw on this mesh", hash, parsed.size());
    return it->second;
}

const ModComponent* FindComponent(const std::vector<ModComponent>& components, UINT startIndex, UINT indexCount) {
    for (const ModComponent& c : components) {
        if (c.matchFirstIndex == startIndex && c.matchIndexCount == indexCount) return &c;
    }
    return nullptr;
}

bool ReadBytes(const void* from, void* to, size_t size) noexcept {
    __try {
        CopyWriteCombined(to, from, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void AnalyzePixelShader(uint64_t hash) {
    rabbitfx::ShaderInfo info;
    const std::vector<uint8_t> code = PixelShaderBytecode(hash);
    if (!code.empty()) {
        if (const auto text = dxil::Disassemble(code.data(), code.size())) info = rabbitfx::AnalyzeDisassembly(*text);
    }
    std::string samples;
    for (int r : info.sampleRegisters) samples += (samples.empty() ? "t" : ",t") + std::to_string(r);
    LogInfo("pixel shader %016llx: RabbitFX %s, %d outputs, samples %s", static_cast<unsigned long long>(hash),
            rabbitfx::VariantName(info.variant), info.outputs, samples.empty() ? "none" : samples.c_str());
    std::lock_guard lock(g_mu);
    (*g_shaders)[hash] = std::move(info);
}

// Bone registers of vertex shaders, by hash: the bN each one indexes per vertex.
constexpr uint32_t kAnalysed = 1u << 31;
std::unordered_map<uint64_t, uint32_t>* g_vertexBones = new std::unordered_map<uint64_t, uint32_t>();

void AnalyzeVertexShader(uint64_t hash) {
    uint32_t indexed = 0;
    const std::vector<uint8_t> code = PixelShaderBytecode(hash);  // Holds vertex shaders too.
    if (!code.empty()) {
        if (const auto text = dxil::Disassemble(code.data(), code.size())) indexed = rabbitfx::IndexedConstantBuffers(*text);
    }
    std::lock_guard lock(g_mu);
    (*g_vertexBones)[hash] = indexed | kAnalysed;
}

// Which of b3 and b4 the draw's vertex shader reads bones from, as bits 3 and 4.
// False while the shader is being read, or when it is not DXIL we kept.
bool VertexShaderBones(void* pso, uint32_t* indexed) {
    const std::optional<PsoInfo> info = FindPso(pso);
    if (!info || !info->vs.hash || info->vs.format != 'I') return false;
    std::lock_guard lock(g_mu);
    const auto it = g_vertexBones->find(info->vs.hash);
    if (it == g_vertexBones->end()) {
        (*g_vertexBones)[info->vs.hash] = 0;  // Pending.
        const uint64_t h = info->vs.hash;
        PostJob([h] { Guard("AnalyzeVertexShader", [&] { AnalyzeVertexShader(h); }); });
        return false;
    }
    if (!(it->second & kAnalysed)) return false;
    *indexed = it->second & ((1u << 3) | (1u << 4));
    return *indexed != 0;
}

// The analysis of the draw's pixel shader, or null while it is being made.
const rabbitfx::ShaderInfo* ShaderFor(void* pso, uint64_t* hash) {
    if (!FindPixelShaderHash(pso, hash)) return nullptr;
    std::lock_guard lock(g_mu);
    const auto it = g_shaders->find(*hash);
    if (it != g_shaders->end()) return &it->second;  // Nodes never move or go away.
    if (g_shadersPending->insert(*hash).second) {
        const uint64_t h = *hash;
        PostJob([h] { Guard("AnalyzePixelShader", [&] { AnalyzePixelShader(h); }); });
    }
    return nullptr;
}

// RabbitFX: each texture the mod gave goes in the register the matching sample reads.
void PlaceRabbitTextures(const Runtime& rt, const ModDraw& draw, int componentIndex, uint64_t game, int slots, void* pso,
                         D3D12_CPU_DESCRIPTOR_HANDLE* sources, uint32_t* taken) {
    if (!draw.HasRabbit() || !g_rabbitTextures.load(std::memory_order_relaxed)) return;
    uint64_t hash = 0;
    const rabbitfx::ShaderInfo* shader = ShaderFor(pso, &hash);
    if (!shader) return;
    rabbitfx::TextureClass classes[4];
    for (int slot = 0; slot < 4; ++slot) {
        const auto srv = descriptors::FindSrv(game, slot);
        classes[slot] = srv ? rabbitfx::Classify(srv->format, srv->width, srv->height, srv->mips) : rabbitfx::TextureClass::kOther;
    }
    bool provided[rabbitfx::kRoleCount];
    for (int role = 0; role < rabbitfx::kRoleCount; ++role) provided[role] = draw.rabbit[role] >= 0 && rt.textureViews[draw.rabbit[role]];
    for (const rabbitfx::Placement& p : rabbitfx::Place(*shader, classes, provided)) {
        if (p.slot >= slots || (*taken & (1u << p.slot))) continue;
        *taken |= 1u << p.slot;
        sources[p.slot].ptr = static_cast<SIZE_T>(rt.textureViews[draw.rabbit[p.role]]);
        const uint64_t key = (uint64_t(0xFFFD) << 40) | (uint64_t(componentIndex) << 16) | (uint64_t(p.role) << 8) | uint64_t(p.slot);
        std::lock_guard lock(g_mu);
        if ((*g_placementLogged)[&rt].insert(key).second) {
            LogInfo("%s: RabbitFX %s, component %d t%d (%s shader %016llx)", rt.object.name.c_str(), rabbitfx::RoleName(p.role),
                    componentIndex, p.slot, rabbitfx::VariantName(shader->variant), static_cast<unsigned long long>(hash));
        }
    }
}

// "this =": a slot holding a game texture whose hash a mod overrides gets the mod's.
void PlaceThisTextures(const Runtime& rt, int componentIndex, uint64_t game, int slots, D3D12_CPU_DESCRIPTOR_HANDLE* sources, uint32_t taken) {
    for (int slot = 0; slot < slots; ++slot) {
        if (taken & (1u << slot)) continue;
        const auto srv = descriptors::FindSrv(game, slot);
        uint32_t hash = 0;
        if (!srv || !srv->resource || !descriptors::FindHash(srv->resource, &hash)) continue;
        const auto it = rt.object.thisByHash.find(hash);
        if (it == rt.object.thisByHash.end() || !rt.textureViews[it->second]) continue;
        sources[slot].ptr = static_cast<SIZE_T>(rt.textureViews[it->second]);
        const uint64_t key = (uint64_t(componentIndex) << 40) | (uint64_t(it->second) << 8) | uint64_t(slot);
        std::lock_guard lock(g_mu);
        if ((*g_placementLogged)[&rt].insert(key).second) {
            LogInfo("%s: by hash %08x, component %d t%d", rt.object.name.c_str(), hash, componentIndex, slot);
        }
    }
}

// Whether a draw changes any texture. A draw that does not stays on the game's heap,
// as moving tables is only safe if every descriptor they hold can be traced.
bool ReplacesTextures(const Runtime& rt, const ModDraw& draw, uint64_t game) {
    if (!draw.textures.empty()) return true;
    if (draw.HasRabbit() && g_rabbitTextures.load(std::memory_order_relaxed)) return true;
    for (int slot = 0; slot < kTextureSlots; ++slot) {
        const auto srv = descriptors::FindSrv(game, slot);
        uint32_t hash = 0;
        if (srv && srv->resource && descriptors::FindHash(srv->resource, &hash) && rt.object.thisByHash.count(hash)) return true;
    }
    return false;
}

// Copies a draw's tables into our heap, with the mod's textures over the pixel
// shader's, and binds them. Entries come from the CPU-only descriptors the game
// copied them from, as reading its shader-visible heap is not allowed.
void BindTables(ID3D12GraphicsCommandList* list, const ListState& s, const RootBones& root, const ModDraw& draw, const Runtime& rt,
                int componentIndex, const ListFns& fns) {
    D3D12_CPU_DESCRIPTOR_HANDLE sources[kMaxTableEntries];
    UINT ones[kMaxTableEntries];
    for (int t = 0; t < root.tableCount; ++t) {
        const int param = root.tables[t].param;
        const int count = std::min(root.tables[t].count, kMaxTableEntries);
        const uint64_t game = s.rootTable[param];
        if (!game || !count) continue;
        int lost = 0;
        for (int i = 0; i < count; ++i) {
            const uint64_t source = descriptors::FindSource(game, i);
            if (!source) ++lost;
            sources[i].ptr = static_cast<SIZE_T>(source ? source : g_nullView);
            ones[i] = 1;
        }
        if (lost) {
            const uint64_t key = (uint64_t(0xFFFF) << 40) | (uint64_t(param) << 16) | (uint64_t(componentIndex) << 8);
            std::lock_guard lock(g_mu);
            if ((*g_placementLogged)[&rt].insert(key).second) {
                LogInfo("%s: component %d table p%d: %d of %d descriptors have no known source", rt.object.name.c_str(), componentIndex, param, lost, count);
            }
        }
        if (param == root.psSrvTable) {
            uint32_t taken = 0;
            for (const ModTextureBind& bind : draw.textures) {
                if (bind.slot < count && rt.textureViews[bind.texture]) sources[bind.slot].ptr = static_cast<SIZE_T>(rt.textureViews[bind.texture]);
                if (bind.slot < kTextureSlots) taken |= 1u << bind.slot;
            }
            const int slots = std::min(count, kTextureSlots);
            PlaceRabbitTextures(rt, draw, componentIndex, game, slots, s.pso, sources, &taken);
            PlaceThisTextures(rt, componentIndex, game, slots, sources, taken);
        }
        const uint32_t start = g_viewNext.fetch_add(static_cast<uint32_t>(count), std::memory_order_relaxed) % (kViewRingSize - kMaxTableEntries);
        const D3D12_CPU_DESCRIPTOR_HANDLE to{static_cast<SIZE_T>(g_viewCpu + uint64_t(start) * g_viewStep)};
        const UINT toSize = static_cast<UINT>(count);
        g_device->CopyDescriptors(1, &to, &toSize, toSize, sources, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        fns.setTable(list, param, D3D12_GPU_DESCRIPTOR_HANDLE{g_viewGpu + uint64_t(start) * g_viewStep});
    }
}

// Copies rows of a constant buffer the game wrote into an upload heap.
bool ReadRows(uint64_t va, Row* to, int rows) {
    const auto buffer = GetTracker().FindBuffer(va);
    if (!buffer || !buffer->cpu) return false;
    const uint64_t offset = va - buffer->va;
    const size_t bytes = rows * sizeof(Row);
    if (offset + bytes > buffer->size) return false;
    return ReadBytes(static_cast<const uint8_t*>(buffer->cpu) + offset, to, bytes);
}

bool IsBoneBuffer(Runtime* rt, uint64_t va) {
    if (!va) return false;
    for (int i = 0; i < rt->boneCheckCount; ++i) {
        if (rt->boneChecks[i].va == va) return rt->boneChecks[i].bones;
    }
    Row rows[kBoneProbeRows];
    const bool bones = ReadRows(va, rows, kBoneProbeRows) && LooksLikeBones(rows, kBoneProbeRows);
    if (rt->boneCheckCount < kBoneCacheSize) rt->boneChecks[rt->boneCheckCount++] = {va, bones};
    return bones;
}

// Publishes a skeleton for the GPU, at most once per frame for each remap.
// Diagnostics for merged skeletons: of a run of bones, how many are empty and how many
// are the identity (a bone at its bind pose: what a part stuck in the A-pose would get).
void CountBones(const Row* rows, int bones, int* empty, int* identity) {
    *empty = *identity = 0;
    for (int b = 0; b < bones; ++b) {
        const Row* r = rows + b * kRowsPerBone;
        bool zero = true, ident = true;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                if (r[i][j] != 0) zero = false;
                if (std::fabs(r[i][j] - (i == j ? 1.0f : 0.0f)) > 1e-3f) ident = false;
            }
        }
        *empty += zero;
        *identity += ident && !zero;
    }
}
std::map<std::pair<const void*, int>, int>* g_boneLogs = new std::map<std::pair<const void*, int>, int>();
bool BoneLogDue(const Runtime* rt, int key) {
    std::lock_guard lock(g_mu);
    int& n = (*g_boneLogs)[{rt, key}];
    return n++ < 3 || n % 2000 == 0;
}

uint64_t SkeletonVa(Runtime* rt, int slot, int remap) {
    uint64_t& va = rt->ringVa[slot][remap + 1];
    if (va) return va;
    const uint32_t index = g_ringNext.fetch_add(1, std::memory_order_relaxed) % kRingSlots;
    uint8_t* to = g_ringCpu + uint64_t(index) * kRingSlotBytes;
    if (remap < 0) {
        std::memcpy(to, rt->rows[slot], kRingSlotBytes);
    } else {
        thread_local Row remapped[kMaxMergedBones * kRowsPerBone];  // 48 KB: off the game thread's stack.
        RemapBones(rt->rows[slot], rt->remapForward.data(), rt->remapForward.size(), remap, rt->object.remapBoneCount,
                   rt->object.remapVgCount[remap], remapped);
        if (slot == 0 && BoneLogDue(rt, 1000 + remap)) {
            int empty, identity;
            const int count = std::min(rt->object.remapVgCount[remap], kMaxBonesPerDraw);
            CountBones(remapped, count, &empty, &identity);
            LogInfo("%s: remap %d gives %d bones (map stride %d): %d empty, %d at bind pose", rt->object.name.c_str(), remap, count,
                    rt->object.remapBoneCount, empty, identity);
        }
        std::memcpy(to, remapped, kRingSlotBytes);
    }
    va = g_ringVa + uint64_t(index) * kRingSlotBytes;
    return va;
}

// Mirrors CommandListMergeSkeleton and the vs-cb3 and vs-cb4 overrides. Returns
// false until a skeleton exists, as WWMI draws the original until then too.
bool PrepareBones(const ListState& s, Runtime* rt, const ModComponent& component, int componentBit, BoneBinding* out) {
    if (!rt->object.mergedSkeleton) return true;
    const RootBones root = FindRootBones(s.rootSignature);
    const uint64_t b3 = root.b3 >= 0 && root.b3 < kMaxRootParams ? s.rootCbv[root.b3] : 0;
    const uint64_t b4 = root.b4 >= 0 && root.b4 < kMaxRootParams ? s.rootCbv[root.b4] : 0;
    // The vertex shader says which buffers hold bones. Looking at the data alone can
    // mistake an object's matrix for a bone; it is only the fallback until then.
    uint32_t indexed = 0;
    const bool known = VertexShaderBones(s.pso, &indexed);

    AcquireSRWLockExclusive(&rt->skeletonLock);
    const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);
    if (rt->frame != frame) {
        rt->frame = frame;
        std::memset(rt->mergedThisFrame, 0, sizeof(rt->mergedThisFrame));
        rt->boneCheckCount = 0;
        std::memset(rt->ringVa, 0, sizeof(rt->ringVa));
    }
    const bool bones4 = known ? (indexed & (1u << 4)) && b4 : IsBoneBuffer(rt, b4);
    const bool bones3 = known ? (indexed & (1u << 3)) && b3 : IsBoneBuffer(rt, b3);
    if (bones4) {
        out->param[0] = root.b4;
        out->game[0] = b4;
        if (bones3) {
            out->param[1] = root.b3;
            out->game[1] = b3;
        }
    } else if (bones3) {
        out->param[0] = root.b3;
        out->game[0] = b3;
    }
    const bool ready = rt->hasBones[0];
    for (int slot = 0; ready && slot < kBoneSlots; ++slot) {
        if (out->param[slot] < 0) continue;
        out->mod[slot] = SkeletonVa(rt, rt->hasBones[slot] ? slot : 0, component.remap);
    }
    // Each skeleton is merged from the first draw that has it: a component's first
    // pass may bind only the current bones, and a later one the extra set as well.
    if (component.vgCount) {
        Row game[kMaxBonesPerDraw * kRowsPerBone];
        const int rows = std::min<int>(component.vgCount, kMaxBonesPerDraw) * kRowsPerBone;
        for (int slot = 0; slot < kBoneSlots; ++slot) {
            if (out->param[slot] < 0 || (rt->mergedThisFrame[slot] & (1u << componentBit))) continue;
            if (!ReadRows(out->game[slot], game, rows)) continue;
            rt->mergedThisFrame[slot] |= 1u << componentBit;
            MergeBones(game, rt->rows[slot], component.vgOffset, component.vgCount);
            if (slot == 0 && BoneLogDue(rt, componentBit)) {
                int empty, identity;
                const int count = std::min<int>(component.vgCount, kMaxBonesPerDraw);
                CountBones(game, count, &empty, &identity);
                const std::optional<PsoInfo> info = FindPso(s.pso);
                uint32_t sum = 2166136261u;  // FNV-1a of the first 8 bones: equal for parts given the same bone list.
                const uint8_t* bytes = reinterpret_cast<const uint8_t*>(game);
                for (size_t i = 0; i < sizeof(Row) * kRowsPerBone * 8; ++i) sum = (sum ^ bytes[i]) * 16777619u;
                LogInfo("%s: component %d merges %d bones at %d from b%d va=%llx (vs %016llx, frame %llu): %d empty, %d at bind pose, "
                        "first bones %08x, bone 0 t=%.3f,%.3f,%.3f",
                        rt->object.name.c_str(), componentBit, count, component.vgOffset, out->param[0] == root.b4 ? 4 : 3,
                        static_cast<unsigned long long>(out->game[slot]), static_cast<unsigned long long>(info ? info->vs.hash : 0),
                        static_cast<unsigned long long>(frame), empty, identity, sum, game[0][3], game[1][3], game[2][3]);
            }
            rt->hasBones[slot] = true;
        }
    }
    ReleaseSRWLockExclusive(&rt->skeletonLock);
    return ready;
}

// What each pixel shader texture slot holds for a mod draw: the ground truth for
// working out how mod hashes relate to what the game has bound.
void LogTextures(const ListState& s, const char* mod, UINT startIndex, UINT indexCount) {
    const RootBones root = FindRootBones(s.rootSignature);
    const uint64_t table = root.psSrvTable >= 0 && root.psSrvTable < kMaxRootParams ? s.rootTable[root.psSrvTable] : 0;
    LogInfo("texdiag %s first=%u count=%u table=%llx param=%d", mod, startIndex, indexCount, static_cast<unsigned long long>(table), root.psSrvTable);
    if (!table) return;
    for (int slot = 0; slot < kTextureSlots; ++slot) {
        const auto srv = descriptors::FindSrv(table, slot);
        if (!srv || !srv->resource) continue;
        uint32_t crcs[descriptors::kTrackedMips];
        descriptors::FindUploads(srv->resource, crcs);
        char list[9 * descriptors::kTrackedMips + 1];
        int at = 0;
        for (uint32_t crc : crcs) at += snprintf(list + at, sizeof(list) - at, "%08x,", crc);
        LogInfo("texdiag   t%d %ux%u mips=%u arr=%u fmt=%u view=%u res=%p crc=%s", slot, srv->width, srv->height, srv->mips,
                srv->arraySize, srv->format, srv->viewFormat, srv->resource, list);
    }
}

// Tells the next build where the bones are. One line per root CBV: the bone
// buffer is the one holding hundreds of non-zero rows that look like 3x4 matrices.
void LogBindings(const ListState& s, void* pso, UINT startIndex, UINT indexCount) {
    const auto psoInfo = FindPso(pso);
    LogInfo("diag draw first=%u count=%u vs=%016llx%c root=%s", startIndex, indexCount,
            psoInfo ? static_cast<unsigned long long>(psoInfo->vs.hash) : 0, psoInfo ? psoInfo->vs.format : '?',
            DescribeRootSignature(s.rootSignature).c_str());
    for (int i = 0; i < kMaxRootParams; ++i) {
        const uint64_t va = s.rootCbv[i];
        if (!va) continue;
        const auto buffer = GetTracker().FindBuffer(va);
        float rows[768][4]{};
        char text[256] = "unreadable";
        if (buffer && buffer->cpu) {
            const uint64_t offset = va - buffer->va;
            const size_t size = static_cast<size_t>(std::min<uint64_t>(sizeof(rows), buffer->size - offset));
            if (ReadBytes(static_cast<const uint8_t*>(buffer->cpu) + offset, rows, size)) {
                int nonZero = 0;
                for (const auto& row : rows) {
                    if (row[0] != 0 || row[1] != 0 || row[2] != 0 || row[3] != 0) ++nonZero;
                }
                snprintf(text, sizeof(text), "nonzero=%d/768 row0=%.3f,%.3f,%.3f,%.3f row1=%.3f,%.3f,%.3f,%.3f row2=%.3f,%.3f,%.3f,%.3f",
                         nonZero, rows[0][0], rows[0][1], rows[0][2], rows[0][3], rows[1][0], rows[1][1], rows[1][2],
                         rows[1][3], rows[2][0], rows[2][1], rows[2][2], rows[2][3]);
            }
        }
        LogInfo("diag   p%d cbv va=%llx heap=%s %s", i, static_cast<unsigned long long>(va),
                buffer ? HeapName(buffer->heap) : "untracked", text);
    }
}

}  // namespace

std::atomic<uint64_t> g_replacedDraws{0}, g_texturedDraws{0};
std::atomic<uint64_t> g_indexedDrawHits{0}, g_instancedDrawHits{0}, g_armedDraws{0};

void OnUploadHashed(ID3D12Resource* destination, uint64_t va, uint64_t size, uint32_t dataCrc) {
    const ModIndex* mods = GetModIndex();
    if (!mods) return;
    const uint32_t hash = BufferHash(dataCrc, BufferDesc11{static_cast<uint32_t>(size), 0, kBindVbSrv, 0, 0, 0});
    if (!mods->Has(hash)) return;
    RememberMesh(va, hash);
    // Never keep a device from D3D12CreateDevice: the game makes throwaway ones
    // first, and holding one alive changes how the real device behaves. A mesh
    // the game uploaded can only belong to the device it renders with.
    if (!g_device) {
        ID3D12Device* device = nullptr;
        if (FAILED(destination->GetDevice(IID_PPV_ARGS(&device)))) return;
        g_device = device;
        LogInfo("using the game's device %p", device);
    }
    // This is the render thread, and finding the runtime can mean reading the ini.
    PostJob([=] {
        Guard("ActivateMod", [&] {
            if (Runtime* rt = RuntimeForHash(hash, *mods)) {
                Activate(va, rt);
                LogInfo("mesh %08x uploaded at %llx: %s", hash, static_cast<unsigned long long>(va), rt->object.name.c_str());
            }
        });
    });
}

void OnRangeOverwritten(uint64_t va, uint64_t size) {
    const int n = std::min(g_knownMeshCount.load(std::memory_order_acquire), kKnownMeshes);
    for (int i = 0; i < n; ++i) {
        const uint64_t v = g_knownMeshes[i].va.load(std::memory_order_relaxed);
        if (v >= va && v < va + size) g_knownMeshes[i].va.store(0, std::memory_order_release);
    }
    for (auto& active : g_activeVa) {
        const uint64_t v = active.load(std::memory_order_relaxed);
        if (v >= va && v < va + size) active.store(0, std::memory_order_release);
    }
}

struct Retired {
    Runtime* rt;
    uint64_t frame;
};
std::vector<Retired>* g_retired = new std::vector<Retired>();

// Frees a mod's GPU memory. The Runtime itself stays: a command list not reset since
// may still point at it, and it is small.
void FreeRuntime(Runtime* rt) {
    for (ID3D12Pageable* p : BufferResources(*rt)) p->Release();
    for (Runtime::ModTexture& m : rt->modTextures) {
        if (m.full) m.full->Release();
        if (m.lowRes) m.lowRes->Release();
    }
    for (GpuBuffer* b : {&rt->ib, &rt->ibFlipped, &rt->colorOpaque, &rt->zeroShapeKeys}) *b = {};
    for (GpuBuffer& b : rt->vb) b = {};
    for (GpuBuffer& b : rt->remapBlend) b = {};
    for (GpuBuffer& b : rt->keyBuffers) {
        if (b.resource) b.resource->Release();
        b = {};
    }
    std::lock_guard lock(g_mu);
    for (const Runtime::ModTexture& m : rt->modTextures) {
        for (uint64_t cpu : {m.fullView, m.smallView}) {
            if (cpu) g_offlineFree->push_back(static_cast<uint32_t>((cpu - g_offlineCpu) / g_viewStep));
        }
    }
    rt->modTextures.clear();
}

IDXGIAdapter3* VramAdapter() {
    static IDXGIAdapter3* adapter = nullptr;
    static bool tried = false;
    if (tried || !g_device) return adapter;
    tried = true;
    IDXGIFactory4* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        factory->EnumAdapterByLuid(g_device->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
        factory->Release();
    }
    if (!adapter) LogError("no DXGI adapter for the game's device: VRAM budget off");
    return adapter;
}

uint64_t FixedVramCap() {
    static const uint64_t cap = [] {
        wchar_t value[32]{};
        if (!GetEnvironmentVariableW(L"WWMI12_VRAM_MB", value, 32)) return uint64_t(0);
        return uint64_t(_wtoi64(value)) << 20;
    }();
    return cap;
}

// Puts each texture's small copy in, making the copy the first time: the mips from the
// first one no bigger than kSmallTextureSize down. Textures that small already stay.
// Job thread only.
bool ScaleDown(Runtime* rt) {
    uint64_t smallBytes = 0;
    for (size_t i = 0; i < rt->modTextures.size(); ++i) {
        Runtime::ModTexture& m = rt->modTextures[i];
        if (!m.full) continue;
        if (!m.lowRes) {
            const D3D12_RESOURCE_DESC desc = m.full->GetDesc();
            UINT skip = 0;
            while (skip + 1 < desc.MipLevels && std::max<UINT64>(desc.Width >> skip, desc.Height >> skip) > kSmallTextureSize) ++skip;
            if (skip == 0) continue;
            D3D12_RESOURCE_DESC smallDesc = desc;
            smallDesc.Width = std::max<UINT64>(desc.Width >> skip, 1);
            smallDesc.Height = std::max<UINT>(desc.Height >> skip, 1);
            smallDesc.MipLevels = static_cast<UINT16>(desc.MipLevels - skip);
            // Block-compressed sizes must stay whole blocks for the copy.
            if ((smallDesc.Width % 4) || (smallDesc.Height % 4)) continue;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            ID3D12Resource* lowRes = nullptr;
            if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                         IID_PPV_ARGS(&lowRes)))) {
                continue;
            }
            const bool copied = RunCopy([&](ID3D12GraphicsCommandList* list) {
                for (UINT mip = 0; mip < smallDesc.MipLevels; ++mip) {
                    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
                    to.pResource = lowRes;
                    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    to.SubresourceIndex = mip;
                    from.pResource = m.full;
                    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    from.SubresourceIndex = mip + skip;
                    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                }
            });
            const uint64_t view = copied ? NewOfflineView() : 0;
            if (!view) {
                lowRes->Release();
                continue;
            }
            g_device->CreateShaderResourceView(lowRes, nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(view)});
            m.lowRes = lowRes;
            m.smallView = view;
            m.smallBytes = AllocationBytes(lowRes);
        }
        smallBytes += m.smallBytes;
        rt->textureViews[i].store(m.smallView, std::memory_order_release);
    }
    rt->smallTextureBytes = smallBytes;
    return smallBytes != 0;
}

void UseFullTextures(Runtime* rt) {
    for (size_t i = 0; i < rt->modTextures.size(); ++i) {
        if (rt->modTextures[i].fullView) rt->textureViews[i].store(rt->modTextures[i].fullView, std::memory_order_release);
    }
}

// Called by every draw of a mod. The draw goes ahead whatever the textures' state: at
// worst with the small copies, while the full ones come back in the background.
void WantFullTextures(Runtime* rt) {
    for (;;) {
        int state = rt->residency.load(std::memory_order_acquire);
        if (state == Runtime::kResident || state == Runtime::kScaling || state == Runtime::kRestoring) return;
        if (state == Runtime::kEvictPending) {
            // Not evicted yet: the full textures are still there.
            if (rt->residency.compare_exchange_weak(state, Runtime::kResident)) {
                UseFullTextures(rt);
                return;
            }
            continue;
        }
        if (rt->residency.compare_exchange_weak(state, Runtime::kRestoring)) {
            PostJob([rt] {
                Guard("MakeResident", [&] {
                    const std::vector<ID3D12Pageable*> textures = ScaledTextures(*rt);
                    if (!textures.empty() && FAILED(g_device->MakeResident(static_cast<UINT>(textures.size()), textures.data()))) {
                        LogError("%s: MakeResident failed", rt->object.name.c_str());
                    }
                    UseFullTextures(rt);
                    rt->residency.store(Runtime::kResident, std::memory_order_release);
                    LogInfo("%s: full textures back in VRAM", rt->object.name.c_str());
                });
            });
            return;
        }
    }
}

int ReloadMods() {
    LoadModIndex();
    const ModIndex* mods = GetModIndex();
    if (!mods) return 0;
    {
        std::lock_guard lock(g_mu);
        // The old mods stop drawing now and are freed once the GPU is surely done.
        const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);
        for (const auto& [hash, head] : *g_runtimes) {
            for (Runtime* rt = head; rt; rt = rt->next) {
                if (!rt->ready.exchange(false)) continue;
                g_retired->push_back({rt, frame});
            }
        }
        g_runtimes->clear();
        g_unmatchedLogged->clear();
        g_whyLogged->clear();
        g_diagnosed->clear();
        g_placementLogged->clear();
        g_passNumbers->clear();
        g_passCounts->clear();
        g_keyWatchCount.store(0, std::memory_order_release);
    }
    for (auto& active : g_activeVa) active.store(0, std::memory_order_release);
    std::vector<std::pair<uint64_t, uint32_t>> meshes;
    for (const CopyRecord& copy : GetTracker().Copies()) {
        if (copy.size > UINT32_MAX) continue;
        const uint32_t hash = BufferHash(copy.dataCrc, BufferDesc11{static_cast<uint32_t>(copy.size), 0, kBindVbSrv, 0, 0, 0});
        if (mods->Has(hash)) {
            meshes.emplace_back(copy.va, hash);
            RememberMesh(copy.va, hash);
        }
    }
    int matched = 0;
    for (const auto& [va, hash] : meshes) {
        if (Runtime* rt = RuntimeForHash(hash, *mods)) {
            Activate(va, rt);
            ++matched;
        }
    }
    LogInfo("mods reloaded: %d meshes already uploaded have a mod", matched);
    return matched;
}

void ManageVram(bool evictAllNow) {
    if (!g_device) return;
    const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);

    std::vector<Runtime*> freeNow;
    {
        std::lock_guard lock(g_mu);
        for (auto it = g_retired->begin(); it != g_retired->end();) {
            if (frame - it->frame >= kRetireFrames) {
                freeNow.push_back(it->rt);
                it = g_retired->erase(it);
            } else {
                ++it;
            }
        }
    }
    for (Runtime* rt : freeNow) FreeRuntime(rt);
    if (!freeNow.empty()) LogInfo("freed %zu mods from before the last reload", freeNow.size());

    const std::vector<Runtime*> runtimes = ReadyRuntimes();
    // Second step: evict the full textures of mods scaled down last time and not drawn
    // since, once the frames that may still read them are done. force: tests that have
    // waited for the GPU.
    const auto evictPending = [&](bool force) {
        for (Runtime* rt : runtimes) {
            if (rt->residency.load() != Runtime::kEvictPending || rt->lastDrawFrame.load() > rt->evictMarkFrame ||
                (frame - rt->evictMarkFrame < kEvictAfterFrames && !force)) {
                continue;
            }
            int state = Runtime::kEvictPending;
            if (!rt->residency.compare_exchange_strong(state, Runtime::kEvicted)) continue;
            const std::vector<ID3D12Pageable*> textures = ScaledTextures(*rt);
            if (!textures.empty()) g_device->Evict(static_cast<UINT>(textures.size()), textures.data());
            LogInfo("%s: textures scaled down while off screen, %llu MB of VRAM released", rt->object.name.c_str(),
                    (unsigned long long)((rt->fullTextureBytes - rt->smallTextureBytes) >> 20));
        }
    };
    evictPending(false);

    uint64_t resident = 0;
    for (Runtime* rt : runtimes) {
        const int state = rt->residency.load();
        resident += rt->bufferBytes + rt->smallTextureBytes;
        if (state != Runtime::kEvicted) resident += rt->fullTextureBytes;
    }
    uint64_t excess = 0;
    if (evictAllNow) {
        excess = ~0ull;
    } else if (const uint64_t cap = FixedVramCap()) {
        excess = resident > cap ? resident - cap : 0;
    } else if (IDXGIAdapter3* adapter = VramAdapter()) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || !info.Budget) return;
        if (info.CurrentUsage > info.Budget * kVramHigh) excess = info.CurrentUsage - static_cast<uint64_t>(info.Budget * kVramTarget);
        static uint64_t lastLogged = 0;
        if (excess && frame - lastLogged > 3600) {
            lastLogged = frame;
            LogInfo("VRAM: game uses %llu of %llu MB, mods %llu MB", (unsigned long long)(info.CurrentUsage >> 20),
                    (unsigned long long)(info.Budget >> 20), (unsigned long long)(resident >> 20));
        }
    }
    if (!excess) return;

    // First step: scale down the longest unseen mods. A draw before the next call
    // puts their full textures straight back.
    std::vector<Runtime*> idle;
    for (Runtime* rt : runtimes) {
        if (rt->residency.load() == Runtime::kResident && (evictAllNow || frame - rt->lastDrawFrame.load() >= kIdleFramesBeforeEvict)) {
            idle.push_back(rt);
        }
    }
    std::sort(idle.begin(), idle.end(), [](Runtime* a, Runtime* b) { return a->lastDrawFrame.load() < b->lastDrawFrame.load(); });
    uint64_t freed = 0;
    for (Runtime* rt : idle) {
        if (freed >= excess) break;
        int state = Runtime::kResident;
        if (!rt->residency.compare_exchange_strong(state, Runtime::kScaling)) continue;
        freed += rt->fullTextureBytes;
        rt->evictMarkFrame = frame;
        if (evictAllNow) {  // Tests: synchronously, and evicted straight away.
            const bool scaled = ScaleDown(rt);
            rt->residency.store(scaled ? Runtime::kEvictPending : Runtime::kResident);
            continue;
        }
        PostJob([rt, frame] {
            Guard("ScaleDown", [&] {
                const bool scaled = ScaleDown(rt);
                rt->evictMarkFrame = g_stats.presents.load(std::memory_order_relaxed);
                // Drawn while the copies were made: keep the full textures.
                if (!scaled || rt->lastDrawFrame.load() > frame) {
                    UseFullTextures(rt);
                    rt->residency.store(Runtime::kResident);
                } else {
                    rt->residency.store(Runtime::kEvictPending);
                }
            });
        });
    }
    if (evictAllNow) evictPending(true);
}

void RefreshTextureReport() {
    std::lock_guard lock(g_mu);
    g_diagnosed->clear();
    g_diagnosedPerMod->clear();
    g_diagnosticDraws.store(kBindingReports, std::memory_order_relaxed);
}

int CycleHiddenComponent() {
    constexpr int kComponents = 10;
    const int next = g_hiddenComponent.load() + 1;
    g_hiddenComponent.store(next >= kComponents ? -1 : next);
    g_originalPass.store(-1);
    g_variant.store(kVariantOff);
    return g_hiddenComponent.load();
}

// Writes a shader's DXIL disassembly to shaders\<hash>.txt next to the logs.
void DumpShader(uint64_t hash) {
    if (!hash) return;
    wchar_t name[64];
    swprintf(name, 64, L"\\%016llx.txt", static_cast<unsigned long long>(hash));
    const std::wstring dir = LogDir() + L"\\shaders";
    CreateDirectoryW(dir.c_str(), nullptr);
    if (GetFileAttributesW((dir + name).c_str()) != INVALID_FILE_ATTRIBUTES) return;
    const std::vector<uint8_t> code = PixelShaderBytecode(hash);
    if (code.empty()) return;
    const std::optional<std::string> text = dxil::Disassemble(code.data(), code.size());
    if (!text) return;
    std::ofstream(dir + name, std::ios::binary) << *text;
}

// Numbers each PSO a component is drawn with, logging its shaders and root
// signature and saving their disassembly, so a pass seen with the debug keys can
// be studied.
int PassNumber(const Runtime& rt, int component, void* pso, void* signature) {
    std::lock_guard lock(g_mu);
    const auto key = std::make_tuple(static_cast<const void*>(&rt), component, pso);
    const auto it = g_passNumbers->find(key);
    if (it != g_passNumbers->end()) return it->second;
    const int number = (*g_passCounts)[{&rt, component}]++;
    (*g_passNumbers)[key] = number;
    const std::optional<PsoInfo> info = FindPso(pso);
    const uint64_t vs = info ? info->vs.hash : 0, ps = info ? info->ps.hash : 0;
    LogInfo("%s: component %d pass %d is vs=%016llx ps=%016llx layout=%s root=%s", rt.object.name.c_str(), component, number,
            static_cast<unsigned long long>(vs), static_cast<unsigned long long>(ps), info ? info->inputLayout.c_str() : "?",
            DescribeRootSignature(signature).c_str());
    PostJob([vs, ps] {
        Guard("DumpShader", [&] {
            DumpShader(vs);
            DumpShader(ps);
        });
    });
    return number;
}

int CycleVariant() {
    if (g_hiddenComponent.load() < 0) return -2;
    const int next = (g_variant.load() + 1) % kVariantCount;
    g_variant.store(next);
    return next;
}

int CycleOriginalPass() {
    const int component = g_hiddenComponent.load();
    if (component < 0) return -2;
    int passes = 0;  // Of the picked component, in whichever mod has the most.
    {
        std::lock_guard lock(g_mu);
        for (const auto& [key, count] : *g_passCounts) {
            if (key.second == component) passes = std::max(passes, count);
        }
    }
    passes = std::min(passes, kMaxDebugPasses);
    // Each pass alone, then all of them, then all but each one, then hidden again.
    const int current = g_originalPass.load();
    int next;
    if (current >= kAllButPass) {
        next = current + 1 - kAllButPass >= passes ? -1 : current + 1;
    } else if (current == kAllPasses) {
        next = kAllButPass;
    } else {
        next = current + 1 >= passes ? kAllPasses : current + 1;
    }
    g_originalPass.store(next);
    return next;
}

void PollModKeys() {
    for (Runtime* rt : ReadyRuntimes()) {
        for (size_t k = 0; k < rt->object.keys.size(); ++k) {
            const bool down = (GetAsyncKeyState(rt->object.keys[k].vk) & 0x8000) != 0;
            if (down && !rt->keyDown[k]) Press(rt, k);
            rt->keyDown[k] = down;
        }
    }
}

void PressModKey(int vk) {
    for (Runtime* rt : ReadyRuntimes()) {
        for (size_t k = 0; k < rt->object.keys.size(); ++k) {
            if (rt->object.keys[k].vk == vk) Press(rt, k);
        }
    }
}

bool ToggleRabbitTextures() {
    const bool on = !g_rabbitTextures.load();
    g_rabbitTextures.store(on);
    return on;
}

bool ToggleEnabled() {
    const bool on = !g_enabled.load();
    g_enabled.store(on);
    return on;
}

void OnReset(void* list) {
    ListState* s = g_lists->Get(list);
    *s = ListState{};
}

void OnSetIndexBuffer(void* list, const D3D12_INDEX_BUFFER_VIEW* view) {
    ListState* s = g_lists->Get(list);
    if (view) {
        s->ib = {view->BufferLocation, view->SizeInBytes, static_cast<uint32_t>(view->Format)};
    } else {
        s->ib = {};
    }
}

void OnSetVertexBuffers(void* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    ListState* s = g_lists->Get(list);
    for (UINT i = 0; i < count && start + i < kMaxVb; ++i) {
        if (views) {
            s->vb[start + i] = {views[i].BufferLocation, views[i].SizeInBytes, views[i].StrideInBytes};
        } else {
            s->vb[start + i] = {};
        }
    }
    if (start == 0 && count > 0) {
        if (s->vb[0].va) MeshBound(s->vb[0].va);
        s->armed = FindRuntime(s->vb[0].va);
        if (s->armed) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) LogInfo("first bind of a mod mesh: %s", s->armed->object.name.c_str());
        }
    }
}

void OnSetPipelineState(void* list, void* pso) { g_lists->Get(list)->pso = pso; }

void OnSetRootSignature(void* list, void* signature) {
    ListState* s = g_lists->Get(list);
    if (s->rootSignature != signature) {
        s->rootSignature = signature;
        std::memset(s->rootCbv, 0, sizeof(s->rootCbv));  // D3D12 clears root arguments here too.
        std::memset(s->rootTable, 0, sizeof(s->rootTable));
    }
}

void OnSetRootCbv(void* list, UINT index, uint64_t va) {
    if (index < kMaxRootParams) g_lists->Get(list)->rootCbv[index] = va;
}

void OnSetComputeRootCbv(uint64_t va) {
    const int watches = g_keyWatchCount.load(std::memory_order_acquire);
    if (!watches || !va) return;
    const std::optional<BufferInfo> info = GetTracker().FindBuffer(va);
    constexpr uint64_t kControlBytes = shapekeys::kControlRows * 16;
    if (!info || !info->cpu || info->heap != Heap::Upload || va - info->va + kControlBytes > info->size) return;
    const uint32_t* mapped = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(info->cpu) + (va - info->va));
    uint32_t first[4];
    std::memcpy(first, mapped, sizeof(first));
    const uint32_t checksum = shapekeys::Checksum(first);
    uint32_t control[shapekeys::kControlRows * 4];
    bool read = false;
    for (int i = 0; i < watches; ++i) {
        const ShapeKeyWatch& w = g_keyWatches[i];
        if (w.checksum != checksum) continue;
        if (!read) {
            std::memcpy(control, mapped, sizeof(control));
            if (!shapekeys::LooksLikeControl(control)) return;
            read = true;
        }
        if (w.checkFirst && shapekeys::FirstEntry(control) != w.firstEntry) continue;
        StoreShapeKeyWeights(w.rt, w.batch, control);
    }
}

void OnSetHeaps(void* list, UINT count, ID3D12DescriptorHeap* const* heaps) {
    ListState* s = g_lists->Get(list);
    s->heapCount = std::min(count, 2u);
    s->samplerHeap = nullptr;
    for (UINT i = 0; i < s->heapCount; ++i) {
        s->heaps[i] = heaps[i];
        if (heaps[i] && heaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) s->samplerHeap = heaps[i];
    }
}

void OnSetRootTable(void* list, UINT index, uint64_t table) {
    if (index < kMaxRootParams) g_lists->Get(list)->rootTable[index] = table;
}

bool Armed(void* list) { return g_lists->Get(list)->armed != nullptr; }

// Once per mod, reason and detail: true when this one is new and should be logged.
bool FirstWhy(const Runtime* rt, int reason, uint32_t detail) {
    std::lock_guard lock(g_mu);
    return g_whyLogged->insert({rt, reason, detail}).second;
}

// Texture detectors: as on DX11, where a [TextureOverride] matching a texture bound in the
// mod's draw runs its "$var = N" lines, a variable is set while its texture (or mesh) is bound
// in this mod's draws, and for about a second after, as it is not bound in every pass. Forms
// change in combat (Hiyuki's ice form and back), so it must follow both ways. Streamed copies
// of the texture are recognised through the mips learned from it (texlearn.txt). When the
// variables change, the draw lists are rebuilt, as a toggle key does.
constexpr uint64_t kDetectorHoldFrames = 60;


void CheckDetectors(const ListState& s, Runtime* rt) {
    const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);
    const RootBones root = FindRootBones(s.rootSignature);
    const uint64_t table = root.psSrvTable >= 0 && root.psSrvTable < kMaxRootParams ? s.rootTable[root.psSrvTable] : 0;
    for (int slot = 0; table && slot < kTextureSlots; ++slot) {
        const auto srv = descriptors::FindSrv(table, slot);
        uint32_t hash = 0;
        if (!srv || !srv->resource || !descriptors::FindHash(srv->resource, &hash)) continue;
        const auto it = rt->detectorSeen.find(hash);
        if (it != rt->detectorSeen.end()) it->second.store(frame, std::memory_order_relaxed);
    }
    // Once a frame: what the detectors say now, against what the draw lists were built with.
    uint64_t checked = rt->detectorCheckFrame.load(std::memory_order_relaxed);
    if (checked == frame || !rt->detectorCheckFrame.compare_exchange_strong(checked, frame)) return;
    std::map<std::string, int> now;
    for (const auto& [hash, sets] : rt->object.varsByHash) {
        const auto it = rt->detectorSeen.find(hash);
        const uint64_t seen = std::max(it == rt->detectorSeen.end() ? 0 : it->second.load(std::memory_order_relaxed), MeshSeen(hash));
        if (!seen || frame - seen > kDetectorHoldFrames) continue;
        for (const auto& [name, value] : sets) now[name] = value;
    }
    std::map<std::string, int> toggles;
    {
        std::lock_guard lock(rt->toggleMu);
        // A variable no detector sets now goes back to what the ini declares (left out of the map).
        if (now == rt->detected) return;
        rt->detected = now;
        toggles = rt->toggles;
    }
    std::string list;
    for (const auto& [name, value] : now) list += " " + name + "=" + std::to_string(value);
    LogInfo("%s: texture detectors now set%s", rt->object.name.c_str(), list.empty() ? " nothing" : list.c_str());
    PostJob([rt, toggles] { Guard("ApplyToggles", [&] { ApplyToggles(rt, toggles); }); });
}

bool TryDrawMod(ID3D12GraphicsCommandList* list, ListState* s, Runtime* rt, UINT indexCount, UINT instanceCount, UINT startIndex,
                INT baseVertex, UINT startInstance, const ListFns& fns) {
    if (!rt->ready.load(std::memory_order_acquire)) {
        if (FirstWhy(rt, kNotLoaded, 0)) {
            LogInfo("%s: the game draws its mesh, but the mod is %s; the original is drawn", rt->object.name.c_str(),
                    rt->failed.load() ? "one that failed to load" : "not loaded yet");
        }
        return false;
    }

    const auto components = rt->components.load(std::memory_order_acquire);
    const ModComponent* component = FindComponent(*components, startIndex, indexCount);
    if (!component) {
        // On DX11 this draw would be left alone as well, e.g. a lower LOD.
        std::lock_guard lock(g_mu);
        if (g_unmatchedLogged->insert({startIndex, indexCount}).second) {
            LogInfo("%s: no component for first=%u count=%u", rt->object.name.c_str(), startIndex, indexCount);
        }
        return false;
    }

    const int componentIndex = static_cast<int>(component - components->data());
    rt->lastDrawFrame.store(g_stats.presents.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (!rt->detectorSeen.empty()) CheckDetectors(*s, rt);
    WantFullTextures(rt);
    int variant = kVariantOff;
    if (componentIndex == g_hiddenComponent.load(std::memory_order_relaxed)) {
        const int original = g_originalPass.load(std::memory_order_relaxed);
        const int pass = PassNumber(*rt, componentIndex, s->pso, s->rootSignature);  // Numbers and dumps every pass.
        variant = g_variant.load(std::memory_order_relaxed);
        if (variant == kVariantOff) {
            if (original < 0) return true;
            if (original == kAllPasses) return false;
            if (original >= kAllButPass) {
                if (pass != original - kAllButPass) return false;
            } else if (pass == original) {
                return false;
            }
        }
    }

    // Build the mod's bindings over a copy of the game's. Only bound slots change,
    // and a stride that differs means this pass reads a format we don't know.
    D3D12_VERTEX_BUFFER_VIEW views[kMaxVb]{};
    for (int i = 0; i < kMaxVb; ++i) {
        views[i] = {s->vb[i].va, s->vb[i].size, s->vb[i].stride};
    }
    for (int i = 0; i < kModVbSlots; ++i) {
        if (!views[i].BufferLocation || !views[i].StrideInBytes || !rt->vb[i].resource) continue;
        if (views[i].StrideInBytes != rt->object.vb[i].stride) {
            if (FirstWhy(rt, kStride, static_cast<uint32_t>(i) << 16 | views[i].StrideInBytes)) {
                LogError("%s: first=%u count=%u: slot %d stride %u, mod has %u; drawing the original", rt->object.name.c_str(), startIndex,
                         indexCount, i, views[i].StrideInBytes, rt->object.vb[i].stride);
            }
            return false;
        }
        views[i].BufferLocation = rt->vb[i].va;
        views[i].SizeInBytes = rt->vb[i].size;
    }
    BoneBinding bones;
    if (!PrepareBones(*s, rt, *component, componentIndex, &bones)) {
        // The first draw of a frame only merges; a mod that never gets past this has no bones.
        const bool found = bones.param[0] >= 0;
        if (FirstWhy(rt, kNoBones, static_cast<uint32_t>(componentIndex) << 1 | (found ? 1u : 0u))) {
            LogInfo("%s: component %d (first=%u count=%u): %s; the original is drawn", rt->object.name.c_str(), componentIndex, startIndex,
                    indexCount,
                    found ? "its merged skeleton has no bones yet (normal for the first draw of a frame, not for every one)"
                          : "no bone buffer found for this pass (neither b3 nor b4 holds bones by its vertex shader)");
        }
        return false;
    }
    if (component->remap >= 0 && views[kBlendSlot].BufferLocation && rt->remapBlend[component->remap].resource) {
        views[kBlendSlot].BufferLocation = rt->remapBlend[component->remap].va;
    }
    const bool keysInSlot6 = views[kShapeKeySlot].BufferLocation && views[kShapeKeySlot].StrideInBytes == kShapeKeyStride;
    if (keysInSlot6) {
        const GpuBuffer keys = variant == kVariantNoShapeKeys ? rt->zeroShapeKeys : CurrentShapeKeys(rt);
        views[kShapeKeySlot].BufferLocation = keys.va;
        views[kShapeKeySlot].SizeInBytes = keys.size;
    }
    // Some meshes (Hsin's gold outfit) take their shape key offsets in slot 5 instead, a
    // float3 that the vertex shader adds to the position (and to last frame's). Left as the
    // game's, the mod's vertices read the game mesh's offsets by their own ids. A per-vertex
    // buffer there (one entry per game vertex) gets the mod's keys; zeros where slot 6 has them.
    if (views[kOffsetSlot].BufferLocation && views[kOffsetSlot].StrideInBytes >= 12 && s->vb[0].stride &&
        views[kOffsetSlot].SizeInBytes / views[kOffsetSlot].StrideInBytes >= s->vb[0].size / s->vb[0].stride) {
        const GpuBuffer keys = keysInSlot6 || variant == kVariantNoShapeKeys ? rt->zeroShapeKeys : CurrentShapeKeys(rt);
        if (FirstWhy(rt, kOffsets, static_cast<uint32_t>(componentIndex) << 1 | (keysInSlot6 ? 1u : 0u))) {
            LogInfo("%s: component %d (first=%u count=%u): slot 5 is per-vertex (stride %u, %u vertices; game mesh %u), given the mod's %s",
                    rt->object.name.c_str(), componentIndex, startIndex, indexCount, views[kOffsetSlot].StrideInBytes,
                    views[kOffsetSlot].SizeInBytes / views[kOffsetSlot].StrideInBytes, s->vb[0].size / s->vb[0].stride,
                    keysInSlot6 ? "zeros (keys are in slot 6)" : "shape keys");
        }
        views[kOffsetSlot].BufferLocation = keys.va;
        views[kOffsetSlot].SizeInBytes = keys.size;
        views[kOffsetSlot].StrideInBytes = kShapeKeyStride;
    }

    // Once per PSO and component, so that every render pass gets reported.
    // Each mod has its own allowance, so one with many passes cannot use up another's.
    {
        bool isNew = false;
        {
            std::lock_guard lock(g_mu);
            int& reported = (*g_diagnosedPerMod)[rt];
            if (reported < kMaxDiagnosticDraws && g_diagnosed->insert({s->pso, startIndex}).second) {
                ++reported;
                isNew = true;
            }
        }
        if (isNew) {
            if (g_diagnosticDraws.fetch_add(1, std::memory_order_relaxed) < kBindingReports) LogBindings(*s, s->pso, startIndex, indexCount);
            LogTextures(*s, rt->object.name.c_str(), startIndex, indexCount);
            const std::optional<PsoInfo> info = FindPso(s->pso);
            const uint64_t vs = info ? info->vs.hash : 0, ps = info ? info->ps.hash : 0;
            std::string slots;
            for (int i = 0; i < kMaxVb; ++i) {
                if (!s->vb[i].va) continue;
                char one[64];
                snprintf(one, sizeof(one), " %d:%u/%u", i, s->vb[i].stride, s->vb[i].stride ? s->vb[i].size / s->vb[i].stride : s->vb[i].size);
                slots += one;
            }
            LogInfo("%s: draw first=%u count=%u vs=%016llx ps=%016llx game vb(stride/vertices)=%s layout=%s root=%s", rt->object.name.c_str(),
                    startIndex, indexCount, static_cast<unsigned long long>(vs), static_cast<unsigned long long>(ps), slots.c_str(),
                    info ? info->inputLayout.c_str() : "?", DescribeRootSignature(s->rootSignature).c_str());
            PostJob([vs, ps] {
                Guard("DumpShader", [&] {
                    DumpShader(vs);
                    DumpShader(ps);
                });
            });
        }
    }

    if (variant == kVariantOpaqueColor && rt->colorOpaque.resource && views[3].BufferLocation) views[3].BufferLocation = rt->colorOpaque.va;
    const GpuBuffer& indices = variant == kVariantFlipped && rt->ibFlipped.resource ? rt->ibFlipped : rt->ib;
    const D3D12_INDEX_BUFFER_VIEW ib{indices.va, indices.size, DXGI_FORMAT_R32_UINT};
    fns.setIb(list, &ib);
    fns.setVb(list, 0, kMaxVb, views);
    for (int i = 0; i < kBoneSlots; ++i) {
        if (bones.mod[i]) fns.setCbv(list, bones.param[i], bones.mod[i]);
    }
    const RootBones root = FindRootBones(s->rootSignature);
    const bool canSwap = g_viewHeap && s->heapCount && root.psSrvTable >= 0 && root.psSrvTable < kMaxRootParams && s->rootTable[root.psSrvTable];
    bool inModHeap = false;
    for (const ModDraw& d : component->draws) {
        if (canSwap && (inModHeap || ReplacesTextures(*rt, d, s->rootTable[root.psSrvTable]))) {
            if (!inModHeap) {
                ID3D12DescriptorHeap* heaps[2] = {g_viewHeap, s->samplerHeap};
                fns.setHeaps(list, s->samplerHeap ? 2 : 1, heaps);
                inModHeap = true;
            }
            BindTables(list, *s, root, d, *rt, componentIndex, fns);
            g_texturedDraws.fetch_add(1, std::memory_order_relaxed);
        }
        fns.draw(list, d.indexCount, instanceCount, d.firstIndex, d.baseVertex, startInstance);
    }
    if (inModHeap) {
        fns.setHeaps(list, s->heapCount, s->heaps);
        for (int t = 0; t < root.tableCount; ++t) {
            const int param = root.tables[t].param;
            if (s->rootTable[param]) fns.setTable(list, param, D3D12_GPU_DESCRIPTOR_HANDLE{s->rootTable[param]});
        }
    }
    g_replacedDraws.fetch_add(1, std::memory_order_relaxed);

    // Restore, as later draws may rely on what the game bound.
    for (int i = 0; i < kBoneSlots; ++i) {
        if (bones.mod[i]) fns.setCbv(list, bones.param[i], bones.game[i]);
    }
    const D3D12_INDEX_BUFFER_VIEW gameIb{s->ib.va, s->ib.size, static_cast<DXGI_FORMAT>(s->ib.format)};
    for (int i = 0; i < kMaxVb; ++i) {
        views[i] = {s->vb[i].va, s->vb[i].size, s->vb[i].stride};
    }
    fns.setIb(list, s->ib.va ? &gameIb : nullptr);
    fns.setVb(list, 0, kMaxVb, views);
    return true;
}


// Hash auto-update (hashfix.h): Alt+F8 turns mods off for a few frames, records one frame
// of the game's own draws, turns mods back on, and fixes mods' hashes from it.
namespace {

enum HashFixState : int { kFixIdle, kFixArming, kFixWaiting, kFixRecording, kFixAnalyzing };
std::atomic<int> g_fixState{kFixIdle};
std::atomic<uint64_t> g_fixFrame{0};
std::atomic<int> g_fixPass{0};  // 1: the first pass; 2: the one after meshes were fixed.
// Textures a mod needs that were only streamed in small: try again a few times, as they
// load once the character has been on screen a while.
constexpr int kFixRetries = 5;
constexpr uint64_t kFixRetryFrames = 120;
std::atomic<int> g_fixAttempt{0};
std::atomic<uint64_t> g_fixRetryAt{0};
constexpr uint64_t kFixWaitFrames = 4;  // Mods off this long before recording.
constexpr uint64_t kFixRecordFrames = 4;
constexpr size_t kFixMaxDraws = 60000;

struct FixTexture {
    ID3D12Resource* resource = nullptr;  // AddRef'd until the analysis is done.
    uint64_t srv = 0;                    // Our copy of its descriptor.
    std::set<uint64_t> meshes;           // vb0 addresses of the draws it is bound in.
};
struct FixDraw {
    uint64_t vb0 = 0;
    uint32_t first = 0, count = 0;
    std::vector<int> textures;
};
std::mutex g_fixMu;
std::vector<FixDraw>* g_fixDraws = new std::vector<FixDraw>();
std::vector<FixTexture>* g_fixTextures = new std::vector<FixTexture>();
std::map<ID3D12Resource*, int>* g_fixByResource = new std::map<ID3D12Resource*, int>();
std::set<std::tuple<uint64_t, uint32_t, uint32_t, uint64_t>>* g_fixSeenDraws = new std::set<std::tuple<uint64_t, uint32_t, uint32_t, uint64_t>>();

std::wstring Widen(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    w.resize(MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size())));
    return w;
}

// Backs the ini up next to itself ("<ini> <date> <time>.BAK", which no loader reads) and
// rewrites its hash lines. Returns how many changed, -1 on a file error.
int WriteHashChanges(const std::wstring& ini, const std::vector<hashfix::Change>& changes) {
    std::ifstream in(ini, std::ios::binary);
    if (!in) return -1;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const int changed = hashfix::RewriteHashes(&text, changes);
    if (!changed) return 0;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L" %04u-%02u-%02u %02u%02u%02u.BAK", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const std::wstring backup = ini + stamp;
    if (!CopyFileW(ini.c_str(), backup.c_str(), TRUE)) return -1;
    const std::wstring temporary = backup + L".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    if (out && MoveFileExW(temporary.c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return changed;
    DeleteFileW(temporary.c_str());
    return -1;
}

void ReleaseFixCapture() {
    std::lock_guard lock(g_fixMu);
    for (FixTexture& t : *g_fixTextures) {
        if (t.resource) t.resource->Release();
    }
    g_fixTextures->clear();
    g_fixDraws->clear();
    g_fixByResource->clear();
    g_fixSeenDraws->clear();
    thumbs::Forget();
}

std::string Rewritten(const std::string& file, int n) {
    return file + ": " + (n < 0 ? std::string("could not be rewritten") : std::to_string(n) + " hash lines rewritten");
}

void AnalyzeHashFix() {
    const ModIndex* mods = GetModIndex();
    std::vector<FixDraw> draws;
    std::vector<FixTexture> captured;
    {
        std::lock_guard lock(g_fixMu);
        draws = *g_fixDraws;
        captured = *g_fixTextures;
    }
    std::vector<std::string> report;
    char line[512];
    snprintf(line, sizeof(line), "hash auto-update, pass %d: %zu draws, %zu textures recorded with mods off", g_fixPass.load(), draws.size(),
             captured.size());
    report.push_back(line);
    if (!mods) report.push_back("the mods are not loaded yet");
    if (!g_device) report.push_back("no device yet");
    int written = 0;
    bool meshesChanged = false;
    bool retry = false;
    if (mods && g_device) {
        // The DX11 hash of each draw's mesh, as the upload hashing has it.
        std::map<uint64_t, uint32_t> meshHash;
        for (const FixDraw& d : draws) {
            if (meshHash.count(d.vb0)) continue;
            uint32_t h = 0;
            if (const auto copy = GetTracker().FindCopy(d.vb0); copy && copy->va == d.vb0 && copy->size <= UINT32_MAX) {
                h = BufferHash(copy->dataCrc, BufferDesc11{static_cast<uint32_t>(copy->size), 0, kBindVbSrv, 0, 0, 0});
            }
            meshHash[d.vb0] = h;
        }
        std::vector<hashfix::GameDraw> gameDraws;
        for (const FixDraw& d : draws) {
            if (meshHash[d.vb0]) gameDraws.push_back({meshHash[d.vb0], d.first, d.count, d.textures});
        }
        // Every mod mesh, from the index: components per (file, hash).
        std::map<std::pair<std::string, uint32_t>, hashfix::ModMesh> meshes;
        std::vector<uint32_t> allHashes;
        for (const auto& [hash, entries] : mods->All()) {
            allHashes.push_back(hash);
            for (const ModEntry& e : entries) {
                if (e.kind != HashKind::Vb0Component || !e.matchFirstIndex || !e.matchIndexCount) continue;
                hashfix::ModMesh& m = meshes[{e.file, hash}];
                m.file = e.file;
                m.vb0 = hash;
                m.components.push_back({*e.matchFirstIndex, *e.matchIndexCount});
            }
        }
        std::vector<hashfix::ModMesh> meshList;
        for (auto& [key, m] : meshes) meshList.push_back(m);
        const hashfix::Result meshResult = hashfix::MatchMeshes(gameDraws, meshList, allHashes);
        report.insert(report.end(), meshResult.notes.begin(), meshResult.notes.end());
        for (const auto& [file, changes] : meshResult.changes) {
            std::wstring path = mods->Dir() + L"\\" + Widen(file);
            for (auto& c : path) {
                if (c == L'/') c = L'\\';
            }
            const int n = WriteHashChanges(path, changes);
            report.push_back(Rewritten(file, n));
            if (n > 0) {
                written += n;
                meshesChanged = true;
            }
        }

        // Textures, for the mods whose mesh is drawn (a fixed mesh's textures in the next pass).
        if (!meshesChanged) {
            std::vector<hashfix::GameTexture> gameTextures(captured.size());
            std::vector<thumbs::Job> jobs;
            for (size_t i = 0; i < captured.size(); ++i) {
                const FixTexture& t = captured[i];
                hashfix::GameTexture& g = gameTextures[i];
                const D3D12_RESOURCE_DESC desc = t.resource->GetDesc();
                uint32_t crcs[descriptors::kTrackedMips];
                descriptors::FindUploads(t.resource, crcs);
                if (crcs[0]) g.hash = TextureHash11(crcs[0], static_cast<uint32_t>(desc.Width), desc.Height, desc.Format);
                g.known = g.hash && mods->Has(g.hash);
                std::set<uint32_t> owners;
                for (uint64_t va : t.meshes) owners.insert(meshHash.count(va) ? meshHash[va] : 0);
                g.shared = owners.size() > 2;  // A character's own meshes may share textures; engine ones are on many.
                if (t.srv) {
                    g.thumb = static_cast<int>(jobs.size());
                    thumbs::Job job;
                    job.srv = t.srv;
                    job.lod = thumbs::LodFor(static_cast<uint32_t>(desc.Width), desc.Height, desc.MipLevels);
                    jobs.push_back(job);
                }
            }
            std::vector<hashfix::ModMesh> drawnMods;
            std::map<std::string, std::wstring> iniOf;
            {
                std::set<uint32_t> drawnMeshes;
                for (const auto& d : gameDraws) drawnMeshes.insert(d.vb0);
                std::lock_guard lock(g_mu);
                for (const auto& [hash, head] : *g_runtimes) {
                    if (!drawnMeshes.count(hash)) continue;
                    for (Runtime* rt = head; rt; rt = rt->next) {
                        if (!rt->ready.load()) continue;
                        hashfix::ModMesh m;
                        m.file = rt->object.name;
                        m.vb0 = hash;
                        iniOf[m.file] = rt->ini;
                        for (const auto& [texHash, index] : rt->object.thisByHash) {
                            hashfix::ModTexture mt;
                            mt.hash = texHash;
                            const uint64_t view = index >= 0 && index < static_cast<int>(rt->object.textures.size()) ? rt->textureViews[index].load() : 0;
                            if (view) {
                                const Runtime::TextureShape& shape = rt->textureShapes[index];
                                const float lod = thumbs::LodFor(shape.width, shape.height, 16);
                                // The whole file, and its left half: mod authors often widen a
                                // texture to twice the game's to fit new parts on the right.
                                for (float right : {1.0f, 0.5f}) {
                                    thumbs::Job job;
                                    job.srv = view;
                                    job.rect[2] = right;
                                    job.lod = lod;
                                    mt.thumbs.push_back(static_cast<int>(jobs.size()));
                                    jobs.push_back(job);
                                }
                            }
                            m.textures.push_back(mt);
                        }
                        drawnMods.push_back(m);
                    }
                }
            }
            if (drawnMods.empty()) {
                report.push_back("no mod's mesh is drawn: no textures to check");
            } else {
                std::vector<hashfix::Thumb> thumbnails;
                if (!thumbs::Render(g_device, jobs, &thumbnails)) {
                    report.push_back("thumbnails could not be rendered: textures not checked");
                } else {
                    const hashfix::Result texResult = hashfix::MatchTextures(gameDraws, gameTextures, drawnMods, thumbnails, SeenTextureHashes());
                    report.insert(report.end(), texResult.notes.begin(), texResult.notes.end());
                    for (const auto& [file, changes] : texResult.changes) {
                        const int n = WriteHashChanges(iniOf[file], changes);
                        report.push_back(Rewritten(file, n));
                        if (n > 0) written += n;
                    }
                    if (texResult.missingLeft && texResult.unhashable && g_fixAttempt.load() < kFixRetries) {
                        retry = true;
                        report.push_back("trying again in a moment, for textures still streaming in (attempt " +
                                         std::to_string(g_fixAttempt.load() + 2) + " of " + std::to_string(kFixRetries + 1) + ")");
                    }
                }
            }
        }
    }
    ReleaseFixCapture();
    if (!written) report.push_back("nothing changed");
    FILE* f = nullptr;
    _wfopen_s(&f, (LogDir() + L"\\hashfix.log").c_str(), L"ab");
    for (const std::string& r : report) {
        LogInfo("hashfix: %s", r.c_str());
        if (f) fprintf(f, "%s\r\n", r.c_str());
    }
    if (f) {
        fprintf(f, "\r\n");
        fclose(f);
    }
    if (retry) {
        g_fixAttempt.fetch_add(1);
        g_fixRetryAt.store(g_stats.presents.load() + kFixRetryFrames);
    }
    if (written) {
        ReloadMods();
        // A mesh that was fixed has a mod now: its textures are checked in a second pass.
        if (meshesChanged && g_fixPass.load() == 1) {
            g_fixPass.store(2);
            g_fixRetryAt.store(g_stats.presents.load() + kFixWaitFrames);
        }
        MessageBeep(MB_OK);
    } else {
        MessageBeep(MB_ICONASTERISK);
    }
}

}  // namespace

void RequestHashFix(bool fromKey) {
    int expected = kFixIdle;
    if (!g_fixState.compare_exchange_strong(expected, kFixArming)) return;
    if (fromKey) {
        g_fixPass.store(1);
        g_fixAttempt.store(0);
        g_fixRetryAt.store(0);
    }
    ReleaseFixCapture();
    g_fixFrame.store(g_stats.presents.load());
    g_fixState.store(kFixWaiting);
    LogInfo("hash auto-update: mods off for a moment to see the game's own draws");
}

bool HashFixRecording() { return g_fixState.load(std::memory_order_relaxed) == kFixRecording; }

void AbortHashFix() {
    int expected = kFixRecording;
    if (!g_fixState.compare_exchange_strong(expected, kFixAnalyzing)) return;
    LogError("hash auto-update: a fault while recording the game's draws; cancelled, nothing changed");
    PostJob([] {
        Guard("HashFixAbort", [] {
            ReleaseFixCapture();
            g_fixState.store(kFixIdle);
            MessageBeep(MB_ICONHAND);
        });
    });
}

void OnPresent() {
    const int state = g_fixState.load(std::memory_order_relaxed);
    const uint64_t frame = g_stats.presents.load(std::memory_order_relaxed);
    if (state == kFixIdle) {
        uint64_t at = g_fixRetryAt.load(std::memory_order_relaxed);
        if (at && frame >= at && g_fixRetryAt.compare_exchange_strong(at, 0)) RequestHashFix(false);
        return;
    }
    if (state != kFixWaiting && state != kFixRecording) return;
    if (state == kFixWaiting && frame - g_fixFrame.load() >= kFixWaitFrames) {
        g_fixFrame.store(frame);
        g_fixState.store(kFixRecording);
    } else if (state == kFixRecording && frame - g_fixFrame.load() >= kFixRecordFrames) {
        int recording = kFixRecording;
        if (!g_fixState.compare_exchange_strong(recording, kFixAnalyzing)) return;
        PostJob([] {
            Guard("HashFix", [] { AnalyzeHashFix(); });
            g_fixState.store(kFixIdle);
        });
    }
}

void RecordHashFixDraw(void* list, UINT indexCount, UINT startIndex) {
    ListState* s = g_lists->Get(list);
    if (!s->vb[0].va) return;
    const RootBones root = FindRootBones(s->rootSignature);
    const uint64_t table = root.psSrvTable >= 0 && root.psSrvTable < kMaxRootParams ? s->rootTable[root.psSrvTable] : 0;
    std::lock_guard lock(g_fixMu);
    if (!HashFixRecording() || g_fixDraws->size() >= kFixMaxDraws || !g_fixSeenDraws->insert({s->vb[0].va, startIndex, indexCount, table}).second) return;
    FixDraw d{s->vb[0].va, startIndex, indexCount, {}};
    for (int slot = 0; table && slot < kTextureSlots; ++slot) {
        const auto srv = descriptors::FindSrv(table, slot);
        // Plain 2D views only: the thumbnail shader reads a Texture2D.
        const bool plain2d = srv && (srv->viewDimension == D3D12_SRV_DIMENSION_TEXTURE2D || (!srv->viewDimension && srv->arraySize == 1));
        if (!plain2d || !srv->resource || srv->arraySize != 1 || srv->width < 64 || srv->height < 64) continue;
        auto [it, added] = g_fixByResource->try_emplace(srv->resource, static_cast<int>(g_fixTextures->size()));
        if (added) {
            FixTexture t;
            t.resource = srv->resource;
            t.resource->AddRef();
            ID3D12Device* device = g_device;
            if (!device && SUCCEEDED(srv->resource->GetDevice(IID_PPV_ARGS(&device)))) g_device = device;  // The game's, as the resource is.
            t.srv = device ? thumbs::Keep(device, descriptors::FindSource(table, slot)) : 0;
            g_fixTextures->push_back(t);
        }
        (*g_fixTextures)[it->second].meshes.insert(s->vb[0].va);
        d.textures.push_back(it->second);
    }
    g_fixDraws->push_back(std::move(d));
}

bool TryDraw(ID3D12GraphicsCommandList* list, UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex,
             UINT startInstance, const ListFns& fns) {
    ListState* s = g_lists->Get(list);
    g_armedDraws.fetch_add(1, std::memory_order_relaxed);
    const int fix = g_fixState.load(std::memory_order_relaxed);
    if (fix == kFixWaiting || fix == kFixRecording) return false;
    if (!s->armed || !g_enabled.load(std::memory_order_relaxed) || g_failSafe.load(std::memory_order_relaxed)) return false;
    bool drawn = false;
    for (Runtime* rt = s->armed; rt; rt = rt->next) {
        drawn = TryDrawMod(list, s, rt, indexCount, instanceCount, startIndex, baseVertex, startInstance, fns) || drawn;
    }
    return drawn;
}

}  // namespace wwmi12::replace
