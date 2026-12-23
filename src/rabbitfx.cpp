#include "rabbitfx.h"

#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace wwmi12::rabbitfx {
namespace {

// DXGI formats RabbitFX names, as the game creates its textures.
constexpr uint32_t kBc7Typeless = 97, kBgra8Typeless = 90, kR8Unorm = 61;

// Numbers in "op(i32 57, i8 0, i32 2, i32 2, i1 false)" style argument lists.
std::vector<long> Arguments(const std::string& line, size_t open) {
    std::vector<long> out;
    const size_t close = line.find(')', open);
    std::string args = line.substr(open + 1, close == std::string::npos ? std::string::npos : close - open - 1);
    std::stringstream in(args);
    std::string part;
    while (std::getline(in, part, ',')) {
        const size_t space = part.find_last_of(' ');
        const std::string value = space == std::string::npos ? part : part.substr(space + 1);
        char* end = nullptr;
        const long n = std::strtol(value.c_str(), &end, 10);
        out.push_back(end && *end == '\0' && !value.empty() ? n : -1);
    }
    return out;
}

// "%7" from "  %7 = call ..."
std::string Assigned(const std::string& line) {
    const size_t at = line.find('%');
    const size_t eq = line.find(" = ");
    if (at == std::string::npos || eq == std::string::npos || at > eq) return {};
    return line.substr(at, eq - at);
}

}  // namespace

const char* RoleName(int role) {
    static const char* const kNames[] = {"diffuse", "lightmap", "normalmap", "materialmap", "cutoutmap", "specialmap"};
    return role >= 0 && role < kRoleCount ? kNames[role] : "?";
}

int RoleFromResourceName(const std::string& lowerName) {
    // Older Lynae mod INIs use this spelling for the body normal map.
    if (lowerName == "nom") return kNormalmap;
    for (int r = 0; r < kRoleCount; ++r) {
        if (lowerName == RoleName(r)) return r;
    }
    return -1;
}

const char* VariantName(Variant v) {
    switch (v) {
        case Variant::kMain: return "main";
        case Variant::kTransparent: return "transparent";
        case Variant::kEye: return "eye";
        default: return "none";
    }
}

ShaderInfo AnalyzeDisassembly(const std::string& text) {
    ShaderInfo info;
    std::map<std::string, int> srvHandles;  // Handle to register.
    std::set<int> targets;
    bool inOutputs = false, inInputs = false;
    std::stringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // The first output signature table lists SV_Target rows; later tables repeat it.
        if (line.rfind("; Output signature:", 0) == 0) {
            inOutputs = targets.empty();
            inInputs = false;
            continue;
        }
        if (line.rfind("; Input signature:", 0) == 0) {
            inInputs = info.inputs == 0;
            continue;
        }
        if (inInputs) {
            if (line.rfind("; ", 0) != 0 && line != ";") {
                inInputs = false;
            } else {
                for (const char* name : {"; TEXCOORD", "; ATTRIBUTE", "; COLOR", "; NORMAL", "; SV_"}) {
                    if (line.rfind(name, 0) == 0) {
                        ++info.inputs;
                        break;
                    }
                }
            }
            continue;
        }
        // "Buffer Definitions": ";   [6016 x i8] (type annotation not present)", one per cbuffer.
        if (line.rfind(";   [", 0) == 0 && line.find(" x i8]") != std::string::npos) {
            info.cbufferRows.push_back(std::atoi(line.c_str() + 5) / 16);
            continue;
        }
        if (inOutputs) {
            if (line.rfind("; ", 0) != 0 && line != ";") {
                inOutputs = false;
            } else if (line.rfind("; SV_Target", 0) == 0) {
                targets.insert(std::atoi(line.c_str() + 11));
            }
            continue;
        }
        size_t at;
        if ((at = line.find("@dx.op.createHandle(")) != std::string::npos) {
            // createHandle(opcode, class, rangeId, index, nonUniform): class 0 is SRV and
            // the index is the absolute register.
            const auto args = Arguments(line, line.find('(', at));
            if (args.size() >= 4 && args[1] == 0 && args[3] >= 0) srvHandles[Assigned(line)] = static_cast<int>(args[3]);
        } else if ((at = line.find("@dx.op.createHandleFromBinding(")) != std::string::npos) {
            // SM 6.6: ResBind { lower, upper, space, class }, index.
            const size_t open = line.find('{', at), close = line.find('}', at);
            if (open == std::string::npos || close == std::string::npos) continue;
            std::string fields = line.substr(open, close - open);
            fields[0] = '(';
            const auto bind = Arguments(fields + ")", 0);   // lower, upper, space, class
            const auto rest = Arguments("(" + line.substr(close + 2), 0);  // index, nonUniform
            if (bind.size() == 4 && bind[3] == 0 && !rest.empty() && rest[0] >= 0) srvHandles[Assigned(line)] = static_cast<int>(rest[0]);
        } else if ((at = line.find("@dx.op.annotateHandle(")) != std::string::npos) {
            const size_t handle = line.find("%dx.types.Handle %", at);
            if (handle != std::string::npos) {
                std::string from = line.substr(handle + 17);
                from = from.substr(0, from.find_first_of(", )"));
                const auto it = srvHandles.find(from);
                if (it != srvHandles.end()) srvHandles[Assigned(line)] = it->second;
            }
        } else if ((at = line.find("@dx.op.sample")) != std::string::npos) {
            // sample, sampleBias, sampleLevel, sampleGrad, sampleCmp...: all "sample_" in DXBC.
            const size_t handle = line.find("%dx.types.Handle %", at);
            if (handle == std::string::npos) continue;
            std::string srv = line.substr(handle + 17);
            srv = srv.substr(0, srv.find_first_of(", )"));
            const auto it = srvHandles.find(srv);
            info.sampleRegisters.push_back(it == srvHandles.end() ? -1 : it->second);
        }
    }
    info.outputs = static_cast<int>(targets.size());
    {
        std::set<int> registers;
        for (const auto& [handle, reg] : srvHandles) registers.insert(reg);
        info.textures = static_cast<int>(registers.size());
    }
    // Which of RabbitFX's patterns would patch it (rabbitfx.h). ShaderRegexTransparent:
    // one target, and normal map, lightmap, diffuse samples.
    const auto& rows = info.cbufferRows;
    const auto& s = info.sampleRegisters;
    const bool gbuffer = info.outputs == 7 && rows.size() >= 5 && rows[1] == 4;
    if (gbuffer && rows.size() == 6 && rows[4] < 100 && rows[5] >= 100 && rows[5] < 1000 && s.size() >= 2) {
        info.variant = Variant::kEye;
    } else if (gbuffer && rows.size() == 5 && rows[4] >= 10 && rows[4] < 1000 && info.textures >= 6 && info.inputs <= 10 && s.size() >= 2 &&
               s[0] >= 0 && s[0] <= 1 && s[1] >= 0 && s[1] <= 1) {
        info.variant = Variant::kMain;
    } else if (info.outputs == 1 && s.size() >= 3) {
        info.variant = Variant::kTransparent;
    }
    return info;
}

uint32_t IndexedConstantBuffers(const std::string& text) {
    std::map<std::string, int> cbHandles;  // Handle to register.
    uint32_t indexed = 0;
    std::stringstream in(text);
    std::string line;
    const auto handleArgument = [](const std::string& l, size_t from) {
        const size_t handle = l.find("%dx.types.Handle %", from);
        if (handle == std::string::npos) return std::string();
        std::string name = l.substr(handle + 17);
        return name.substr(0, name.find_first_of(", )"));
    };
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t at;
        if ((at = line.find("@dx.op.createHandle(")) != std::string::npos) {
            // Class 2 is CBV.
            const auto args = Arguments(line, line.find('(', at));
            if (args.size() >= 4 && args[1] == 2 && args[3] >= 0) cbHandles[Assigned(line)] = static_cast<int>(args[3]);
        } else if ((at = line.find("@dx.op.createHandleFromBinding(")) != std::string::npos) {
            const size_t open = line.find('{', at), close = line.find('}', at);
            if (open == std::string::npos || close == std::string::npos) continue;
            std::string fields = line.substr(open, close - open);
            fields[0] = '(';
            const auto bind = Arguments(fields + ")", 0);
            const auto rest = Arguments("(" + line.substr(close + 2), 0);
            if (bind.size() == 4 && bind[3] == 2 && !rest.empty() && rest[0] >= 0) cbHandles[Assigned(line)] = static_cast<int>(rest[0]);
        } else if ((at = line.find("@dx.op.annotateHandle(")) != std::string::npos) {
            const auto it = cbHandles.find(handleArgument(line, at));
            if (it != cbHandles.end()) cbHandles[Assigned(line)] = it->second;
        } else if ((at = line.find("@dx.op.cbufferLoadLegacy")) != std::string::npos) {
            // cbufferLoadLegacy(opcode, handle, row): a row held in a value, not a
            // constant, is an array read, which in a skinning shader is the bones.
            const std::string handle = handleArgument(line, at);
            const auto it = cbHandles.find(handle);
            const size_t row = line.find("Handle " + handle + ", ", at);
            if (it == cbHandles.end() || row == std::string::npos || it->second >= 32) continue;
            const size_t value = row + 7 + handle.size() + 2;
            if (line.compare(value, 5, "i32 %") == 0) indexed |= 1u << it->second;
        }
    }
    return indexed;
}

TextureClass Classify(uint32_t format, uint32_t width, uint32_t height, uint32_t mips) {
    if (width != height) return TextureClass::kOther;
    if (format == kBc7Typeless) {
        if (mips == 1) return TextureClass::kMaterialmap;  // TextureOverrideMaterialmapHair
        if (height > 1 && mips > 10) return TextureClass::kDiffuseNormal;
        if (height < 513 && mips < 11) return TextureClass::kDiffuseNormalLod;
    }
    if (format == kBgra8Typeless) {
        if (height == 1 && mips == 1) return TextureClass::kMagicDot;
        if (height < 512 && mips > 1) return TextureClass::kDiffuseNormal;  // TextureOverrideChisaSpecialTexture
    }
    if (format == kR8Unorm && height > 1 && mips > 1) return TextureClass::kMaterialmap;
    return TextureClass::kOther;
}

std::vector<Placement> Place(const ShaderInfo& shader, const TextureClass classes[4], const bool provided[kRoleCount]) {
    std::vector<Placement> out;
    const auto& s = shader.sampleRegisters;
    const auto put = [&](size_t sample, int role) {
        if (sample >= s.size() || s[sample] < 0 || !provided[role]) return;
        for (const Placement& p : out) {
            if (p.slot == s[sample]) return;  // The first sample to claim a register decides.
        }
        out.push_back({s[sample], role});
    };

    if (shader.variant == Variant::kTransparent) {
        put(0, kNormalmap);
        put(1, kLightmap);
        put(2, kDiffuse);
        return out;
    }
    if (shader.variant == Variant::kEye) {
        // ShaderRegexEye: both colour samples read one register, the second-to-last texture.
        const int reg = shader.textures - 2;
        int reads = 0;
        for (int r : s) reads += r == reg;
        if (reg >= 0 && reads >= 2 && provided[kDiffuse]) out.push_back({reg, kDiffuse});
        return out;
    }
    if (shader.variant != Variant::kMain) return out;

    // CommandList\RabbitFX\SetTextures: x187..w187 from what t0 to t3 hold. LOD-sized
    // diffuse textures take precedence over full ones when either of t0, t1 has one.
    const bool lod = classes[0] == TextureClass::kDiffuseNormalLod || classes[1] == TextureClass::kDiffuseNormalLod;
    const TextureClass d = lod ? TextureClass::kDiffuseNormalLod : TextureClass::kDiffuseNormal;
    bool x = classes[0] == d, y = classes[1] == d, z = false, w = false;
    if (classes[2] == d) {
        z = true;
    } else if (classes[2] == TextureClass::kMaterialmap) {
        w = true;
    }
    if (classes[1] == TextureClass::kMagicDot) {
        if (classes[2] == d) {
            y = true;
        } else if (classes[3] == d) {
            z = true;
        }
    }
    // treg3: more than one diffuse/normal texture among the samples the shader has.
    const size_t samples = s.size();
    const int count = int(x) + int(y) + (samples > 2 ? int(z) : 0) + (samples > 3 ? int(w) : 0);
    const bool several = count > 1;

    put(0, x ? (several && provided[kNormalmap] ? kNormalmap : kDiffuse) : kLightmap);
    put(1, y ? kDiffuse : kLightmap);
    if (samples > 2) {
        if (z) {
            put(2, kDiffuse);
        } else if (w) {
            put(2, samples > 3 ? kMaterialmap : kLightmap);
        }
    }
    if (samples > 3) {
        if (w) {
            put(3, several ? kDiffuse : kMaterialmap);
        } else if (several && !x) {
            put(3, kNormalmap);
        }
    }
    return out;
}

}  // namespace wwmi12::rabbitfx
