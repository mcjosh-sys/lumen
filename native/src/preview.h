// Quick development renders of Bayer data for lumen-cli (not the photo pipeline of 4.2-4.4):
// white balance and colour matrix from the frame's result, bilinear or 2x2 demosaic, gain, sRGB
// curve, 8-bit PNG.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "lbf.h"

namespace lumen {

struct RenderOptions {
    bool half = true;               // one output pixel per 2x2 block; else bilinear full resolution
    int crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;   // crop in sensor pixels (0 width: all)
    double ev = 0;                  // extra exposure, stops
    bool apply_boost = true;        // multiply by postRawSensitivityBoost / 100, like the HAL preview
    bool rotate = true;             // turn upright by the manifest orientation
    bool shading = true;            // apply the frame's lens shading map (RAW is not corrected)
};

struct Rgb8 {
    int w = 0, h = 0;
    std::vector<uint8_t> px;        // w * h * 3
};

// bayer: width x height black-subtracted values in raw units (DN).
Rgb8 render(const Burst& b, const float* bayer, const FrameMeta& m, const RenderOptions& o);

bool write_png(const char* path, const Rgb8& img, std::string* err);

}  // namespace lumen
