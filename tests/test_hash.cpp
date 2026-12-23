// Checks the hash code against values that came from real mods, not from itself.
#include <cstdio>
#include <cstring>
#include <vector>

#include <fstream>
#include <sstream>
#include <string>

#include "hash.h"
#include "rabbitfx.h"
#include "shapekeys.h"
#include "skeleton.h"

using namespace wwmi12;

static int g_failed = 0;

static void Expect(const char* name, uint32_t got, uint32_t want) {
    const bool ok = got == want;
    printf("%-52s %08x %s\n", name, got, ok ? "ok" : "FAIL");
    if (!ok) {
        printf("  expected %08x\n", want);
        ++g_failed;
    }
}

int main() {
    // Standard CRC-32C check value.
    Expect("crc32c('123456789')", Crc32c(0, "123456789", 9), 0xe3069283);

    // Appending must equal hashing in one go: 3DMigoto chains data then desc.
    Expect("crc32c chained", Crc32c(Crc32c(0, "1234", 4), "56789", 5), 0xe3069283);

    // Hashes from installed mods with no initial data, hash = crc(0, desc).
    // Aemeath: shape key buffers, 78124 vertices at the strides the ini states.
    constexpr uint32_t kVbSrvUav = 0x89;
    Expect("Aemeath ShapeKeyScale 61ccff68", BufferHash(0, BufferDesc11{78124 * 4, 0, kVbSrvUav, 0, 0, 0}), 0x61ccff68);
    Expect("Aemeath ShapeKeyOffsets 15eeff11", BufferHash(0, BufferDesc11{78124 * 24, 0, kVbSrvUav, 0, 0, 0}), 0x15eeff11);
    // Shared skeleton constant buffer: dynamic, CPU write, 16 KB.
    Expect("bone CB f02baf77", BufferHash(0, BufferDesc11{16384, 2, 4, 0x10000, 0, 0}), 0xf02baf77);

    // The write-combined path must agree at every alignment and around chunk edges.
    std::vector<uint8_t> data(64 * 1024 + 123);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 2654435761u >> 24);
    for (size_t offset : {0, 1, 7, 8, 15, 16, 17, 63}) {
        for (size_t length : {0, 1, 15, 16, 17, 255, 4096, 16383, 16384, 16385, 40000, 64000}) {
            if (Crc32cWriteCombined(0, data.data() + offset, length) != Crc32c(0, data.data() + offset, length)) {
                printf("write-combined mismatch offset=%zu length=%zu FAIL\n", offset, length);
                ++g_failed;
            }
        }
    }

    // Bone data as logged from the game, and buffers that are not bones.
    {
        const Row real[6] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0.977f, 0.056f, -0.207f, 21.969f},
                             {0.087f, 0.778f, 0.622f, -55.867f}, {0.196f, -0.625f, 0.755f, 11.948f}};
        const Row flags[3] = {{1, 0, 0, 1}, {1, 0, 0, 0}, {0, 0, 0, 0}};
        const Row params[3] = {{1, 1, 0, 1}, {0.5f, 1, 1, 5}, {0, 1, 0, 0}};
        const Row empty[6] = {};
        Expect("bones: real data, first bone unused", LooksLikeBones(real, 6), 1);
        Expect("bones: flag block rejected", LooksLikeBones(flags, 3), 0);
        Expect("bones: parameter block rejected", LooksLikeBones(params, 3), 0);
        Expect("bones: empty buffer rejected", LooksLikeBones(empty, 6), 0);
    }

    // SkeletonMerger: bone i lands at vg_offset + i, and an empty bone keeps the old one.
    {
        std::vector<float> merged(kMaxMergedBones * kRowsPerBone * 4, 7.0f);
        Row game[6] = {};
        game[0][3] = 5;
        MergeBones(game, reinterpret_cast<Row*>(merged.data()), 10, 2);
        Expect("merge: bone copied to its offset", merged[10 * 12 + 3] == 5 && merged[10 * 12] == 0, 1);
        Expect("merge: empty bone left alone", merged[11 * 12] == 7, 1);
        Expect("merge: neighbours untouched", merged[9 * 12] == 7 && merged[12 * 12] == 7, 1);
    }

    // SkeletonRemapper: output bone i is merged[forward[remap * 512 + i]].
    {
        std::vector<float> merged(kMaxMergedBones * kRowsPerBone * 4), out(merged.size());
        for (int b = 0; b < kMaxMergedBones; ++b) merged[b * 12] = static_cast<float>(b);
        std::vector<uint16_t> forward(kRemapBoneCount * 2);
        forward[kRemapBoneCount + 0] = 300;
        forward[kRemapBoneCount + 1] = 400;
        RemapBones(reinterpret_cast<const Row*>(merged.data()), forward.data(), forward.size(), 1, kRemapBoneCount, 2, reinterpret_cast<Row*>(out.data()));
        Expect("remap: uses the second map", out[0] == 300 && out[12] == 400, 1);
        Expect("remap: bones past vg_count stay merged", out[2 * 12] == 2, 1);
    }

    // BlendRemapper: ids come from the 16-bit list through the reverse map, weights stay.
    {
        uint8_t blend[16] = {1, 2, 3, 4, 5, 6, 7, 8, 100, 101, 102, 103, 104, 105, 106, 107};
        std::vector<uint16_t> vertexVg = {300, 301, 0, 0, 0, 0, 0, 0};
        std::vector<uint16_t> reverse(kRemapBoneCount * 2);
        reverse[kRemapBoneCount + 300] = 9;
        reverse[kRemapBoneCount + 301] = 10;
        RemapBlend(blend, sizeof(blend), 16, vertexVg.data(), vertexVg.size(), reverse.data(), reverse.size(), 1, kRemapBoneCount);
        Expect("blend remap: 16-bit ids mapped to 8-bit", blend[0] == 9 && blend[1] == 10 && blend[2] == 0, 1);
        Expect("blend remap: weights untouched", blend[8] == 100 && blend[15] == 107, 1);
    }

    {
        uint8_t from[64], to[64] = {};
        for (int i = 0; i < 64; ++i) from[i] = static_cast<uint8_t>(i + 1);
        CopyWriteCombined(to + 3, from + 5, 40);
        Expect("write-combined copy", std::memcmp(to + 3, from + 5, 40) == 0 && to[2] == 0 && to[43] == 0, 1);
    }

    // RabbitFX: a real dxc disassembly of a shader sampling t3, t4, then t2.
    Expect("RabbitFX: Lynae's Nom alias selects the normal map",
           rabbitfx::RoleFromResourceName("nom"), rabbitfx::kNormalmap);
    {
        using namespace rabbitfx;
        std::ifstream f(WWMI12_TEST_DIR "/transparent_ps.dxil.txt", std::ios::binary);
        std::stringstream text;
        text << f.rdbuf();
        const ShaderInfo info = AnalyzeDisassembly(text.str());
        Expect("dxil: one output", info.outputs, 1);
        Expect("dxil: sample order t3,t4,t2", info.sampleRegisters == std::vector<int>{3, 4, 2}, 1);
        Expect("dxil: transparent variant", info.variant == Variant::kTransparent, 1);

        const TextureClass none[4] = {};
        bool diffuseOnly[kRoleCount] = {true};
        auto placed = Place(info, none, diffuseOnly);
        Expect("transparent: diffuse goes to the third sample's register", placed.size() == 1 && placed[0].slot == 2 && placed[0].role == kDiffuse, 1);

        // A GBuffer shader sampling t0 to t3, with two diffuse/normal textures bound:
        // RabbitFX gives the first sample the normal map and the second the diffuse.
        ShaderInfo main;
        main.outputs = 7;
        main.sampleRegisters = {0, 1, 2, 3};
        main.variant = Variant::kMain;
        const TextureClass twoDiffuse[4] = {TextureClass::kDiffuseNormal, TextureClass::kDiffuseNormal, TextureClass::kOther, TextureClass::kOther};
        bool diffuseAndNormal[kRoleCount] = {};
        diffuseAndNormal[kDiffuse] = diffuseAndNormal[kNormalmap] = true;
        placed = Place(main, twoDiffuse, diffuseAndNormal);
        Expect("main: t0 gets the normal map", placed.size() == 2 && placed[0].slot == 0 && placed[0].role == kNormalmap, 1);
        Expect("main: t1 gets the diffuse", placed.size() == 2 && placed[1].slot == 1 && placed[1].role == kDiffuse, 1);
        // One diffuse texture in t0 and a lightmap in t1.
        const TextureClass oneDiffuse[4] = {TextureClass::kDiffuseNormal, TextureClass::kOther, TextureClass::kOther, TextureClass::kOther};
        bool diffuseAndLight[kRoleCount] = {};
        diffuseAndLight[kDiffuse] = diffuseAndLight[kLightmap] = true;
        placed = Place(main, oneDiffuse, diffuseAndLight);
        Expect("main: one diffuse, t0 diffuse and t1 lightmap",
               placed.size() == 2 && placed[0].role == kDiffuse && placed[0].slot == 0 && placed[1].role == kLightmap && placed[1].slot == 1, 1);

        // Real game shaders (DX12 builds), labelled by running RabbitFX 8.5's patterns on
        // their DX11 builds: which family each is, and where an eye's diffuse goes.
        const auto load = [](const char* name) {
            std::ifstream in(std::string(WWMI12_TEST_DIR "/") + name, std::ios::binary);
            std::stringstream t;
            t << in.rdbuf();
            return AnalyzeDisassembly(t.str());
        };
        const ShaderInfo eye5 = load("eye5_ps.dxil.txt"), eye4 = load("eye4_ps.dxil.txt");
        const ShaderInfo gmain = load("main_ps.dxil.txt"), unpatched = load("gbuffer_unpatched_ps.dxil.txt");
        Expect("family: eye with 5 textures", eye5.variant == Variant::kEye, 1);
        Expect("family: eye with 4 textures", eye4.variant == Variant::kEye, 1);
        Expect("family: main", gmain.variant == Variant::kMain, 1);
        Expect("family: a 7-target shader RabbitFX does not patch", unpatched.variant == Variant::kNone, 1);
        placed = Place(eye5, none, diffuseOnly);
        Expect("eye: 5 textures, diffuse to t3", placed.size() == 1 && placed[0].slot == 3 && placed[0].role == kDiffuse, 1);
        placed = Place(eye4, none, diffuseOnly);
        Expect("eye: 4 textures, diffuse to t2", placed.size() == 1 && placed[0].slot == 2 && placed[0].role == kDiffuse, 1);
        placed = Place(unpatched, oneDiffuse, diffuseAndLight);
        Expect("unpatched: nothing placed", placed.empty(), 1);

        Expect("class: BC7 2048 with 12 mips is diffuse/normal", Classify(97, 2048, 2048, 12) == TextureClass::kDiffuseNormal, 1);
        Expect("class: BC7 512 with 10 mips is its LOD", Classify(97, 512, 512, 10) == TextureClass::kDiffuseNormalLod, 1);
        Expect("class: R8 256 is a material map", Classify(61, 256, 256, 9) == TextureClass::kMaterialmap, 1);
        Expect("class: 1x1 BGRA is the magic dot", Classify(90, 1, 1, 1) == TextureClass::kMagicDot, 1);
        Expect("class: non-square is nothing", Classify(97, 2048, 1024, 12) == TextureClass::kOther, 1);
    }

    {
        using namespace wwmi12::shapekeys;
        Expect("half 1.0", HalfToFloat(0x3c00) == 1.0f, 1);
        Expect("half -2.0", HalfToFloat(0xc000) == -2.0f, 1);
        Expect("half 0.5", HalfToFloat(0x3800) == 0.5f, 1);

        // Two batches. Batch 0: key 0 has entries 0-1, key 1 has entry 2. Batch 1
        // starts at entry 3: its key 0 has entry 3.
        std::vector<uint32_t> offsets(2 * kKeysPerBatch, 0);
        for (int k = 1; k < kKeysPerBatch; ++k) offsets[k] = k == 1 ? 2 : 3;
        for (int k = 1; k < kKeysPerBatch; ++k) offsets[kKeysPerBatch + k] = 1;
        const uint32_t ids[4] = {0, 1, 1, 2};
        std::vector<uint16_t> deltas(4 * kFloatsPerVertex, 0x3c00);  // All 1.0.
        float w0[kKeysPerBatch] = {0.5f, 2.0f}, w1[kKeysPerBatch] = {1.0f};
        const Batch batches[2] = {{0, w0}, {3, w1}};
        std::vector<float> out;
        Apply(offsets.data(), offsets.size(), ids, deltas.data(), 4, batches, 2, 3, &out);
        Expect("shape keys: vertex 0 moved by key 0", out[0] == 0.5f && out[3] == 0.5f, 1);
        Expect("shape keys: vertex 1 sums keys 0 and 1", out[6] == 2.5f, 1);
        Expect("shape keys: vertex 1 normal divided by weight 2.5", out[9] == 1.0f, 1);
        Expect("shape keys: batch 1 reads from its own offset", out[12] == 1.0f && out[15] == 1.0f, 1);
        const Batch unseen[2] = {{0, w0}, {3, nullptr}};
        Apply(offsets.data(), offsets.size(), ids, deltas.data(), 4, unseen, 2, 3, &out);
        Expect("shape keys: a batch not run yet adds nothing", out[12] == 0.0f, 1);

        uint32_t control[kControlRows * 4] = {};
        for (int k = 0; k < kKeysPerBatch; ++k) control[k] = k * 10;
        Expect("control: rising offsets look right", LooksLikeControl(control), 1);
        control[5] = 1;
        Expect("control: falling offsets do not", LooksLikeControl(control), 0);
    }

    {
        // Mornye's tights: one pass skins from b3 alone, another from b4 and b3.
        const auto read = [](const char* name) {
            std::ifstream f(std::string(WWMI12_TEST_DIR "/") + name, std::ios::binary);
            std::stringstream s;
            s << f.rdbuf();
            return s.str();
        };
        using wwmi12::rabbitfx::IndexedConstantBuffers;
        Expect("bones: pass reading b3 only", IndexedConstantBuffers(read("vs_14440fd64d642564.dxil.txt")), 1u << 3);
        Expect("bones: pass reading b4 and b3", IndexedConstantBuffers(read("vs_b13a3eeb20d0f7b7.dxil.txt")), (1u << 3) | (1u << 4));
        Expect("bones: constant rows are not bones",
               IndexedConstantBuffers("  %1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 4, i1 false)\n"
                                      "  %2 = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %1, i32 7)\n"),
               0);
    }

    // FNV-1 with a zero start, as 3DMigoto's fnv_64_buf: 0*p^'a' = 0x61.
    if (Fnv64("a", 1) != 0x61 || Fnv64("ab", 2) != ((0x61ull * 0x100000001b3ULL) ^ 0x62)) {
        printf("fnv FAIL\n");
        ++g_failed;
    }

    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
