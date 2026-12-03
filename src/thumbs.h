// Small thumbnails of textures, rendered on the GPU: block-compressed formats (BC7 above
// all) need no decoder here, and the game's textures are read where they are. A pixel
// shader samples each texture, as the game's own pixel shaders do, so textures stay in the
// state the game keeps them in: no barriers on resources that are not ours.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <vector>

#include "hashfix.h"

namespace wwmi12::thumbs {

struct Job {
    uint64_t srv = 0;         // A CPU-only SRV descriptor of a 2D texture.
    float rect[4] = {0, 0, 1, 1};  // The part of the texture to show: u0, v0, u1, v1.
    float lod = 0;            // Mip to sample.
};

// Keeps a copy of a CPU-only descriptor (the game recycles its own) in a heap of ours,
// until Forget. Returns 0 when that heap is full.
uint64_t Keep(ID3D12Device* device, uint64_t srcCpu);
void Forget();

// Renders the jobs, at most a few thousand. False when the GPU work failed; the thumbs
// of jobs it could not render are left black.
bool Render(ID3D12Device* device, const std::vector<Job>& jobs, std::vector<hashfix::Thumb>* out);

// The mip of a w x h texture closest to a thumbnail's size.
float LodFor(uint32_t width, uint32_t height, uint32_t mips);

}  // namespace wwmi12::thumbs
