// One-frame capture. DX12 records draws into command lists, possibly on several
// threads and possibly out of order, so draws are buffered per list and only
// become part of the frame, in submission order, at ExecuteCommandLists.
//
//   F10 -> armed -> Present A -> warming -> Present B -> live -> Present C -> report
//
// Recording starts at A but only submissions between B and C are kept, so every
// reported list was Reset while recording was on and has complete binding state.
#pragma once
#include <d3d12.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace wwmi12 {

constexpr int kMaxVb = 8;

struct IbView {
    uint64_t va = 0;
    uint32_t size = 0;
    uint32_t format = 0;
};

struct VbView {
    uint64_t va = 0;
    uint32_t size = 0;
    uint32_t stride = 0;
};

struct DrawEvent {
    uint32_t indexCount, instanceCount, startIndex;
    int32_t baseVertex;
    uint32_t startInstance;
    uint32_t submission;
    void* pso;
    IbView ib;
    VbView vb[kMaxVb];
};

// Other draw kinds, reported so that a mesh missing from the log can be explained.
struct FrameCounters {
    uint64_t drawInstanced = 0;
    uint64_t executeIndirect = 0;
    uint64_t submissions = 0;
    uint64_t listsNotTracked = 0;
};

namespace capture {

extern std::atomic<bool> g_recording;

void Request();
bool Idle();

void OnPresent();
void OnExecute(UINT count, ID3D12CommandList* const* lists);

// Only called while g_recording is set.
void OnReset(void* list, void* pso);
void OnSetPipelineState(void* list, void* pso);
void OnSetIndexBuffer(void* list, const D3D12_INDEX_BUFFER_VIEW* view);
void OnSetVertexBuffers(void* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views);
void OnDrawIndexed(void* list, UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance);
void OnDrawInstanced();
void OnExecuteIndirect();

}  // namespace capture
}  // namespace wwmi12
