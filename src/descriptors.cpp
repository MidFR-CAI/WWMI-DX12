#include "descriptors.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <unordered_map>

#include "common.h"

namespace wwmi12::descriptors {
namespace {

constexpr int kMaxHeaps = 16;

// Shader-visible heaps. Copies into these happen for almost every draw, so each
// descriptor's source is a plain array entry and the heap list is append-only.
struct Heap {
    uint64_t cpu, gpu;
    uint32_t count, step;
    std::atomic<uint64_t>* source;
};
Heap g_heaps[kMaxHeaps];
std::atomic<int> g_heapCount{0};

SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, SrvInfo>* g_srvs = new std::unordered_map<uint64_t, SrvInfo>();
using Uploads = std::array<uint32_t, kTrackedMips>;
std::unordered_map<void*, Uploads>* g_uploads = new std::unordered_map<void*, Uploads>();
std::unordered_map<void*, uint32_t>* g_hashes = new std::unordered_map<void*, uint32_t>();

}  // namespace

void OnCreateHeap(ID3D12DescriptorHeap* heap) {
    const D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
    if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return;
    const int n = g_heapCount.load();
    if (n == kMaxHeaps) {
        LogError("too many shader-visible descriptor heaps");
        return;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(heap->GetDevice(IID_PPV_ARGS(&device)))) return;
    g_heaps[n] = {heap->GetCPUDescriptorHandleForHeapStart().ptr, heap->GetGPUDescriptorHandleForHeapStart().ptr, desc.NumDescriptors,
                  device->GetDescriptorHandleIncrementSize(desc.Type), new std::atomic<uint64_t>[desc.NumDescriptors]()};
    device->Release();
    g_heapCount.store(n + 1, std::memory_order_release);
    LogInfo("shader-visible heap %d: %u descriptors", n, desc.NumDescriptors);
}

void OnCreateSrv(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, uint64_t cpuHandle) {
    SrvInfo info;
    if (resource) {
        const D3D12_RESOURCE_DESC r = resource->GetDesc();
        if (r.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
        info = {resource, static_cast<uint32_t>(r.Width), r.Height, r.MipLevels, r.DepthOrArraySize, static_cast<uint32_t>(r.Format),
                desc ? static_cast<uint32_t>(desc->Format) : 0, desc ? static_cast<uint32_t>(desc->ViewDimension) : 0u};
    }
    AcquireSRWLockExclusive(&g_lock);
    (*g_srvs)[cpuHandle] = info;
    ReleaseSRWLockExclusive(&g_lock);
    OnCopy(cpuHandle, cpuHandle, 1);  // A view written straight into a visible heap.
}

void OnCopy(uint64_t dstCpu, uint64_t srcCpu, uint32_t count) {
    const int heaps = g_heapCount.load(std::memory_order_acquire);
    for (int h = 0; h < heaps; ++h) {
        const Heap& heap = g_heaps[h];
        if (dstCpu < heap.cpu || dstCpu >= heap.cpu + uint64_t(heap.count) * heap.step) continue;
        const uint64_t first = (dstCpu - heap.cpu) / heap.step;
        for (uint64_t i = 0; i < count && first + i < heap.count; ++i) {
            heap.source[first + i].store(srcCpu + i * heap.step, std::memory_order_relaxed);
        }
        return;
    }
}

std::optional<SrvInfo> FindSrv(uint64_t tableGpu, int slot) {
    const int heaps = g_heapCount.load(std::memory_order_acquire);
    for (int h = 0; h < heaps; ++h) {
        const Heap& heap = g_heaps[h];
        if (tableGpu < heap.gpu || tableGpu >= heap.gpu + uint64_t(heap.count) * heap.step) continue;
        const uint64_t index = (tableGpu - heap.gpu) / heap.step + slot;
        if (index >= heap.count) return std::nullopt;
        const uint64_t source = heap.source[index].load(std::memory_order_relaxed);
        AcquireSRWLockShared(&g_lock);
        const auto it = g_srvs->find(source);
        std::optional<SrvInfo> found;
        if (it != g_srvs->end()) found = it->second;
        ReleaseSRWLockShared(&g_lock);
        return found;
    }
    return std::nullopt;
}

uint64_t FindSource(uint64_t tableGpu, int slot) {
    const int heaps = g_heapCount.load(std::memory_order_acquire);
    for (int h = 0; h < heaps; ++h) {
        const Heap& heap = g_heaps[h];
        if (tableGpu < heap.gpu || tableGpu >= heap.gpu + uint64_t(heap.count) * heap.step) continue;
        const uint64_t index = (tableGpu - heap.gpu) / heap.step + slot;
        return index < heap.count ? heap.source[index].load(std::memory_order_relaxed) : 0;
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
