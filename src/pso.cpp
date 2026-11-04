#include "pso.h"

#include <cstring>
#include <mutex>
#include <unordered_map>

#include "common.h"
#include "hash.h"

namespace wwmi12 {
namespace {

std::mutex g_mu;
std::unordered_map<void*, PsoInfo>* g_psos = new std::unordered_map<void*, PsoInfo>();
constexpr size_t kMaxKeptBytecode = 512u << 20;
std::unordered_map<uint64_t, std::vector<uint8_t>>* g_pixelShaders = new std::unordered_map<uint64_t, std::vector<uint8_t>>();
size_t g_keptBytes = 0;
std::unordered_map<void*, std::string>* g_rootSignatures = new std::unordered_map<void*, std::string>();
std::unordered_map<void*, RootBones>* g_rootBones = new std::unordered_map<void*, RootBones>();

ShaderId Identify(const D3D12_SHADER_BYTECODE& code) {
    ShaderId id;
    if (!code.pShaderBytecode || code.BytecodeLength < 32) return id;
    auto bytes = static_cast<const uint8_t*>(code.pShaderBytecode);
    id.hash = Fnv64(bytes, code.BytecodeLength);
    id.format = 'B';
    if (std::memcmp(bytes, "DXBC", 4) == 0) {
        uint32_t count;
        std::memcpy(&count, bytes + 28, 4);
        for (uint32_t i = 0; i < count && 32 + (i + 1) * 4 <= code.BytecodeLength; ++i) {
            uint32_t offset;
            std::memcpy(&offset, bytes + 32 + i * 4, 4);
            if (offset + 4 <= code.BytecodeLength && std::memcmp(bytes + offset, "DXIL", 4) == 0) id.format = 'I';
        }
    }
    return id;
}

std::string DescribeLayout(const D3D12_INPUT_LAYOUT_DESC& layout, uint32_t* slotsRead) {
    std::string out;
    for (UINT i = 0; i < layout.NumElements; ++i) {
        const auto& e = layout.pInputElementDescs[i];
        *slotsRead |= 1u << (e.InputSlot & 31);
        out += e.SemanticName ? e.SemanticName : "?";
        out += std::to_string(e.SemanticIndex) + "@" + std::to_string(e.InputSlot) + "+" +
               std::to_string(e.AlignedByteOffset) + ":" + std::to_string(static_cast<int>(e.Format));
        if (i + 1 < layout.NumElements) out += ' ';
    }
    return out;
}

void Store(void* pso, PsoInfo&& info) {
    g_stats.psosCreated.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(g_mu);
    (*g_psos)[pso] = std::move(info);
}

// Advances past one stream subobject: each is a type tag followed by a value,
// and the whole subobject is pointer-aligned.
template <class T>
const uint8_t* Next(const uint8_t* p, const T** value) {
    const size_t offset = (sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) + alignof(T) - 1) & ~(alignof(T) - 1);
    *value = reinterpret_cast<const T*>(p + offset);
    return p + ((offset + sizeof(T) + sizeof(void*) - 1) & ~(sizeof(void*) - 1));
}

template <class T>
const uint8_t* Skip(const uint8_t* p) {
    const T* ignored;
    return Next(p, &ignored);
}

}  // namespace

void KeepPixelShader(const ShaderId& id, const D3D12_SHADER_BYTECODE& code) {
    if (id.format != 'I') return;
    std::lock_guard lock(g_mu);
    if (g_pixelShaders->count(id.hash) || g_keptBytes + code.BytecodeLength > kMaxKeptBytecode) return;
    const auto bytes = static_cast<const uint8_t*>(code.pShaderBytecode);
    g_pixelShaders->emplace(id.hash, std::vector<uint8_t>(bytes, bytes + code.BytecodeLength));
    g_keptBytes += code.BytecodeLength;
}

void RegisterGraphicsPso(void* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    PsoInfo info;
    info.vs = Identify(desc.VS);
    info.ps = Identify(desc.PS);
    KeepPixelShader(info.ps, desc.PS);
    KeepPixelShader(info.vs, desc.VS);  // Vertex shaders too, for the pass dumps of the debug keys.
    info.inputLayout = DescribeLayout(desc.InputLayout, &info.slotsRead);
    Store(pso, std::move(info));
}

void RegisterComputePso(void* pso, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) {
    PsoInfo info;
    info.cs = Identify(desc.CS);
    Store(pso, std::move(info));
}

void RegisterStreamPso(void* pso, const D3D12_PIPELINE_STATE_STREAM_DESC& desc) {
    PsoInfo info;
    auto p = static_cast<const uint8_t*>(desc.pPipelineStateSubobjectStream);
    const uint8_t* const end = p + desc.SizeInBytes;
    while (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        std::memcpy(&type, p, sizeof(type));
        const D3D12_SHADER_BYTECODE* code = nullptr;
        switch (type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: p = Skip<void*>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: p = Next(p, &code); info.vs = Identify(*code); KeepPixelShader(info.vs, *code); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: p = Next(p, &code); info.ps = Identify(*code); KeepPixelShader(info.ps, *code); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: p = Next(p, &code); info.cs = Identify(*code); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
                p = Skip<D3D12_SHADER_BYTECODE>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: p = Skip<D3D12_STREAM_OUTPUT_DESC>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: p = Skip<D3D12_BLEND_DESC>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: p = Skip<UINT>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: p = Skip<D3D12_RASTERIZER_DESC>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: p = Skip<D3D12_DEPTH_STENCIL_DESC>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
                const D3D12_INPUT_LAYOUT_DESC* layout;
                p = Next(p, &layout);
                info.inputLayout = DescribeLayout(*layout, &info.slotsRead);
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: p = Skip<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: p = Skip<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: p = Skip<D3D12_RT_FORMAT_ARRAY>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: p = Skip<DXGI_FORMAT>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: p = Skip<DXGI_SAMPLE_DESC>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: p = Skip<UINT>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: p = Skip<D3D12_CACHED_PIPELINE_STATE>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: p = Skip<D3D12_PIPELINE_STATE_FLAGS>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: p = Skip<D3D12_DEPTH_STENCIL_DESC1>(p); break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: p = Skip<D3D12_VIEW_INSTANCING_DESC>(p); break;
            default:
                // A newer subobject whose size this SDK does not know. Keep what we parsed so far.
                LogError("PSO stream: unknown subobject type %d", static_cast<int>(type));
                p = end;
                break;
        }
    }
    Store(pso, std::move(info));
}

void RegisterRootSignature(void* signature, const void* blob, size_t size) {
    ID3D12VersionedRootSignatureDeserializer* deserializer = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&deserializer)))) return;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    std::string text;
    RootBones bones;
    if (SUCCEEDED(deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc)) && desc) {
        static const char* const kVisibility[] = {"ALL", "VS", "HS", "DS", "GS", "PS"};
        static const char* const kRange[] = {"SRV", "UAV", "CBV", "SAMPLER"};
        const auto& d = desc->Desc_1_1;
        for (UINT i = 0; i < d.NumParameters; ++i) {
            const auto& p = d.pParameters[i];
            text += " p" + std::to_string(i) + ":";
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && p.DescriptorTable.NumDescriptorRanges > 0 &&
                p.DescriptorTable.pDescriptorRanges[0].RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER &&
                bones.tableCount < RootBones::kMaxTables) {
                int count = 0;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) count += static_cast<int>(p.DescriptorTable.pDescriptorRanges[r].NumDescriptors);
                bones.tables[bones.tableCount++] = {static_cast<int>(i), count};
            }
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && p.ShaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL &&
                p.DescriptorTable.NumDescriptorRanges > 0 && p.DescriptorTable.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
                bones.psSrvTable = static_cast<int>(i);
            }
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && p.Descriptor.RegisterSpace == 0 &&
                (p.ShaderVisibility == D3D12_SHADER_VISIBILITY_VERTEX || p.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL)) {
                if (p.Descriptor.ShaderRegister == 3) bones.b3 = static_cast<int>(i);
                if (p.Descriptor.ShaderRegister == 4) bones.b4 = static_cast<int>(i);
            }
            switch (p.ParameterType) {
                case D3D12_ROOT_PARAMETER_TYPE_CBV: text += "CBV b" + std::to_string(p.Descriptor.ShaderRegister); break;
                case D3D12_ROOT_PARAMETER_TYPE_SRV: text += "SRV t" + std::to_string(p.Descriptor.ShaderRegister); break;
                case D3D12_ROOT_PARAMETER_TYPE_UAV: text += "UAV u" + std::to_string(p.Descriptor.ShaderRegister); break;
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                    text += "CONST b" + std::to_string(p.Constants.ShaderRegister) + "x" + std::to_string(p.Constants.Num32BitValues);
                    break;
                default:
                    text += "TABLE(";
                    for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                        const auto& range = p.DescriptorTable.pDescriptorRanges[r];
                        text += std::string(kRange[range.RangeType & 3]) + " " + std::to_string(range.BaseShaderRegister) + "+" +
                                std::to_string(range.NumDescriptors) + ",";
                    }
                    text += ")";
                    break;
            }
            text += " ";
            if (static_cast<int>(p.ShaderVisibility) < 6) text += kVisibility[p.ShaderVisibility];
        }
    }
    deserializer->Release();
    std::lock_guard lock(g_mu);
    (*g_rootSignatures)[signature] = std::move(text);
    (*g_rootBones)[signature] = bones;
}

RootBones FindRootBones(void* signature) {
    std::lock_guard lock(g_mu);
    auto it = g_rootBones->find(signature);
    return it == g_rootBones->end() ? RootBones{} : it->second;
}

std::string DescribeRootSignature(void* signature) {
    std::lock_guard lock(g_mu);
    auto it = g_rootSignatures->find(signature);
    return it == g_rootSignatures->end() ? "(unknown)" : it->second;
}

bool FindPixelShaderHash(void* pso, uint64_t* hash) {
    std::lock_guard lock(g_mu);
    const auto it = g_psos->find(pso);
    if (it == g_psos->end() || it->second.ps.format != 'I') return false;
    *hash = it->second.ps.hash;
    return true;
}

std::vector<uint8_t> PixelShaderBytecode(uint64_t hash) {
    std::lock_guard lock(g_mu);
    const auto it = g_pixelShaders->find(hash);
    return it == g_pixelShaders->end() ? std::vector<uint8_t>() : it->second;
}

std::optional<PsoInfo> FindPso(void* pso) {
    std::lock_guard lock(g_mu);
    auto it = g_psos->find(pso);
    if (it == g_psos->end()) return std::nullopt;
    return it->second;
}

}  // namespace wwmi12
