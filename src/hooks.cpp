#include "hooks.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <mutex>

#include "capture.h"
#include "common.h"
#include "descriptors.h"
#include "hash.h"
#include "pso.h"
#include "modindex.h"
#include "replace.h"
#include "report.h"
#include "tracker.h"
#include "vtidx.h"

namespace wwmi12 {
namespace {

constexpr uint64_t kMinHashedCopy = 256;
constexpr uint64_t kMaxHashedCopy = 1ull << 30;

std::mutex g_hookMu;  // MinHook's API is not thread safe.

// One hooked method. D3D12 uses different classes for direct, compute and copy
// lists, which may give the same method different code addresses. Each address
// gets its own trampoline here, and the object's vtable picks the right one.
struct Slot {
    static constexpr int kMax = 8;
    std::atomic<int> count{0};
    void* target[kMax]{};
    void* trampoline[kMax]{};

    void* Get(void* self, int index) const {
        void* t = (*static_cast<void***>(self))[index];
        const int n = count.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i) {
            if (target[i] == t) return trampoline[i];
        }
        return trampoline[0];
    }
};

template <class Fn>
Fn Orig(const Slot& slot, void* self, int index) {
    return reinterpret_cast<Fn>(slot.Get(self, index));
}

void Install(void* object, int index, Slot& slot, void* detour, const char* name) {
    std::lock_guard lock(g_hookMu);
    void* target = (*static_cast<void***>(object))[index];
    const int n = slot.count.load();
    for (int i = 0; i < n; ++i) {
        if (slot.target[i] == target) return;
    }
    if (n == Slot::kMax) {
        LogError("hook %s: too many targets", name);
        return;
    }
    void* trampoline = nullptr;
    MH_STATUS status = MH_CreateHook(target, detour, &trampoline);
    if (status != MH_OK) {
        LogError("hook %s at %p: %s", name, target, MH_StatusToString(status));
        return;
    }
    slot.target[n] = target;
    slot.trampoline[n] = trampoline;
    slot.count.store(n + 1, std::memory_order_release);
    status = MH_EnableHook(target);
    if (status != MH_OK) {
        LogError("enable %s: %s", name, MH_StatusToString(status));
        return;
    }
    LogInfo("hooked %s #%d at %p", name, n, target);
}

Slot s_CreateCommandQueue, s_CreateCommandList, s_CreateCommandList1, s_CreateCommittedResource, s_CreatePlacedResource,
    s_CreateCommittedResource1, s_CreateCommittedResource2, s_CreatePlacedResource1, s_CreateGraphicsPso, s_CreateComputePso,
    s_CreatePso, s_LoadGraphicsPipeline, s_LoadComputePipeline, s_LoadPipeline, s_Map, s_Reset, s_CopyBufferRegion, s_CopyResource, s_CopyTextureRegion, s_IASetIndexBuffer, s_IASetVertexBuffers,
    s_DrawIndexedInstanced, s_DrawInstanced, s_SetPipelineState, s_ExecuteIndirect, s_ExecuteCommandLists, s_Present,
    s_Present1, s_CreateRootSignature, s_SetGraphicsRootSignature, s_SetGraphicsRootCbv, s_SetComputeRootCbv, s_SetGraphicsRootTable, s_SetDescriptorHeaps,
    s_CreateDescriptorHeap, s_CreateShaderResourceView, s_CopyDescriptors, s_CopyDescriptorsSimple;

using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
D3D12CreateDeviceFn g_origCreateDevice = nullptr;
std::atomic<bool> g_deviceHooked{false};

void HookList(ID3D12GraphicsCommandList* list);
void HookQueue(ID3D12CommandQueue* queue);

// --- Buffer uploads ---------------------------------------------------------

bool HashMapped(const void* data, uint64_t size, uint32_t* crc) noexcept {
    __try {
        *crc = Crc32cWriteCombined(0, data, static_cast<size_t>(size));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnCopy(ID3D12Resource* dst, uint64_t dstOffset, ID3D12Resource* src, uint64_t srcOffset, uint64_t size) {
    g_stats.copies.fetch_add(1, std::memory_order_relaxed);
    auto& tracker = GetTracker();
    BufferInfo d, s;
    if (!tracker.Ensure(dst, &d) || !tracker.Ensure(src, &s)) return;
    if (size == UINT64_MAX) size = d.size;  // CopyResource
    if (size < kMinHashedCopy || size > kMaxHashedCopy) return;
    if (d.heap != Heap::Default || s.heap != Heap::Upload) {
        g_stats.copiesOtherHeap.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t dstVa = d.va + dstOffset;
    if (tracker.IsDynamicRange(dstVa, size)) {
        g_stats.copiesSkippedDynamic.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Map nests and is free-threaded; upload heaps stay mapped at the same address.
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (FAILED(src->Map(0, &noRead, &mapped)) || !mapped) return;
    uint32_t crc = 0;
    const bool ok = HashMapped(static_cast<const uint8_t*>(mapped) + srcOffset, size, &crc);
    src->Unmap(0, &noRead);
    if (!ok) {
        LogError("read fault hashing %llu bytes", static_cast<unsigned long long>(size));
        return;
    }
    replace::OnRangeOverwritten(dstVa, size);
    tracker.AddCopy(dstVa, size, crc);
    replace::OnUploadHashed(dst, dstVa, size, crc);
    g_stats.copiesHashed.fetch_add(1, std::memory_order_relaxed);
    g_stats.bytesHashed.fetch_add(size, std::memory_order_relaxed);
}

void STDMETHODCALLTYPE Hk_CopyBufferRegion(ID3D12GraphicsCommandList* self, ID3D12Resource* dst, UINT64 dstOffset,
                                           ID3D12Resource* src, UINT64 srcOffset, UINT64 size) {
    Guard("CopyBufferRegion", [&] { OnCopy(dst, dstOffset, src, srcOffset, size); });
    Orig<decltype(&Hk_CopyBufferRegion)>(s_CopyBufferRegion, self, vt::ListCopyBufferRegion)(self, dst, dstOffset, src, srcOffset, size);
}

void STDMETHODCALLTYPE Hk_CopyResource(ID3D12GraphicsCommandList* self, ID3D12Resource* dst, ID3D12Resource* src) {
    Guard("CopyResource", [&] { OnCopy(dst, 0, src, 0, UINT64_MAX); });
    Orig<decltype(&Hk_CopyResource)>(s_CopyResource, self, vt::ListCopyResource)(self, dst, src);
}

// Bytes per 4x4 block for block-compressed formats, else 0.
uint32_t BlockBytes(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
            return 8;
        case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
            return 16;
        default:
            return 0;
    }
}

// The typeless and sRGB siblings of a BC format sit next to it in the enum.
void FormatFamily(uint32_t format, uint32_t out[3]) {
    const uint32_t bc7 = DXGI_FORMAT_BC7_TYPELESS;
    uint32_t base = format;
    if (format >= bc7 && format <= bc7 + 2) base = bc7;
    if (format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC3_UNORM_SRGB) base = DXGI_FORMAT_BC1_TYPELESS + (format - DXGI_FORMAT_BC1_TYPELESS) / 3 * 3;
    if (format >= DXGI_FORMAT_BC4_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) base = DXGI_FORMAT_BC4_TYPELESS + (format - DXGI_FORMAT_BC4_TYPELESS) / 3 * 3;
    if (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC6H_SF16) base = DXGI_FORMAT_BC6H_TYPELESS;
    out[0] = base;
    out[1] = base + 1;
    out[2] = base + 2;
}

bool HashRows(const uint8_t* data, uint32_t rows, uint32_t rowBytes, uint32_t rowPitch, uint32_t* crc) noexcept {
    __try {
        uint32_t c = 0;
        for (uint32_t r = 0; r < rows; ++r) c = Crc32cWriteCombined(c, data + uint64_t(r) * rowPitch, rowBytes);
        *crc = c;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::atomic<uint64_t> g_texturesHashed{0}, g_texturesMatched{0};
std::atomic<uint64_t> g_texCopies{0}, g_texFromUpload{0}, g_texFromTexture{0}, g_texWithBox{0}, g_texPartial{0}, g_texNotCompressed{0};
std::atomic<uint64_t> g_texSmall{0}, g_texNot2D{0}, g_texArray{0}, g_texSrcDefault{0}, g_texSrcCustom{0}, g_texSrcOther{0}, g_texMapFailed{0};
std::atomic<int> g_textureLines{0}, g_textureCopyLines{0};

// Logs how one texture was filled from another, as streaming may work that way.
void LogTextureToTexture(const D3D12_TEXTURE_COPY_LOCATION* dst, const D3D12_TEXTURE_COPY_LOCATION* src) {
    constexpr int kMaxLines = 80;
    const D3D12_RESOURCE_DESC to = dst->pResource->GetDesc(), from = src->pResource->GetDesc();
    if (to.Width < 1024 || !BlockBytes(to.Format) || g_textureCopyLines.fetch_add(1, std::memory_order_relaxed) >= kMaxLines) return;
    D3D12_HEAP_PROPERTIES heap{};
    const HRESULT hr = src->pResource->GetHeapProperties(&heap, nullptr);
    LogInfo("texture copy: to %llux%u mips=%u sub=%u, from %llux%u mips=%u sub=%u heap=%d cpu=%d (hr %08lx)", static_cast<unsigned long long>(to.Width),
            to.Height, to.MipLevels, dst->SubresourceIndex, static_cast<unsigned long long>(from.Width), from.Height, from.MipLevels,
            src->SubresourceIndex, static_cast<int>(heap.Type), static_cast<int>(heap.CPUPageProperty), static_cast<unsigned long>(hr));
}

uint32_t FullMipCount(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    for (uint32_t size = std::max(w, h); size > 1; size >>= 1) ++n;
    return n;
}

// 3DMigoto hashes a texture's top mip, rows only, then its D3D11_TEXTURE2D_DESC.
// Solved offline from mods whose DDS files are named after their hash: usage 0,
// bind SRV, misc 0, TYPELESS format. Any mip counts as a possible top mip, because
// the DX11 dump a mod was made from can use a lower texture tier than this game.
void OnTextureCopy(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    constexpr uint32_t kMinSize = 16;
    constexpr int kMaxLines = 4000;
    g_texCopies.fetch_add(1, std::memory_order_relaxed);
    if (!dst || !src || dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) return;
    if (src->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        g_texFromTexture.fetch_add(1, std::memory_order_relaxed);
        LogTextureToTexture(dst, src);
        // Streaming moves a texture into a new resource this way. As in 3DMigoto,
        // the hash follows, since no upload will ever be seen for the new resource.
        uint32_t hash = 0;
        if (src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && descriptors::FindHash(src->pResource, &hash)) {
            descriptors::RecordHash(dst->pResource, hash);
        }
        return;
    }
    g_texFromUpload.fetch_add(1, std::memory_order_relaxed);
    if (box) g_texWithBox.fetch_add(1, std::memory_order_relaxed);
    if (x || y || z) {
        g_texPartial.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const ModIndex* mods = GetModIndex();
    if (!mods) return;
    const D3D12_RESOURCE_DESC desc = dst->pResource->GetDesc();
    const auto& fp = src->PlacedFootprint;
    const uint32_t block = BlockBytes(fp.Footprint.Format);
    if (!block) {
        g_texNotCompressed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t width = box ? box->right - box->left : fp.Footprint.Width;
    const uint32_t height = box ? box->bottom - box->top : fp.Footprint.Height;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        g_texNot2D.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (desc.DepthOrArraySize != 1) {
        g_texArray.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (width < kMinSize) {
        g_texSmall.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    BufferInfo upload;
    if (!GetTracker().Ensure(src->pResource, &upload)) return;
    if (upload.heap == Heap::Default) {
        g_texSrcDefault.fetch_add(1, std::memory_order_relaxed);  // No CPU access to it.
        return;
    }
    if (upload.heap == Heap::Custom) {
        g_texSrcCustom.fetch_add(1, std::memory_order_relaxed);
    } else if (upload.heap != Heap::Upload) {
        g_texSrcOther.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (FAILED(src->pResource->Map(0, &noRead, &mapped)) || !mapped) {
        g_texMapFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint32_t crc = 0;
    uint64_t offset = fp.Offset;
    if (box) offset += uint64_t(box->top / 4) * fp.Footprint.RowPitch + uint64_t(box->left / 4) * block;
    const uint32_t rows = (height + 3) / 4, rowBytes = (width + 3) / 4 * block;
    const bool ok = HashRows(static_cast<const uint8_t*>(mapped) + offset, rows, rowBytes, fp.Footprint.RowPitch, &crc);
    src->pResource->Unmap(0, &noRead);
    if (!ok) return;
    g_texturesHashed.fetch_add(1, std::memory_order_relaxed);
    descriptors::RecordUpload(dst->pResource, dst->SubresourceIndex, crc);

    uint32_t formats[3];
    FormatFamily(desc.Format, formats);
    const uint32_t mip = dst->SubresourceIndex;
    const uint32_t mipOptions[] = {FullMipCount(width, height), desc.MipLevels > mip ? desc.MipLevels - mip : 1u};
    for (uint32_t format : formats) {
        for (uint32_t mips : mipOptions) {
            const TextureDesc11 d{width, height, mips, 1, format, 1, 0, 0, 0x8, 0, 0};
            const uint32_t hash = Crc32c(crc, &d, sizeof(d));
            if (!mods->Has(hash)) continue;
            g_texturesMatched.fetch_add(1, std::memory_order_relaxed);
            descriptors::RecordHash(dst->pResource, hash);
            LogInfo("texture MATCH %08x %ux%u mips=%u format=%u mip %u of %ux%u %s", hash, width, height, mips, format, mip,
                    static_cast<uint32_t>(desc.Width), desc.Height, mods->Entries(hash).front().file.c_str());
            return;
        }
    }
    if (width >= 1024 && g_textureLines.fetch_add(1, std::memory_order_relaxed) < kMaxLines) {
        LogInfo("texture nomatch data=%08x %ux%u mips=%u format=%u sub=%u of %llux%u box=%d", crc, width, height, desc.MipLevels,
                static_cast<unsigned>(desc.Format), mip, static_cast<unsigned long long>(desc.Width), desc.Height, box ? 1 : 0);
    }
}

void STDMETHODCALLTYPE Hk_CopyTextureRegion(ID3D12GraphicsCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                            const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    Guard("CopyTextureRegion", [&] { OnTextureCopy(dst, x, y, z, src, box); });
    Orig<decltype(&Hk_CopyTextureRegion)>(s_CopyTextureRegion, self, vt::ListCopyTextureRegion)(self, dst, x, y, z, src, box);
}

HRESULT STDMETHODCALLTYPE Hk_Map(ID3D12Resource* self, UINT subresource, const D3D12_RANGE* range, void** data) {
    g_stats.maps.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = Orig<decltype(&Hk_Map)>(s_Map, self, vt::ResMap)(self, subresource, range, data);
    if (SUCCEEDED(hr) && data && *data) Guard("Map", [&] { GetTracker().OnMapped(self, *data); });
    return hr;
}

// --- Draw state -------------------------------------------------------------

HRESULT STDMETHODCALLTYPE Hk_Reset(ID3D12GraphicsCommandList* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {
    Guard("Reset", [&] {
        replace::OnReset(self);
        if (capture::g_recording.load(std::memory_order_relaxed)) capture::OnReset(self, pso);
    });
    return Orig<decltype(&Hk_Reset)>(s_Reset, self, vt::ListReset)(self, allocator, pso);
}

void STDMETHODCALLTYPE Hk_SetPipelineState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pso) {
    Guard("SetPipelineState", [&] {
        replace::OnSetPipelineState(self, pso);
        if (capture::g_recording.load(std::memory_order_relaxed)) capture::OnSetPipelineState(self, pso);
    });
    Orig<decltype(&Hk_SetPipelineState)>(s_SetPipelineState, self, vt::ListSetPipelineState)(self, pso);
}

void STDMETHODCALLTYPE Hk_IASetIndexBuffer(ID3D12GraphicsCommandList* self, const D3D12_INDEX_BUFFER_VIEW* view) {
    Guard("IASetIndexBuffer", [&] {
        replace::OnSetIndexBuffer(self, view);
        if (capture::g_recording.load(std::memory_order_relaxed)) capture::OnSetIndexBuffer(self, view);
    });
    Orig<decltype(&Hk_IASetIndexBuffer)>(s_IASetIndexBuffer, self, vt::ListIASetIndexBuffer)(self, view);
}

void STDMETHODCALLTYPE Hk_IASetVertexBuffers(ID3D12GraphicsCommandList* self, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    Guard("IASetVertexBuffers", [&] {
        replace::OnSetVertexBuffers(self, start, count, views);
        if (capture::g_recording.load(std::memory_order_relaxed)) capture::OnSetVertexBuffers(self, start, count, views);
    });
    Orig<decltype(&Hk_IASetVertexBuffers)>(s_IASetVertexBuffers, self, vt::ListIASetVertexBuffers)(self, start, count, views);
}

void STDMETHODCALLTYPE Hk_DrawIndexedInstanced(ID3D12GraphicsCommandList* self, UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance) {
    replace::g_indexedDrawHits.fetch_add(1, std::memory_order_relaxed);
    if (capture::g_recording.load(std::memory_order_relaxed))
        Guard("DrawIndexedInstanced", [&] { capture::OnDrawIndexed(self, indexCount, instanceCount, startIndex, baseVertex, startInstance); });
    const auto draw = Orig<decltype(&Hk_DrawIndexedInstanced)>(s_DrawIndexedInstanced, self, vt::ListDrawIndexedInstanced);
    bool replaced = false;
    Guard("TryDraw", [&] {
        if (!replace::Armed(self)) return;
        const replace::ListFns fns{Orig<replace::SetIbFn>(s_IASetIndexBuffer, self, vt::ListIASetIndexBuffer),
                                   Orig<replace::SetVbFn>(s_IASetVertexBuffers, self, vt::ListIASetVertexBuffers), draw,
                                   Orig<replace::SetCbvFn>(s_SetGraphicsRootCbv, self, vt::ListSetGraphicsRootConstantBufferView),
                                   Orig<replace::SetTableFn>(s_SetGraphicsRootTable, self, vt::ListSetGraphicsRootDescriptorTable),
                                   Orig<replace::SetHeapsFn>(s_SetDescriptorHeaps, self, vt::ListSetDescriptorHeaps)};
        replaced = replace::TryDraw(self, indexCount, instanceCount, startIndex, baseVertex, startInstance, fns);
    });
    if (!replaced) draw(self, indexCount, instanceCount, startIndex, baseVertex, startInstance);

}

void STDMETHODCALLTYPE Hk_SetGraphicsRootSignature(ID3D12GraphicsCommandList* self, ID3D12RootSignature* signature) {
    Guard("SetGraphicsRootSignature", [&] { replace::OnSetRootSignature(self, signature); });
    Orig<decltype(&Hk_SetGraphicsRootSignature)>(s_SetGraphicsRootSignature, self, vt::ListSetGraphicsRootSignature)(self, signature);
}

void STDMETHODCALLTYPE Hk_SetDescriptorHeaps(ID3D12GraphicsCommandList* self, UINT count, ID3D12DescriptorHeap* const* heaps) {
    Guard("SetDescriptorHeaps", [&] { replace::OnSetHeaps(self, count, heaps); });
    Orig<decltype(&Hk_SetDescriptorHeaps)>(s_SetDescriptorHeaps, self, vt::ListSetDescriptorHeaps)(self, count, heaps);
}

void STDMETHODCALLTYPE Hk_SetGraphicsRootTable(ID3D12GraphicsCommandList* self, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) {
    Guard("SetGraphicsRootDescriptorTable", [&] { replace::OnSetRootTable(self, index, table.ptr); });
    Orig<decltype(&Hk_SetGraphicsRootTable)>(s_SetGraphicsRootTable, self, vt::ListSetGraphicsRootDescriptorTable)(self, index, table);
}

void STDMETHODCALLTYPE Hk_SetGraphicsRootCbv(ID3D12GraphicsCommandList* self, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    Guard("SetGraphicsRootConstantBufferView", [&] { replace::OnSetRootCbv(self, index, va); });
    Orig<decltype(&Hk_SetGraphicsRootCbv)>(s_SetGraphicsRootCbv, self, vt::ListSetGraphicsRootConstantBufferView)(self, index, va);
}

// The game's shape key weights reach its compute shader this way.
void STDMETHODCALLTYPE Hk_SetComputeRootCbv(ID3D12GraphicsCommandList* self, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    Guard("SetComputeRootConstantBufferView", [&] { replace::OnSetComputeRootCbv(va); });
    Orig<decltype(&Hk_SetComputeRootCbv)>(s_SetComputeRootCbv, self, vt::ListSetComputeRootConstantBufferView)(self, index, va);
}

void STDMETHODCALLTYPE Hk_DrawInstanced(ID3D12GraphicsCommandList* self, UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance) {
    replace::g_instancedDrawHits.fetch_add(1, std::memory_order_relaxed);
    if (capture::g_recording.load(std::memory_order_relaxed)) capture::OnDrawInstanced();
    Orig<decltype(&Hk_DrawInstanced)>(s_DrawInstanced, self, vt::ListDrawInstanced)(self, vertexCount, instanceCount, startVertex, startInstance);
}

void STDMETHODCALLTYPE Hk_ExecuteIndirect(ID3D12GraphicsCommandList* self, ID3D12CommandSignature* signature, UINT maxCount,
                                          ID3D12Resource* args, UINT64 argsOffset, ID3D12Resource* countBuffer, UINT64 countOffset) {
    if (capture::g_recording.load(std::memory_order_relaxed)) capture::OnExecuteIndirect();
    Orig<decltype(&Hk_ExecuteIndirect)>(s_ExecuteIndirect, self, vt::ListExecuteIndirect)(self, signature, maxCount, args, argsOffset, countBuffer, countOffset);
}

void STDMETHODCALLTYPE Hk_ExecuteCommandLists(ID3D12CommandQueue* self, UINT count, ID3D12CommandList* const* lists) {
    g_stats.ecls.fetch_add(1, std::memory_order_relaxed);
    Guard("ExecuteCommandLists", [&] { capture::OnExecute(count, lists); });
    Orig<decltype(&Hk_ExecuteCommandLists)>(s_ExecuteCommandLists, self, vt::QueueExecuteCommandLists)(self, count, lists);
}

HRESULT STDMETHODCALLTYPE Hk_Present(IDXGISwapChain* self, UINT sync, UINT flags) {
    g_stats.presents.fetch_add(1, std::memory_order_relaxed);
    Guard("Present", [&] { capture::OnPresent(); });
    return Orig<decltype(&Hk_Present)>(s_Present, self, vt::SwapPresent)(self, sync, flags);
}

HRESULT STDMETHODCALLTYPE Hk_Present1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    g_stats.presents.fetch_add(1, std::memory_order_relaxed);
    Guard("Present1", [&] { capture::OnPresent(); });
    return Orig<decltype(&Hk_Present1)>(s_Present1, self, vt::SwapPresent1)(self, sync, flags, params);
}

// --- Resource creation ------------------------------------------------------

HRESULT STDMETHODCALLTYPE Hk_CreateDescriptorHeap(ID3D12Device* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateDescriptorHeap)>(s_CreateDescriptorHeap, self, vt::DevCreateDescriptorHeap)(self, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("CreateDescriptorHeap", [&] { descriptors::OnCreateHeap(static_cast<ID3D12DescriptorHeap*>(*out)); });
    return hr;
}

void STDMETHODCALLTYPE Hk_CreateShaderResourceView(ID3D12Device* self, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    Guard("CreateShaderResourceView", [&] { descriptors::OnCreateSrv(resource, desc, handle.ptr); });
    Orig<decltype(&Hk_CreateShaderResourceView)>(s_CreateShaderResourceView, self, vt::DevCreateShaderResourceView)(self, resource, desc, handle);
}

void STDMETHODCALLTYPE Hk_CopyDescriptorsSimple(ID3D12Device* self, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) Guard("CopyDescriptorsSimple", [&] { descriptors::OnCopy(dst.ptr, src.ptr, count); });
    Orig<decltype(&Hk_CopyDescriptorsSimple)>(s_CopyDescriptorsSimple, self, vt::DevCopyDescriptorsSimple)(self, count, dst, src, type);
}

void STDMETHODCALLTYPE Hk_CopyDescriptors(ID3D12Device* self, UINT dstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dstStarts, const UINT* dstSizes, UINT srcRanges,
                                          const D3D12_CPU_DESCRIPTOR_HANDLE* srcStarts, const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        Guard("CopyDescriptors", [&] {
            // Both lists describe one run of descriptors, split differently. A null
            // size array means each range is a single descriptor.
            const UINT step = self->GetDescriptorHandleIncrementSize(type);
            UINT d = 0, s = 0, dDone = 0, sDone = 0;
            while (d < dstRanges && s < srcRanges) {
                const UINT dSize = dstSizes ? dstSizes[d] : 1, sSize = srcSizes ? srcSizes[s] : 1;
                const UINT run = std::min(dSize - dDone, sSize - sDone);
                descriptors::OnCopy(dstStarts[d].ptr + uint64_t(dDone) * step, srcStarts[s].ptr + uint64_t(sDone) * step, run);
                dDone += run;
                sDone += run;
                if (dDone == dSize) { ++d; dDone = 0; }
                if (sDone == sSize) { ++s; sDone = 0; }
            }
        });
    }
    Orig<decltype(&Hk_CopyDescriptors)>(s_CopyDescriptors, self, vt::DevCopyDescriptors)(self, dstRanges, dstStarts, dstSizes, srcRanges, srcStarts, srcSizes, type);
}

HRESULT STDMETHODCALLTYPE Hk_CreateRootSignature(ID3D12Device* self, UINT mask, const void* blob, SIZE_T size, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateRootSignature)>(s_CreateRootSignature, self, vt::DevCreateRootSignature)(self, mask, blob, size, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("CreateRootSignature", [&] { RegisterRootSignature(*out, blob, size); });
    return hr;
}

void AfterResourceCreated(REFIID riid, void** out) {
    if (!out || !*out) return;
    (void)riid;
    ID3D12Resource* resource = nullptr;
    if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&resource)))) return;
    descriptors::OnResourceCreated(resource);
    const auto dim = resource->GetDesc().Dimension;
    if (dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
        g_stats.buffersCreated.fetch_add(1, std::memory_order_relaxed);
        replace::OnRangeOverwritten(resource->GetGPUVirtualAddress(), resource->GetDesc().Width);
        GetTracker().OnCreated(resource);
    }
    resource->Release();
}

HRESULT STDMETHODCALLTYPE Hk_CreateCommittedResource(ID3D12Device* self, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                                     const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                                     const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateCommittedResource)>(s_CreateCommittedResource, self, vt::DevCreateCommittedResource)(self, heap, flags, desc, state, clear, riid, out);
    if (SUCCEEDED(hr)) Guard("CreateCommittedResource", [&] { AfterResourceCreated(riid, out); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreatePlacedResource(ID3D12Device* self, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                                  D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreatePlacedResource)>(s_CreatePlacedResource, self, vt::DevCreatePlacedResource)(self, heap, offset, desc, state, clear, riid, out);
    if (SUCCEEDED(hr)) Guard("CreatePlacedResource", [&] { AfterResourceCreated(riid, out); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreateCommittedResource1(ID3D12Device4* self, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                                      const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                      ID3D12ProtectedResourceSession* session, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateCommittedResource1)>(s_CreateCommittedResource1, self, vt::Dev4CreateCommittedResource1)(self, heap, flags, desc, state, clear, session, riid, out);
    if (SUCCEEDED(hr)) Guard("CreateCommittedResource1", [&] { AfterResourceCreated(riid, out); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreateCommittedResource2(ID3D12Device8* self, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                                      const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                      ID3D12ProtectedResourceSession* session, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateCommittedResource2)>(s_CreateCommittedResource2, self, vt::Dev8CreateCommittedResource2)(self, heap, flags, desc, state, clear, session, riid, out);
    if (SUCCEEDED(hr)) Guard("CreateCommittedResource2", [&] { AfterResourceCreated(riid, out); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreatePlacedResource1(ID3D12Device8* self, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC1* desc,
                                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreatePlacedResource1)>(s_CreatePlacedResource1, self, vt::Dev8CreatePlacedResource1)(self, heap, offset, desc, state, clear, riid, out);
    if (SUCCEEDED(hr)) Guard("CreatePlacedResource1", [&] { AfterResourceCreated(riid, out); });
    return hr;
}

// --- Pipeline states --------------------------------------------------------

HRESULT STDMETHODCALLTYPE Hk_CreateGraphicsPso(ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateGraphicsPso)>(s_CreateGraphicsPso, self, vt::DevCreateGraphicsPipelineState)(self, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("CreateGraphicsPipelineState", [&] { RegisterGraphicsPso(*out, *desc); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreateComputePso(ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateComputePso)>(s_CreateComputePso, self, vt::DevCreateComputePipelineState)(self, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("CreateComputePipelineState", [&] { RegisterComputePso(*out, *desc); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreatePso(ID3D12Device2* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreatePso)>(s_CreatePso, self, vt::Dev2CreatePipelineState)(self, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("CreatePipelineState", [&] { RegisterStreamPso(*out, *desc); });
    return hr;
}

// UE loads most PSOs from its disk cache through a pipeline library, not Create*.
HRESULT STDMETHODCALLTYPE Hk_LoadGraphicsPipeline(ID3D12PipelineLibrary* self, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_LoadGraphicsPipeline)>(s_LoadGraphicsPipeline, self, vt::LibLoadGraphicsPipeline)(self, name, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("LoadGraphicsPipeline", [&] { RegisterGraphicsPso(*out, *desc); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_LoadComputePipeline(ID3D12PipelineLibrary* self, LPCWSTR name, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_LoadComputePipeline)>(s_LoadComputePipeline, self, vt::LibLoadComputePipeline)(self, name, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("LoadComputePipeline", [&] { RegisterComputePso(*out, *desc); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_LoadPipeline(ID3D12PipelineLibrary1* self, LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_LoadPipeline)>(s_LoadPipeline, self, vt::Lib1LoadPipeline)(self, name, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("LoadPipeline", [&] { RegisterStreamPso(*out, *desc); });
    return hr;
}

// --- Objects we learn vtables from ------------------------------------------

HRESULT STDMETHODCALLTYPE Hk_CreateCommandList(ID3D12Device* self, UINT mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator,
                                               ID3D12PipelineState* pso, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateCommandList)>(s_CreateCommandList, self, vt::DevCreateCommandList)(self, mask, type, allocator, pso, riid, out);
    if (SUCCEEDED(hr) && out && *out && type != D3D12_COMMAND_LIST_TYPE_BUNDLE)
        Guard("CreateCommandList", [&] { HookList(static_cast<ID3D12GraphicsCommandList*>(*out)); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreateCommandList1(ID3D12Device4* self, UINT mask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateCommandList1)>(s_CreateCommandList1, self, vt::Dev4CreateCommandList1)(self, mask, type, flags, riid, out);
    if (SUCCEEDED(hr) && out && *out && type != D3D12_COMMAND_LIST_TYPE_BUNDLE)
        Guard("CreateCommandList1", [&] { HookList(static_cast<ID3D12GraphicsCommandList*>(*out)); });
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_CreateCommandQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** out) {
    HRESULT hr = Orig<decltype(&Hk_CreateCommandQueue)>(s_CreateCommandQueue, self, vt::DevCreateCommandQueue)(self, desc, riid, out);
    if (SUCCEEDED(hr) && out && *out) Guard("CreateCommandQueue", [&] { HookQueue(static_cast<ID3D12CommandQueue*>(*out)); });
    return hr;
}

void HookList(ID3D12GraphicsCommandList* list) {
    Install(list, vt::ListReset, s_Reset, Hk_Reset, "Reset");
    Install(list, vt::ListCopyBufferRegion, s_CopyBufferRegion, Hk_CopyBufferRegion, "CopyBufferRegion");
    Install(list, vt::ListCopyResource, s_CopyResource, Hk_CopyResource, "CopyResource");
    Install(list, vt::ListCopyTextureRegion, s_CopyTextureRegion, Hk_CopyTextureRegion, "CopyTextureRegion");
    Install(list, vt::ListIASetIndexBuffer, s_IASetIndexBuffer, Hk_IASetIndexBuffer, "IASetIndexBuffer");
    Install(list, vt::ListIASetVertexBuffers, s_IASetVertexBuffers, Hk_IASetVertexBuffers, "IASetVertexBuffers");
    Install(list, vt::ListDrawIndexedInstanced, s_DrawIndexedInstanced, Hk_DrawIndexedInstanced, "DrawIndexedInstanced");
    Install(list, vt::ListDrawInstanced, s_DrawInstanced, Hk_DrawInstanced, "DrawInstanced");
    Install(list, vt::ListSetPipelineState, s_SetPipelineState, Hk_SetPipelineState, "SetPipelineState");
    Install(list, vt::ListExecuteIndirect, s_ExecuteIndirect, Hk_ExecuteIndirect, "ExecuteIndirect");
    Install(list, vt::ListSetGraphicsRootSignature, s_SetGraphicsRootSignature, Hk_SetGraphicsRootSignature, "SetGraphicsRootSignature");
    Install(list, vt::ListSetGraphicsRootConstantBufferView, s_SetGraphicsRootCbv, Hk_SetGraphicsRootCbv, "SetGraphicsRootConstantBufferView");
    Install(list, vt::ListSetComputeRootConstantBufferView, s_SetComputeRootCbv, Hk_SetComputeRootCbv, "SetComputeRootConstantBufferView");
    Install(list, vt::ListSetGraphicsRootDescriptorTable, s_SetGraphicsRootTable, Hk_SetGraphicsRootTable, "SetGraphicsRootDescriptorTable");
    Install(list, vt::ListSetDescriptorHeaps, s_SetDescriptorHeaps, Hk_SetDescriptorHeaps, "SetDescriptorHeaps");
}

void HookQueue(ID3D12CommandQueue* queue) {
    Install(queue, vt::QueueExecuteCommandLists, s_ExecuteCommandLists, Hk_ExecuteCommandLists, "ExecuteCommandLists");
}

void HookPipelineLibrary(ID3D12Device* device) {
    ID3D12Device1* d1 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d1)))) return;
    ID3D12PipelineLibrary* library = nullptr;
    const HRESULT hr = d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library));
    if (SUCCEEDED(hr)) {
        Install(library, vt::LibLoadGraphicsPipeline, s_LoadGraphicsPipeline, Hk_LoadGraphicsPipeline, "LoadGraphicsPipeline");
        Install(library, vt::LibLoadComputePipeline, s_LoadComputePipeline, Hk_LoadComputePipeline, "LoadComputePipeline");
        ID3D12PipelineLibrary1* library1 = nullptr;
        if (SUCCEEDED(library->QueryInterface(IID_PPV_ARGS(&library1)))) {
            Install(library1, vt::Lib1LoadPipeline, s_LoadPipeline, Hk_LoadPipeline, "LoadPipeline");
            library1->Release();
        }
        library->Release();
    } else {
        LogError("probe pipeline library failed: 0x%08lx", static_cast<unsigned long>(hr));
    }
    d1->Release();
}

void HookDevice(ID3D12Device* device) {
    Install(device, vt::DevCreateDescriptorHeap, s_CreateDescriptorHeap, Hk_CreateDescriptorHeap, "CreateDescriptorHeap");
    Install(device, vt::DevCreateShaderResourceView, s_CreateShaderResourceView, Hk_CreateShaderResourceView, "CreateShaderResourceView");
    Install(device, vt::DevCopyDescriptors, s_CopyDescriptors, Hk_CopyDescriptors, "CopyDescriptors");
    Install(device, vt::DevCopyDescriptorsSimple, s_CopyDescriptorsSimple, Hk_CopyDescriptorsSimple, "CopyDescriptorsSimple");
    Install(device, vt::DevCreateRootSignature, s_CreateRootSignature, Hk_CreateRootSignature, "CreateRootSignature");
    Install(device, vt::DevCreateCommandQueue, s_CreateCommandQueue, Hk_CreateCommandQueue, "CreateCommandQueue");
    Install(device, vt::DevCreateCommandList, s_CreateCommandList, Hk_CreateCommandList, "CreateCommandList");
    Install(device, vt::DevCreateCommittedResource, s_CreateCommittedResource, Hk_CreateCommittedResource, "CreateCommittedResource");
    Install(device, vt::DevCreatePlacedResource, s_CreatePlacedResource, Hk_CreatePlacedResource, "CreatePlacedResource");
    Install(device, vt::DevCreateGraphicsPipelineState, s_CreateGraphicsPso, Hk_CreateGraphicsPso, "CreateGraphicsPipelineState");
    Install(device, vt::DevCreateComputePipelineState, s_CreateComputePso, Hk_CreateComputePso, "CreateComputePipelineState");

    ID3D12Device2* d2 = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d2)))) {
        Install(d2, vt::Dev2CreatePipelineState, s_CreatePso, Hk_CreatePso, "CreatePipelineState");
        d2->Release();
    }
    ID3D12Device4* d4 = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d4)))) {
        Install(d4, vt::Dev4CreateCommandList1, s_CreateCommandList1, Hk_CreateCommandList1, "CreateCommandList1");
        Install(d4, vt::Dev4CreateCommittedResource1, s_CreateCommittedResource1, Hk_CreateCommittedResource1, "CreateCommittedResource1");
        d4->Release();
    }
    ID3D12Device8* d8 = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d8)))) {
        Install(d8, vt::Dev8CreateCommittedResource2, s_CreateCommittedResource2, Hk_CreateCommittedResource2, "CreateCommittedResource2");
        Install(d8, vt::Dev8CreatePlacedResource1, s_CreatePlacedResource1, Hk_CreatePlacedResource1, "CreatePlacedResource1");
        d8->Release();
    }
}

// A swap chain needs a window, so this one goes on a hidden throwaway window.
void HookSwapChain(ID3D12CommandQueue* queue) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"wwmi12_probe";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        LogError("probe window failed: %lu", GetLastError());
        return;
    }
    IDXGIFactory2* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = 16;
        desc.Height = 16;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* swap = nullptr;
        hr = factory->CreateSwapChainForHwnd(queue, hwnd, &desc, nullptr, nullptr, &swap);
        if (SUCCEEDED(hr)) {
            Install(swap, vt::SwapPresent, s_Present, Hk_Present, "Present");
            Install(swap, vt::SwapPresent1, s_Present1, Hk_Present1, "Present1");
            swap->Release();
        }
        factory->Release();
    }
    if (FAILED(hr)) LogError("probe swap chain failed: 0x%08lx. Capture falls back to timing by submissions.", hr);
    DestroyWindow(hwnd);
}

void ProbeType(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) {
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    if (SUCCEEDED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(device->CreateCommandList(0, type, allocator, nullptr, IID_PPV_ARGS(&list)))) {
        HookList(list);
    } else {
        LogError("probe command list of type %d failed", static_cast<int>(type));
    }
    if (list) list->Release();
    if (allocator) allocator->Release();
}

void HookEverything(ID3D12Device* device) {
    bool expected = false;
    if (!g_deviceHooked.compare_exchange_strong(expected, true)) return;
    LogInfo("device %p: installing hooks", device);

    wchar_t path[MAX_PATH]{};
    if (HMODULE core = GetModuleHandleW(L"D3D12Core.dll")) {
        GetModuleFileNameW(core, path, MAX_PATH);
        LogInfo("D3D12Core: %s", ToUtf8(path).c_str());
    }

    HookDevice(device);
    HookPipelineLibrary(device);
    ProbeType(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ProbeType(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    ProbeType(device, D3D12_COMMAND_LIST_TYPE_COPY);

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ID3D12CommandQueue* queue = nullptr;
    if (SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) {
        HookQueue(queue);
        HookSwapChain(queue);
        queue->Release();
    } else {
        LogError("probe queue failed");
    }

    // A placeholder upload buffer gives us the ID3D12Resource vtable.
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 256;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* probe = nullptr;
    if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&probe)))) {
        Install(probe, vt::ResMap, s_Map, Hk_Map, "Map");
        probe->Release();
    }
    LogInfo("hooks installed");
}

HRESULT WINAPI Hk_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** out) {
    HRESULT hr = g_origCreateDevice(adapter, level, riid, out);
    LogInfo("D3D12CreateDevice level=0x%x -> 0x%08lx device=%p", static_cast<unsigned>(level), static_cast<unsigned long>(hr), out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) {
        g_stats.devices.fetch_add(1, std::memory_order_relaxed);
        Guard("D3D12CreateDevice", [&] {
            ID3D12Device* device = nullptr;
            if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&device)))) {
                HookEverything(device);
                device->Release();
            }
        });
    }
    return hr;
}

}  // namespace

bool InstallCreateDeviceHook() {
    MH_STATUS status = MH_Initialize();
    if (status != MH_OK) {
        LogError("MH_Initialize: %s", MH_StatusToString(status));
        return false;
    }
    HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    if (!d3d12) {
        LogError("d3d12.dll failed to load: %lu", GetLastError());
        return false;
    }
    void* target = reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice"));
    void* trampoline = nullptr;
    std::lock_guard lock(g_hookMu);
    status = target ? MH_CreateHook(target, reinterpret_cast<void*>(Hk_D3D12CreateDevice), &trampoline) : MH_ERROR_FUNCTION_NOT_FOUND;
    if (status != MH_OK) {
        LogError("hook D3D12CreateDevice: %s", MH_StatusToString(status));
        return false;
    }
    g_origCreateDevice = reinterpret_cast<D3D12CreateDeviceFn>(trampoline);
    status = MH_EnableHook(target);
    if (status != MH_OK) {
        LogError("enable D3D12CreateDevice: %s", MH_StatusToString(status));
        return false;
    }
    LogInfo("D3D12CreateDevice hooked at %p", target);
    return true;
}

bool DeviceSeen() { return g_deviceHooked.load(); }

uint64_t TexturesHashed() { return g_texturesHashed.load(); }
uint64_t TexturesMatched() { return g_texturesMatched.load(); }

void LogTextureCounters() {
    LogInfo("texture copies: all=%llu upload=%llu texture=%llu box=%llu partial=%llu uncompressed=%llu small=%llu not2d=%llu array=%llu srcdefault=%llu srccustom=%llu srcother=%llu mapfail=%llu",
            (unsigned long long)g_texCopies.load(), (unsigned long long)g_texFromUpload.load(),
            (unsigned long long)g_texFromTexture.load(), (unsigned long long)g_texWithBox.load(),
            (unsigned long long)g_texPartial.load(), (unsigned long long)g_texNotCompressed.load(), (unsigned long long)g_texSmall.load(),
            (unsigned long long)g_texNot2D.load(), (unsigned long long)g_texArray.load(), (unsigned long long)g_texSrcDefault.load(),
            (unsigned long long)g_texSrcCustom.load(), (unsigned long long)g_texSrcOther.load(), (unsigned long long)g_texMapFailed.load());
}

int BrokenDrawHooks() {
    int broken = 0;
    for (const Slot* slot : {&s_DrawIndexedInstanced, &s_DrawInstanced, &s_IASetVertexBuffers}) {
        const int n = slot->count.load();
        for (int i = 0; i < n; ++i) {
            if (*static_cast<const uint8_t*>(slot->target[i]) != 0xE9) ++broken;  // MinHook's jmp rel32.
        }
    }
    return broken;
}

void LateAttach() {
    if (g_deviceHooked.load() || !g_origCreateDevice) return;
    ID3D12Device* device = nullptr;
    // D3D12 hands back the existing device for the same adapter and feature level.
    HRESULT hr = g_origCreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    if (FAILED(hr) || !device) {
        LogError("late attach failed: 0x%08lx", static_cast<unsigned long>(hr));
        return;
    }
    LogInfo("late attach: resources created before this point are unknown until they are next used");
    HookEverything(device);
    device->Release();
}

}  // namespace wwmi12
