#include "capture.h"

#include <memory>
#include <mutex>

#include "common.h"
#include "listtable.h"
#include "report.h"

namespace wwmi12::capture {
namespace {

enum State { kIdle, kArmed, kWarming, kLive };

constexpr ULONGLONG kNoPresentFrameMs = 200;  // Frame length if Present could not be hooked.

struct ListState {
    uint32_t generation = 0;
    void* pso = nullptr;
    IbView ib;
    VbView vb[kMaxVb];
    std::vector<DrawEvent> draws;
};

ListTable<ListState>* g_lists = new ListTable<ListState>();

std::atomic<int> g_state{kIdle};
std::atomic<uint32_t> g_generation{1};
std::atomic<uint64_t> g_drawInstanced{0}, g_executeIndirect{0};
std::atomic<bool> g_sawPresent{false};
std::atomic<ULONGLONG> g_lastTick{0};

std::mutex g_frameMu;
std::vector<DrawEvent>* g_frame = new std::vector<DrawEvent>();
FrameCounters g_counters;

ListState* Lookup(void* list) { return g_lists->Get(list); }

// State from an earlier capture is dropped lazily, on the thread recording the list.
ListState* Current(void* list) {
    ListState* s = Lookup(list);
    const uint32_t gen = g_generation.load(std::memory_order_relaxed);
    if (s->generation != gen) {
        s->generation = gen;
        s->pso = nullptr;
        s->ib = {};
        for (auto& v : s->vb) v = {};
        s->draws.clear();
    }
    return s;
}

void Advance() {
    switch (g_state.load()) {
        case kArmed:
            {
                std::lock_guard lock(g_frameMu);
                g_frame->clear();
                g_counters = {};
            }
            g_drawInstanced = 0;
            g_executeIndirect = 0;
            g_generation.fetch_add(1);
            g_recording.store(true);
            g_state.store(kWarming);
            break;
        case kWarming:
            g_drawInstanced = 0;
            g_executeIndirect = 0;
            g_state.store(kLive);
            break;
        case kLive: {
            g_recording.store(false);
            auto frame = std::make_shared<std::vector<DrawEvent>>();
            FrameCounters counters;
            {
                std::lock_guard lock(g_frameMu);
                frame->swap(*g_frame);
                counters = g_counters;
            }
            counters.drawInstanced = g_drawInstanced.load();
            counters.executeIndirect = g_executeIndirect.load();
            g_state.store(kIdle);
            PostJob([frame, counters] { WriteFrameReport(*frame, counters); });
            break;
        }
        default:
            break;
    }
}

}  // namespace

std::atomic<bool> g_recording{false};

void Request() {
    int expected = kIdle;
    if (g_state.compare_exchange_strong(expected, kArmed)) {
        LogInfo("capture requested");
    }
}

bool Idle() { return g_state.load() == kIdle; }

void OnPresent() {
    g_sawPresent.store(true, std::memory_order_relaxed);
    if (g_state.load(std::memory_order_relaxed) != kIdle) Advance();
}

void OnExecute(UINT count, ID3D12CommandList* const* lists) {
    const int state = g_state.load(std::memory_order_relaxed);
    if (state == kIdle) return;

    if (state == kLive) {
        std::lock_guard lock(g_frameMu);
        const uint32_t submission = static_cast<uint32_t>(g_counters.submissions++);
        for (UINT i = 0; i < count; ++i) {
            ListState* s = Lookup(lists[i]);
            if (s->generation != g_generation.load(std::memory_order_relaxed)) {
                ++g_counters.listsNotTracked;
                continue;
            }
            for (DrawEvent& d : s->draws) {
                d.submission = submission;
                g_frame->push_back(d);
            }
            s->draws.clear();
        }
    }

    // Without a Present hook, time the capture from submissions instead.
    if (!g_sawPresent.load(std::memory_order_relaxed)) {
        const ULONGLONG now = GetTickCount64();
        if (now - g_lastTick.load(std::memory_order_relaxed) >= kNoPresentFrameMs) {
            g_lastTick.store(now, std::memory_order_relaxed);
            Advance();
        }
    }
}

void OnReset(void* list, void* pso) {
    ListState* s = Current(list);
    s->pso = pso;
    s->ib = {};
    for (auto& v : s->vb) v = {};
    s->draws.clear();
}

void OnSetPipelineState(void* list, void* pso) { Current(list)->pso = pso; }

void OnSetIndexBuffer(void* list, const D3D12_INDEX_BUFFER_VIEW* view) {
    ListState* s = Current(list);
    if (view) {
        s->ib = {view->BufferLocation, view->SizeInBytes, static_cast<uint32_t>(view->Format)};
    } else {
        s->ib = {};
    }
}

void OnSetVertexBuffers(void* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    ListState* s = Current(list);
    for (UINT i = 0; i < count && start + i < kMaxVb; ++i) {
        if (views) {
            s->vb[start + i] = {views[i].BufferLocation, views[i].SizeInBytes, views[i].StrideInBytes};
        } else {
            s->vb[start + i] = {};
        }
    }
}

void OnDrawIndexed(void* list, UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance) {
    ListState* s = Current(list);
    DrawEvent d{};
    d.indexCount = indexCount;
    d.instanceCount = instanceCount;
    d.startIndex = startIndex;
    d.baseVertex = baseVertex;
    d.startInstance = startInstance;
    d.pso = s->pso;
    d.ib = s->ib;
    for (int i = 0; i < kMaxVb; ++i) d.vb[i] = s->vb[i];
    s->draws.push_back(d);
}

void OnDrawInstanced() { g_drawInstanced.fetch_add(1, std::memory_order_relaxed); }
void OnExecuteIndirect() { g_executeIndirect.fetch_add(1, std::memory_order_relaxed); }

}  // namespace wwmi12::capture
