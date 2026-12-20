#include "noise.h"

#include <math.h>
#include <string.h>

#include <algorithm>

#include "lbf.h"

namespace lumen {
namespace {

constexpr double kGate = 4;   // texture gate and detail cut, in sigmas

struct Block {
    float level, d, h, v;
};

// Fits the summed bins (count n, summed variance s, summed level l) over levels in [0, max_level].
NoiseLine fit_sums(const NoiseBins& nb, const std::vector<double>& n, const std::vector<double>& s,
                   const std::vector<double>& l, double max_level) {
    NoiseLine r;
    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (int i = 0; i < nb.bins(); i++) {
        if (n[i] < 2000) continue;
        const double x = l[i] / n[i], y = s[i] / n[i];
        if (x < 0 || x > max_level || y <= 0) continue;
        const double w = n[i] / (y * y);   // the mean of n squared Gaussian values has variance 2 y^2 / n
        sw += w, sx += w * x, sy += w * y, sxx += w * x * x, sxy += w * x * y;
        r.bins++;
    }
    if (r.bins < 2 || sw * sxx - sx * sx <= 0) return r;
    r.a = (sw * sxy - sx * sy) / (sw * sxx - sx * sx);
    r.b = (sy - r.a * sx) / sw;
    double ss = 0;
    for (int i = 0; i < nb.bins(); i++) {
        if (n[i] < 2000) continue;
        const double x = l[i] / n[i], y = s[i] / n[i];
        if (x < 0 || x > max_level || y <= 0) continue;
        const double e = y / (r.a * x + r.b) - 1;
        if (fabs(e) > fabs(r.worst)) r.worst = e;
        ss += e * e;
    }
    r.rms = sqrt(ss / r.bins);
    return r;
}

// The calibration of one camera: var = a * level + b in raw units at each ISO (interpolated
// linearly between them, clamped at the ends).
struct IsoPoint {
    int iso;
    double a, b;
};

struct Calibration {
    const char* model;   // Build.MODEL in the manifest
    const char* camera;
    int width, height;
    const IsoPoint* points;
    int count;
};

// Xiaomi 11T Pro main camera, RAW10 4000x3000 (device-results "3.10: noise"), from `lumen-cli
// noise` on manual-exposure bursts: the variance over time of still bursts at ISO 400, 800, 1600
// and 2000; at ISO 50, 100 and 200, where the light changed or the exposures were long, single-frame
// estimates (the green positions, which have the most data; one slope fits all four over time). The
// offsets of the long exposures at low ISO include some dark current.
constexpr IsoPoint kVili0[] = {
    {50, 0.0188, 0.25}, {100, 0.0386, 0.39}, {200, 0.0756, 0.36}, {400, 0.146, 0.67},
    {800, 0.294, 1.1}, {1600, 0.538, 2.49}, {2000, 0.690, 3.6},
};
constexpr Calibration kCalibrations[] = {
    {"2107113SG", "0", 4000, 3000, kVili0, sizeof kVili0 / sizeof kVili0[0]},
};

}  // namespace

NoiseBins::NoiseBins(float range) {
    // 4-unit bins up to 32, where the variance changes fastest relative to its value, then 25%
    // steps, stopping short of white.
    for (double e = -8; e < 32; e += 4) edges.push_back(e);
    for (double e = 32; e < range - 60; e *= 1.25) edges.push_back(e);
    edges.push_back(std::max(32.0, range - 60.0));
    for (int p = 0; p < 4; p++) n[p] = var[p] = level[p] = std::vector<double>(bins());
}

int NoiseBins::find(double v) const {
    const int i = static_cast<int>(std::upper_bound(edges.begin(), edges.end(), v) - edges.begin()) - 1;
    return i < 0 || i >= bins() ? -1 : i;
}

void noise_add_frame(const uint16_t* frame, int width, int height, const float black[4], NoiseBins* nb) {
    const int nbins = nb->bins();
    std::vector<Block> blocks;
    blocks.reserve(static_cast<size_t>(width) * height / 16 + 1);
    for (int p = 0; p < 4; p++) {
        const int px = p & 1, py = p >> 1;
        blocks.clear();
        for (int y = py; y + 2 < height; y += 4) {
            for (int x = px; x + 2 < width; x += 4) {
                const uint16_t* q = frame + static_cast<size_t>(y) * width + x;
                const float a = q[0], b = q[2], c = q[2 * width], d = q[2 * width + 2];
                blocks.push_back({(a + b + c + d) / 4 - black[p], (a - b - c + d) / 2, (a + b - c - d) / 2,
                                  (a - b + c - d) / 2});
            }
        }
        // First fit: per bin, the mean of D^2 below 10x its median (texture can't dominate that).
        std::vector<std::vector<float>> d2(nbins);
        for (const Block& k : blocks) {
            const int i = nb->find(k.level);
            if (i >= 0) d2[i].push_back(k.d * k.d);
        }
        std::vector<double> n(nbins), s(nbins), l(nbins);
        for (int i = 0; i < nbins; i++) {
            if (d2[i].size() < 2000) continue;
            auto mid = d2[i].begin() + d2[i].size() / 2;
            std::nth_element(d2[i].begin(), mid, d2[i].end());
            const double limit = 10 * (*mid + 0.25);
            for (float v : d2[i]) {
                if (v < limit) n[i]++, s[i] += v;
            }
            l[i] = n[i] * (nb->edges[i] + nb->edges[i + 1]) / 2;
        }
        NoiseLine line = fit_sums(*nb, n, s, l, 1e9);
        // Second fit from the blocks inside the texture gate, then the sums inside the gate with D
        // cut at kGate sigma: a Gaussian keeps 99.994% of its values there, with 0.99893 of its
        // variance.
        for (int pass = 0; pass < 2; pass++) {
            std::fill(n.begin(), n.end(), 0.0);
            std::fill(s.begin(), s.end(), 0.0);
            std::fill(l.begin(), l.end(), 0.0);
            for (const Block& k : blocks) {
                const int i = nb->find(k.level);
                if (i < 0) continue;
                const double sigma = sqrt(std::max(0.5, line.a * std::max(0.f, k.level) + line.b));
                if (fabs(k.h) > kGate * sigma || fabs(k.v) > kGate * sigma) continue;
                if (pass == 1 && fabs(k.d) > kGate * sigma) continue;
                n[i]++, s[i] += k.d * k.d, l[i] += k.level;
            }
            if (pass == 0) {
                NoiseLine next = fit_sums(*nb, n, s, l, 1e9);
                if (next.bins >= 2) line = next;
            }
        }
        for (int i = 0; i < nbins; i++) {
            nb->n[p][i] += n[i];
            nb->var[p][i] += s[i] / 0.99893;
            nb->level[p][i] += l[i];
        }
    }
}

void noise_add_temporal(const uint16_t* const* frames, int count, int width, int height, const float black[4],
                        NoiseBins* nb) {
    if (count < 2) return;
    const size_t total = static_cast<size_t>(width) * height;
    // The light can change during a burst (daylight, a lamp): each frame is scaled to the burst's
    // mean level above black first.
    std::vector<double> gain(count);
    double all = 0;
    for (int z = 0; z < count; z++) {
        double s = 0;
        for (int y = 0; y < height; y++) {
            const uint16_t* row = frames[z] + static_cast<size_t>(y) * width;
            for (int x = 0; x < width; x++) s += row[x] - black[(x & 1) + 2 * (y & 1)];
        }
        gain[z] = s;
        all += s / count;
    }
    for (int z = 0; z < count; z++) gain[z] = gain[z] > 0 && all > 0 ? all / gain[z] : 1;
    std::vector<float> mean(total), var(total);
    for (size_t k = 0; k < total; k++) {
        const int p = static_cast<int>(k % width & 1) + 2 * static_cast<int>(k / width & 1);
        double s = 0, ss = 0;
        for (int z = 0; z < count; z++) {
            const double v = (frames[z][k] - black[p]) * gain[z] + black[p];
            s += v, ss += v * v;
        }
        mean[k] = static_cast<float>(s / count);
        var[k] = static_cast<float>((ss - s * s / count) / (count - 1));
    }
    // Flat: every same-colour neighbour's mean within 6 standard deviations of a mean of count
    // frames of the pixel's, with the variance from the neighbours (not the pixel, which would
    // favour noisier pixels).
    for (int y = 2; y < height - 2; y++) {
        for (int x = 2; x < width - 2; x++) {
            const size_t k = static_cast<size_t>(y) * width + x;
            const int p = (x & 1) + 2 * (y & 1);
            float nvar = 0;
            for (int dy = -2; dy <= 2; dy += 2) {
                for (int dx = -2; dx <= 2; dx += 2) {
                    if (dx || dy) nvar += var[k + dy * width + dx];
                }
            }
            const float limit = 6 * sqrtf(std::max(1.f, nvar / 8) / count);
            bool flat = true;
            for (int dy = -2; dy <= 2 && flat; dy += 2) {
                for (int dx = -2; dx <= 2; dx += 2) {
                    if ((dx || dy) && fabsf(mean[k + dy * width + dx] - mean[k]) > limit) {
                        flat = false;
                        break;
                    }
                }
            }
            if (!flat) continue;
            const double level = mean[k] - black[p];
            const int i = nb->find(level);
            if (i < 0) continue;
            nb->n[p][i]++, nb->var[p][i] += var[k], nb->level[p][i] += level;
        }
    }
}

NoiseLine noise_fit(const NoiseBins& nb, int p, double max_level) {
    return fit_sums(nb, nb.n[p], nb.var[p], nb.level[p], max_level);
}

bool noise_calibrated(const Burst& b, const FrameMeta& m, float s[4], float o[4]) {
    if (m.iso <= 0) return false;
    const std::string& model = b.manifest["device"]["model"].str();
    const std::string& camera = b.manifest["camera_id"].str();
    for (const Calibration& c : kCalibrations) {
        if (model != c.model || camera != c.camera || b.width != c.width || b.height != c.height) continue;
        const int max_analog =
            static_cast<int>(b.manifest["characteristics"]["android.sensor.maxAnalogSensitivity"].integer(0));
        const double iso = max_analog > 0 ? std::min(m.iso, max_analog) : m.iso;
        const IsoPoint* pt = c.points;
        double a, bb;
        if (iso <= pt[0].iso) {
            a = pt[0].a * iso / pt[0].iso, bb = pt[0].b;
        } else if (iso >= pt[c.count - 1].iso) {
            a = pt[c.count - 1].a * iso / pt[c.count - 1].iso, bb = pt[c.count - 1].b;
        } else {
            int i = 0;
            while (pt[i + 1].iso < iso) i++;
            const double t = (iso - pt[i].iso) / (pt[i + 1].iso - pt[i].iso);
            a = pt[i].a + t * (pt[i + 1].a - pt[i].a);
            bb = pt[i].b + t * (pt[i + 1].b - pt[i].b);
        }
        for (int p = 0; p < 4; p++) {
            const double range = std::max(1.f, m.white - m.black[p]);
            s[p] = static_cast<float>(a / range);
            o[p] = static_cast<float>(bb / (range * range));
        }
        return true;
    }
    return false;
}

}  // namespace lumen
