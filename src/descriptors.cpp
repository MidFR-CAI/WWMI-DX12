#include "descriptors.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <unordered_map>

#include "common.h"

namespace wwmi12::descriptors {
namespace {

constexpr int kMaxHeaps = 16;

// Shader-visible heaps. Copies into these happen for almost every draw, so each
// descriptor's source is a plain array entry and the heap list is append-only.
//
// The game reuses its CPU-only descriptors for other views, so what a visible slot holds
// is taken when it is written, not looked up later: each slot keeps a copy of the view's
// info. Looked up later, a slot named whatever its source descriptor had become since:
// other textures, and freed ones. (The shadow fields stay unused: see OnCreateHeap.)
struct Heap {
    uint64_t cpu, gpu;
    uint32_t count, step;
    std::atomic<uint64_t>* source;  // Nonzero: written, by a copy or a view created in place.
    SrvInfo* info;                  // What the slot held when written.
    uint64_t shadow;                // CPU handle of the shadow heap's start; 0 if none.
};
ID3D12Device* g_device = nullptr;
thread_local int t_ownHeaps = 0;
// Shadow heaps' ranges: views we write there come back through the hooks, and are skipped.
struct Range {
    uint64_t begin, end;
};
Range g_shadows[16];
std::atomic<int> g_shadowCount{0};

bool InShadow(uint64_t cpu) {
    const int n = g_shadowCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (cpu >= g_shadows[i].begin && cpu < g_shadows[i].end) return true;
    }
    return false;
}
Heap g_heaps[kMaxHeaps];
std::atomic<int> g_heapCount{0};

SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, SrvInfo>* g_srvs = new std::unordered_map<uint64_t, SrvInfo>();
using Uploads = std::array<uint32_t, kTrackedMips>;
std::unordered_map<void*, Uploads>* g_uploads = new std::unordered_map<void*, Uploads>();
std::unordered_map<void*, uint32_t>* g_hashes = new std::unordered_map<void*, uint32_t>();

// The visible heap a CPU handle is in, or null.
const Heap* VisibleHeap(uint64_t cpu) {
    const int heaps = g_heapCount.load(std::memory_order_acquire);
    for (int h = 0; h < heaps; ++h) {
        const Heap& heap = g_heaps[h];
        if (cpu >= heap.cpu && cpu < heap.cpu + uint64_t(heap.count) * heap.step) return &heap;
    }
    return nullptr;
}

}  // namespace

OwnHeaps::OwnHeaps() { ++t_ownHeaps; }
OwnHeaps::~OwnHeaps() { --t_ownHeaps; }

void OnCreateHeap(ID3D12DescriptorHeap* heap) {
    if (t_ownHeaps) return;
    const D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
    if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return;
    const int n = g_heapCount.load();
    if (n == kMaxHeaps) {
        LogError("too many shader-visible descriptor heaps");
        return;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(heap->GetDevice(IID_PPV_ARGS(&device)))) return;
    // No shadow heap: with one, tables rebuilt for mod draws came out black in game (not in
    // the smoke test), so they are rebuilt from the game's own sources, as before.
    ID3D12DescriptorHeap* shadow = nullptr;
    if (shadow) {
        const int s = g_shadowCount.load();
        if (s < 16) {
            const uint64_t begin = shadow->GetCPUDescriptorHandleForHeapStart().ptr;
            g_shadows[s] = {begin, begin + uint64_t(desc.NumDescriptors) * device->GetDescriptorHandleIncrementSize(desc.Type)};
            g_shadowCount.store(s + 1, std::memory_order_release);
        }
    }
    g_heaps[n] = {heap->GetCPUDescriptorHandleForHeapStart().ptr, heap->GetGPUDescriptorHandleForHeapStart().ptr, desc.NumDescriptors,
                  device->GetDescriptorHandleIncrementSize(desc.Type), new std::atomic<uint64_t>[desc.NumDescriptors](),
                  new SrvInfo[desc.NumDescriptors](), shadow ? shadow->GetCPUDescriptorHandleForHeapStart().ptr : 0};
    if (!g_device) g_device = device;  // Kept: the game's device lives as long as the game.
    else device->Release();
    g_heapCount.store(n + 1, std::memory_order_release);
    LogInfo("shader-visible heap %d: %u descriptors", n, desc.NumDescriptors);
}

void OnCreateSrv(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, uint64_t cpuHandle) {
    if (InShadow(cpuHandle)) return;
    SrvInfo info;  // Empty for anything but a 2D texture: the slot no longer holds the old one.
    if (resource) {
        const D3D12_RESOURCE_DESC r = resource->GetDesc();
        if (r.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            info = {resource, static_cast<uint32_t>(r.Width), r.Height, r.MipLevels, r.DepthOrArraySize, static_cast<uint32_t>(r.Format),
                    desc ? static_cast<uint32_t>(desc->Format) : 0, desc ? static_cast<uint32_t>(desc->ViewDimension) : 0u};
        }
    }
    AcquireSRWLockExclusive(&g_lock);
    (*g_srvs)[cpuHandle] = info;
    ReleaseSRWLockExclusive(&g_lock);
    // A view written straight into a visible heap: its info, and the same view in the shadow.
    if (const Heap* heap = VisibleHeap(cpuHandle)) {
        const uint64_t i = (cpuHandle - heap->cpu) / heap->step;
        heap->info[i] = info;
        heap->source[i].store(cpuHandle, std::memory_order_relaxed);
        if (heap->shadow && g_device) {
            g_device->CreateShaderResourceView(resource, desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap->shadow + i * heap->step)});
        }
    }
}

void OnCreateCbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, uint64_t cpuHandle) {
    if (InShadow(cpuHandle)) return;
    AcquireSRWLockExclusive(&g_lock);
    (*g_srvs)[cpuHandle] = SrvInfo{};
    ReleaseSRWLockExclusive(&g_lock);
    if (const Heap* heap = VisibleHeap(cpuHandle)) {
        const uint64_t i = (cpuHandle - heap->cpu) / heap->step;
        heap->info[i] = SrvInfo{};
        heap->source[i].store(cpuHandle, std::memory_order_relaxed);
        if (heap->shadow && g_device) g_device->CreateConstantBufferView(desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap->shadow + i * heap->step)});
    }
}

void OnCreateUav(ID3D12Resource* resource, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, uint64_t cpuHandle) {
    if (InShadow(cpuHandle)) return;
    AcquireSRWLockExclusive(&g_lock);
    (*g_srvs)[cpuHandle] = SrvInfo{};
    ReleaseSRWLockExclusive(&g_lock);
    if (const Heap* heap = VisibleHeap(cpuHandle)) {
        const uint64_t i = (cpuHandle - heap->cpu) / heap->step;
        heap->info[i] = SrvInfo{};
        heap->source[i].store(cpuHandle, std::memory_order_relaxed);
        if (heap->shadow && g_device) {
            g_device->CreateUnorderedAccessView(resource, counter, desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap->shadow + i * heap->step)});
        }
    }
}

void OnCopy(uint64_t dstCpu, uint64_t srcCpu, uint32_t count) {
    const Heap* heap = VisibleHeap(dstCpu);
    if (!heap) return;
    const uint64_t first = (dstCpu - heap->cpu) / heap->step;
    const uint64_t n = std::min<uint64_t>(count, heap->count - first);
    {
        AcquireSRWLockShared(&g_lock);
        for (uint64_t i = 0; i < n; ++i) {
            const uint64_t source = srcCpu + i * heap->step;
            heap->source[first + i].store(source, std::memory_order_relaxed);
            const auto it = g_srvs->find(source);
            heap->info[first + i] = it == g_srvs->end() ? SrvInfo{} : it->second;
        }
        ReleaseSRWLockShared(&g_lock);
    }
    // The descriptors themselves, while the source still holds them. Sources in a visible
    // heap (which D3D12 does not let a copy read) never come here.
    if (heap->shadow && g_device && n && !VisibleHeap(srcCpu)) {
        g_device->CopyDescriptorsSimple(static_cast<UINT>(n), D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap->shadow + first * heap->step)},
                                        D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(srcCpu)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
}

std::optional<SrvInfo> FindSrv(uint64_t tableGpu, int slot) {
    const int heaps = g_heapCount.load(std::memory_order_acquire);
    for (int h = 0; h < heaps; ++h) {
        const Heap& heap = g_heaps[h];
        if (tableGpu < heap.gpu || tableGpu >= heap.gpu + uint64_t(heap.count) * heap.step) continue;
        const uint64_t index = (tableGpu - heap.gpu) / heap.step + slot;
        if (index >= heap.count || !heap.source[index].load(std::memory_order_relaxed)) return std::nullopt;
        return heap.info[index];
    }
    return std::nullopt;
}

uint64_t FindSource(uint64_t tableGpu, int slot) {
    const int heaps = g_heapCount.load(std::memory_order_acquire);
    for (int h = 0; h < heaps; ++h) {
        const Heap& heap = g_heaps[h];
        if (tableGpu < heap.gpu || tableGpu >= heap.gpu + uint64_t(heap.count) * heap.step) continue;
        const uint64_t index = (tableGpu - heap.gpu) / heap.step + slot;
        if (index >= heap.count || !heap.source[index].load(std::memory_order_relaxed)) return 0;
        return heap.source[index].load(std::memory_order_relaxed);
    }
    return 0;
}

void RecordHash(void* resource, uint32_t hash) {
    AcquireSRWLockExclusive(&g_lock);
    (*g_hashes)[resource] = hash;
    ReleaseSRWLockExclusive(&g_lock);
}

bool FindHash(void* resource, uint32_t* hash) {
    AcquireSRWLockShared(&g_lock);
    const auto it = g_hashes->find(resource);
    const bool found = it != g_hashes->end();
    if (found) *hash = it->second;
    ReleaseSRWLockShared(&g_lock);
    return found;
}

void OnResourceCreated(void* resource) {
    AcquireSRWLockExclusive(&g_lock);
    g_hashes->erase(resource);
    g_uploads->erase(resource);
    ReleaseSRWLockExclusive(&g_lock);
}

void RecordUpload(ID3D12Resource* resource, uint32_t subresource, uint32_t crc) {
    if (subresource >= kTrackedMips) return;
    AcquireSRWLockExclusive(&g_lock);
    (*g_uploads)[resource][subresource] = crc;
    ReleaseSRWLockExclusive(&g_lock);
}

void FindUploads(ID3D12Resource* resource, uint32_t* crcs) {
    AcquireSRWLockShared(&g_lock);
    const auto it = g_uploads->find(resource);
    for (int i = 0; i < kTrackedMips; ++i) crcs[i] = it == g_uploads->end() ? 0 : it->second[i];
    ReleaseSRWLockShared(&g_lock);
}

}  // namespace wwmi12::descriptors
