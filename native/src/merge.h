// Burst align and merge on Bayer data (roadmap 4.1), CPU reference version.
// After Hasinoff et al. 2016, "Burst photography for high dynamic range and low-light imaging on
// mobile cameras": tile alignment on a 4-level pyramid of the 2x2-binned frames, then a pairwise
// Wiener merge of 16x16 tiles per Bayer plane in the DFT domain, driven by the noise model.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace lumen {

struct MergeInput {
    const uint16_t* raw = nullptr;   // width x height Bayer, tightly packed
    float black[4] = {};             // per 2x2 position, row-major
    float scale = 1;                 // (raw - black) * scale matches the reference's exposure
};

struct MergeParams {
    int ref = -1;                    // reference frame; -1: the sharpest of the newest 3
    float temporal = 8;              // c in A = |D|^2 / (|D|^2 + c * E|D_noise|^2): 8 as in Hasinoff et
                                     // al. 2016, with the calibrated noise model (noise.h)
    int threads = 0;                 // 0: all cores
    bool gpu = true;                 // merge on the GPU (OpenCL) when it is available, else the CPU
    bool stats = false;              // also fill MergeStats::offsets, and on the GPU measure
                                     // MergeStats::rejected (~15% slower; the CPU always does)
    // The reference's noise model (Android's normalised S, O per 2x2 position) and white level.
    // merge_job.cpp sets them from Lumen's calibration (noise.h) where it has one, else, or with
    // hal_noise, from the newest frame's android.sensor.noiseProfile.
    float noise_s[4] = {}, noise_o[4] = {};
    float white = 1023;
    bool hal_noise = false;
    // Hot pixels (hot.h), replaced in every frame before the alignment by merge_frames and
    // merge_packed_gpu (not merge_bayer): hot_list[0..hot_count) (indices y * width + x) and, with
    // hot_find, those hot_find() finds at hot_threshold, which MergeStats::hot_found lists.
    const int32_t* hot_list = nullptr;
    int hot_count = 0;
    bool hot_find = false;
    int hot_threshold = 12;
};

struct MergeStats {
    int ref = 0;
    double gray_ms = 0, align_ms = 0, merge_ms = 0;
    bool gpu = false;                // the merge ran on the GPU
    bool gpu_align = false;          // so did the unpack, pyramid and alignment (merge_packed_gpu)
    bool gpu_import = false;         // ...reading the packed frames in place (imported, no upload)
    std::string gpu_error;           // why a requested GPU merge fell back to the CPU
    // GPU merge parts (within merge_ms): program build (first use only), frame upload (or import),
    // the merge kernels (profiled) and reading the result back.
    double gpu_build_ms = 0, gpu_upload_ms = 0, gpu_kernel_ms = 0, gpu_read_ms = 0;
    double gpu_align_ms = 0;         // with gpu_align: the alignment kernels (profiled, within align_ms)
    double gpu_alloc_ms = 0;         // with gpu_align: making its GPU buffers, when this merge had to
    std::string gpu_info;            // with the build: the compiled kernel's memory use
    std::vector<double> mean_shift;  // per frame: mean |offset| of the finest-level tiles, raw pixels
    std::vector<double> rejected;    // per frame: mean Wiener weight A (0 = fully merged, 1 = rejected);
                                     // empty after a GPU merge without p.stats
    std::vector<int16_t> offsets;    // with p.stats: finest-level tile offsets (dx, dy), count x ny x nx,
                                     // in plane pixels; zeros for the reference
    std::vector<int32_t> hot_found;  // with p.hot_find: the hot pixels this burst shows, ascending
    double hot_ms = 0;               // finding and replacing them (CPU; within gray_ms on the GPU)
};

// out: width x height black-subtracted Bayer values (raw units, the reference's exposure).
// width and height must be even. Returns false on bad arguments.
bool merge_bayer(int width, int height, const MergeInput* frames, int count, const MergeParams& p,
                 float* out, MergeStats* stats);

}  // namespace lumen
