// The hash auto-update's decisions (hashfix.h), without the game.
#include <cstdio>
#include <cstring>
#include <string>

#include "hashfix.h"

using namespace wwmi12::hashfix;

static int g_failed = 0;
static void Check(bool ok, const char* what) {
    std::printf("%-60s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++g_failed;
}

// A thumbnail with a pattern of its own: a gradient in one direction plus stripes.
static Thumb Pattern(int seed, int noise = 0) {
    Thumb t{};
    for (int y = 0; y < kThumbSize; ++y) {
        for (int x = 0; x < kThumbSize; ++x) {
            for (int c = 0; c < 3; ++c) {
                int v = ((seed % 2 ? x : y) * 6 + ((x + y * seed) % (seed + 3)) * 9 + c * 20 + seed * 13) % 256;
                v = (v + noise * ((x * 7 + y * 13 + c) % 5 - 2)) & 255;
                t[(y * kThumbSize + x) * 4 + c] = static_cast<uint8_t>(v);
            }
            t[(y * kThumbSize + x) * 4 + 3] = 255;
        }
    }
    return t;
}

int main() {
    // Rewriting: only whole "hash = x" lines, any spacing and case, line endings kept.
    std::string ini = "[TextureOverrideA]\r\nhash = 0f0a8e09\r\n[B]\r\nHash=0F0A8E09 ; old\r\n; hash = 0f0a8e09\r\nhash = 0f0a8e091\r\nfilename = 0f0a8e09.dds\r\n";
    const int n = RewriteHashes(&ini, {{0x0f0a8e09, 0xaad02281, false, 1}});
    Check(n == 2, "rewrite: two hash lines changed");
    Check(ini.find("hash = aad02281\r\n") != std::string::npos && ini.find("Hash=aad02281 ; old\r\n") != std::string::npos, "rewrite: values replaced in place");
    Check(ini.find("; hash = 0f0a8e09") != std::string::npos && ini.find("0f0a8e091") != std::string::npos && ini.find("0f0a8e09.dds") != std::string::npos,
          "rewrite: comments, longer numbers and file names untouched");

    // Meshes: the one drawn mesh with every component of the mod.
    std::vector<GameDraw> draws = {
        {0x11111111, 0, 100, {}}, {0x11111111, 100, 50, {}}, {0x11111111, 150, 20, {}},  // New mesh of the mod.
        {0x22222222, 0, 100, {}},                                                         // Another mesh, one range alike.
        {0x33333333, 0, 30, {}},                                                          // Another mod's mesh, drawn.
    };
    ModMesh changed{"Hero/mod.ini", 0xdeadbeef, {{0, 100}, {100, 50}}, {}};
    ModMesh fine{"Other/mod.ini", 0x33333333, {{0, 30}}, {}};
    ModMesh away{"Away/mod.ini", 0x44444444, {{0, 7}}, {}};
    Result r = MatchMeshes(draws, {changed, fine, away}, {0xdeadbeef, 0x33333333, 0x44444444});
    Check(r.changes.size() == 1 && r.changes["Hero/mod.ini"].size() == 1 && r.changes["Hero/mod.ini"][0].to == 0x11111111,
          "meshes: the changed mod gets the one mesh that has all its parts");
    draws.push_back({0x55555555, 0, 100, {}});
    draws.push_back({0x55555555, 100, 50, {}});
    r = MatchMeshes(draws, {changed}, {0xdeadbeef});
    Check(r.changes.empty() && !r.notes.empty(), "meshes: two that fit means no change, and a note");

    // Textures: pairs by look, weak and shared ones left out.
    std::vector<Thumb> thumbs = {Pattern(1), Pattern(2), Pattern(3), Pattern(4),     // 0-3: game textures.
                                 Pattern(1, 6), Pattern(3, 6), Pattern(9), Pattern(2, 6)};  // 4-7: the mod's files.
    std::vector<GameTexture> textures = {
        {0xa0000001, 0, false, false},  // Looks like mod file 4.
        {0xa0000002, 1, true, false},   // Looks like mod file 7, but every mesh uses it.
        {0xa0000003, 2, false, false},  // Looks like mod file 5.
        {0xa0000004, 3, false, true},   // Some mod's already.
    };
    std::vector<GameDraw> texDraws = {{0x11111111, 0, 100, {0, 1, 2, 3}}};
    ModMesh mod{"Hero/mod.ini", 0x11111111, {}, {{0xb0000001, {4}}, {0xb0000002, {5}}, {0xb0000003, {6}}, {0xb0000004, {7}}, {0xb0000005, {4}}}};
    r = MatchTextures(texDraws, textures, {mod}, thumbs, {0xb0000005});
    auto& c = r.changes["Hero/mod.ini"];
    bool p1 = false, p2 = false, other = false;
    for (const Change& ch : c) {
        if (ch.from == 0xb0000001 && ch.to == 0xa0000001) p1 = true;
        else if (ch.from == 0xb0000002 && ch.to == 0xa0000003) p2 = true;
        else other = true;
    }
    Check(p1 && p2, "textures: each edited file finds its game texture");
    Check(!other, "textures: no pair for an unlike file, a shared or a known texture");
    Check(Similarity(Pattern(5), Pattern(5, 6)) > 0.8f && Similarity(Pattern(5), Pattern(6)) < 0.6f, "similarity: alike high, unlike low");

    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
