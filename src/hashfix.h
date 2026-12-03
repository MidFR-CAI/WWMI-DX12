// Hash auto-update: game updates change the hashes mods match on (meshes and textures),
// which breaks mods on DX11 too. With the character on screen, Alt+F8 turns mods off for a
// few frames, records one frame of the game's own draws, and works out the new hashes:
//
//   meshes    a mod whose vb0 hash is not drawn gets the hash of the drawn mesh that has
//             every one of its components (match_first_index and match_index_count), if
//             exactly one does.
//   textures  each texture hash of the mod the game never showed is paired with a texture
//             bound in that mesh's draws that no mod knows and no other mesh uses, by how
//             alike they look (small thumbnails of both, rendered on the GPU). Mod textures
//             are edits of the game's, so the right pair is by far the most alike; a weak or
//             ambiguous best match is reported instead of written.
//
// This file is the decision, kept apart from the game so it can be tested; replace.cpp
// records the frame and thumbs.cpp renders the thumbnails.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wwmi12::hashfix {

constexpr int kThumbSize = 32;
using Thumb = std::array<uint8_t, kThumbSize * kThumbSize * 4>;  // RGBA.

struct GameTexture {
    uint32_t hash = 0;  // Its DX11 hash, 0 when its pixels were never seen.
    int thumb = -1;     // Index into thumbs, -1 for none.
    bool shared = false;  // Bound by the draws of many meshes: an engine texture.
    bool known = false;   // Some mod already uses its hash.
};

struct GameDraw {
    uint32_t vb0 = 0;  // The mesh's DX11 hash.
    uint32_t first = 0, count = 0;
    std::vector<int> textures;  // Indices into the captured textures.
};

struct ModTexture {
    uint32_t hash = 0;
    std::vector<int> thumbs;  // Ways to look at the mod's file (whole, left half).
};

struct ModMesh {
    std::string file;  // Relative to the Mods folder.
    uint32_t vb0 = 0;
    std::vector<std::pair<uint32_t, uint32_t>> components;  // First index, index count.
    std::vector<ModTexture> textures;  // Only filled for a mod whose mesh is drawn.
};

struct Change {
    uint32_t from = 0, to = 0;
    bool mesh = false;
    float score = 0;  // Texture pairs: how alike, 0 to 1.
};

struct Result {
    std::map<std::string, std::vector<Change>> changes;  // Per mod file.
    std::vector<std::string> notes;                       // For hashfix.log.
    int missingLeft = 0;  // Texture hashes still not paired.
    int unhashable = 0;   // The character's textures not yet seen whole (still streaming in).
};

// How alike two thumbnails look, -1 to 1: the mean correlation of their colour channels.
float Similarity(const Thumb& a, const Thumb& b);

// Meshes: which mods get a new vb0 hash. allModHashes: every hash any mod uses.
Result MatchMeshes(const std::vector<GameDraw>& draws, const std::vector<ModMesh>& mods, const std::vector<uint32_t>& allModHashes);

// Textures of mods whose mesh is drawn. seen: texture hashes the game showed this session.
Result MatchTextures(const std::vector<GameDraw>& draws, const std::vector<GameTexture>& textures, const std::vector<ModMesh>& mods,
                     const std::vector<Thumb>& thumbs, const std::vector<uint32_t>& seen);

// Rewrites "hash = from" lines to "to" in an ini, keeping everything else byte for byte.
// Returns how many lines changed.
int RewriteHashes(std::string* text, const std::vector<Change>& changes);

}  // namespace wwmi12::hashfix
