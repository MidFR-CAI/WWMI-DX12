// Follows textures through D3D12's descriptors. UE creates SRVs in CPU-only heaps
// and copies them into a shader-visible heap just before drawing, so a bound table
// is only a GPU address. This maps it back to the SRV, and so to the resource.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <optional>

namespace wwmi12::descriptors {

struct SrvInfo {
    ID3D12Resource* resource = nullptr;  // Not owned.
    uint32_t width = 0, height = 0, mips = 0, arraySize = 0, format = 0, viewFormat = 0;
    uint32_t viewDimension = 0;  // D3D12_SRV_DIMENSION; 0 when the view had no desc (the resource's own: 2D here).
};

constexpr int kTrackedMips = 14;

void OnCreateHeap(ID3D12DescriptorHeap* heap);

// While one is alive on a thread, heaps it creates are ours, not the game's: not tracked.
struct OwnHeaps {
    OwnHeaps();
    ~OwnHeaps();
};
void OnCreateSrv(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, uint64_t cpuHandle);
void OnCopy(uint64_t dstCpu, uint64_t srcCpu, uint32_t count);
// Other views written over a slot: it holds no texture any more.
void OnCreateCbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, uint64_t cpuHandle);
void OnCreateUav(ID3D12Resource* resource, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, uint64_t cpuHandle);

// The SRV behind one slot of a bound table.
std::optional<SrvInfo> FindSrv(uint64_t tableGpu, int slot);

// The CPU-only descriptor a table entry was copied from, or 0.
uint64_t FindSource(uint64_t tableGpu, int slot);

// A resource's 3DMigoto hash, found when its pixels were uploaded.
void RecordHash(void* resource, uint32_t hash);
bool FindHash(void* resource, uint32_t* hash);
void OnResourceCreated(void* resource);  // The address may be a reused one.

void RecordUpload(ID3D12Resource* resource, uint32_t subresource, uint32_t crc);
// crcs: kTrackedMips values, 0 where nothing was seen.
void FindUploads(ID3D12Resource* resource, uint32_t* crcs);

}  // namespace wwmi12::descriptors
