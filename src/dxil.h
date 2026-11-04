// DXIL disassembly through Microsoft's dxcompiler.dll, shipped next to wwmi12.dll.
#pragma once
#include <cstddef>
#include <optional>
#include <string>

namespace wwmi12::dxil {

// Slow (milliseconds) and loads a 14 MB DLL on first use: job thread only.
std::optional<std::string> Disassemble(const void* code, size_t size);

}  // namespace wwmi12::dxil
