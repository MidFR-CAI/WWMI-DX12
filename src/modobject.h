// What one mod does to one vb0 hash, read from its ini. This is a small subset of
// the 3DMigoto ini language; the full runtime is a later milestone. Toggle keys work
// by parsing the ini again with new variable values.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "rabbitfx.h"

namespace wwmi12 {

struct ModTextureBind {
    int slot;     // ps-tN
    int texture;  // Index into ModObject::textures.
};

struct ModDraw {
    uint32_t indexCount, firstIndex;
    int32_t baseVertex;
    std::vector<ModTextureBind> textures;  // In force for this draw.
    // Texture given to RabbitFX for each role, or -1; placed per shader at draw time.
    std::array<int, rabbitfx::kRoleCount> rabbit{-1, -1, -1, -1, -1, -1};

    bool HasRabbit() const {
        for (int t : rabbit) {
            if (t >= 0) return true;
        }
        return false;
    }
};

struct ModComponent {
    uint32_t matchFirstIndex, matchIndexCount;
    std::vector<ModDraw> draws;  // Empty: the component is hidden.
    uint32_t vgOffset = 0, vgCount = 0;  // Place in the merged skeleton; count 0: none.
    int remap = -1;                      // Components past 256 bones use a remap.
};

// A [Key*] section. Every installed mod uses type = cycle.
struct ModKey {
    int vk = 0;
    std::string var;          // Lower case, with the $.
    std::vector<int> values;  // Cycled through in order.
    bool whenVisible = false;  // condition = $active == 1 or $object_detected == 1.
};

struct ModBufferFile {
    std::wstring path;
    uint32_t stride = 0;
};

// One dispatch of the game's shape key compute shader. Its constant buffer is known
// by a checksum, the sum of its first four shape key offsets.
struct ModShapeKeyBatch {
    uint32_t checksum = 0;
    uint32_t originalOffset = 0;  // First entry the game's dispatch reads.
    uint32_t customOffset = 0;    // Where the mod's entries for it start.
};

// WWMI's shape keys: the game weighs per-vertex offsets for its mesh, and WWMI runs
// the same pass on the mod's entries instead, with the game's weights.
struct ModShapeKeys {
    ModBufferFile offsets;        // uint per shape key, 128 per batch.
    ModBufferFile vertexIds;      // uint per entry.
    ModBufferFile vertexOffsets;  // 6 halfs per entry: position xyz, normal xyz.
    std::vector<ModShapeKeyBatch> batches;
};

constexpr int kModVbSlots = 5;  // Position, Vector, TexCoord, Color, Blend.
constexpr int kBlendSlot = 4;
constexpr int kMaxRemaps = 8;

struct ModObject {
    uint32_t hash = 0;
    std::string name;
    std::vector<ModComponent> components;
    ModBufferFile ib;
    ModBufferFile vb[kModVbSlots];
    std::vector<std::wstring> textures;  // DDS files.

    // "hash = X" with "this = ResourceY": game texture hash to its replacement.
    std::map<uint32_t, int> thisByHash;
    // "hash = X" with "$var = N": a texture that, bound in the mod's draws, sets a variable, as
    // a mod tells one of the character's outfits from another that shares the mesh by a texture
    // only that one has (Hiyuki's ice skin: $body = 1).
    std::map<uint32_t, std::vector<std::pair<std::string, int>>> varsByHash;
    std::vector<ModKey> keys;
    std::map<std::string, int> toggles;  // Current values of the variables keys change.

    // False: the mod's bone ids match the game's and need no merged skeleton.
    bool mergedSkeleton = false;
    int remapCount = 0;
    int remapVgCount[kMaxRemaps]{};
    int remapBoneCount = 512;  // $\WWMIv1\blend_remap_bone_count: each remap's stride in the map buffers.
    ModBufferFile remapForward, remapReverse, remapVertexVg;
    ModShapeKeys shapeKeys;  // No batches: the mod has none.
};

// ini: full path. relative: path below the Mods folder. userIni: d3dx_user.ini,
// which holds the values of persisted toggles. toggles: values that win over both.
// Texture indices depend only on the ini, so they stay valid across toggles.
std::optional<ModObject> ParseModObject(const std::wstring& ini, const std::string& relative, const std::wstring& userIni,
                                        uint32_t hash, const std::map<std::string, int>* toggles = nullptr);

}  // namespace wwmi12
