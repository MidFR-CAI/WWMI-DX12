#include "report.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <unordered_map>

#include "common.h"
#include "hash.h"
#include "modindex.h"
#include "pso.h"
#include "tracker.h"

namespace wwmi12 {
namespace {

// Replaced as a whole on reload. Old indices stay alive: a draw may still read one.
std::atomic<ModIndex*> g_mods{new ModIndex()};
std::atomic<bool> g_modsReady{false};

constexpr uint32_t kBindVb = 0x1, kBindIb = 0x2, kBindSrv = 0x8, kBindUav = 0x80;
constexpr uint32_t kMiscRaw = 0x20;
constexpr uint32_t kCpuWrite = 0x10000;

// DX11 descs UE4's RHI plausibly gives a mesh buffer. The offline test against
// the mods proved usage=0 bind=VB|SRV|UAV for shape keys. DX12 has no such desc,
// so 3DMigoto's hash has to be reproduced by trying these.
struct Flags {
    uint32_t usage, bind, cpu, misc;
};
std::vector<Flags> Candidates(bool indexBuffer) {
    const uint32_t base = indexBuffer ? kBindIb : kBindVb;
    std::vector<Flags> out;
    for (uint32_t extra : {0u, kBindSrv, kBindSrv | kBindUav, kBindUav}) {
        for (uint32_t misc : {0u, kMiscRaw}) {
            out.push_back({0, base | extra, 0, misc});
            out.push_back({2, base | extra, kCpuWrite, misc});
        }
    }
    return out;
}

struct Slot {
    bool bound = false;
    bool hasBuffer = false;
    bool hasCopy = false;
    Heap heap = Heap::Unknown;
    uint32_t viewSize = 0;
    uint32_t dataCrc = 0;
    uint64_t copyOffset = 0;  // Of the view inside the uploaded range.
    uint64_t copySize = 0;
    uint32_t copyWrites = 0;
    uint32_t matched = 0;
    bool isMatched = false;
    BufferDesc11 matchedDesc{};
    bool matchedWithData = false;
};

bool TryMatch(uint32_t seed, bool withData, uint32_t byteWidth, const Flags& f, Slot* s) {
    BufferDesc11 d{byteWidth, f.usage, f.bind, f.cpu, f.misc, 0};
    const uint32_t h = BufferHash(seed, d);
    if (!g_mods.load(std::memory_order_acquire)->Has(h)) return false;
    s->matched = h;
    s->isMatched = true;
    s->matchedDesc = d;
    s->matchedWithData = withData;
    return true;
}

Slot Resolve(uint64_t va, uint32_t viewSize, bool indexBuffer) {
    Slot s;
    if (!va) return s;
    s.bound = true;
    s.viewSize = viewSize;
    auto& tracker = GetTracker();
    if (auto b = tracker.FindBuffer(va)) {
        s.hasBuffer = true;
        s.heap = b->heap;
    }
    if (auto c = tracker.FindCopy(va)) {
        s.hasCopy = true;
        s.dataCrc = c->dataCrc;
        s.copyOffset = va - c->va;
        s.copySize = c->size;
        s.copyWrites = c->count;
    }
    static const std::vector<Flags> vbFlags = Candidates(false);
    static const std::vector<Flags> ibFlags = Candidates(true);
    const auto& flags = indexBuffer ? ibFlags : vbFlags;
    for (const Flags& f : flags) {
        if (s.hasCopy && s.copyOffset == 0) {
            if (TryMatch(s.dataCrc, true, static_cast<uint32_t>(s.copySize), f, &s)) return s;
            if (viewSize != s.copySize && TryMatch(s.dataCrc, true, viewSize, f, &s)) return s;
        }
        // A desc-only hash means the buffer was created empty. Uploaded data rules
        // that out, and a same-sized mesh buffer would otherwise match by chance.
        if (!s.hasCopy && TryMatch(0, false, viewSize, f, &s)) return s;
    }
    return s;
}

using SlotKey = std::pair<uint64_t, uint32_t>;

const Slot& Cached(std::map<SlotKey, Slot>& cache, uint64_t va, uint32_t size, bool indexBuffer) {
    auto [it, inserted] = cache.try_emplace({va, size});
    if (inserted) it->second = Resolve(va, size, indexBuffer);
    return it->second;
}

void FormatSlot(FILE* f, const char* name, const Slot& s, uint64_t va, uint32_t stride) {
    fprintf(f, " %s={va=%llx size=%u", name, static_cast<unsigned long long>(va), s.viewSize);
    if (stride) fprintf(f, " stride=%u", stride);
    fprintf(f, " heap=%s", s.hasBuffer ? HeapName(s.heap) : "untracked");
    if (s.hasCopy) {
        fprintf(f, " data=%08x copy=+%llu/%llu", s.dataCrc, static_cast<unsigned long long>(s.copyOffset),
                static_cast<unsigned long long>(s.copySize));
        if (s.copyWrites > 1) fprintf(f, " writes=%u", s.copyWrites);
    } else {
        fprintf(f, " data=none");
    }
    if (s.isMatched) fprintf(f, " MATCH=%08x", s.matched);
    fprintf(f, "}");
}

// Searches a much wider flag space for one specific mod hash. Only run for a
// draw whose index count and first index match that mod, so a hit means something.
bool SolveDesc(uint32_t dataCrc, uint32_t size, uint32_t target, BufferDesc11* out) {
    static const uint32_t strides[] = {0, 4, 8, 12, 16, 20, 24, 28, 32, 40, 48};
    static const std::pair<uint32_t, uint32_t> usage[] = {
        {0, 0}, {1, 0}, {2, 0x10000}, {3, 0x10000}, {3, 0x20000}, {3, 0x30000}};
    for (auto [u, cpu] : usage) {
        for (uint32_t bind = 0; bind < 256; ++bind) {
            for (uint32_t misc : {0u, 0x10u, 0x20u, 0x30u, 0x40u}) {
                for (uint32_t stride : strides) {
                    BufferDesc11 d{size, u, bind, cpu, misc, stride};
                    if (BufferHash(dataCrc, d) == target) {
                        *out = d;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

std::string ModName(const std::string& file) { return file.substr(0, file.find('/')); }

FILE* OpenLog(const wchar_t* name) {
    FILE* f = nullptr;
    _wfopen_s(&f, (LogDir() + L"\\" + name).c_str(), L"wb");
    if (!f) LogError("could not open %s", ToUtf8(name).c_str());
    return f;
}

void WriteCrossref(const std::vector<DrawEvent>& frame, const FrameCounters& counters, std::map<SlotKey, Slot>& vbCache) {
    FILE* f = OpenLog(L"crossref.log");
    if (!f) return;

    size_t tracked = 0, upload = 0, psosKnown = 0;
    std::map<uint32_t, std::set<uint32_t>> matchedDraws, readDraws;
    std::map<uint32_t, std::string> howMatched;
    std::map<std::pair<uint32_t, uint32_t>, std::vector<size_t>> byGeometry;
    std::map<SlotKey, Slot> ibCache;

    for (size_t i = 0; i < frame.size(); ++i) {
        const DrawEvent& d = frame[i];
        byGeometry[{d.startIndex, d.indexCount}].push_back(i);
        const Slot& vb0 = Cached(vbCache, d.vb[0].va, d.vb[0].size, false);
        if (vb0.hasCopy) ++tracked;
        if (vb0.bound && vb0.hasBuffer && vb0.heap == Heap::Upload) ++upload;
        const auto pso = FindPso(d.pso);
        if (pso) ++psosKnown;
        for (int v = 0; v < kMaxVb; ++v) {
            const Slot& s = Cached(vbCache, d.vb[v].va, d.vb[v].size, false);
            if (!s.isMatched) continue;
            matchedDraws[s.matched].insert(static_cast<uint32_t>(i));
            if (pso && (pso->slotsRead & (1u << v))) readDraws[s.matched].insert(static_cast<uint32_t>(i));
            char how[160];
            snprintf(how, sizeof(how), "vb%d %s bw=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x", v,
                     s.matchedWithData ? "data+desc" : "desc-only", s.matchedDesc.byteWidth, s.matchedDesc.usage,
                     s.matchedDesc.bindFlags, s.matchedDesc.cpuAccessFlags, s.matchedDesc.miscFlags);
            howMatched[s.matched] = how;
        }
        const Slot& ib = Cached(ibCache, d.ib.va, d.ib.size, true);
        if (ib.isMatched) {
            matchedDraws[ib.matched].insert(static_cast<uint32_t>(i));
            howMatched[ib.matched] = "ib";
        }
    }

    std::map<HashKind, size_t> kinds;
    for (const auto& [hash, entries] : g_mods.load(std::memory_order_acquire)->All()) ++kinds[entries.front().kind];

    fprintf(f, "wwmi12 cross-reference\r\n");
    fprintf(f, "mods folder: %s\r\n", ToUtf8(g_mods.load(std::memory_order_acquire)->Dir()).c_str());
    fprintf(f, "mods: %zu ini files, %zu unique hashes", g_mods.load(std::memory_order_acquire)->IniCount(), g_mods.load(std::memory_order_acquire)->All().size());
    for (auto [k, n] : kinds) fprintf(f, ", %zu %s", n, HashKindName(k));
    fprintf(f, "\r\n\r\n");

    fprintf(f, "frame: %zu DrawIndexedInstanced, %llu DrawInstanced, %llu ExecuteIndirect, %llu submissions, %llu lists skipped\r\n",
            frame.size(), static_cast<unsigned long long>(counters.drawInstanced),
            static_cast<unsigned long long>(counters.executeIndirect),
            static_cast<unsigned long long>(counters.submissions),
            static_cast<unsigned long long>(counters.listsNotTracked));
    fprintf(f, "draws with an uploaded vb0: %zu of %zu (vb0 in an upload heap: %zu), known PSO: %zu\r\n", tracked, frame.size(), upload, psosKnown);
    fprintf(f, "tracker: %zu buffers, %zu copy records\r\n\r\n", GetTracker().BufferCount(), GetTracker().CopyCount());

    fprintf(f, "== HASH MATCHES: %zu ==\r\n", matchedDraws.size());
    for (const auto& [hash, draws] : matchedDraws) {
        const auto& e = g_mods.load(std::memory_order_acquire)->Entries(hash).front();
        fprintf(f, "%08x %-16s %zu draws (%zu via a slot the PSO reads)  %s/%s  [%s]\r\n", hash, HashKindName(e.kind),
                draws.size(), readDraws[hash].size(), ModName(e.file).c_str(), e.section.c_str(), howMatched[hash].c_str());
    }

    // Independent of any hash: mods record each component's first index and
    // index count. If those show up in the frame, it is the same mesh, and a
    // missing hash match means the desc guess is wrong and not the tracking.
    fprintf(f, "\r\n== GEOMETRY CHECK (per vb0 hash: components found by first index + index count) ==\r\n");
    for (const auto& [hash, entries] : g_mods.load(std::memory_order_acquire)->All()) {
        std::vector<const ModEntry*> components;
        for (const auto& e : entries) {
            if (e.matchFirstIndex && e.matchIndexCount) components.push_back(&e);
        }
        if (components.empty()) continue;

        std::map<SlotKey, size_t> vbVotes;
        size_t found = 0;
        for (const ModEntry* e : components) {
            auto it = byGeometry.find({*e->matchFirstIndex, *e->matchIndexCount});
            if (it == byGeometry.end()) continue;
            ++found;
            std::set<SlotKey> seen;
            for (size_t i : it->second) seen.insert({frame[i].vb[0].va, frame[i].vb[0].size});
            for (const SlotKey& k : seen) ++vbVotes[k];
        }
        if (!found) {
            fprintf(f, "%08x %s: 0/%zu components (not on screen?)\r\n", hash, ModName(components[0]->file).c_str(), components.size());
            continue;
        }
        const auto best = std::max_element(vbVotes.begin(), vbVotes.end(),
                                           [](const auto& a, const auto& b) { return a.second < b.second; });
        const Slot& vb0 = Cached(vbCache, best->first.first, best->first.second, false);
        fprintf(f, "%08x %s: %zu/%zu components, best vb0 has %zu of them, va=%llx size=%u", hash,
                ModName(components[0]->file).c_str(), found, components.size(), best->second,
                static_cast<unsigned long long>(best->first.first), best->first.second);
        if (vb0.hasCopy) {
            fprintf(f, " data=%08x copy=+%llu/%llu", vb0.dataCrc, static_cast<unsigned long long>(vb0.copyOffset),
                    static_cast<unsigned long long>(vb0.copySize));
        } else {
            fprintf(f, " data=none");
        }
        fprintf(f, " heap=%s", vb0.hasBuffer ? HeapName(vb0.heap) : "untracked");
        if (matchedDraws.count(hash)) {
            fprintf(f, " HASH-OK");
        } else if (vb0.hasCopy && best->second == found) {
            BufferDesc11 d;
            const auto size = static_cast<uint32_t>(vb0.copySize);
            if (SolveDesc(vb0.dataCrc, size, hash, &d)) {
                fprintf(f, " SOLVED bw=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x stride=%u", d.byteWidth, d.usage,
                        d.bindFlags, d.cpuAccessFlags, d.miscFlags, d.structureByteStride);
            } else {
                fprintf(f, " NO-HASH (data differs from DX11, or the upload is split)");
            }
        }
        fprintf(f, "\r\n");
    }

    fprintf(f, "\r\n== MOD HASHES NOT SEEN IN THIS FRAME (excluding textures and constant buffers, not tracked yet) ==\r\n");
    for (const auto& [hash, entries] : g_mods.load(std::memory_order_acquire)->All()) {
        const HashKind k = entries.front().kind;
        if (matchedDraws.count(hash) || k == HashKind::Texture || k == HashKind::ConstantBuffer) continue;
        fprintf(f, "%08x %-14s %s/%s\r\n", hash, HashKindName(k), ModName(entries.front().file).c_str(),
                entries.front().section.c_str());
    }
    fclose(f);
}

}  // namespace

void LoadModIndex() {
    ModIndex* mods = new ModIndex();
    mods->Load(DefaultModsDir());
    LogInfo("mods: %zu ini files, %zu unique hashes in %s", mods->IniCount(), mods->All().size(), ToUtf8(mods->Dir()).c_str());
    if (mods->All().empty()) LogError("no mod hashes found; set WWMI12_MODS to the Mods folder");
    g_mods.store(mods, std::memory_order_release);
    g_modsReady.store(true, std::memory_order_release);
}

const ModIndex* GetModIndex() { return g_modsReady.load(std::memory_order_acquire) ? g_mods.load(std::memory_order_acquire) : nullptr; }

void WriteFrameReport(const std::vector<DrawEvent>& frame, const FrameCounters& counters) {
    Guard("WriteFrameReport", [&] {
        FILE* f = OpenLog(L"frame.log");
        if (!f) return;
        fprintf(f, "# one line per DrawIndexedInstanced, in submission order\r\n");
        fprintf(f, "# data=crc32c of the uploaded bytes, copy=+offset/size of the upload this view sits in\r\n");
        fprintf(f, "# shader hashes: B=DXBC (comparable with 3DMigoto), I=DXIL\r\n");
        std::map<SlotKey, Slot> ibCache, vbCache;
        for (size_t i = 0; i < frame.size(); ++i) {
            const DrawEvent& d = frame[i];
            fprintf(f, "%zu sub=%u indices=%u first=%u base=%d instances=%u startInst=%u", i, d.submission, d.indexCount,
                    d.startIndex, d.baseVertex, d.instanceCount, d.startInstance);
            if (auto pso = FindPso(d.pso)) {
                fprintf(f, " vs=%016llx%c ps=%016llx%c", static_cast<unsigned long long>(pso->vs.hash), pso->vs.format,
                        static_cast<unsigned long long>(pso->ps.hash), pso->ps.format);
            } else {
                fprintf(f, " pso=%p(unknown)", d.pso);
            }
            FormatSlot(f, "ib", Cached(ibCache, d.ib.va, d.ib.size, true), d.ib.va, 0);
            fprintf(f, " ibfmt=%u", d.ib.format);
            for (int v = 0; v < kMaxVb; ++v) {
                if (!d.vb[v].va) continue;
                char name[8];
                snprintf(name, sizeof(name), "vb%d", v);
                FormatSlot(f, name, Cached(vbCache, d.vb[v].va, d.vb[v].size, false), d.vb[v].va, d.vb[v].stride);
            }
            fprintf(f, "\r\n");
        }
        // Each distinct input layout once, so the vertex format can be read off.
        std::set<std::string> layouts;
        for (const DrawEvent& d : frame) {
            if (auto pso = FindPso(d.pso)) {
                if (!pso->inputLayout.empty()) layouts.insert(pso->inputLayout);
            }
        }
        fprintf(f, "\r\n# input layouts (semantic@slot+offset:dxgiformat)\r\n");
        for (const auto& l : layouts) fprintf(f, "%s\r\n", l.c_str());
        fclose(f);
        WriteCrossref(frame, counters, vbCache);

        // frame.log is always the latest; numbered copies keep every F10 of this run.
        static int captureNumber = 0;
        const std::wstring n = std::to_wstring(++captureNumber);
        CopyFileW((LogDir() + L"\\frame.log").c_str(), (LogDir() + L"\\frame." + n + L".log").c_str(), FALSE);
        CopyFileW((LogDir() + L"\\crossref.log").c_str(), (LogDir() + L"\\crossref." + n + L".log").c_str(), FALSE);
        LogInfo("capture %d written: %zu draws", captureNumber, frame.size());
    });
}

}  // namespace wwmi12
