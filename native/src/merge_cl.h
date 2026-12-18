// GPU (OpenCL) version of merge.cpp (roadmap 3.3, 4.1). merge_tiles_gpu is the Wiener merge alone:
// the same 16x16 tiles at a stride of 8, raised cosine window, noise model and pairwise Wiener
// weights, so its output matches the CPU merge to float rounding. merge_packed_gpu runs the whole
// pipeline from the camera's packed frames: unpack, grey pyramid, reference choice and alignment
// in integer arithmetic (the same offsets as the CPU), then that merge.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "merge.h"

typedef struct AHardwareBuffer AHardwareBuffer;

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

// Packed camera frames: RAW10 (4 pixels in 5 bytes) or RAW16, row_stride bytes per row, either in
// memory the CPU reads (data, copied to the GPU) or in AHardwareBuffers the GPU imports without a
// copy (ahb, at least row_stride x height bytes each, not written during the merge).
struct PackedFrames {
    int width = 0, height = 0, row_stride = 0;
    bool raw10 = true;
    std::vector<const uint8_t*> data;   // one per frame, or empty with ahb
    std::vector<AHardwareBuffer*> ahb;  // one per frame, or empty with data
};

// merge_bayer (merge.h) on packed frames, entirely on the GPU. meta gives each frame's black levels
// and scale (raw is unused). width must be a multiple of 4, height even. Fills stats as merge_bayer
// does, with gpu and gpu_align set; on failure returns false with the reason in *err, leaving out
// undefined and stats unchanged apart from build times.
bool merge_packed_gpu(const PackedFrames& frames, const MergeInput* meta, int count, const MergeParams& p,
                      float* out, MergeStats* stats, std::string* err);

// Sets up OpenCL and builds the merge kernel without statistics and the alignment kernels ahead of
// the first merge; with sizes, also makes merge_packed_gpu's buffers for count frames of width x
// height, which it keeps between merges until merge_gpu_release. Returns false with the reason in
// *info, or true with the build time, kernel resources and workspace size.
bool merge_gpu_warmup(int width, int height, int count, std::string* info);

// Frees merge_packed_gpu's buffers (they are made again on the next merge).
void merge_gpu_release();

// Keeps compiled GPU programs in dir (made if missing), keyed by their source, build options,
// device and driver: a later process loads them in a few ms instead of compiling (~1 s for all).
// Null or empty: no cache. Applies to programs not yet built in this process.
void merge_gpu_cache(const char* dir);

}  // namespace lumen
