// Burst align and merge on Bayer data (roadmap 4.1), CPU reference version.
// After Hasinoff et al. 2016, "Burst photography for high dynamic range and low-light imaging on
// mobile cameras": tile alignment on a 4-level pyramid of the 2x2-binned frames, then a pairwise
// Wiener merge of 16x16 tiles per Bayer plane in the DFT domain, driven by the noise model.
#pragma once

#include <stdint.h>

#include <vector>

namespace lumen {

struct MergeInput {
    const uint16_t* raw = nullptr;   // width x height Bayer, tightly packed
    float black[4] = {};             // per 2x2 position, row-major
    float scale = 1;                 // (raw - black) * scale matches the reference's exposure
};

struct MergeParams {
    int ref = -1;                    // reference frame; -1: the sharpest of the newest 3
    float temporal = 8;              // c in A = |D|^2 / (|D|^2 + c * E|D_noise|^2)
    int threads = 0;                 // 0: all cores
    // The reference's noise model (Android's normalised S, O per 2x2 position) and white level.
    float noise_s[4] = {}, noise_o[4] = {};
    float white = 1023;
};

struct MergeStats {
    int ref = 0;
    double gray_ms = 0, align_ms = 0, merge_ms = 0;
    std::vector<double> mean_shift;  // per frame: mean |offset| of the finest-level tiles, raw pixels
    std::vector<double> rejected;    // per frame: mean Wiener weight A (0 = fully merged, 1 = rejected)
};

// out: width x height black-subtracted Bayer values (raw units, the reference's exposure).
// width and height must be even. Returns false on bad arguments.
bool merge_bayer(int width, int height, const MergeInput* frames, int count, const MergeParams& p,
                 float* out, MergeStats* stats);

}  // namespace lumen
