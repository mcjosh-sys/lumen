#include "ae.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <vector>

#include "lumen_core.h"

namespace lumen {

namespace {

constexpr int kStep = kAeStep;
constexpr int kBins = 1024;
constexpr double kMeterClip = 0.97;  // AeStats::clipped counts blocks at or above this
constexpr double kKeyFloor = 5e-4;   // about half a DN: noise around black does not sink the key
constexpr int kLogSize = 8192;

// Colours of positions (0,0) (1,0) (0,1) (1,1) per arrangement, as in lbf.cpp.
const int kColours[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};

double percentile(const int* hist, int total, double q) {
    double want = q * total;
    int sum = 0;
    for (int b = 0; b < kBins; b++) {
        sum += hist[b];
        if (sum >= want) return (b + 0.5) / kBins;
    }
    return 1;
}

// The meter on pairs of rows: pair j (frame rows j * kStep and j * kStep + 1) starts at
// data + j * pair_stride, its second row row_stride further.
void meter_pairs(const uint8_t* data, size_t pair_stride, size_t row_stride, const AeSensor& s, double cx,
                 double cy, double sigma, AeStats* out) {
    *out = AeStats();
    // log() per block costs more than the rest of a block on the little cores the ring thread
    // runs on: a table at 1/8192 of the range (0.12 DN here) instead.
    static const std::vector<float> kLog = [] {
        std::vector<float> t(kLogSize);
        for (int i = 0; i < kLogSize; i++) t[i] = static_cast<float>(log(std::max((i + 0.5) / kLogSize, kKeyFloor)));
        return t;
    }();
    // Positions (0,0) (1,0) (0,1) (1,1) holding red, blue and the two greens.
    const int* col = kColours[s.cfa & 3];
    int pr = 0, pb = 0, pg[2] = {0, 0}, ng = 0;
    for (int p = 0; p < 4; p++) {
        if (col[p] == 0) pr = p;
        else if (col[p] == 2) pb = p;
        else pg[ng++ & 1] = p;
    }
    // Each block has two pixels per position: their sum less twice the black, times half the
    // inverse range, is their mean on the 0..1 scale.
    float black2[4], half[4];
    for (int i = 0; i < 4; i++) {
        black2[i] = 2 * s.black[i];
        half[i] = 0.5f / std::max(1.0f, s.white - s.black[i]);
    }
    const int nx = s.width / kStep, ny = s.height / kStep;
    if (nx <= 0 || ny <= 0) return;
    // Separable Gaussian weight; blocks sit at (x + 2, y + 1) within their 4x2 pixels.
    std::vector<float> wx(nx), wy(ny);
    const double k = -0.5 / (sigma * sigma);
    for (int i = 0; i < nx; i++) {
        double d = (i * kStep + 2.0) / s.width - cx;
        wx[i] = static_cast<float>(exp(k * d * d));
    }
    for (int j = 0; j < ny; j++) {
        double d = (j * kStep + 1.0) / s.height - cy;
        wy[j] = static_cast<float>(exp(k * d * d));
    }
    int hist[kBins] = {};
    double lsum = 0, wsum = 0;
    int clipped = 0;
    const float* lut = kLog.data();
    for (int j = 0; j < ny; j++) {
        const uint8_t* g0 = data + j * pair_stride;
        const uint8_t* g1 = g0 + row_stride;
        float lrow = 0, wrow = 0;
        for (int i = 0; i < nx; i++, g0 += kStep / 4 * 5, g1 += kStep / 4 * 5) {
            const int l0 = g0[4], l1 = g1[4];
            const int a0 = ((g0[0] << 2) | (l0 & 3)) + ((g0[2] << 2) | ((l0 >> 4) & 3));
            const int a1 = ((g0[1] << 2) | ((l0 >> 2) & 3)) + ((g0[3] << 2) | (l0 >> 6));
            const int a2 = ((g1[0] << 2) | (l1 & 3)) + ((g1[2] << 2) | ((l1 >> 4) & 3));
            const int a3 = ((g1[1] << 2) | ((l1 >> 2) & 3)) + ((g1[3] << 2) | (l1 >> 6));
            const float v[4] = {(a0 - black2[0]) * half[0], (a1 - black2[1]) * half[1],
                                (a2 - black2[2]) * half[2], (a3 - black2[3]) * half[3]};
            const float g = 0.5f * (v[pg[0]] + v[pg[1]]);
            const float hi = std::max(g, std::max(v[pr], v[pb]));
            hist[std::min(kBins - 1, std::max(0, static_cast<int>(hi * kBins)))]++;
            clipped += hi >= kMeterClip;
            lrow += wx[i] * lut[std::min(kLogSize - 1, std::max(0, static_cast<int>(g * kLogSize)))];
            wrow += wx[i];
        }
        lsum += wy[j] * lrow;
        wsum += wy[j] * wrow;
    }
    const int n = nx * ny;
    out->blocks = n;
    out->key = exp(lsum / wsum);
    out->p99 = percentile(hist, n, 0.99);
    out->p999 = percentile(hist, n, 0.999);
    out->clipped = static_cast<double>(clipped) / n;
}

size_t row_bytes(const AeSensor& s) {
    return static_cast<size_t>(s.width) * 5 / 4;
}

}  // namespace

void ae_meter_raw10(const uint8_t* data, int row_stride, const AeSensor& s, double cx, double cy,
                    double sigma, AeStats* out) {
    meter_pairs(data, static_cast<size_t>(kStep) * row_stride, row_stride, s, cx, cy, sigma, out);
}

size_t ae_stage_bytes(const AeSensor& s) {
    return static_cast<size_t>(s.height / kStep) * 2 * row_bytes(s);
}

void ae_stage_raw10(const uint8_t* data, int row_stride, const AeSensor& s, uint8_t* staged) {
    const size_t rb = row_bytes(s);
    for (int j = 0; j < s.height / kStep; j++) {
        const uint8_t* r = data + static_cast<size_t>(j * kStep) * row_stride;
        memcpy(staged + 2 * j * rb, r, rb);
        memcpy(staged + (2 * j + 1) * rb, r + row_stride, rb);
    }
}

void ae_meter_staged(const uint8_t* staged, const AeSensor& s, double cx, double cy, double sigma,
                     AeStats* out) {
    meter_pairs(staged, 2 * row_bytes(s), row_bytes(s), s, cx, cy, sigma, out);
}

bool ae_target(const AeParams& p, const AeSensor& s, const AeStats& st, const AeFrame& f, double ev,
               AeDecision* d) {
    // Above the analog maximum the HAL adds gain after RAW (device-results.md, 3.10 noise).
    const double iso_raw = std::min(f.iso, s.iso_max);
    const double e_frame = f.exposure_s * iso_raw;
    if (!(e_frame > 0) || st.blocks <= 0) return false;
    const double scene = std::max(st.key, 1e-6) / e_frame;
    double key = p.key;
    if (scene < p.dark_scene) key *= pow(scene / p.dark_scene, p.dark_slope);
    key = std::max(key, p.key_min) * exp2(ev);
    const double raw_min = s.exposure_min_s * s.iso_min, raw_max = p.max_exposure_s * s.iso_max;
    double e_out = std::min(std::max(key / scene, raw_min), raw_max * p.max_boost);
    const bool clipped = st.p999 >= p.clip_level;
    const double e_hi = clipped ? e_frame * 0.5 : e_frame * p.highlight / std::max(st.p999, 1e-3);
    double e_raw = std::max(std::min(e_out, e_hi), e_out / p.max_under);
    e_raw = std::min(std::max(e_raw, raw_min), raw_max);
    *d = AeDecision();
    d->scene = scene;
    d->target_key = key;
    d->e_out = std::max(e_out, e_raw);
    d->e_raw = e_raw;
    d->highlights = e_hi < e_out;
    d->clipped = clipped;
    return true;
}

void ae_split(const AeParams& p, const AeSensor& s, double e_out, double e_raw, int flicker_hz,
              AeDecision* d) {
    double t = std::min(p.max_exposure_s,
                        std::max(std::min(e_raw / s.iso_min, p.knee_exposure_s), e_raw / p.knee_iso));
    if (flicker_hz > 0) {
        // Whole half-periods of the mains flicker once the exposure is long enough for one.
        const double half = 0.5 / flicker_hz;
        if (t >= half) t = floor(t / half + 1e-6) * half;
    }
    t = std::max(t, s.exposure_min_s);
    const int iso = static_cast<int>(lround(std::min<double>(std::max<double>(e_raw / t, s.iso_min), s.iso_max)));
    const double raw = t * iso;
    d->exposure_ns = llround(t * 1e9);
    d->iso = iso;
    d->boost = static_cast<int>(std::min(lround(100 * p.max_boost), std::max(100L, lround(100 * e_out / raw))));
}

void AutoExposure::Channel::step(double target, const AeParams& p, bool now) {
    const double e = target - ev;
    if (now && e < 0) {
        ev = target;
        moving = false;
        return;
    }
    if (!moving && fabs(e) > p.dead_band) moving = true;
    if (!moving) return;
    ev += p.smooth * e;
    if (fabs(target - ev) < p.settle) moving = false;
}

bool AutoExposure::update(const AeStats& st, const AeFrame& f, double ev, AeDecision* d) {
    AeDecision t;
    if (!ae_target(p_, s_, st, f, ev, &t)) return false;
    // A flicker once reported stays: with AE off the HAL may stop detecting it, and outdoors it costs
    // only rounding exposures of 10 ms or more, which bright light does not reach.
    if (f.flicker_hz > 0) flicker_hz_ = f.flicker_hz;
    const double lo = log2(t.e_out), lr = log2(t.e_raw);
    if (!init_) {
        out_.ev = lo;
        raw_.ev = lr;
        init_ = true;
    } else {
        out_.step(lo, p_, false);
        raw_.step(lr, p_, t.clipped);   // a clipping frame cuts the RAW exposure at once
    }
    const double e_out = exp2(out_.ev), e_raw = std::min(exp2(raw_.ev), e_out);
    ae_split(p_, s_, e_out, e_raw, flicker_hz_, &t);
    const bool changed = t.exposure_ns != last_.exposure_ns || t.iso != last_.iso || t.boost != last_.boost;
    last_ = t;
    *d = t;
    return changed;
}

}  // namespace lumen

// ---------------------------------------------------------------- C API

struct lumen_ae {
    lumen::AutoExposure ae;
    std::vector<uint8_t> staged;
    explicit lumen_ae(const lumen::AeSensor& s) : ae(s), staged(lumen::ae_stage_bytes(s)) {}
};

lumen_ae* lumen_ae_create(int width, int height, int cfa, const float black[4], float white, int iso_min,
                          int iso_max, int64_t exposure_min_ns) {
    if (width < 16 || height < 16 || width % 4 || !black || white <= 0 || iso_min <= 0 || iso_max < iso_min) {
        return nullptr;
    }
    lumen::AeSensor s;
    s.width = width;
    s.height = height;
    s.cfa = cfa;
    memcpy(s.black, black, sizeof s.black);
    s.white = white;
    s.iso_min = iso_min;
    s.iso_max = iso_max;
    s.exposure_min_s = std::max<int64_t>(exposure_min_ns, 1000) / 1e9;
    return new lumen_ae(s);
}

int lumen_ae_stage_raw10(lumen_ae* ae, const void* data, size_t bytes, int row_stride) {
    if (!ae || !data) return -EINVAL;
    const lumen::AeSensor& s = ae->ae.sensor();
    if (row_stride < s.width * 5 / 4 || bytes < static_cast<size_t>(row_stride) * (s.height - 1) + s.width * 5 / 4) {
        return -EINVAL;
    }
    lumen::ae_stage_raw10(static_cast<const uint8_t*>(data), row_stride, s, ae->staged.data());
    return 0;
}

int lumen_ae_meter_staged(const lumen_ae* ae, float cx, float cy, float sigma, double stats[LUMEN_AE_STATS]) {
    memset(stats, 0, sizeof(double) * LUMEN_AE_STATS);
    if (!ae) return -EINVAL;
    timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    lumen::AeStats st;
    lumen::ae_meter_staged(ae->staged.data(), ae->ae.sensor(), cx, cy, sigma > 0 ? sigma : 0.2, &st);
    clock_gettime(CLOCK_MONOTONIC, &b);
    stats[0] = st.key;
    stats[1] = st.p99;
    stats[2] = st.p999;
    stats[3] = st.clipped;
    stats[4] = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    return 0;
}

int lumen_ae_update(lumen_ae* ae, const double stats[LUMEN_AE_STATS], int64_t exposure_ns, int iso, int boost,
                    int flicker_hz, double ev, int64_t out[3], char* report, size_t report_len) {
    if (!ae || !stats || !out) return -EINVAL;
    lumen::AeStats st;
    st.key = stats[0];
    st.p99 = stats[1];
    st.p999 = stats[2];
    st.clipped = stats[3];
    st.blocks = st.key > 0 ? 1 : 0;
    lumen::AeFrame f;
    f.exposure_s = exposure_ns / 1e9;
    f.iso = iso;
    f.boost = boost;
    f.flicker_hz = flicker_hz;
    lumen::AeDecision d;
    const bool changed = ae->ae.update(st, f, ev, &d);
    if (d.iso == 0) return 0;   // nothing usable in this frame
    out[0] = d.exposure_ns;
    out[1] = d.iso;
    out[2] = d.boost;
    if (report && report_len > 0) {
        snprintf(report, report_len,
                 "%.2f ms ISO %d x%.2f (frame %.2f ms ISO %d x%.2f: key %.4f p99.9 %.3f clipped %.2f%%, scene %.3g; "
                 "target key %.3f, out %.3g ISO*s, raw %.3g%s%s)",
                 d.exposure_ns / 1e6, d.iso, d.boost / 100.0, exposure_ns / 1e6, iso, boost / 100.0, st.key, st.p999,
                 st.clipped * 100, d.scene, d.target_key, d.e_out, d.e_raw, d.highlights ? ", highlights" : "",
                 d.clipped ? ", clipping" : "");
    }
    return changed ? 1 : 0;
}

void lumen_ae_free(lumen_ae* ae) {
    delete ae;
}
