// Buffers by GPU virtual address range, and the hashes of uploads into them.
// UE's DX12 RHI suballocates meshes out of large pooled buffers, so "one
// ID3D11Buffer" on DX11 is a byte range here, not a resource. These ranges are
// what later milestones will use to redirect IB/VB bindings.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <map>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace wwmi12 {

enum class Heap : uint8_t { Unknown, Default, Upload, Readback, Custom };
const char* HeapName(Heap h);

struct BufferInfo {
    uint64_t va = 0;
    uint64_t size = 0;
    ID3D12Resource* resource = nullptr;  // Not owned; may dangle, never dereferenced by reports.
    Heap heap = Heap::Unknown;
    void* cpu = nullptr;  // Set once the game has mapped it.
};

// One upload-heap to default-heap copy.
struct CopyRecord {
    uint64_t va = 0;
    uint64_t size = 0;
    uint32_t dataCrc = 0;
    uint32_t count = 1;  // Times this exact range has been written.
};

class Tracker {
public:
    // Looks the resource up, registering it first if needed. Works for
    // resources whose creation we never saw (late attach, unhooked Create*).
    bool Ensure(ID3D12Resource* resource, BufferInfo* out);

    // Called for new resources: also forgets stale data in the same range.
    void OnCreated(ID3D12Resource* resource);
    void OnMapped(ID3D12Resource* resource, void* cpu);

    // True when this range is rewritten so often it is dynamic data, not a mesh.
    bool IsDynamicRange(uint64_t va, uint64_t size);
    void AddCopy(uint64_t va, uint64_t size, uint32_t dataCrc);

    std::optional<BufferInfo> FindBuffer(uint64_t va);
    std::optional<CopyRecord> FindCopy(uint64_t va);
    std::vector<CopyRecord> Copies();  // Every upload still in place, for matching new mods.

    size_t BufferCount();
    size_t CopyCount();

private:
    static bool Describe(ID3D12Resource* resource, BufferInfo* out);
    void InsertBufferLocked(const BufferInfo& info);

    std::shared_mutex mu_;
    std::map<uint64_t, BufferInfo> buffers_;
    std::map<uint64_t, CopyRecord> copies_;
};

Tracker& GetTracker();

}  // namespace wwmi12
