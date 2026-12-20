#include "photo.h"

#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <jpeglib.h>

#include <algorithm>
#include <atomic>
#include <thread>

namespace lumen {

namespace {

double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

template <typename F>
void parallel_for(int n, int threads, F fn) {
    if (n <= 0) return;
    threads = std::max(1, std::min(threads, n));
    std::atomic<int> next(0);
    auto work = [&] {
        for (int i; (i = next.fetch_add(1)) < n;) fn(i);
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; t++) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

// ---------------------------------------------------------------- display curve

// The HAL's own JPEGs (lumen-cli photo; DR 4.2) have a log-log slope of about 1.8 below the key
// and 1.2 above it, around a pivot that maps to itself; then a shoulder that never reaches 1.
constexpr double kPivot = 0.14, kToe = 1.8, kUpper = 1.2, kShoulder = 0.35;

// Linear value (after tone mapping) to display 0..1 (sRGB-encoded).
double display(double v) {
    if (v <= 0) return 0;
    double u = log2(v / kPivot);
    double c = kPivot * exp2(u * (u < 0 ? kToe : kUpper));
    if (c > kShoulder) c = kShoulder + (1 - kShoulder) * (1 - exp(-(c - kShoulder) / (1 - kShoulder)));
    return c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1 / 2.4) - 0.055;
}

// The linear value display() takes to level (0..255).
double display_inverse(double level) {
    double lo = 1e-6, hi = 64;
    for (int i = 0; i < 60; i++) {
        double mid = sqrt(lo * hi);
        (display(mid) * 255 < level ? lo : hi) = mid;
    }
    return sqrt(lo * hi);
}

// display() tabulated over u = v / (v + kU), which covers 0..infinity.
constexpr int kLut = 4096;
constexpr float kU = 0.25f;

struct DisplayLut {
    float t[kLut + 2];
    DisplayLut() {
        for (int i = 0; i < kLut; i++) {
            double u = static_cast<double>(i) / kLut;
            t[i] = static_cast<float>(display(kU * u / (1 - u)));
        }
        t[kLut] = t[kLut + 1] = 1;
    }
    float operator()(float v) const {
        v = std::max(v, 0.f);
        float u = v / (v + kU) * kLut;
        int i = static_cast<int>(u);
        float f = u - i;
        return t[i] + (t[i + 1] - t[i]) * f;
    }
};

// ---------------------------------------------------------------- lens shading

// The lens shading map's 4 gains [r, g_even, g_odd, b] at any pixel of a row: the map is
// interpolated vertically once per row, then horizontally per pixel.
struct Shading {
    const FrameMeta& m;
    int width, height;
    std::vector<int> ix;
    std::vector<float> ax;
    explicit Shading(const FrameMeta& meta, int w, int h) : m(meta), width(w), height(h) {
        if (m.lsc.empty()) return;
        ix.resize(w);
        ax.resize(w);
        for (int x = 0; x < w; x++) {
            float fx = static_cast<float>(x) * (m.lsc_cols - 1) / (w - 1);
            ix[x] = std::min(static_cast<int>(fx), m.lsc_cols - 2);
            ax[x] = fx - ix[x];
        }
    }
    bool on() const { return !m.lsc.empty(); }
    // row: lsc_cols x 4 gains for sensor row y.
    void row(int y, float* out) const {
        float fy = static_cast<float>(y) * (m.lsc_rows - 1) / (height - 1);
        int iy = std::min(static_cast<int>(fy), m.lsc_rows - 2);
        float ay = fy - iy;
        const float* a = &m.lsc[static_cast<size_t>(iy) * m.lsc_cols * 4];
        const float* b = a + m.lsc_cols * 4;
        for (int i = 0; i < m.lsc_cols * 4; i++) out[i] = a[i] + (b[i] - a[i]) * ay;
    }
    float at(const float* row, int x, int ch) const {
        const float* g = row + ix[x] * 4 + ch;
        return g[0] + (g[4] - g[0]) * ax[x];
    }
};

// ---------------------------------------------------------------- bilateral grid

// A bilateral grid on log2 luminance (Chen, Paris and Durand 2007): sums of l and counts per
// spatial cell (kCell full-resolution pixels) and range bin (kBin stops), blurred; slicing it gives
// an edge-aware smooth base layer.
constexpr float kCell = 64, kBin = 0.5f, kLmin = -16, kLmax = 8;

struct Grid {
    int gx = 0, gy = 0, gz = 0;
    std::vector<float> s, w;
    void init(int width, int height) {
        gx = static_cast<int>(ceilf(width / kCell)) + 1;
        gy = static_cast<int>(ceilf(height / kCell)) + 1;
        gz = static_cast<int>((kLmax - kLmin) / kBin) + 1;
        s.assign(static_cast<size_t>(gx) * gy * gz, 0.f);
        w.assign(s.size(), 0.f);
    }
    size_t idx(int x, int y, int z) const { return (static_cast<size_t>(z) * gy + y) * gx + x; }
    void splat(float x, float y, float l) {
        int i = static_cast<int>(x / kCell + 0.5f), j = static_cast<int>(y / kCell + 0.5f);
        int k = static_cast<int>((l - kLmin) / kBin + 0.5f);
        size_t n = idx(std::min(i, gx - 1), std::min(j, gy - 1), std::max(0, std::min(k, gz - 1)));
        s[n] += l;
        w[n] += 1;
    }
    // [1 4 6 4 1] / 16 along one axis (stride, count, lines), zero outside.
    static void blur_axis(std::vector<float>& v, int n, size_t stride, int lines_a, size_t step_a, int lines_b,
                          size_t step_b) {
        std::vector<float> line(n + 4);
        for (int b = 0; b < lines_b; b++) {
            for (int a = 0; a < lines_a; a++) {
                float* p = &v[b * step_b + a * step_a];
                for (int i = 0; i < n; i++) line[i + 2] = p[i * stride];
                line[0] = line[1] = line[n + 2] = line[n + 3] = 0;
                for (int i = 0; i < n; i++) {
                    p[i * stride] = (line[i] + 4 * line[i + 1] + 6 * line[i + 2] + 4 * line[i + 3] + line[i + 4]) / 16;
                }
            }
        }
    }
    void blur(int xy_passes, int z_passes) {
        size_t plane = static_cast<size_t>(gx) * gy;
        for (std::vector<float>* v : {&s, &w}) {
            for (int p = 0; p < xy_passes; p++) {
                blur_axis(*v, gx, 1, gy, gx, gz, plane);    // along x: lines over y, then z
                blur_axis(*v, gy, gx, gx, 1, gz, plane);    // along y
            }
            for (int p = 0; p < z_passes; p++) blur_axis(*v, gz, plane, gx, 1, gy, gx);
        }
    }
    // The base at full-resolution (x, y) for log luminance l.
    float slice(float x, float y, float l) const {
        float fx = std::min(x / kCell, gx - 1.001f), fy = std::min(y / kCell, gy - 1.001f);
        float fz = std::max(0.f, std::min((l - kLmin) / kBin, gz - 1.001f));
        int i = static_cast<int>(fx), j = static_cast<int>(fy), k = static_cast<int>(fz);
        float ax = fx - i, ay = fy - j, az = fz - k;
        float S = 0, W = 0;
        for (int dz = 0; dz < 2; dz++) {
            float wz = dz ? az : 1 - az;
            for (int dy = 0; dy < 2; dy++) {
                float wy = wz * (dy ? ay : 1 - ay);
                size_t n = idx(i, j + dy, k + dz);
                S += wy * ((1 - ax) * s[n] + ax * s[n + 1]);
                W += wy * ((1 - ax) * w[n] + ax * w[n + 1]);
            }
        }
        return W > 1e-6f ? S / W : l;
    }
};

// ---------------------------------------------------------------- setup

// A raw value (DN above black) is an impulse when it exceeds kImpulse times its brightest
// same-colour neighbour plus kImpulseFloor.
constexpr float kImpulse = 1.6f, kImpulseFloor = 8;
// Highlights fade to grey as the brightest raw channel of a quad goes from kClipStart to kClipFull
// of the white level (smoothstep).
constexpr float kClipStart = 0.8f, kClipFull = 1.0f;
// Saturation falls by up to kDesat as the tone-mapped luminance goes from kDesatStart to
// kDesatFull (linear, before the display curve).
constexpr float kDesat = 0.6f, kDesatStart = 0.3f, kDesatFull = 1.2f;

struct Setup {
    const Burst& b;
    const FrameMeta& m;
    const float* bayer;
    int W, H;
    float scale[4];         // raw units -> white-balanced, at the output exposure
    float inv_range[4];     // raw units -> fraction of the white level
    int lsc_ch[4];          // lens shading channel of each 2x2 position
    int colour[4];          // 0 R, 1 G, 2 B of each 2x2 position
    float exposure;         // boost / 100
    float ccm[9];
    Shading shading;
    Setup(const Burst& burst, const FrameMeta& meta, const float* data)
        : b(burst), m(meta), bayer(data), W(burst.width), H(burst.height), shading(meta, burst.width, burst.height) {
        exposure = static_cast<float>(m.boost / 100.0);
        for (int p = 0; p < 4; p++) {
            int x = p & 1, y = p >> 1;
            colour[p] = b.colour(x, y);
            lsc_ch[p] = colour[p] == 0 ? 0 : colour[p] == 2 ? 3 : (y == 0 ? 1 : 2);
            float range = std::max(1.f, m.white - m.black[p]);
            inv_range[p] = 1 / range;
            scale[p] = m.wb[p] / range * exposure;
        }
        memcpy(ccm, m.ccm, sizeof ccm);
    }
    int mirror_y(int y) const {
        if (y < 0) return -y;
        if (y >= H) return 2 * (H - 1) - y;
        return y;
    }
    // Raw value at (x, y) with isolated bright pixels (hot pixels the merge did not know, impulses)
    // brought down to the brightest of their 8 same-colour neighbours.
    float raw_at(int x, int y) const {
        const float* r = bayer + static_cast<size_t>(y) * W;
        float v = r[x];
        if (v <= kImpulseFloor) return v;
        const int xl = x >= 2 ? x - 2 : x + 2, xr = x + 2 < W ? x + 2 : x - 2;
        const float* up = bayer + static_cast<size_t>(mirror_y(y - 2)) * W;
        const float* dn = bayer + static_cast<size_t>(mirror_y(y + 2)) * W;
        float n = std::max(std::max(std::max(r[xl], r[xr]), std::max(up[x], dn[x])),
                           std::max(std::max(up[xl], up[xr]), std::max(dn[xl], dn[xr])));
        return v > kImpulse * n + kImpulseFloor ? n : v;
    }
    // One mosaic row (sensor row y, mirrored at the edges): white-balanced, shaded, at the output
    // exposure. out has W + 4 values, out[2] is x = 0.
    // raw (optional, W values): the raw value as a fraction of the white level.
    void mosaic_row(int y, float* lsc_row, float* out, float* raw = nullptr) const {
        y = mirror_y(y);
        int py = 2 * (y & 1);
        if (shading.on()) shading.row(y, lsc_row);
        for (int x = 0; x < W; x++) {
            int p = (x & 1) + py;
            float v = raw_at(x, y);
            if (raw) raw[x] = v * inv_range[p];
            out[x + 2] = v * scale[p] * (shading.on() ? shading.at(lsc_row, x, lsc_ch[p]) : 1.f);
        }
        out[0] = out[4];
        out[1] = out[3];
        out[W + 2] = out[W];
        out[W + 3] = out[W - 1];
    }
};

// Three box blurs of radius r (about a Gaussian of sigma sqrt(r (r + 1))) on a w x h field, edges
// replicated.
void blur_field(std::vector<float>& f, int w, int h, int r, int threads) {
    if (r <= 0) return;
    for (int pass = 0; pass < 3; pass++) {
        parallel_for(h, threads, [&](int y) {
            float* row = &f[static_cast<size_t>(y) * w];
            std::vector<float> src(row, row + w);
            float s = src[0] * (r + 1);
            for (int i = 1; i <= r; i++) s += src[std::min(i, w - 1)];
            const float inv = 1.f / (2 * r + 1);
            for (int x = 0; x < w; x++) {
                row[x] = s * inv;
                s += src[std::min(x + r + 1, w - 1)] - src[std::max(x - r, 0)];
            }
        });
        const int kCols = 64;
        parallel_for((w + kCols - 1) / kCols, threads, [&](int cb) {
            const int x0 = cb * kCols, x1 = std::min(w, x0 + kCols), n = x1 - x0;
            std::vector<float> s(n), col(static_cast<size_t>(h) * n);
            for (int y = 0; y < h; y++) memcpy(&col[static_cast<size_t>(y) * n], &f[static_cast<size_t>(y) * w + x0], n * sizeof(float));
            for (int k = 0; k < n; k++) {
                s[k] = col[k] * (r + 1);
                for (int i = 1; i <= r; i++) s[k] += col[static_cast<size_t>(std::min(i, h - 1)) * n + k];
            }
            const float inv = 1.f / (2 * r + 1);
            for (int y = 0; y < h; y++) {
                const float* add = &col[static_cast<size_t>(std::min(y + r + 1, h - 1)) * n];
                const float* sub = &col[static_cast<size_t>(std::max(y - r, 0)) * n];
                float* o = &f[static_cast<size_t>(y) * w + x0];
                for (int k = 0; k < n; k++) {
                    o[k] = s[k] * inv;
                    s[k] += add[k] - sub[k];
                }
            }
        });
    }
}

// Bilinear sample of a half-resolution field (one value per 2x2 quad, centred on the quad) at
// full-resolution pixel (x, y): the four quads and their weights.
struct HalfSample {
    size_t i00, i01, i10, i11;
    float w00, w01, w10, w11;
    void at(int x, int y, int w2, int h2) {
        float fx = std::max(0.f, std::min((x - 0.5f) * 0.5f, w2 - 1.001f));
        float fy = std::max(0.f, std::min((y - 0.5f) * 0.5f, h2 - 1.001f));
        int i = static_cast<int>(fx), j = static_cast<int>(fy);
        float ax = fx - i, ay = fy - j;
        i00 = static_cast<size_t>(j) * w2 + i;
        i01 = i00 + 1;
        i10 = i00 + w2;
        i11 = i10 + 1;
        w00 = (1 - ax) * (1 - ay);
        w01 = ax * (1 - ay);
        w10 = (1 - ax) * ay;
        w11 = ax * ay;
    }
    float of(const std::vector<float>& f) const { return f[i00] * w00 + f[i01] * w01 + f[i10] * w10 + f[i11] * w11; }
};

inline float luminance(float r, float g, float b) { return 0.2126f * r + 0.7152f * g + 0.0722f * b; }

}  // namespace

// ---------------------------------------------------------------- render

bool render_photo(const Burst& b, const FrameMeta& m, const float* bayer, const PhotoParams& p, Rgb8* out,
                  PhotoInfo* info) {
    if (b.width < 8 || b.height < 8 || (b.width & 1) || (b.height & 1)) return false;
    const int threads = p.threads > 0 ? p.threads : std::max(1u, std::thread::hardware_concurrency());
    PhotoInfo inf;
    const double t0 = now_ms();
    Setup su(b, m, bayer);
    const int W = b.width, H = b.height, W2 = W / 2, H2 = H / 2;
    const int lsc_n = std::max(1, m.lsc_cols) * 4;
    const size_t n2 = static_cast<size_t>(W2) * H2;

    // 1. Half resolution, one value per 2x2 quad: log2 luminance, green, the colour differences
    //    R - G and B - G, and the lift that makes clipped highlights neutral. Where the RAW nears
    //    the white level the colour is unknown: the quad goes to grey at its brightest channel.
    std::vector<float> lh(n2), gq(n2), dr(n2), db(n2), lift(n2);
    std::vector<double> row_s(H2), row_w(H2), wxs(W2);
    const double msig2 = std::max(1e-4, p.meter_sigma * p.meter_sigma);
    for (int i = 0; i < W2; i++) wxs[i] = exp(-0.5 * pow((i + 0.5) / W2 - p.meter_cx, 2) / msig2);
    const float lfloor = exp2f(kLmin);
    parallel_for(H2, threads, [&](int j) {
        std::vector<float> lrow(lsc_n), m0(W + 4), m1(W + 4), a0(W), a1(W);
        su.mosaic_row(2 * j, lrow.data(), m0.data(), a0.data());
        su.mosaic_row(2 * j + 1, lrow.data(), m1.data(), a1.data());
        double wy = exp(-0.5 * pow((j + 0.5) / H2 - p.meter_cy, 2) / msig2), s = 0, ws = 0;
        for (int i = 0; i < W2; i++) {
            const int x = 2 * i;
            float q[4] = {m0[x + 2], m0[x + 3], m1[x + 2], m1[x + 3]};
            float raw = std::max(std::max(a0[x], a0[x + 1]), std::max(a1[x], a1[x + 1]));
            float rgb[3] = {0, 0, 0};
            for (int k = 0; k < 4; k++) rgb[su.colour[k]] += q[k];
            rgb[1] *= 0.5f;
            const size_t k = static_cast<size_t>(j) * W2 + i;
            gq[k] = rgb[1];
            float t = std::max(0.f, std::min(1.f, (raw - kClipStart) / (kClipFull - kClipStart)));
            t = t * t * (3 - 2 * t);
            float up = 0;
            if (t > 0) {
                float top = std::max(rgb[0], std::max(rgb[1], rgb[2]));
                up = t * (top - rgb[1]);
                for (int c = 0; c < 3; c++) rgb[c] += t * (top - rgb[c]);
            }
            dr[k] = rgb[0] - rgb[1];
            db[k] = rgb[2] - rgb[1];
            lift[k] = up;
            float r = su.ccm[0] * rgb[0] + su.ccm[1] * rgb[1] + su.ccm[2] * rgb[2];
            float g = su.ccm[3] * rgb[0] + su.ccm[4] * rgb[1] + su.ccm[5] * rgb[2];
            float bb = su.ccm[6] * rgb[0] + su.ccm[7] * rgb[1] + su.ccm[8] * rgb[2];
            float l = log2f(std::max(luminance(r, g, bb), lfloor));
            lh[k] = l;
            double wx = wxs[i] * wy;
            s += wx * l;
            ws += wx;
        }
        row_s[j] = s;
        row_w[j] = ws;
    });
    double ls = 0, lw = 0;
    for (int j = 0; j < H2; j++) ls += row_s[j], lw += row_w[j];
    const double key = exp2(ls / std::max(lw, 1e-9));
    inf.key = key;
    // Scene brightness as ae.h defines it (green key per ISO second, before the boost).
    double t_iso = m.exposure_ns * 1e-9 * m.iso;
    inf.scene = t_iso > 0 ? key / su.exposure / t_iso : 0;
    // Signal to noise at the key, from the noise model (variance S x + O per frame, x a fraction
    // of the white level) and the frames merged (a Wiener merge keeps about 7 of 8).
    double ns = p.noise_s, no = p.noise_o;
    if (ns <= 0) ns = 0.25 * (m.noise_s[0] + m.noise_s[1] + m.noise_s[2] + m.noise_s[3]);
    if (no <= 0) no = 0.25 * (m.noise_o[0] + m.noise_o[1] + m.noise_o[2] + m.noise_o[3]);
    const double xk = key / su.exposure;
    const double frames = p.frames > 1 ? p.frames * 0.88 : 1;
    const double sigma = sqrt(std::max(1e-12, ns * xk + no) / frames);
    inf.snr = xk / sigma;
    auto lerp_log = [](double s, double s0, double s1, double k0, double k1) {
        double a = std::max(0.0, std::min(1.0, log(s / s0) / log(s1 / s0)));
        return exp(log(k0) + a * (log(k1) - log(k0)));
    };
    double level;
    if (inf.scene <= 0) level = p.level_mid;
    else if (inf.scene < p.scene_mid) level = lerp_log(std::max(inf.scene, p.scene_dark), p.scene_dark, p.scene_mid, p.level_dark, p.level_mid);
    else level = lerp_log(std::min(inf.scene, p.scene_bright), p.scene_mid, p.scene_bright, p.level_mid, p.level_bright);
    const double dk = display_inverse(level);
    double gain_ev = std::max(p.min_gain_ev, std::min(p.max_gain_ev, log2(dk / key))) + p.ev;
    inf.display_key = dk;
    inf.gain_ev = gain_ev;
    // Chroma noise: the colour differences are blurred more the noisier the frame (sigma in
    // half-resolution pixels).
    const double cs = std::max(p.chroma_min, std::min(p.chroma_max, p.chroma / std::max(inf.snr, 1e-3)));
    const int cr = static_cast<int>(lround((sqrt(1 + 4 * cs * cs) - 1) / 2));
    inf.chroma_radius = cr;
    // Normalised convolution: each field and green + kn are blurred with the same kernel, and the
    // field becomes their ratio, which step 3 scales by its own green + kn. A bright line's colour
    // and lift reach its dark neighbours at their brightness, not as the line's absolute
    // difference, which painted saturated halos (and clipped a channel to zero) beside it. kn,
    // three times the merged dark noise, keeps the ratio stable in the shadows, where it falls back
    // to a plain blur of the differences.
    const float kn = static_cast<float>(std::max(1e-6, 3 * sqrt(std::max(0.0, no) / frames) * su.exposure));
    for (float& v : gq) v += kn;
    std::vector<float> g1(gq);
    blur_field(g1, W2, H2, 1, threads);
    blur_field(lift, W2, H2, 1, threads);
    if (cr != 1) blur_field(gq, W2, H2, cr, threads);
    else gq = g1;
    blur_field(dr, W2, H2, cr, threads);
    blur_field(db, W2, H2, cr, threads);
    const float dmin = 0.25f * kn;
    parallel_for(H2, threads, [&](int j) {
        for (size_t k = static_cast<size_t>(j) * W2, e = k + W2; k < e; k++) {
            const float c = 1 / std::max(gq[k], dmin);
            dr[k] *= c;
            db[k] *= c;
            lift[k] /= std::max(g1[k], dmin);
        }
    });
    std::vector<float>().swap(g1);
    std::vector<float>().swap(gq);
    const double t1 = now_ms();

    // 2. The bilateral grid, and the brightest base (p99.5, sampled at quarter resolution).
    Grid grid;
    grid.init(W, H);
    for (int j = 0; j < H2; j++) {
        const float* r = &lh[static_cast<size_t>(j) * W2];
        for (int i = 0; i < W2; i++) grid.splat(2.f * i + 1, 2.f * j + 1, r[i]);
    }
    grid.blur(2, 1);
    const int kHist = 2048;
    std::vector<int> hist(kHist, 0);
    long samples = 0;
    for (int j = 0; j < H2; j += 2) {
        for (int i = 0; i < W2; i += 2) {
            float base = grid.slice(2.f * i + 1, 2.f * j + 1, lh[static_cast<size_t>(j) * W2 + i]);
            int k = static_cast<int>((base - kLmin) / (kLmax - kLmin) * kHist);
            hist[std::max(0, std::min(kHist - 1, k))]++;
            samples++;
        }
    }
    long want = static_cast<long>(samples * 0.995), acc = 0;
    int hk = kHist - 1;
    for (int k = 0; k < kHist; k++) {
        acc += hist[k];
        if (acc >= want) { hk = k; break; }
    }
    const double base_hi = kLmin + (hk + 0.5) * (kLmax - kLmin) / kHist + gain_ev;
    const double lk = log2(dk);
    // Roll-off above the knee: y = x / (1 + a x) on x = base - knee, which keeps slope 1 at the knee
    // and takes the brightest base (span X) to the highlight level (span S).
    const double knee = log2(p.knee), span = log2(p.highlight) - knee, over = base_hi - knee;
    const double roll = over > span && span > 0 ? (over - span) / (over * span) : 0;
    inf.base_hi = base_hi;
    inf.compression = roll > 0 ? span / over : 1;
    const double t2 = now_ms();

    // 3. Full resolution in bands: green (Malvar-He-Cutler at red and blue pixels), the colour
    //    and highlight lift from step 1 (ratios to green + kn), colour, tone, display curve, sharpening.
    static const DisplayLut lut;
    out->w = W;
    out->h = H;
    out->px.assign(static_cast<size_t>(W) * H * 3, 0);
    const int kBand = 32;
    const int bands = (H + kBand - 1) / kBand;
    const float g_ev = static_cast<float>(gain_ev), flk = static_cast<float>(lk), fknee = static_cast<float>(knee),
                froll = static_cast<float>(roll), fshadow = static_cast<float>(p.shadows),
                fsat = static_cast<float>(p.saturation);
    // Sharpening fades out as the noise rises.
    const float fsharp = static_cast<float>(p.sharpen * std::max(0.0, std::min(1.0, (inf.snr - 3) / 12)));
    inf.sharpen = fsharp;
    parallel_for(bands, threads, [&](int band) {
        const int y0 = band * kBand, y1 = std::min(H, y0 + kBand);
        // Display rows y0 - 1 .. y1 (clamped), from mosaic rows two beyond.
        const int d0 = std::max(0, y0 - 1), d1 = std::min(H, y1 + 1);
        const int m0 = d0 - 2, mrows = (d1 + 2) - m0;
        std::vector<float> lrow(lsc_n), mos(static_cast<size_t>(mrows) * (W + 4)), disp(static_cast<size_t>(d1 - d0) * W * 3),
            lum(static_cast<size_t>(d1 - d0) * W);
        for (int r = 0; r < mrows; r++) su.mosaic_row(m0 + r, lrow.data(), &mos[static_cast<size_t>(r) * (W + 4)]);
        HalfSample hs;
        for (int y = d0; y < d1; y++) {
            const float* row[5];
            for (int k = 0; k < 5; k++) row[k] = &mos[static_cast<size_t>(y - 2 + k - m0) * (W + 4) + 2];
            const float *n2r = row[0], *n1 = row[1], *c0 = row[2], *s1 = row[3], *s2 = row[4];
            float* dst = &disp[static_cast<size_t>(y - d0) * W * 3];
            const int py = 2 * (y & 1);
            for (int x = 0; x < W; x++) {
                const float C = c0[x];
                float g = C;
                if (su.colour[(x & 1) + py] != 1) {
                    // Clamped to the four greens around it: next to a clipped light, the Laplacian
                    // term (white-balanced red or blue two pixels away) overshoots far below them
                    // and left black dots along the edge.
                    const float a = n1[x], bb = s1[x], c = c0[x - 1], d = c0[x + 1];
                    g = (4 * C + 2 * (a + bb + c + d) - (n2r[x] + s2[x] + c0[x - 2] + c0[x + 2])) * 0.125f;
                    g = std::max(std::min(std::min(a, bb), std::min(c, d)), std::min(g, std::max(std::max(a, bb), std::max(c, d))));
                }
                hs.at(x, y, W2, H2);
                const float gk = std::max(0.f, g + kn);
                g += hs.of(lift) * gk;
                float rgb[3] = {g + hs.of(dr) * gk, g, g + hs.of(db) * gk};
                float r = std::max(0.f, su.ccm[0] * rgb[0] + su.ccm[1] * rgb[1] + su.ccm[2] * rgb[2]);
                float gg = std::max(0.f, su.ccm[3] * rgb[0] + su.ccm[4] * rgb[1] + su.ccm[5] * rgb[2]);
                float bl = std::max(0.f, su.ccm[6] * rgb[0] + su.ccm[7] * rgb[1] + su.ccm[8] * rgb[2]);
                float Y = luminance(r, gg, bl);
                float l = log2f(std::max(Y, lfloor));
                float base = grid.slice(static_cast<float>(x), static_cast<float>(y), l);
                float b1 = base + g_ev;
                float b2 = b1 < flk ? flk + (b1 - flk) * fshadow : b1;
                if (b2 > fknee) b2 = fknee + (b2 - fknee) / (1 + froll * (b2 - fknee));
                float ratio = exp2f(b2 - base);
                r *= ratio;
                gg *= ratio;
                bl *= ratio;
                // Saturation, less towards white: bright colours fade into the shoulder as film's
                // do, instead of running into clipped white.
                const float yy = Y * ratio;
                const float hi = std::max(0.f, std::min(1.f, (yy - kDesatStart) / (kDesatFull - kDesatStart)));
                const float sat = fsat * (1 - kDesat * hi * hi * (3 - 2 * hi));
                if (sat != 1) {
                    r = yy + sat * (r - yy);
                    gg = yy + sat * (gg - yy);
                    bl = yy + sat * (bl - yy);
                }
                dst[3 * x] = lut(r);
                dst[3 * x + 1] = lut(gg);
                dst[3 * x + 2] = lut(bl);
                lum[static_cast<size_t>(y - d0) * W + x] = 0.25f * dst[3 * x] + 0.5f * dst[3 * x + 1] + 0.25f * dst[3 * x + 2];
            }
        }
        // Sharpening: luma unsharp mask (3x3 binomial) with coring, the same offset on R, G and B.
        const float core = 1.5f / 255;
        for (int y = y0; y < y1; y++) {
            const float* src = &disp[static_cast<size_t>(y - d0) * W * 3];
            const float* lc = &lum[static_cast<size_t>(y - d0) * W];
            const float* lu = &lum[static_cast<size_t>(std::max(d0, y - 1) - d0) * W];
            const float* ld = &lum[static_cast<size_t>(std::min(d1 - 1, y + 1) - d0) * W];
            uint8_t* o = &out->px[static_cast<size_t>(y) * W * 3];
            for (int x = 0; x < W; x++) {
                float d = 0;
                if (fsharp > 0) {
                    const int xl = x > 0 ? x - 1 : 0, xr = x + 1 < W ? x + 1 : W - 1;
                    float c = lc[x];
                    float bl = (4 * c + 2 * (lu[x] + ld[x] + lc[xl] + lc[xr]) + lu[xl] + lu[xr] + ld[xl] + ld[xr]) / 16;
                    d = c - bl;
                    d = d > core ? d - core : d < -core ? d + core : 0;
                    d *= fsharp;
                }
                for (int k = 0; k < 3; k++) {
                    float v = std::max(0.f, std::min(1.f, src[3 * x + k] + d));
                    o[3 * x + k] = static_cast<uint8_t>(v * 255 + 0.5f);
                }
            }
        }
    });
    const double t3 = now_ms();
    inf.stats_ms = t1 - t0;
    inf.grid_ms = t2 - t1;
    inf.render_ms = t3 - t2;
    if (p.rotate) *out = rotate_rgb(*out, b.orientation);
    if (info) *info = inf;
    return true;
}

Rgb8 rotate_rgb(const Rgb8& in, int degrees) {
    degrees = ((degrees % 360) + 360) % 360;
    if (degrees == 0) return in;
    Rgb8 out;
    bool swap = degrees == 90 || degrees == 270;
    out.w = swap ? in.h : in.w;
    out.h = swap ? in.w : in.h;
    out.px.resize(in.px.size());
    for (int y = 0; y < in.h; y++) {
        for (int x = 0; x < in.w; x++) {
            int ox, oy;
            if (degrees == 90) { ox = in.h - 1 - y; oy = x; }
            else if (degrees == 180) { ox = in.w - 1 - x; oy = in.h - 1 - y; }
            else { ox = y; oy = in.w - 1 - x; }
            memcpy(&out.px[(static_cast<size_t>(oy) * out.w + ox) * 3], &in.px[(static_cast<size_t>(y) * in.w + x) * 3], 3);
        }
    }
    return out;
}

// ---------------------------------------------------------------- JPEG

namespace {

struct JpegError {
    jpeg_error_mgr mgr;
    jmp_buf jump;
    char message[JMSG_LENGTH_MAX];
};

void jpeg_fail(j_common_ptr c) {
    JpegError* e = reinterpret_cast<JpegError*>(c->err);
    (*c->err->format_message)(c, e->message);
    longjmp(e->jump, 1);
}

}  // namespace

bool write_jpeg(const char* path, const Rgb8& img, int quality, int orientation_deg, std::string* err) {
    FILE* f = fopen(path, "wb");
    if (!f) {
        if (err) *err = strerror(errno);
        return false;
    }
    jpeg_compress_struct c;
    JpegError e;
    c.err = jpeg_std_error(&e.mgr);
    e.mgr.error_exit = jpeg_fail;
    if (setjmp(e.jump)) {
        jpeg_destroy_compress(&c);
        fclose(f);
        if (err) *err = e.message;
        return false;
    }
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, f);
    c.image_width = img.w;
    c.image_height = img.h;
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    c.write_JFIF_header = FALSE;   // EXIF comes first instead
    jpeg_set_quality(&c, quality, TRUE);
    jpeg_start_compress(&c, TRUE);
    // EXIF: a little-endian TIFF block with IFD0 holding only Orientation (1 normal, 6 = 90,
    // 3 = 180, 8 = 270 clockwise to view).
    int deg = ((orientation_deg % 360) + 360) % 360;
    uint16_t orient = deg == 90 ? 6 : deg == 180 ? 3 : deg == 270 ? 8 : 1;
    const uint8_t exif[] = {'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0,   // header, IFD0 at 8
                            1, 0,                                                       // one entry
                            0x12, 0x01, 3, 0, 1, 0, 0, 0,                               // Orientation, SHORT, 1
                            static_cast<uint8_t>(orient), 0, 0, 0,
                            0, 0, 0, 0};                                                // no next IFD
    jpeg_write_marker(&c, JPEG_APP0 + 1, exif, sizeof exif);
    while (c.next_scanline < c.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(&img.px[static_cast<size_t>(c.next_scanline) * img.w * 3]);
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    bool ok = ferror(f) == 0;
    if (fclose(f) != 0) ok = false;
    if (!ok && err) *err = "write failed";
    return ok;
}

}  // namespace lumen
