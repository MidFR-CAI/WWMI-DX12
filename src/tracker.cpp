#include "tracker.h"

#include <mutex>

namespace wwmi12 {
namespace {

constexpr uint32_t kDynamicAfterWrites = 16;

// Erases every entry overlapping [va, va + size).
template <class Map>
void EraseOverlaps(Map& m, uint64_t va, uint64_t size) {
    auto it = m.upper_bound(va);
    if (it != m.begin()) {
        auto prev = std::prev(it);
        if (prev->second.va + prev->second.size > va) it = prev;
    }
    while (it != m.end() && it->second.va < va + size) it = m.erase(it);
}

template <class Map>
auto FindContaining(const Map& m, uint64_t va) -> std::optional<typename Map::mapped_type> {
    auto it = m.upper_bound(va);
    if (it == m.begin()) return std::nullopt;
    --it;
    if (va >= it->second.va + it->second.size) return std::nullopt;
    return it->second;
}

}  // namespace

const char* HeapName(Heap h) {
    switch (h) {
        case Heap::Default: return "default";
        case Heap::Upload: return "upload";
        case Heap::Readback: return "readback";
        case Heap::Custom: return "custom";
        default: return "unknown";
    }
}

bool Tracker::Describe(ID3D12Resource* resource, BufferInfo* out) {
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
    out->va = resource->GetGPUVirtualAddress();
    out->size = desc.Width;
    out->resource = resource;
    D3D12_HEAP_PROPERTIES props{};
    if (SUCCEEDED(resource->GetHeapProperties(&props, nullptr))) {
        switch (props.Type) {
            case D3D12_HEAP_TYPE_DEFAULT: out->heap = Heap::Default; break;
            case D3D12_HEAP_TYPE_UPLOAD: out->heap = Heap::Upload; break;
            case D3D12_HEAP_TYPE_READBACK: out->heap = Heap::Readback; break;
            case D3D12_HEAP_TYPE_CUSTOM: out->heap = Heap::Custom; break;
            default: break;
        }
    }
    return out->va != 0;
}

void Tracker::InsertBufferLocked(const BufferInfo& info) {
    EraseOverlaps(buffers_, info.va, info.size);
    buffers_[info.va] = info;
}

bool Tracker::Ensure(ID3D12Resource* resource, BufferInfo* out) {
    if (!resource) return false;
    const uint64_t va = resource->GetGPUVirtualAddress();
    if (!va) return false;  // Textures report 0.
    {
        std::shared_lock lock(mu_);
        auto it = buffers_.find(va);
        if (it != buffers_.end() && it->second.resource == resource) {
            *out = it->second;
            return true;
        }
    }
    if (!Describe(resource, out)) return false;
    std::unique_lock lock(mu_);
    InsertBufferLocked(*out);
    return true;
}

void Tracker::OnCreated(ID3D12Resource* resource) {
    BufferInfo info;
    if (!Describe(resource, &info)) return;
    std::unique_lock lock(mu_);
    InsertBufferLocked(info);
    EraseOverlaps(copies_, info.va, info.size);
}

void Tracker::OnMapped(ID3D12Resource* resource, void* cpu) {
    const uint64_t va = resource->GetGPUVirtualAddress();
    if (!va) return;
    {
        std::shared_lock lock(mu_);
        auto it = buffers_.find(va);
        if (it == buffers_.end() || it->second.cpu == cpu) return;
    }
    std::unique_lock lock(mu_);
    auto it = buffers_.find(va);
    if (it != buffers_.end()) it->second.cpu = cpu;
}

bool Tracker::IsDynamicRange(uint64_t va, uint64_t size) {
    std::shared_lock lock(mu_);
    auto it = copies_.find(va);
    return it != copies_.end() && it->second.size == size && it->second.count >= kDynamicAfterWrites;
}

void Tracker::AddCopy(uint64_t va, uint64_t size, uint32_t dataCrc) {
    std::unique_lock lock(mu_);
    auto it = copies_.find(va);
    uint32_t count = 1;
    if (it != copies_.end() && it->second.size == size) count = it->second.count + 1;
    EraseOverlaps(copies_, va, size);
    copies_[va] = CopyRecord{va, size, dataCrc, count};
}

std::optional<BufferInfo> Tracker::FindBuffer(uint64_t va) {
    std::shared_lock lock(mu_);
    return FindContaining(buffers_, va);
}

std::optional<CopyRecord> Tracker::FindCopy(uint64_t va) {
    std::shared_lock lock(mu_);
    return FindContaining(copies_, va);
}

std::vector<CopyRecord> Tracker::Copies() {
    std::shared_lock lock(mu_);
    std::vector<CopyRecord> out;
    out.reserve(copies_.size());
    for (const auto& [va, record] : copies_) out.push_back(record);
    return out;
}

size_t Tracker::BufferCount() {
    std::shared_lock lock(mu_);
    return buffers_.size();
}

size_t Tracker::CopyCount() {
    std::shared_lock lock(mu_);
    return copies_.size();
}

Tracker& GetTracker() {
    static Tracker* t = new Tracker();
    return *t;
}

}  // namespace wwmi12
