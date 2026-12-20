// Merging a burst described by an LBF manifest: shared by lumen-cli and the app (liblumen.so).
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "lbf.h"
#include "merge.h"

typedef struct AHardwareBuffer AHardwareBuffer;

namespace lumen {

struct MergeRun {
    std::vector<float> out;   // merged Bayer, black-subtracted raw units at the newest frame's exposure
    MergeStats stats;
    int first = 0;            // index in the burst of raw[0]
    int ref = 0;              // the reference frame's index in the burst
    std::vector<float> scale; // per merged frame
    double unpack_ms = 0;     // merge_packed: unpacking on the CPU (when the GPU pipeline didn't run)
    // The noise model the merge used (normalised, per 2x2 position): Lumen's calibration, or the
    // HAL's noise profile.
    bool noise_calibrated = false;
    float noise_s[4] = {}, noise_o[4] = {};
};

// Merges raw[k] = burst frame (first + k), unpacked. The newest frame sets the exposure scale and
// the noise model; mp.ref (if >= 0) is a burst index. Hot pixels (mp.hot_*) are replaced in raw.
bool merge_frames(const Burst& b, std::vector<std::vector<uint16_t>>& raw, int first, MergeParams mp,
                  MergeRun* run);

// Merges burst frames first .. first + n - 1 from their packed bytes (packed[k] is frame first + k,
// b.row_stride bytes per row). With mp.gpu the whole pipeline runs on the GPU (merge_packed_gpu);
// without, or when that fails (the reason in run->stats.gpu_error), the frames are unpacked on the
// CPU and merged by merge_frames. uncached: the bytes are in memory the CPU reads slowly byte by
// byte (GPU-usable pool buffers), so the CPU unpack bulk-copies each frame first.
bool merge_packed(const Burst& b, const std::vector<const uint8_t*>& packed, int first, MergeParams mp,
                  bool uncached, MergeRun* run);

// The GPU pipeline of merge_packed on frames in AHardwareBuffers (ahb[k] is frame first + k), which
// OpenCL reads in place: no CPU access, no copy. False with the reason in *err if it fails; there
// is no fallback here.
bool merge_ahb_gpu(const Burst& b, const std::vector<AHardwareBuffer*>& ahb, int first, MergeParams mp,
                   MergeRun* run, std::string* err);

}  // namespace lumen
