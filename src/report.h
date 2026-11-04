#pragma once
#include <vector>

#include "capture.h"

namespace wwmi12 {

// Loads the mods' hashes. Runs on the job thread, at startup and on reload.
void LoadModIndex();

// Null until LoadModIndex has finished. An index never changes; a reload makes a new one.
const class ModIndex* GetModIndex();

// Writes frame.log and crossref.log. Runs on the job thread.
void WriteFrameReport(const std::vector<DrawEvent>& frame, const FrameCounters& counters);

}  // namespace wwmi12
