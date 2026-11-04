#pragma once
#include <cstdint>

namespace wwmi12 {

// Hooks D3D12CreateDevice. The rest of the hooks go on when the game creates a device.
bool InstallCreateDeviceHook();

// For injection after device creation: hooks through a throwaway device reference.
void LateAttach();

bool DeviceSeen();
uint64_t TexturesHashed();
uint64_t TexturesMatched();
void LogTextureCounters();

// Installed draw hooks whose patch is no longer in the game's code.
int BrokenDrawHooks();

}  // namespace wwmi12
