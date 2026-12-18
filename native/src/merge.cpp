#include "merge.h"

#include "merge_cl.h"

#include <math.h>
#include <string.h>
#include <time.h>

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

// ---------------------------------------------------------------- pyramid

struct Img {
    int w = 0, h = 0;
    std::vector<uint16_t> px;
    uint16_t at(int x, int y) const {
        x = std::min(std::max(x, 0), w - 1);
        y = std::min(std::max(y, 0), h - 1);
        return px[static_cast<size_t>(y) * w + x];
    }
};

// 2x2-binned grey frame: (sum of the 2x2 block - 4 * mean black) * scale, so values are 4x the
// mean in raw units (2 extra bits), clamped to [0, 65535].
Img grey(const MergeInput& f, int w, int h) {
    Img g;
    g.w = w / 2;
    g.h = h / 2;
    g.px.resize(static_cast<size_t>(g.w) * g.h);
    float black4 = f.black[0] + f.black[1] + f.black[2] + f.black[3];
    for (int y = 0; y < g.h; y++) {
        const uint16_t* r0 = f.raw + static_cast<size_t>(2 * y) * w;
        const uint16_t* r1 = r0 + w;
        uint16_t* o = &g.px[static_cast<size_t>(y) * g.w];
        for (int x = 0; x < g.w; x++) {
            float v = (r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] - black4) * f.scale;
            o[x] = static_cast<uint16_t>(std::min(65535.f, std::max(0.f, v + 0.5f)));
        }
    }
    return g;
}

Img down(const Img& a, int f) {
    Img d;
    d.w = a.w / f;
    d.h = a.h / f;
    d.px.resize(static_cast<size_t>(d.w) * d.h);
    for (int y = 0; y < d.h; y++) {
        for (int x = 0; x < d.w; x++) {
            uint32_t s = 0;
            for (int dy = 0; dy < f; dy++) {
                const uint16_t* r = &a.px[static_cast<size_t>(y * f + dy) * a.w + x * f];
                for (int dx = 0; dx < f; dx++) s += r[dx];
            }
            d.px[static_cast<size_t>(y) * d.w + x] = static_cast<uint16_t>((s + f * f / 2) / (f * f));
        }
    }
    return d;
}

// Gradient energy on a sparse grid: picks the sharpest reference candidate.
double sharpness(const Img& g) {
    double s = 0;
    for (int y = g.h / 8; y < g.h * 7 / 8; y += 2) {
        const uint16_t* r = &g.px[static_cast<size_t>(y) * g.w];
        const uint16_t* n = r + g.w;
        for (int x = g.w / 8; x < g.w * 7 / 8; x += 2) {
            double dx = r[x + 1] - r[x], dy = n[x] - r[x];
            s += dx * dx + dy * dy;
        }
    }
    return s;
}

// ---------------------------------------------------------------- alignment

// Tiles of 16x16 at a stride of 8: tile i covers [8i - 8, 8i + 8), so with the merge's raised
// cosine window every pixel is covered by exactly 2 x 2 tiles whose weights sum to 1.
constexpr int kTile = 16, kStride = 8;

int tiles_for(int n) { return (n + kStride - 1) / kStride + 1; }

struct Offset {
    int16_t dx = 0, dy = 0;
};

struct Field {
    int nx = 0, ny = 0;
    std::vector<Offset> v;
    Offset& at(int i, int j) { return v[static_cast<size_t>(j) * nx + i]; }
    const Offset& at(int i, int j) const { return v[static_cast<size_t>(j) * nx + i]; }
};

// Tile distance between the reference tile at (x0, y0) and the alternate shifted by (dx, dy):
// L1 at the finest level, L2 at the coarser ones (as in the paper).
uint64_t tile_dist(const Img& r, const Img& a, int x0, int y0, int dx, int dy, bool l1) {
    uint64_t s = 0;
    bool inside = x0 >= 0 && y0 >= 0 && x0 + kTile <= r.w && y0 + kTile <= r.h && x0 + dx >= 0 && y0 + dy >= 0
                  && x0 + dx + kTile <= a.w && y0 + dy + kTile <= a.h;
    if (inside) {
        for (int y = 0; y < kTile; y++) {
            const uint16_t* rr = &r.px[static_cast<size_t>(y0 + y) * r.w + x0];
            const uint16_t* ar = &a.px[static_cast<size_t>(y0 + y + dy) * a.w + x0 + dx];
            uint32_t row = 0;
            if (l1) {
                for (int x = 0; x < kTile; x++) row += static_cast<uint32_t>(abs(rr[x] - ar[x]));
                s += row;
            } else {
                uint64_t row2 = 0;
                for (int x = 0; x < kTile; x++) {
                    int64_t d = rr[x] - ar[x];
                    row2 += static_cast<uint64_t>(d * d);
                }
                s += row2;
            }
        }
        return s;
    }
    for (int y = 0; y < kTile; y++) {
        for (int x = 0; x < kTile; x++) {
            int64_t d = r.at(x0 + x, y0 + y) - a.at(x0 + x + dx, y0 + y + dy);
            s += static_cast<uint64_t>(l1 ? (d < 0 ? -d : d) : d * d);
        }
    }
    return s;
}

// Aligns one level. coarse (with factor f to this level) gives up to 3 candidate offsets per tile:
// the nearest coarse tile and its next neighbours in x and in y. Each tile then searches +-radius
// around the best candidate.
Field align_level(const Img& r, const Img& a, const Field* coarse, int f, int radius, bool l1, int threads) {
    Field out;
    out.nx = tiles_for(r.w);
    out.ny = tiles_for(r.h);
    out.v.resize(static_cast<size_t>(out.nx) * out.ny);
    parallel_for(out.ny, threads, [&](int j) {
        for (int i = 0; i < out.nx; i++) {
            int x0 = i * kStride - kStride, y0 = j * kStride - kStride;
            Offset cand[3];
            int nc = 1;
            if (coarse) {
                // Tile centre at this level, then at the coarse level.
                float cx = static_cast<float>(i * kStride) / f, cy = static_cast<float>(j * kStride) / f;
                int ci = std::min(std::max(static_cast<int>(lroundf(cx / kStride)), 0), coarse->nx - 1);
                int cj = std::min(std::max(static_cast<int>(lroundf(cy / kStride)), 0), coarse->ny - 1);
                int ni = std::min(std::max(cx >= ci * kStride ? ci + 1 : ci - 1, 0), coarse->nx - 1);
                int nj = std::min(std::max(cy >= cj * kStride ? cj + 1 : cj - 1, 0), coarse->ny - 1);
                const Offset* src[3] = {&coarse->at(ci, cj), &coarse->at(ni, cj), &coarse->at(ci, nj)};
                nc = 3;
                for (int k = 0; k < 3; k++) {
                    cand[k].dx = static_cast<int16_t>(src[k]->dx * f);
                    cand[k].dy = static_cast<int16_t>(src[k]->dy * f);
                }
            }
            Offset best = cand[0];
            uint64_t best_d = UINT64_MAX;
            for (int k = 0; k < nc; k++) {
                uint64_t d = tile_dist(r, a, x0, y0, cand[k].dx, cand[k].dy, l1);
                if (d < best_d) { best_d = d; best = cand[k]; }
            }
            Offset centre = best;
            for (int dy = -radius; dy <= radius; dy++) {
                for (int dx = -radius; dx <= radius; dx++) {
                    if (!dx && !dy) continue;
                    int ox = centre.dx + dx, oy = centre.dy + dy;
                    uint64_t d = tile_dist(r, a, x0, y0, ox, oy, l1);
                    if (d < best_d) {
                        best_d = d;
                        best.dx = static_cast<int16_t>(ox);
                        best.dy = static_cast<int16_t>(oy);
                    }
                }
            }
            out.at(i, j) = best;
        }
    });
    return out;
}

// ---------------------------------------------------------------- DFT merge

struct Fft16 {
    float cr[16], ci[16];   // twiddles e^{-2 pi i k / 16}
    Fft16() {
        for (int k = 0; k < 16; k++) {
            cr[k] = static_cast<float>(cos(-2 * M_PI * k / 16));
            ci[k] = static_cast<float>(sin(-2 * M_PI * k / 16));
        }
    }
    // In-place forward (or inverse, unscaled) 16-point FFT of re/im at the given stride.
    void run(float* re, float* im, int stride, bool inverse) const {
        static const int br[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        float tr[16], ti[16];
        for (int k = 0; k < 16; k++) {
            tr[k] = re[br[k] * stride];
            ti[k] = im[br[k] * stride];
        }
        float sgn = inverse ? -1.f : 1.f;
        for (int len = 2; len <= 16; len <<= 1) {
            int half = len / 2, step = 16 / len;
            for (int i = 0; i < 16; i += len) {
                for (int k = 0; k < half; k++) {
                    float wr = cr[k * step], wi = sgn * ci[k * step];
                    float xr = tr[i + k + half], xi = ti[i + k + half];
                    float vr = xr * wr - xi * wi, vi = xr * wi + xi * wr;
                    float ur = tr[i + k], ui = ti[i + k];
                    tr[i + k] = ur + vr;
                    ti[i + k] = ui + vi;
                    tr[i + k + half] = ur - vr;
                    ti[i + k + half] = ui - vi;
                }
            }
        }
        for (int k = 0; k < 16; k++) {
            re[k * stride] = tr[k];
            im[k * stride] = ti[k];
        }
    }
    void fft2(float* re, float* im, bool inverse) const {
        for (int y = 0; y < 16; y++) run(re + 16 * y, im + 16 * y, 1, inverse);
        for (int x = 0; x < 16; x++) run(re + x, im + x, 16, inverse);
    }
};

}  // namespace

bool merge_bayer(int width, int height, const MergeInput* frames, int count, const MergeParams& p,
                 float* out, MergeStats* stats) {
    if (width < 64 || height < 64 || (width & 1) || (height & 1) || count < 1 || !frames || !out) return false;
    int threads = p.threads > 0 ? p.threads : std::max(1u, std::thread::hardware_concurrency());
    MergeStats st;
    st.mean_shift.assign(count, 0);
    st.rejected.assign(count, 0);

    // Grey pyramids: level 0 is the 2x2-binned frame, then factors 2, 4, 4.
    double t0 = now_ms();
    const int kLevels = 4, kFactor[kLevels] = {1, 2, 4, 4};
    std::vector<std::vector<Img>> pyr(count, std::vector<Img>(kLevels));
    parallel_for(count, threads, [&](int z) {
        pyr[z][0] = grey(frames[z], width, height);
        for (int l = 1; l < kLevels; l++) pyr[z][l] = down(pyr[z][l - 1], kFactor[l]);
    });
    int ref = p.ref;
    if (ref < 0 || ref >= count) {
        ref = count - 1;
        double best = -1;
        for (int z = std::max(0, count - 3); z < count; z++) {
            double s = sharpness(pyr[z][0]);
            if (s > best) { best = s; ref = z; }
        }
    }
    st.ref = ref;
    double t1 = now_ms();
    st.gray_ms = t1 - t0;

    // Alignment of every alternate against the reference, coarse to fine.
    const int kRadius[kLevels] = {2, 4, 4, 4};
    std::vector<Field> field(count);
    for (int z = 0; z < count; z++) {
        if (z == ref) continue;
        Field f;
        for (int l = kLevels - 1; l >= 0; l--) {
            Field next = align_level(pyr[ref][l], pyr[z][l], l == kLevels - 1 ? nullptr : &f,
                                     l == kLevels - 1 ? 1 : kFactor[l + 1], kRadius[l], l == 0, threads);
            f = std::move(next);
        }
        double sum = 0;
        for (const Offset& o : f.v) sum += sqrt(static_cast<double>(o.dx) * o.dx + static_cast<double>(o.dy) * o.dy);
        st.mean_shift[z] = 2 * sum / f.v.size();   // grey pixels are 2 raw pixels
        field[z] = std::move(f);
    }
    pyr.clear();
    double t2 = now_ms();
    st.align_ms = t2 - t1;

    // Merge, per Bayer plane, 16x16 tiles at a stride of 8 with a raised cosine window.
    const int pw = width / 2, ph = height / 2;
    const int nx = tiles_for(pw), ny = tiles_for(ph);
    std::vector<int16_t> offs;
    if (p.gpu || p.stats) {
        offs.assign(static_cast<size_t>(count) * nx * ny * 2, 0);
        for (int z = 0; z < count; z++) {
            if (z == ref) continue;
            for (size_t t = 0; t < field[z].v.size(); t++) {
                offs[(static_cast<size_t>(z) * nx * ny + t) * 2] = field[z].v[t].dx;
                offs[(static_cast<size_t>(z) * nx * ny + t) * 2 + 1] = field[z].v[t].dy;
            }
        }
    }
    // The same merge in OpenCL (merge_cl.cpp); the CPU version below is the fallback.
    if (p.gpu && merge_tiles_gpu(width, height, frames, count, ref, offs.data(), nx, ny, p, out, &st, &st.gpu_error)) {
        st.gpu = true;
        st.merge_ms = now_ms() - t2;
        if (p.stats) st.offsets = std::move(offs);
        if (stats) *stats = st;
        return true;
    }
    if (p.stats) st.offsets = std::move(offs);
    float win[16];
    double w2 = 0;
    for (int k = 0; k < 16; k++) {
        win[k] = static_cast<float>(0.5 - 0.5 * cos(2 * M_PI * (k + 0.5) / 16));
        w2 += win[k] * win[k];
    }
    const float win2 = static_cast<float>(w2 * w2);   // sum of the 2D window squared
    Fft16 fft;
    memset(out, 0, sizeof(float) * width * height);
    std::vector<std::atomic<double>> rej(count);
    for (auto& r : rej) r = 0;
    for (int parity = 0; parity < 2; parity++) {
        // Tile rows of one parity never overlap, so they can run in parallel.
        parallel_for((ny + 1 - parity) / 2, threads, [&](int jj) {
            int j = 2 * jj + parity;
            std::vector<double> rej_local(count, 0);
            float rr[256], ri[256], ar[256], ai[256], sr[256], si[256];
            for (int plane = 0; plane < 4; plane++) {
                int px = plane & 1, py = plane >> 1;
                float range = std::max(1.f, p.white - frames[ref].black[plane]);
                for (int i = 0; i < nx; i++) {
                    int x0 = i * kStride - kStride, y0 = j * kStride - kStride;
                    auto sample = [&](const MergeInput& f, int x, int y) {
                        x = std::min(std::max(x, 0), pw - 1);
                        y = std::min(std::max(y, 0), ph - 1);
                        return (f.raw[static_cast<size_t>(2 * y + py) * width + 2 * x + px] - f.black[plane]) * f.scale;
                    };
                    double mean = 0;
                    for (int y = 0; y < 16; y++) {
                        for (int x = 0; x < 16; x++) {
                            float v = sample(frames[ref], x0 + x, y0 + y);
                            mean += v;
                            rr[16 * y + x] = v * win[x] * win[y];
                            ri[16 * y + x] = 0;
                        }
                    }
                    mean = std::max(0.0, mean / 256);
                    // Android's model in raw units: var = S * mean * range + O * range^2.
                    double var = p.noise_s[plane] * mean * range + p.noise_o[plane] * range * range;
                    float noise = static_cast<float>(p.temporal * 2 * win2 * var);
                    fft.fft2(rr, ri, false);
                    memcpy(sr, rr, sizeof sr);
                    memcpy(si, ri, sizeof si);
                    for (int z = 0; z < count; z++) {
                        if (z == ref) continue;
                        const Offset& o = field[z].at(i, j);
                        for (int y = 0; y < 16; y++) {
                            for (int x = 0; x < 16; x++) {
                                ar[16 * y + x] = sample(frames[z], x0 + x + o.dx, y0 + y + o.dy) * win[x] * win[y];
                                ai[16 * y + x] = 0;
                            }
                        }
                        fft.fft2(ar, ai, false);
                        double asum = 0;
                        for (int k = 0; k < 256; k++) {
                            float dr = rr[k] - ar[k], di = ri[k] - ai[k];
                            float d2 = dr * dr + di * di;
                            float A = d2 / (d2 + noise + 1e-12f);
                            sr[k] += ar[k] + A * dr;
                            si[k] += ai[k] + A * di;
                            asum += A;
                        }
                        rej_local[z] += asum / 256;
                    }
                    fft.fft2(sr, si, true);
                    float norm = 1.f / (256.f * count);
                    for (int y = 0; y < 16; y++) {
                        int yy = y0 + y;
                        if (yy < 0 || yy >= ph) continue;
                        float* orow = out + static_cast<size_t>(2 * yy + py) * width + px;
                        for (int x = 0; x < 16; x++) {
                            int xx = x0 + x;
                            if (xx < 0 || xx >= pw) continue;
                            orow[2 * xx] += sr[16 * y + x] * norm;
                        }
                    }
                }
            }
            for (int z = 0; z < count; z++) {
                double cur = rej[z].load();
                while (!rej[z].compare_exchange_weak(cur, cur + rej_local[z])) {}
            }
        });
    }
    for (int z = 0; z < count; z++) st.rejected[z] = z == ref ? 0 : rej[z].load() / (4.0 * nx * ny);
    st.merge_ms = now_ms() - t2;
    if (stats) *stats = st;
    return true;
}

}  // namespace lumen
