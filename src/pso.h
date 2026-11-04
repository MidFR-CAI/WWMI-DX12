// Shader hashes per pipeline state object.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace wwmi12 {

struct ShaderId {
    uint64_t hash = 0;
    char format = '-';  // 'B' DXBC, 'I' DXIL, '-' none. Only DXBC can match DX11 hashes.
};

struct PsoInfo {
    ShaderId vs, ps, cs;
    std::string inputLayout;  // e.g. "ATTRIBUTE0@0+0:6 ATTRIBUTE1@1+0:37"
    // Vertex slots the input layout reads. UE leaves other slots bound, so a
    // buffer in a slot outside this mask is left over from an earlier draw.
    uint32_t slotsRead = 0;
};

void RegisterGraphicsPso(void* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc);
void RegisterComputePso(void* pso, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc);
void RegisterStreamPso(void* pso, const D3D12_PIPELINE_STATE_STREAM_DESC& desc);

std::optional<PsoInfo> FindPso(void* pso);

// Pixel shaders are kept as DXIL bytecode, so they can be analysed on demand.
bool FindPixelShaderHash(void* pso, uint64_t* hash);
std::vector<uint8_t> PixelShaderBytecode(uint64_t hash);

// Root signature layout as text, e.g. "p0:CBV b4 VS p1:TABLE(SRV t0+8) PS".
void RegisterRootSignature(void* signature, const void* blob, size_t size);
std::string DescribeRootSignature(void* signature);

// Root parameter indices of the vertex shader CBVs that may hold bones, or -1.
struct RootBones {
    int b3 = -1;
    int b4 = -1;
    int psSrvTable = -1;  // Pixel shader textures, t0 upwards.

    // Tables that live in the CBV/SRV/UAV heap, so must move with any heap change.
    struct Table {
        int param, count;
    };
    static constexpr int kMaxTables = 8;
    Table tables[kMaxTables]{};
    int tableCount = 0;
};
RootBones FindRootBones(void* signature);

}  // namespace wwmi12
