#include "hashfix.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

namespace wwmi12::hashfix {
namespace {

constexpr float kMinScore = 0.6f;    // Below this, the best match is not trusted.
constexpr float kMinMargin = 0.04f;  // Nor when the runner-up is this close.

std::string Hex(uint32_t h) {
    char s[16];
    snprintf(s, sizeof(s), "%08x", h);
    return s;
}

}  // namespace

float Similarity(const Thumb& a, const Thumb& b) {
    constexpr int n = kThumbSize * kThumbSize;
    float total = 0;
    int channels = 0;
    float meanGap = 0;
    for (int c = 0; c < 3; ++c) {
        double ma = 0, mb = 0;
        for (int i = 0; i < n; ++i) {
            ma += a[i * 4 + c];
            mb += b[i * 4 + c];
        }
        ma /= n;
        mb /= n;
        meanGap += static_cast<float>(std::fabs(ma - mb) / 255.0);
        double sab = 0, saa = 0, sbb = 0;
        for (int i = 0; i < n; ++i) {
            const double da = a[i * 4 + c] - ma, db = b[i * 4 + c] - mb;
            sab += da * db;
            saa += da * da;
            sbb += db * db;
        }
        // A flat channel in both says nothing about the layout; flat in one only, a lot.
        const double flat = 4.0 * n;  // A spread of about 2 levels.
        if (saa < flat && sbb < flat) continue;
        total += (saa < flat || sbb < flat) ? 0.0f : static_cast<float>(sab / std::sqrt(saa * sbb));
        ++channels;
    }
    if (!channels) return 1.0f - meanGap / 3.0f * 4.0f;  // Both flat: alike if their colours are.
    return total / channels;
}

Result MatchMeshes(const std::vector<GameDraw>& draws, const std::vector<ModMesh>& mods, const std::vector<uint32_t>& allModHashes) {
    Result r;
    const std::set<uint32_t> modHashes(allModHashes.begin(), allModHashes.end());
    std::map<uint32_t, std::set<std::pair<uint32_t, uint32_t>>> drawn;  // Mesh -> its draws.
    for (const GameDraw& d : draws) drawn[d.vb0].insert({d.first, d.count});
    for (const ModMesh& m : mods) {
        if (m.components.empty() || drawn.count(m.vb0)) continue;
        std::vector<uint32_t> fits;
        for (const auto& [vb0, ranges] : drawn) {
            if (modHashes.count(vb0)) continue;  // Some mod's mesh already.
            bool all = true;
            for (const auto& c : m.components) all = all && ranges.count(c);
            if (all) fits.push_back(vb0);
        }
        if (fits.size() == 1) {
            r.changes[m.file].push_back({m.vb0, fits[0], true, 1.0f});
            r.notes.push_back(m.file + ": mesh " + Hex(m.vb0) + " -> " + Hex(fits[0]) + " (all " + std::to_string(m.components.size()) +
                              " components drawn by it)");
        } else if (fits.size() > 1) {
            r.notes.push_back(m.file + ": mesh " + Hex(m.vb0) + " not drawn, and " + std::to_string(fits.size()) +
                              " drawn meshes have all its components: left as it is");
        }
    }
    return r;
}

Result MatchTextures(const std::vector<GameDraw>& draws, const std::vector<GameTexture>& textures, const std::vector<ModMesh>& mods,
                     const std::vector<Thumb>& thumbs, const std::vector<uint32_t>& seenList) {
    Result r;
    const std::set<uint32_t> seen(seenList.begin(), seenList.end());
    std::set<uint32_t> captured;
    for (const GameTexture& t : textures) {
        if (t.hash) captured.insert(t.hash);
    }
    for (const ModMesh& m : mods) {
        std::set<int> candidates;
        bool drawn = false;
        for (const GameDraw& d : draws) {
            if (d.vb0 != m.vb0) continue;
            drawn = true;
            for (int t : d.textures) candidates.insert(t);
        }
        if (!drawn) continue;
        std::vector<const ModTexture*> missing;
        for (const ModTexture& t : m.textures) {
            if (!seen.count(t.hash) && !captured.count(t.hash)) missing.push_back(&t);
        }
        if (missing.empty()) continue;
        std::vector<int> pool;
        int unhashable = 0;
        for (int t : candidates) {
            const GameTexture& g = textures[t];
            if (g.shared || g.known || g.thumb < 0) continue;
            if (!g.hash) {
                ++unhashable;
                continue;
            }
            pool.push_back(t);
        }
        // Every pair's score: the best of the mod file's views.
        struct Pair {
            float score;
            size_t mod;
            int game;
        };
        std::vector<Pair> pairs;
        std::vector<std::vector<float>> byMod(missing.size());
        for (size_t i = 0; i < missing.size(); ++i) {
            for (int g : pool) {
                float best = -1;
                for (int v : missing[i]->thumbs) {
                    if (v >= 0) best = std::max(best, Similarity(thumbs[v], thumbs[textures[g].thumb]));
                }
                pairs.push_back({best, i, g});
                byMod[i].push_back(best);
            }
            std::sort(byMod[i].rbegin(), byMod[i].rend());
        }
        std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.score > b.score; });
        std::set<size_t> modDone;
        std::set<int> gameDone;
        for (const Pair& p : pairs) {
            if (modDone.count(p.mod) || gameDone.count(p.game)) continue;
            const auto& scores = byMod[p.mod];
            const float second = scores.size() > 1 ? scores[1] : -1.0f;
            const std::string what = m.file + ": texture " + Hex(missing[p.mod]->hash);
            if (p.score < kMinScore) break;  // Sorted: the rest are weaker.
            modDone.insert(p.mod);
            if (p.score - second < kMinMargin) {
                char s[160];
                snprintf(s, sizeof(s), " best match %s (%.2f) is too close to the next (%.2f): left as it is", Hex(textures[p.game].hash).c_str(),
                         p.score, second);
                r.notes.push_back(what + s);
                continue;
            }
            gameDone.insert(p.game);
            r.changes[m.file].push_back({missing[p.mod]->hash, textures[p.game].hash, false, p.score});
            char s[96];
            snprintf(s, sizeof(s), " -> %s (alike %.2f, next %.2f)", Hex(textures[p.game].hash).c_str(), p.score, second);
            r.notes.push_back(what + s);
        }
        for (size_t i = 0; i < missing.size(); ++i) {
            if (modDone.count(i)) continue;
            ++r.missingLeft;
            char s[160];
            snprintf(s, sizeof(s), " not shown by the game, and no texture of this character looks like it (best %.2f of %zu)",
                     byMod[i].empty() ? 0.0f : byMod[i][0], pool.size());
            r.notes.push_back(m.file + ": texture " + Hex(missing[i]->hash) + s);
        }
        r.unhashable += unhashable;
        if (unhashable) {
            r.notes.push_back(m.file + ": " + std::to_string(unhashable) +
                              " of this character's textures were never seen whole (still streaming in): get closer and press again");
        }
    }
    return r;
}

int RewriteHashes(std::string* text, const std::vector<Change>& changes) {
    std::map<uint32_t, uint32_t> to;
    for (const Change& c : changes) to[c.from] = c.to;
    std::string out;
    out.reserve(text->size());
    int changed = 0;
    size_t at = 0;
    while (at < text->size()) {
        size_t end = text->find('\n', at);
        end = end == std::string::npos ? text->size() : end + 1;
        std::string line = text->substr(at, end - at);
        // "hash = 1a2b3c4d", any case and spacing, nothing after but whitespace or a comment.
        size_t i = line.find_first_not_of(" \t");
        if (i != std::string::npos && line.size() - i >= 4 && _strnicmp(line.c_str() + i, "hash", 4) == 0) {
            size_t j = line.find_first_not_of(" \t", i + 4);
            if (j != std::string::npos && line[j] == '=') {
                const size_t k = line.find_first_not_of(" \t", j + 1);
                if (k != std::string::npos && k + 8 <= line.size()) {
                    char* stop = nullptr;
                    const std::string digits = line.substr(k, 8);
                    const unsigned long v = strtoul(digits.c_str(), &stop, 16);
                    const bool whole = stop == digits.c_str() + 8 && (k + 8 == line.size() || !isxdigit(static_cast<unsigned char>(line[k + 8])));
                    const auto it = to.find(static_cast<uint32_t>(v));
                    if (whole && it != to.end()) {
                        line.replace(k, 8, Hex(it->second));
                        ++changed;
                    }
                }
            }
        }
        out += line;
        at = end;
    }
    *text = std::move(out);
    return changed;
}

}  // namespace wwmi12::hashfix
