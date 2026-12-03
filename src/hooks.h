#pragma once
#include <cstdint>
#include <vector>

namespace wwmi12 {

// Hooks D3D12CreateDevice. The rest of the hooks go on when the game creates a device.
bool InstallCreateDeviceHook();

// For injection after device creation: hooks through a throwaway device reference.
void LateAttach();

bool DeviceSeen();
uint64_t TexturesHashed();
uint64_t TexturesMatched();
void LogTextureCounters();

// 3DMigoto's hash of a texture whose top mip's rows hash to crc, with the format the game's
// textures were found to have (TYPELESS for block formats, the format itself otherwise) and a
// full mip chain.
uint32_t TextureHash11(uint32_t crc, uint32_t width, uint32_t height, uint32_t dxgiFormat);
// Mod texture hashes the game has shown this session.
std::vector<uint32_t> SeenTextureHashes();

// Installed draw hooks whose patch is no longer in the game's code.
int BrokenDrawHooks();

}  // namespace wwmi12
