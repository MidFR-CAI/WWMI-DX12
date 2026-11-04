// Per-command-list state. Lists are recorded by one thread at a time, so a T
// needs no lock; the shards only protect the pointer table. Entries live until
// process exit, and D3D12 reuses list objects, so the table stays small.
#pragma once
#include <windows.h>

#include <cstdint>
#include <unordered_map>

namespace wwmi12 {

template <class T>
class ListTable {
public:
    T* Get(void* list) {
        static thread_local void* cachedList = nullptr;
        static thread_local T* cachedState = nullptr;
        if (list == cachedList) return cachedState;
        Shard& s = shards_[(reinterpret_cast<uintptr_t>(list) >> 6) % kShards];
        T* state = nullptr;
        AcquireSRWLockShared(&s.lock);
        auto it = s.lists.find(list);
        if (it != s.lists.end()) state = it->second;
        ReleaseSRWLockShared(&s.lock);
        if (!state) {
            AcquireSRWLockExclusive(&s.lock);
            auto& slot = s.lists[list];
            if (!slot) slot = new T();
            state = slot;
            ReleaseSRWLockExclusive(&s.lock);
        }
        cachedList = list;
        cachedState = state;
        return state;
    }

private:
    struct Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<void*, T*> lists;
    };
    static constexpr size_t kShards = 32;
    Shard shards_[kShards];
};

}  // namespace wwmi12
