// GPU (OpenCL) version of the Wiener merge in merge.cpp (roadmap 3.3, 4.1): the same 16x16 tiles
// at a stride of 8, raised cosine window, noise model and pairwise Wiener weights, so its output
// matches the CPU merge to float rounding. Alignment stays on the CPU.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "merge.h"

namespace lumen {

// Merges frames[0..count-1] (width x height Bayer) into out with ref as the reference.
// offsets: count x ny x nx tile offsets (dx, dy) in plane pixels, row-major per frame; the
// reference's are ignored. nx, ny: tiles per plane row and column (tiles_for in merge.cpp).
// noise_s, noise_o, white and temporal come from p. On success fills the gpu_* timings and, with
// p.stats, stats->rejected (per frame); on failure returns false with a reason in *err and leaves
// out undefined.
bool merge_tiles_gpu(int width, int height, const MergeInput* frames, int count, int ref,
                     const int16_t* offsets, int nx, int ny, const MergeParams& p, float* out,
                     MergeStats* stats, std::string* err);

// Sets up OpenCL and builds the merge kernel without statistics ahead of the first merge. Returns
// false with the reason in *info, or true with the build time and kernel resources.
bool merge_gpu_warmup(std::string* info);

}  // namespace lumen
