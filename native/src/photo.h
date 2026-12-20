// Lumen's photo renderer (roadmap 4.2-4.4, first version): a merged Bayer frame to an sRGB JPEG,
// so Merge mode's picture no longer goes through the HAL's ISP. With Lumen's AE off the HAL's
// still loses its local tone mapping (ADRC) and gets darker; this renders the RAW Lumen kept.
//
//   1. Lens shading, white balance and the output exposure (the post-RAW boost) on the mosaic.
//   2. Colour at half resolution: R - G and B - G per 2x2 quad, blurred against chroma noise by
//      an amount set by the noise model's SNR at the key; quads whose RAW nears the white level fade
//      to grey at their brightest channel (clipped colour is unknown). Green at full resolution
//      (Malvar-He-Cutler at red and blue pixels) carries the detail. Isolated bright raw pixels
//      are clamped to their same-colour neighbours first.
//   3. Camera RGB to linear sRGB with the calibration's forward matrix.
//   4. Tone: luminance is split into a base layer (a bilateral grid on log2 luminance, ~100 px, 0.5
//      EV) and detail. The base is moved so the scene's key lands on the display key, and above a
//      knee rolls off so that the brightest base fits; the detail is kept.
//      The display key follows the HAL's own JPEGs: brighter for brighter scenes (lumen-cli photo).
//   5. A display curve fitted to the HAL's own JPEGs (log-log slope 1.8 below a 0.14 pivot, 1.2
//      above, a shoulder from 0.35 that never clips), per channel, then sRGB.
//   6. Luma sharpening with coring, faded out in noisy frames, and 8-bit output.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "lbf.h"

namespace lumen {

struct Rgb8 {
    int w = 0, h = 0;
    std::vector<uint8_t> px;        // w * h * 3
};

struct PhotoParams {
    int threads = 0;                // 0: all cores
    double ev = 0;                  // exposure compensation, stops (the render's own brightening
                                    // would otherwise undo the AE's)
    // Metering for the key: a Gaussian around (cx, cy) with spread sigma, fractions of the frame
    // (ae.h's centre weighting, or the tapped spot).
    double meter_cx = 0.5, meter_cy = 0.5, meter_sigma = 0.2;
    // The display level (0..255) the scene's key (centre-weighted log-mean luminance) lands on. It
    // rises with the scene's brightness, as the HAL's own JPEGs do: level_dark at scene_dark and
    // below, level_bright at scene_bright and above, log-linear in between (scene = key /
    // (exposure s * ISO), as in ae.h).
    double level_dark = 78, level_mid = 115, level_bright = 130;
    double scene_dark = 1.0e-4, scene_mid = 2.5e-4, scene_bright = 5.0e-3;
    double max_gain_ev = 2.0;       // the most the render brightens the frame's output exposure
    double min_gain_ev = -1.0;
    double shadows = 1.0;           // base contrast below the key (1: none, less lifts shadows)
    // Highlights: the base above knee (linear) rolls off so that the brightest base (p99.5) lands
    // at highlight; below the knee the base is untouched.
    double knee = 0.25, highlight = 0.9;
    double saturation = 1.0;
    double sharpen = 0.6;           // luma unsharp mask amount (3x3), faded out below SNR 15
    // Chroma noise: the colour differences are blurred with sigma chroma / SNR at the key (half-
    // resolution pixels), within chroma_min .. chroma_max.
    double chroma = 24, chroma_min = 1.0, chroma_max = 8;
    // Noise: frames merged, and one frame's model (variance S x + O, x a fraction of the white
    // level; 0: frame m's android.sensor.noiseProfile).
    int frames = 1;
    double noise_s = 0, noise_o = 0;
    bool rotate = false;            // turn the pixels upright (the app sets EXIF orientation instead)
};

struct PhotoInfo {
    double key = 0;                 // centre-weighted log-mean luminance at the output exposure
    double scene = 0;
    double display_key = 0;         // the linear value (before the display curve) the key lands on
    double gain_ev = 0;             // global brightening applied
    double base_hi = 0;             // p99.5 of the base after the gain, log2
    double compression = 1;         // highlight span after / before the roll-off
    double snr = 0;                 // signal to noise at the key
    int chroma_radius = 0;          // box radius of the colour-difference blur
    double sharpen = 0;             // the sharpening amount used
    double stats_ms = 0, grid_ms = 0, render_ms = 0;
};

// bayer: width x height black-subtracted values in raw units, at frame m's exposure (a merge's
// output, or one frame). m supplies white balance, black and white levels, the lens shading map,
// the exposure and the boost; b the CFA, the size and the colour matrix (m.ccm).
bool render_photo(const Burst& b, const FrameMeta& m, const float* bayer, const PhotoParams& p, Rgb8* out,
                  PhotoInfo* info);

// Baseline JPEG (4:2:0) with an EXIF block carrying the orientation (0, 90, 180, 270: the
// clockwise rotation that turns the pixels upright).
bool write_jpeg(const char* path, const Rgb8& img, int quality, int orientation_deg, std::string* err);

// The pixels turned clockwise by degrees.
Rgb8 rotate_rgb(const Rgb8& in, int degrees);

}  // namespace lumen
