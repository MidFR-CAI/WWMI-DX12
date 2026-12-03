// RabbitFX texture slot replacement ("TSR") without its shader patches.
//
// RabbitFX regex-patches DX11 pixel shader assembly so that the Nth texture sample
// reads a mod texture (ps-t60 and up) instead of the game's, chosen from the shapes
// of the textures bound in t0 to t3. DX12 shaders are DXIL, so the patterns cannot
// match. The same choice can be made here instead, from a DXIL disassembly, and the
// mod texture put into the register that sample reads.
//
// Only TSR is reproduced. Its glow, FX map and colour shift add shader code; no
// installed mod uses them. Rules below follow RabbitFX 8.5.
//
// Which game shaders it patches is told apart here as RabbitFX's patterns tell them apart
// in DX11 assembly, by what the shader declares. Measured by running RabbitFX 8.5's own
// patterns on the game's exported DX11 shaders and pairing them with the DX12 builds of
// the same shaders (314 of 323 agree; the rest are left alone, never patched wrongly):
//   Main  7 targets; constant buffers 376, 4, 45, 65, 10-999 rows; 6+ textures; at most 10
//         inputs; the first two samples read t0 and t1.
//   Eye   7 targets; constant buffers 376, 4, 45, 65, <100, 100-999 rows. Both of the eye's
//         colour samples read the second-to-last texture, which gets the mod's diffuse.
// Other 7-target shaders (outlines, effects) are not patched, as on DX11.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wwmi12::rabbitfx {

// What a mod hands to CommandList\RabbitFX\SetTextures.
enum Role { kDiffuse, kLightmap, kNormalmap, kMaterialmap, kCutoutmap, kSpecialmap, kRoleCount };
const char* RoleName(int role);
int RoleFromResourceName(const std::string& lowerName);  // "diffuse" etc, or -1.

// RabbitFX's shader patterns. Each patches a different family of game shaders.
enum class Variant { kNone, kMain, kTransparent, kEye };
const char* VariantName(Variant v);

struct ShaderInfo {
    int outputs = 0;                 // SV_Target count.
    std::vector<int> sampleRegisters;  // tN read by each sample, in program order.
    std::vector<int> cbufferRows;      // Each constant buffer's size in 16-byte rows, in declaration order.
    int textures = 0;                  // SRVs the shader declares.
    int inputs = 0;                    // Input signature rows (TEXCOORD, ATTRIBUTE, COLOR, NORMAL, SV_*).
    Variant variant = Variant::kNone;
};

// From IDxcCompiler::Disassemble output.
ShaderInfo AnalyzeDisassembly(const std::string& text);

// Not RabbitFX, but the same DXIL reading: the bN registers a shader indexes with a
// computed row, one bit each. In a skinning vertex shader those hold the bones.
uint32_t IndexedConstantBuffers(const std::string& text);

// RabbitFX's [TextureOverride*] filters, which sort game textures into these.
enum class TextureClass { kOther, kDiffuseNormal, kDiffuseNormalLod, kMaterialmap, kMagicDot };
TextureClass Classify(uint32_t format, uint32_t width, uint32_t height, uint32_t mips);

struct Placement {
    int slot;  // tN
    int role;
};

// Where each provided role goes for one draw. classes: of the textures bound in t0
// to t3. provided[role]: whether the mod gave that texture.
std::vector<Placement> Place(const ShaderInfo& shader, const TextureClass classes[4], const bool provided[kRoleCount]);

}  // namespace wwmi12::rabbitfx
