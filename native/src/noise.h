// Sensor noise (roadmap 3.10). Android's model: a raw value's variance is S * x + O, with x the level
// above black as a fraction of the range (white - black); in raw units var = a * level + b with
// a = S * range and b = O * range^2. On camera 0 the HAL's android.sensor.noiseProfile has 4 times
// the measured a and 2-7 times the measured b (device-results "3.10: noise"), so the merge and the
// DNG use Lumen's own calibration where it has one.
#pragma once

#include <stdint.h>

#include <vector>

namespace lumen {

struct Burst;
struct FrameMeta;

// Noise measurements binned by level (raw units above black), per 2x2 position.
struct NoiseBins {
    std::vector<double> edges;   // bin i is [edges[i], edges[i + 1])
    std::vector<double> n[4], var[4], level[4];   // per bin: count, summed variance, summed level
    explicit NoiseBins(float range);
    int bins() const { return static_cast<int>(edges.size()) - 1; }
    int find(double level) const;
};

// var = a * level + b in raw units, fitted over the bins up to some level; rms and worst are the
// bins' relative deviations from the line.
struct NoiseLine {
    double a = 0, b = 0;
    double rms = 0, worst = 0;
    int bins = 0;
};

// Adds one frame (width x height Bayer, black per 2x2 position) by a single-frame estimate: on each
// colour plane, 2x2 Haar blocks of same-colour pixels (2 apart) give the level (their mean) and the
// diagonal detail D = (p00 - p20 - p02 + p22) / 2, whose variance is the noise variance for white
// noise and doesn't depend on a gradient. Blocks whose horizontal or vertical detail exceeds 4 sigma
// of a first fit are texture and left out, as is D beyond 4 sigma (with the variance corrected for
// that cut). On a still burst it is within 2% of the variance over time in a and 3% in b.
void noise_add_frame(const uint16_t* frame, int width, int height, const float black[4], NoiseBins* bins);

// Adds a still burst's variance over time: per pixel, the sample variance of its count values, for
// pixels whose 8 same-colour neighbours have means close to its own (a flat area, so a little
// camera movement adds nothing), after scaling each frame to the burst's mean level (the light can
// change during a burst). The reference for the single-frame estimate.
void noise_add_temporal(const uint16_t* const* frames, int count, int width, int height, const float black[4],
                        NoiseBins* bins);

// Weighted least-squares line through the bins of position p with levels in [0, max_level] and at
// least 2000 samples.
NoiseLine noise_fit(const NoiseBins& bins, int p, double max_level);

// Lumen's calibrated model for frame m of b as Android's normalised S and O per 2x2 position, for
// the ISO the RAW was taken at (the HAL reports up to 3200 on camera 0 but the RAW stays at the
// 2000 maximum analog sensitivity). False if there is no calibration for b's device, camera and
// frame size.
bool noise_calibrated(const Burst& b, const FrameMeta& m, float s[4], float o[4]);

}  // namespace lumen
