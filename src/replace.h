// Milestone 2: draws a mod's mesh instead of a matched game mesh.
//
//   upload hashed -> hash is a mod's vb0 -> load the mod's buffers (job thread)
//   vb0 bound at that address -> list is armed
//   DrawIndexedInstanced on an armed list, matching a component -> mod draws
//
// A mesh is identified when it is uploaded, so binding it costs only an address
// compare and no hashing happens at draw time.
#pragma once
#include <d3d12.h>

#include <atomic>
#include <cstdint>

namespace wwmi12::replace {

extern std::atomic<uint64_t> g_replacedDraws, g_texturedDraws;
extern std::atomic<uint64_t> g_indexedDrawHits, g_instancedDrawHits, g_armedDraws;

// destination: the game buffer written, which also tells us the game's real device.
void OnUploadHashed(ID3D12Resource* destination, uint64_t va, uint64_t size, uint32_t dataCrc);
void OnRangeOverwritten(uint64_t va, uint64_t size);

bool ToggleEnabled();  // Returns the new state.

// Reads the Mods folder again and rebuilds every mod, matching the meshes the game
// has already uploaded. Old mods are left in memory, as the GPU may still use them.
// Job thread only. Returns how many on-screen meshes have a mod.
int ReloadMods();

// Keeps mod data in VRAM within budget: mods whose characters have been off screen
// for a while are evicted when the game nears its VRAM budget (or, with
// WWMI12_VRAM_MB set, when mods pass that size), and made resident again when drawn.
// Also frees mods left over from a reload. Call every few seconds; evictAllNow is for
// tests that have waited for the GPU.
void ManageVram(bool evictAllNow = false);

// Mods' [Key*] sections: polled from the input thread. PressModKey acts as one press.
void PollModKeys();
void PressModKey(int vk);
int CycleHiddenComponent();  // Debug: which component of each mod to hide, -1 for none.
int CycleOriginalPass();
// Debug: draw the hidden component with one change: 1 no shape keys, 2 triangles
// turned round, 3 opaque vertex colours, 0 back to hidden. -2: no component picked.
int CycleVariant();     // Debug: draw only that pass of the hidden component with the game mesh.
bool ToggleRabbitTextures();  // Same; for comparing RabbitFX textures with the game's.

// Logs the texture slots of mod draws again. Textures stream in after a draw is
// first seen, so a single report would only ever show their lowest mips.
void RefreshTextureReport();

// Hash auto-update (hashfix.h). RequestHashFix: Alt+F8; fromKey is false for the second
// pass it starts itself after fixing meshes. OnPresent: every Present. While
// HashFixRecording, every indexed draw goes to RecordHashFixDraw.
void RequestHashFix(bool fromKey = true);
void OnPresent();
bool HashFixRecording();
void AbortHashFix();  // After a fault while recording: mods back on, nothing analysed.
void RecordHashFixDraw(void* list, UINT indexCount, UINT startIndex);

// Always called, so that a replaced draw can put the game's bindings back.
void OnReset(void* list);
void OnSetIndexBuffer(void* list, const D3D12_INDEX_BUFFER_VIEW* view);
void OnSetVertexBuffers(void* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views);
void OnSetPipelineState(void* list, void* pso);
void OnSetRootSignature(void* list, void* signature);
void OnSetRootCbv(void* list, UINT index, uint64_t va);
void OnSetComputeRootCbv(uint64_t va);  // Looks for the game's shape key weights.
void OnSetRootTable(void* list, UINT index, uint64_t table);
void OnSetHeaps(void* list, UINT count, ID3D12DescriptorHeap* const* heaps);

// The game's own functions, reached through the hook trampolines.
using SetIbFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
using SetVbFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using SetCbvFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using SetTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
struct ListFns {
    SetIbFn setIb;
    SetVbFn setVb;
    DrawFn draw;
    SetCbvFn setCbv;
    SetTableFn setTable;
    SetHeapsFn setHeaps;
};

bool Armed(void* list);

// Returns true when it handled the draw, and the game's draw must be skipped.
bool TryDraw(ID3D12GraphicsCommandList* list, UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex,
             UINT startInstance, const ListFns& fns);

}  // namespace wwmi12::replace
