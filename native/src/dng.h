// DNG writer for merged (or single) Bayer frames (roadmap 4.9, first version).
#pragma once

#include <string>

#include "lbf.h"

namespace lumen {

struct DngOptions {
    int frames_merged = 1;          // for NoiseProfile and the Software tag
    std::string software = "Lumen";
    // One frame's noise model (Android's normalised S and O) for NoiseProfile; negative: frame m's
    // android.sensor.noiseProfile.
    double noise_s = -1, noise_o = -1;
};

// Writes bayer (width x height black-subtracted values in raw units) as a 16-bit uncompressed CFA
// DNG with 4 extra bits (value * 16 + 1024). Colour and calibration tags come from the burst's
// characteristics, exposure, white balance and the lens shading map (as GainMap opcodes in
// OpcodeList2) from frame m. BaselineExposure carries the HAL's post-RAW boost, so raw converters
// open the file at the brightness of the HAL photo.
bool write_dng(const char* path, const Burst& b, const FrameMeta& m, const float* bayer, const DngOptions& o,
               std::string* err);

}  // namespace lumen
