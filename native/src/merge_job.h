// Merging a burst described by an LBF manifest: shared by lumen-cli and the app (liblumen.so).
#pragma once

#include <stdint.h>

#include <vector>

#include "lbf.h"
#include "merge.h"

namespace lumen {

struct MergeRun {
    std::vector<float> out;   // merged Bayer, black-subtracted raw units at the newest frame's exposure
    MergeStats stats;
    int first = 0;            // index in the burst of raw[0]
    int ref = 0;              // the reference frame's index in the burst
    std::vector<float> scale; // per merged frame
};

// Merges raw[k] = burst frame (first + k), unpacked. The newest frame sets the exposure scale and
// the noise model; mp.ref (if >= 0) is a burst index.
bool merge_frames(const Burst& b, const std::vector<std::vector<uint16_t>>& raw, int first, MergeParams mp,
                  MergeRun* run);

}  // namespace lumen
