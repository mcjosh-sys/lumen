#include "merge_cl.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <thread>
#include <vector>

#include "cl_loader.h"
#include "hot.h"

namespace lumen {

namespace {

double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

void appendf(std::string& s, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void appendf(std::string& s, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    s += buf;
}

// The CPU merge's window (merge.cpp): raised cosine over 16 samples, offset by half a sample, so
// tiles at a stride of 8 sum to 1.
float window(int k) { return static_cast<float>(0.5 - 0.5 * cos(2 * M_PI * (k + 0.5) / 16)); }

// An 8-point radix-2 FFT as a preprocessor macro on the scalars P##0 .. P##7, unrolled with literal
// twiddles: forward uses e^{-2 pi i k / 8}, the inverse its conjugate, unscaled. %.9e keeps every
// float twiddle exact.
void fft8_source(std::string& s, const char* name, bool inverse) {
    static const int br[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    appendf(s, "#define %s(P) do { float2 u_, x_; \\\n", name);
    for (int k = 0; k < 8; k++) {
        if (br[k] > k) appendf(s, "    x_ = P##%d; P##%d = P##%d; P##%d = x_; \\\n", k, k, br[k], br[k]);
    }
    for (int len = 2; len <= 8; len <<= 1) {
        int half = len / 2, step = 8 / len;
        for (int i = 0; i < 8; i += len) {
            for (int k = 0; k < half; k++) {
                int a = i + k, b = a + half, idx = k * step;
                appendf(s, "    u_ = P##%d; x_ = P##%d; ", a, b);
                if (idx == 2) {
                    // w = -i (forward) or +i (inverse).
                    appendf(s, "x_ = (float2)(%sx_.y, %sx_.x); ", inverse ? "-" : "", inverse ? "" : "-");
                } else if (idx != 0) {
                    float wr = static_cast<float>(cos(-2 * M_PI * idx / 8));
                    float wi = static_cast<float>(sin(-2 * M_PI * idx / 8)) * (inverse ? -1.f : 1.f);
                    appendf(s, "x_ = (float2)(x_.x * %.9ef - x_.y * %.9ef, x_.x * %.9ef + x_.y * %.9ef); ", wr, wi,
                            wi, wr);
                }
                appendf(s, "P##%d = u_ + x_; P##%d = u_ - x_; \\\n", a, b);
            }
        }
    }
    s += "} while (0)\n";
}

// The merge kernel. Tuned on the Adreno 660 (8 frames of 12MP, plain kernel in lumen-cli):
// - 16-point transforms in registers with one work item per row or column took ~1 s because the
//   compiler's register limit left too few waves to hide memory latency. Splitting each 16-point
//   DFT into two 8-point halves (even and odd bins, one work item each) halves the live state.
// - No reqd_work_group_size attribute: the compiler's code with it ran 310 ms, without 293 ms (the
//   wave size is the same either way); in the final kernel 272 against 249 ms.
// - native_divide for the Wiener weights: 293 -> 272 ms, with the same output to 1e-6 DN.
// - Two planes per work-group of 64 (one wave) instead of four per 128: 272 -> 259 ms.
// - The frame loop indexes around the reference rather than skipping it: 259 -> 249 ms.
std::string kernel_source() {
    std::string s = "constant float kWin[16] = {";
    for (int k = 0; k < 16; k++) appendf(s, "%.9ef%s", window(k), k < 15 ? ", " : "};\n");
    s += "constant float8 kWinLo = (float8)(";
    for (int k = 0; k < 8; k++) appendf(s, "%.9ef%s", window(k), k < 7 ? ", " : ");\n");
    s += "constant float8 kWinHi = (float8)(";
    for (int k = 8; k < 16; k++) appendf(s, "%.9ef%s", window(k), k < 15 ? ", " : ");\n");
    // The odd-bin half's twiddles e^{-2 pi i n / 16}; the even half's are 1.
    s += "#define TWIDDLES";
    for (int n = 0; n < 8; n++) {
        appendf(s, " \\\n    const float2 tw%d = h ? (float2)(%.9ef, %.9ef) : (float2)(1.f, 0.f);", n,
                static_cast<float>(cos(-2 * M_PI * n / 16)), static_cast<float>(sin(-2 * M_PI * n / 16)));
    }
    s += "\n";
    fft8_source(s, "FFT8", false);
    fft8_source(s, "IFFT8", true);
    s += R"CLC(
#ifdef LUMEN_STATS
#pragma OPENCL EXTENSION cl_khr_subgroups : enable
#endif
#define R8(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7)
inline float2 cmul(float2 a, float2 b) { return (float2)(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
inline float2 cmulc(float2 a, float2 b) { return (float2)(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y); }

// One work-group of 64 merges one row parity py of tile (ti, tj): the planes (px, py) for px = 0
// and 1, which read the same rows. The two groups of a tile (py = 0, 1) are neighbours in the
// grid. Item lid works on plane px = lid / 32 and on row (lid / 2) % 16 in the row passes, column
// (lid / 2) % 16 in the column passes. Each 16-point DFT is split into its even (h = 0) and odd
// (h = 1) bins, one item each:
//   X[2m + h] = FFT8_n((x[n] + (-1)^h x[n + 8]) * w^(h n))[m],  w = e^{-2 pi i / 16}
// and the inverse the same way with conjugate twiddles. buf transposes between row and column
// passes. v##m is the half row or column being transformed, f##m the reference's spectrum and a##m
// the merged one (bins 2m + h of column r). Tiles of one parity (pi, pj) never overlap, so their
// outputs are added without races; the host runs the four parities one after another.
//   frames  count frames of width x height Bayer values
//   fpar    per frame 8 floats: black[4] (per 2x2 position), scale, 3 unused
//   npar    per plane: noise variance = npar[p] * mean + npar[4 + p], already scaled by c and the
//           window energy as in merge.cpp
//   offs    per frame ny x nx tile offsets in plane pixels
//   rej     with LUMEN_STATS: per frame and tile, 4 slots for the sub-groups of both groups, each
//           the sum of its Wiener weights / 256; after them the number of slots used
__kernel void merge_tiles(__global const ushort* frames, int width, int height, int count, int ref,
                          __global const float* fpar, __constant float* npar, __global const short2* offs,
                          int nx, int ny, int pi, int pj, __global float* out, __global float* rej) {
    __local float2 buf[2][16][17];
    __local float red[64];
    const int lid = get_local_id(0), px = lid >> 5, r = (lid >> 1) & 15, h = lid & 1;
    const int py = get_group_id(0) & 1, plane = 2 * py + px;
    const float sgn = h ? -1.f : 1.f;
    const int ti = 2 * ((int)get_group_id(0) >> 1) + pi, tj = 2 * (int)get_group_id(1) + pj;
    const int pw = width >> 1, ph = height >> 1;
    const int x0 = ti * 8 - 8, y0 = tj * 8 - 8;
    const size_t npx = (size_t)width * height;
    const float wy = kWin[r];
    TWIDDLES
#define DECL(k) float2 v##k, f##k, a##k;
    R8(DECL)
#define ROW_TO_BUF(m) buf[px][r][2 * m + h] = v##m;
#define COL_COMB(n) v##n = cmul(buf[px][n][r] + sgn * buf[px][n + 8][r], tw##n);

    // The reference, rows then columns. Both halves of a row load all 16 values; the even half
    // also sums them for the tile mean that sets the noise level.
    {
        const float blk = fpar[8 * ref + plane], sc = fpar[8 * ref + 4];
        const int yy = clamp(y0 + r, 0, ph - 1);
        __global const ushort* row = frames + ref * npx + (size_t)(2 * yy + py) * width + px;
        float sum = 0;
        if (x0 >= 0 && x0 + 15 < pw) {
            // Inside the frame: two vector loads, as for the other frames below (~10 ms faster).
            __global const ushort* p_ = row + 2 * x0;
            const float8 ra = (convert_float8(vload16(0, p_).even) - blk) * sc;
            const float8 rb = (convert_float8(vload16(0, p_ + 16).even) - blk) * sc;
            const float8 xa = ra * kWinLo, xb = rb * kWinHi;
#define REF_VROW(n) sum += ra.s##n + rb.s##n; v##n = ((xa.s##n + sgn * xb.s##n) * wy) * tw##n;
            R8(REF_VROW)
        } else {
#define REFVAL(K) (((float)row[2 * clamp(x0 + (K), 0, pw - 1)] - blk) * sc)
#define REF_ROW(n) { float a_ = REFVAL(n), b_ = REFVAL(n + 8); sum += a_ + b_; \
                     v##n = ((a_ * kWin[n] + sgn * (b_ * kWin[n + 8])) * wy) * tw##n; }
            R8(REF_ROW)
        }
        FFT8(v);
        R8(ROW_TO_BUF)
        red[lid] = h ? 0.f : sum;
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    float mean = 0;
    for (int k = 0; k < 32; k++) mean += red[32 * px + k];
    mean = max(0.f, mean / 256);
    const float noise = npar[plane] * mean + npar[4 + plane];
    R8(COL_COMB)
    FFT8(v);
#define KEEP(k) f##k = v##k; a##k = v##k;
    R8(KEEP)
    barrier(CLK_LOCAL_MEM_FENCE);

    // Every frame but the reference.
    for (int i = 0; i < count - 1; i++) {
        const int z = i + (i >= ref);
        const short2 o = offs[((size_t)z * ny + tj) * nx + ti];
        const float blk = fpar[8 * z + plane], sc = fpar[8 * z + 4];
        const int yy = clamp(y0 + r + o.y, 0, ph - 1);
        __global const ushort* row = frames + z * npx + (size_t)(2 * yy + py) * width + px;
        const int xs = x0 + o.x;
        if (xs >= 0 && xs + 15 < pw) {
            // Inside the frame (the same for the whole group): two unit-stride vector loads.
            __global const ushort* p_ = row + 2 * xs;
            const float8 xa = (convert_float8(vload16(0, p_).even) - blk) * sc * kWinLo;
            const float8 xb = (convert_float8(vload16(0, p_ + 16).even) - blk) * sc * kWinHi;
#define ALT_VROW(n) v##n = ((xa.s##n + sgn * xb.s##n) * wy) * tw##n;
            R8(ALT_VROW)
        } else {
#define ALTVAL(K) (((float)row[2 * clamp(xs + (K), 0, pw - 1)] - blk) * sc * kWin[K])
#define ALT_ROW(n) v##n = ((ALTVAL(n) + sgn * ALTVAL(n + 8)) * wy) * tw##n;
            R8(ALT_ROW)
        }
        FFT8(v);
        R8(ROW_TO_BUF)
        barrier(CLK_LOCAL_MEM_FENCE);
        R8(COL_COMB)
        FFT8(v);
        float asum = 0;
#define WIENER(k) { float2 d_ = f##k - v##k; float d2_ = d_.x * d_.x + d_.y * d_.y; \
                    float A_ = native_divide(d2_, d2_ + noise + 1e-12f); a##k += v##k + A_ * d_; asum += A_; }
        R8(WIENER)
#ifdef LUMEN_STATS
        {
            const float t_ = sub_group_reduce_add(asum);
            const int slot_ = py * get_num_sub_groups() + get_sub_group_id();
            if (get_sub_group_local_id() == 0 && slot_ < 4)
                rej[(((size_t)z * ny + tj) * nx + ti) * 4 + slot_] = t_ / 256;
            if (lid == 0 && ti == 0 && tj == 0 && py == 0) rej[(size_t)count * ny * nx * 4] = 2.f * get_num_sub_groups();
        }
#endif
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    // Inverse: columns, then rows, each as two 8-point halves. The window already sums to 1 over
    // the overlapping tiles.
#define ACC_TO_BUF(m) buf[px][2 * m + h][r] = a##m;
    R8(ACC_TO_BUF)
    barrier(CLK_LOCAL_MEM_FENCE);
#define ICOL_COMB(n) v##n = cmulc(buf[px][n][r] + sgn * buf[px][n + 8][r], tw##n);
    R8(ICOL_COMB)
    IFFT8(v);
    barrier(CLK_LOCAL_MEM_FENCE);
#define ICOL_TO_BUF(m) buf[px][2 * m + h][r] = v##m;
    R8(ICOL_TO_BUF)
    barrier(CLK_LOCAL_MEM_FENCE);
#define IROW_COMB(n) v##n = cmulc(buf[px][r][n] + sgn * buf[px][r][n + 8], tw##n);
    R8(IROW_COMB)
    IFFT8(v);
    const int yy = y0 + r;
    if (yy < 0 || yy >= ph) return;
    const float norm = 1.f / (256.f * count);
    __global float* orow = out + (size_t)(2 * yy + py) * width + px;
#define STORE(m) { int xx_ = x0 + 2 * m + h; if (xx_ >= 0 && xx_ < pw) orow[2 * xx_] += v##m.x * norm; }
    R8(STORE)
}
)CLC";
    return s;
}

// In both alignment programs. kClamp: the grey levels are read through images, by integer
// coordinates clamped to the frame as merge.cpp's Img::at. best_cand: the best of tile t's three
// candidates (align_cand_*), the first of the lowest, as merge.cpp; plane: tiles per candidate
// (count x ny x nx).
const char* kAlignShared = R"CLC(
constant sampler_t kClamp = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;

void best_cand(__global const short2* cbest, __global const ulong* cdist, size_t t, size_t plane, short2* c,
               ulong* d) {
    short2 bc = cbest[t];
    ulong bd = cdist[t];
    for (int k = 1; k < 3; k++) {
        const ulong dk = cdist[k * plane + t];
        if (dk < bd) {
            bd = dk;
            bc = cbest[k * plane + t];
        }
    }
    *c = bc;
    *d = bd;
}
)CLC";

// The packed-frame pipeline ahead of the merge: unpack, grey pyramid, reference choice and tile
// alignment, all reproducing merge.cpp's CPU code exactly (integer arithmetic, no contraction), so
// the GPU alignment gives the same offsets.
const char* kAlignSource = R"CLC(
#pragma OPENCL FP_CONTRACT OFF

// Grey levels hold each frame at a stride of gs pixels, rows at a pitch of gp (Pyramid), so that
// each frame can be read as an image.

// Rows 2y and 2y + 1 of frame z (at offset in packed), pixels 4g .. 4g + 3: unpacked into frames,
// and grey pixels 2g and 2g + 1 of row y as merge.cpp's grey(): (2x2 sum - black4) * scale + 0.5,
// clamped to [0, 65535] and truncated. RAW10 packs 4 pixels in 5 bytes: bits 9..2 of each, then a
// byte of bits 1..0.
//   gpar  per frame: black4 (sum of the 4 black levels), scale
__kernel void unpack_grey(__global const uchar* packed, ulong offset, int row_stride, int raw10, int width,
                          int height, int z, __global const float* gpar, __global ushort* frames,
                          __global ushort* grey, int gp, int gs) {
    const int g = get_global_id(0), y = get_global_id(1);
    __global const uchar* r0 = packed + offset + (size_t)(2 * y) * row_stride;
    __global const uchar* r1 = r0 + row_stride;
    ushort4 a, b;
    if (raw10) {
        r0 += 5 * g;
        r1 += 5 * g;
        const uint la = r0[4], lb = r1[4];
        a = (ushort4)((r0[0] << 2) | (la & 3), (r0[1] << 2) | ((la >> 2) & 3),
                      (r0[2] << 2) | ((la >> 4) & 3), (r0[3] << 2) | ((la >> 6) & 3));
        b = (ushort4)((r1[0] << 2) | (lb & 3), (r1[1] << 2) | ((lb >> 2) & 3),
                      (r1[2] << 2) | ((lb >> 4) & 3), (r1[3] << 2) | ((lb >> 6) & 3));
    } else {
        a = vload4(g, (__global const ushort*)r0);
        b = vload4(g, (__global const ushort*)r1);
    }
    __global ushort* o = frames + (size_t)z * width * height + (size_t)(2 * y) * width + 4 * g;
    vstore4(a, 0, o);
    vstore4(b, 0, o + width);
    const float black4 = gpar[2 * z], sc = gpar[2 * z + 1];
    const float v0 = ((float)(a.x + a.y + b.x + b.y) - black4) * sc;
    const float v1 = ((float)(a.z + a.w + b.z + b.w) - black4) * sc;
    const ushort2 gv = (ushort2)(convert_ushort(min(65535.f, max(0.f, v0 + 0.5f))),
                                 convert_ushort(min(65535.f, max(0.f, v1 + 0.5f))));
    vstore2(gv, 0, grey + (size_t)z * gs + (size_t)y * gp + 2 * g);
}

// Hot pixels (hot.h), after the unpack. hot holds the listed pixels (y * width + x) in [0, n0) and
// hot_find appends those it finds, up to end; *hotn counts them all, and if more than end - n0 were
// found none of them count, as on the CPU.

// Pixels x0 .. x0 + 3 of row y (x0 = 4 * id + 2; width is a multiple of 4), each appended if it is
// above all 8 same-colour neighbours by more than t in every frame. Each frame's three rows are
// three 8-wide loads (one pixel per item with scalar loads: 7.8 ms).
__kernel void hot_find(__global const ushort* frames, int width, int height, int count, int t, __global int* hot,
                       __global int* hotn, int end) {
    const int x0 = 4 * get_global_id(0) + 2, y = get_global_id(1) + 2;
    if (x0 >= width - 2 || y >= height - 2) return;
    const size_t npx = (size_t)width * height;
    __global const ushort* p = frames + (size_t)y * width + x0 - 2;
    int4 alive = (int4)(-1);
    for (int z = 0; z < count; z++, p += npx) {
        const int8 a = convert_int8(vload8(0, p - 2 * width)), c = convert_int8(vload8(0, p));
        const int8 b = convert_int8(vload8(0, p + 2 * width));
        const int4 m = max(max(max(a.s0123, a.s2345), max(a.s4567, c.s0123)),
                           max(max(c.s4567, b.s0123), max(b.s2345, b.s4567)));
        alive &= c.s2345 - m > t;
        if (!any(alive)) return;
    }
    const int k = y * width + x0;
    if (alive.s0) { const int i = atomic_inc(hotn); if (i < end) hot[i] = k; }
    if (alive.s1) { const int i = atomic_inc(hotn); if (i < end) hot[i] = k + 1; }
    if (alive.s2) { const int i = atomic_inc(hotn); if (i < end) hot[i] = k + 2; }
    if (alive.s3) { const int i = atomic_inc(hotn); if (i < end) hot[i] = k + 3; }
}

// Entry i of hot to replace: its pixel, or -1 past the entries that count or outside the interior.
int hot_entry(int i, int width, int height, __global const int* hot, __global const int* hotn, int n0, int end) {
    const int n = *hotn;
    if (i >= (n > end ? n0 : n)) return -1;
    const int k = hot[i], x = k % width, y = k / width;
    return x >= 2 && x < width - 2 && y >= 2 && y < height - 2 ? k : -1;
}

// Entry i's replacement in frame z, the median of its 8 same-colour neighbours (the mean of the
// middle two, rounded up) as hot_fix() computes it, from the frames before any is replaced.
__kernel void hot_value(__global const ushort* frames, int width, int height, int count, __global const int* hot,
                        __global const int* hotn, int n0, int end, __global ushort* vals) {
    const int i = get_global_id(0), z = get_global_id(1);
    const int k = hot_entry(i, width, height, hot, hotn, n0, end);
    if (k < 0) return;
    __global const ushort* p = frames + (size_t)z * width * height + k;
    const int w2 = 2 * width;
    int v0 = p[-w2 - 2], v1 = p[-w2], v2 = p[-w2 + 2], v3 = p[-2], v4 = p[2], v5 = p[w2 - 2], v6 = p[w2],
        v7 = p[w2 + 2];
    // Batcher's odd-even merge sort of 8 (19 compare-exchanges) in registers: an array went to local memory.
#define CX(a, b) { const int lo = min(a, b); b = max(a, b); a = lo; }
    CX(v0, v1) CX(v2, v3) CX(v4, v5) CX(v6, v7)
    CX(v0, v2) CX(v1, v3) CX(v4, v6) CX(v5, v7)
    CX(v1, v2) CX(v5, v6)
    CX(v0, v4) CX(v1, v5) CX(v2, v6) CX(v3, v7)
    CX(v2, v4) CX(v3, v5)
    CX(v1, v2) CX(v3, v4) CX(v5, v6)
#undef CX
    vals[(size_t)i * count + z] = (ushort)((v3 + v4 + 1) >> 1);
}

__kernel void hot_put(__global ushort* frames, int width, int height, int count, __global const int* hot,
                      __global const int* hotn, int n0, int end, __global const ushort* vals) {
    const int i = get_global_id(0), z = get_global_id(1);
    const int k = hot_entry(i, width, height, hot, hotn, n0, end);
    if (k >= 0) frames[(size_t)z * width * height + k] = vals[(size_t)i * count + z];
}

// The grey pixel over entry i in frame z, again from the replaced frames, as unpack_grey.
__kernel void hot_grey(__global const ushort* frames, int width, int height, int count, __global const int* hot,
                       __global const int* hotn, int n0, int end, __global const float* gpar, __global ushort* grey,
                       int gp, int gs) {
    const int i = get_global_id(0), z = get_global_id(1);
    const int k = hot_entry(i, width, height, hot, hotn, n0, end);
    if (k < 0) return;
    const int gx = k % width / 2, gy = k / width / 2;
    __global const ushort* a = frames + (size_t)z * width * height + (size_t)(2 * gy) * width + 2 * gx;
    const float v = ((float)(a[0] + a[1] + a[width] + a[width + 1]) - gpar[2 * z]) * gpar[2 * z + 1];
    grey[(size_t)z * gs + (size_t)gy * gp + gx] = convert_ushort(min(65535.f, max(0.f, v + 0.5f)));
}

// One pyramid level: the f x f box average with rounding, as merge.cpp's down(). Pitch and frame
// stride of the input (ip, is) and the output (op, os).
__kernel void down(__global const ushort* in, int ip, int is, __global ushort* out, int op, int os, int f) {
    const int x = get_global_id(0), y = get_global_id(1), z = get_global_id(2);
    __global const ushort* src = in + (size_t)z * is + (size_t)(y * f) * ip + x * f;
    uint s = 0;
    for (int dy = 0; dy < f; dy++)
        for (int dx = 0; dx < f; dx++) s += src[dy * ip + dx];
    out[(size_t)z * os + (size_t)y * op + x] = (ushort)((s + f * f / 2) / (f * f));
}

// merge.cpp's sharpness(): gradient energy on every second pixel of the central 3/4, as exact
// integers. Each 16x16 work-group writes one partial sum; frame z0 + get_global_id(2).
__kernel __attribute__((reqd_work_group_size(16, 16, 1)))
void sharpness(__global const ushort* grey, int w, int h, int gp, int gs, int z0, __global ulong* partial) {
    __local ulong red[256];
    const int xs = w / 8, xe = w * 7 / 8, ys = h / 8, ye = h * 7 / 8;
    const int x = xs + 2 * (int)get_global_id(0), y = ys + 2 * (int)get_global_id(1);
    const int lid = get_local_id(1) * 16 + get_local_id(0);
    ulong v = 0;
    if (x < xe && y < ye) {
        __global const ushort* r = grey + (size_t)(z0 + get_global_id(2)) * gs + (size_t)y * gp;
        const long dx = (int)r[x + 1] - (int)r[x], dy = (int)r[x + gp] - (int)r[x];
        v = (ulong)(dx * dx + dy * dy);
    }
    red[lid] = v;
    barrier(CLK_LOCAL_MEM_FENCE);
    for (int s = 128; s > 0; s >>= 1) {
        if (lid < s) red[lid] += red[lid + s];
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    if (lid == 0)
        partial[(get_global_id(2) * get_num_groups(1) + get_group_id(1)) * get_num_groups(0) + get_group_id(0)] = red[0];
}

// The end of merge.cpp's align_level(): the lowest of the 2r + 1 search rows (align_search_*), the
// first in row-major order among equals, replaces the best candidate if it is lower.
__kernel void align_pick(int ref, int r, __global const short2* cbest, __global const ulong* cdist,
                         __global const ulong* rows, int nx, int ny, int count, __global short2* field) {
    const int i = get_global_id(0), j = get_global_id(1), z = get_global_id(2);
    if (i >= nx) return;
    const size_t t = ((size_t)z * ny + j) * nx + i;
    if (z == ref) {
        field[t] = (short2)(0, 0);
        return;
    }
    const int side = 2 * r + 1;
    const size_t plane = (size_t)count * ny * nx;
    short2 c;
    ulong bd;
    best_cand(cbest, cdist, t, plane, &c, &bd);
    int bq = -1;
    for (int qy = 0; qy < side; qy++) {
        const ulong key = rows[qy * plane + t];
        if ((key >> 8) < bd) {
            bd = key >> 8;
            bq = qy * side + (int)(key & 255);
        }
    }
    field[t] = bq < 0 ? c : (short2)(c.x + bq % side - r, c.y + bq / side - r);
}

// L2 distances square |d| <= 65535 with mul24, which the spec leaves implementation-defined above
// 2^24 - 1 (24-bit inputs, 32-bit result): align_program_locked checks it is exact on this device.
__kernel void check_mul24(__global const uint* in, __global uint* out) {
    const int i = get_global_id(0);
    out[i] = mul24(in[i], in[i]);
}
)CLC";

// Generated parts of the alignment kernels. Work items keep a reference row (r0..r15) and a row
// of the alternate (b0..b<n-1>) in scalar registers: the compiler puts private arrays in scratch
// memory. Each launch aligns one frame, the alternate A, to the reference R: both are read as
// images, through the texture cache, which on the Adreno 660 is about twice as fast as loads from
// buffers here, and the sampler (kClamp) clamps coordinates outside the frame.

// Inside a loop over py: declares and reads the alternate's row ay + py from ax into b0..b<n-1>
// and the reference's row y0 + py from x0 into r0..r15. r4: where the reference row is inside the
// frame (rin4), as 4 texels of R4, the same frame read 4 pixels at a time (from x4 = x0 / 4).
void emit_rows(std::string& s, int n, bool r4) {
    s += "        int ";
    for (int k = 0; k < 16; k++) appendf(s, "r%d, ", k);
    for (int k = 0; k < n; k++) appendf(s, "b%d%s", k, k < n - 1 ? ", " : ";\n");
    for (int k = 0; k < n; k++) appendf(s, "        b%d = read_imageui(A, kClamp, (int2)(ax + %d, ay + py)).x;\n", k, k);
    const char* in = r4 ? "            " : "        ";
    if (r4) {
        s += "        if (rin4) {\n";
        for (int t = 0; t < 4; t++)
            appendf(s, "            const uint4 q%d = read_imageui(R4, kClamp, (int2)(x4 + %d, y0 + py));\n", t, t);
        for (int k = 0; k < 16; k++) appendf(s, "            r%d = q%d.s%d;\n", k, k / 4, k % 4);
        s += "        } else {\n";
    }
    for (int k = 0; k < 16; k++) appendf(s, "%sr%d = read_imageui(R, kClamp, (int2)(x0 + %d, y0 + py)).x;\n", in, k, k);
    if (r4) s += "        }\n";
}

// Adds one row's terms for the shifts 0 .. n - 1 of the alternate row to s0 .. s<n-1>: |d| (uint
// sums: at most 256 x 65535) or d^2 (ulong sums, or uint where no value exceeds 4095: see
// kNarrowMax).
void emit_sums(std::string& s, int n, bool l1) {
    for (int q = 0; q < n; q++) {
        if (l1) {
            appendf(s, "        s%d += ", q);
            for (int k = 0; k < 16; k++) appendf(s, "abs(r%d - b%d)%s", k, k + q, k < 15 ? " + " : ";\n");
        } else {
            for (int k = 0; k < 16; k++)
                appendf(s, "        { const uint a_ = abs(r%d - b%d); s%d += mul24(a_, a_); }\n", k, k + q, q);
        }
    }
}

// The first half of merge.cpp's align_level(), as align_cand_l1 or align_cand_l2 for frame z:
// work item (i, j, k) measures candidate k of tile (i, j), from the coarser level's offsets (the
// nearest coarse tile and its next neighbours in x and y, scaled by f), into cbest and cdist
// [k][z][j][i]. At the coarsest level (cnx = 0) the only candidate is (0, 0). A repeated candidate
// gets ULONG_MAX: it has its first copy's distance, so it can't win (strict <) either way. narrow:
// L2 sums in 32 bits (_u).
std::string cand_source(bool l1, bool narrow) {
    std::string s;
    appendf(s, "__kernel void align_cand_%s%s(__read_only image2d_t R, __read_only image2d_t A, int z,\n"
               "        __global const short2* coarse, int cnx, int cny, int f, int nx, int ny, int count,\n"
               "        __global short2* cbest, __global ulong* cdist) {\n", l1 ? "l1" : "l2", narrow ? "_u" : "");
    s += "    const int i = get_global_id(0), j = get_global_id(1), k = get_global_id(2);\n"
         "    const size_t plane = (size_t)count * ny * nx, t = ((size_t)z * ny + j) * nx + i, o = k * plane + t;\n"
         "    if (i >= nx) return;\n"
         "    short2 c = (short2)(0, 0);\n"
         "    bool repeat = k > 0;\n"
         "    if (cnx > 0) {\n"
         "        // merge.cpp's lroundf(i * 8 / f / 8) and cx >= ci * 8 in integers: exact for f = 2 and\n"
         "        // 4, where its float division is exact too.\n"
         "        const int ci = clamp((2 * i + f) / (2 * f), 0, cnx - 1), cj = clamp((2 * j + f) / (2 * f), 0, cny - 1);\n"
         "        const int ni = clamp(i >= ci * f ? ci + 1 : ci - 1, 0, cnx - 1);\n"
         "        const int nj = clamp(j >= cj * f ? cj + 1 : cj - 1, 0, cny - 1);\n"
         "        __global const short2* C = coarse + (size_t)z * cnx * cny;\n"
         "        const short2 c0 = C[cj * cnx + ci] * (short)f, c1 = C[cj * cnx + ni] * (short)f;\n"
         "        const short2 c2 = C[nj * cnx + ci] * (short)f;\n"
         "        c = k == 0 ? c0 : k == 1 ? c1 : c2;\n"
         "        repeat = (k == 1 && all(c1 == c0)) || (k == 2 && (all(c2 == c0) || all(c2 == c1)));\n"
         "    }\n"
         "    cbest[o] = c;\n"
         "    if (repeat) {\n"
         "        cdist[o] = ULONG_MAX;\n"
         "        return;\n"
         "    }\n"
         "    const int x0 = i * 8 - 8, y0 = j * 8 - 8, ax = x0 + c.x, ay = y0 + c.y;\n";
    appendf(s, "    %s s0 = 0;\n", l1 || narrow ? "uint" : "ulong");
    s += "    #pragma unroll 1\n"
         "    for (int py = 0; py < 16; py++) {\n";
    emit_rows(s, 16, false);
    emit_sums(s, 1, l1);
    s += "    }\n"
         "    cdist[o] = s0;\n"
         "}\n";
    return s;
}

// The search of merge.cpp's align_level(), +-r around each tile's best candidate, as
// align_search_l1_r<r> or align_search_l2_r<r> (_u: narrow, L2 sums in 32 bits) for frame z. Work
// item (i, j * (2r + 1) + qy) sums the positions of search row qy for tile (i, j): a wave's lanes
// are neighbouring tiles of one tile row, so their reads share cache lines. Writes the row's lowest
// distance, the first among equals and skipping the centre (the candidate itself), as
// (d << 8) | qx to rows[qy][z][j][i]; align_pick takes the lowest of the rows. r4: the reference
// rows from R4 (see emit_rows), which on the Adreno 660 suits the L1 search at level 0 (98 -> 70
// ms at 540 MHz) but not the L2 search (43 -> 67 ms at level 1) or the candidates.
std::string search_source(int r, bool l1, bool narrow, bool r4) {
    const int side = 2 * r + 1, n = 16 + 2 * r;
    std::string s;
    appendf(s, "__kernel void align_search_%s_r%d%s(__read_only image2d_t R, __read_only image2d_t A,%s int z,\n"
               "        __global const short2* cbest, __global const ulong* cdist, int nx, int ny, int count,\n"
               "        __global ulong* rows) {\n",
            l1 ? "l1" : "l2", r, narrow ? "_u" : "", r4 ? " __read_only image2d_t R4," : "");
    appendf(s, "    const int i = get_global_id(0), j = get_global_id(1) / %d, qy = get_global_id(1) %% %d;\n", side,
            side);
    s += "    if (i >= nx) return;\n"
         "    const size_t plane = (size_t)count * ny * nx, t = ((size_t)z * ny + j) * nx + i;\n"
         "    short2 c;\n"
         "    ulong cd;\n"
         "    best_cand(cbest, cdist, t, plane, &c, &cd);\n"
         "    const int x0 = i * 8 - 8, y0 = j * 8 - 8;\n";
    appendf(s, "    const int ax = x0 + c.x - %d, ay = y0 + c.y + qy - %d;\n", r, r);
    if (r4)
        s += "    const bool rin4 = x0 >= 0 && x0 + 16 <= get_image_width(R);\n"
             "    const int x4 = x0 >> 2;\n";
    for (int x = 0; x < side; x++) appendf(s, "    %s s%d = 0;\n", l1 || narrow ? "uint" : "ulong", x);
    s += "    #pragma unroll 1\n"
         "    for (int py = 0; py < 16; py++) {\n";
    emit_rows(s, n, r4);
    emit_sums(s, side, l1);
    s += "    }\n"
         "    ulong my_d = ULONG_MAX;\n"
         "    uint my_q = 0;\n";
    for (int x = 0; x < side; x++) {
        if (x == r) appendf(s, "    if (qy != %d && s%d < my_d) { my_d = s%d; my_q = %d; }\n", r, x, x, x);
        else appendf(s, "    if (s%d < my_d) { my_d = s%d; my_q = %d; }\n", x, x, x);
    }
    s += "    rows[qy * plane + t] = (my_d << 8) | my_q;\n"
         "}\n";
    return s;
}

constexpr int kGroup = 64;    // work-group size of merge_tiles, two per tile
constexpr int kStatSlots = 4; // sub-group slots per tile and frame in rej

// A program, built once on first use, and its kernels.
struct Program {
    cl_program prog = nullptr;
    std::vector<std::pair<std::string, cl_kernel>> kernels;
    std::string error, info;
    double build_ms = 0;
    bool built = false, reported = false;
    cl_kernel get(const char* name) const {
        for (const auto& k : kernels) {
            if (k.first == name) return k.second;
        }
        return nullptr;
    }
};

int tiles_for(int n) { return (n + 7) / 8 + 1; }   // as in merge.cpp: 16x16 tiles at a stride of 8

// The alignment pyramid of merge.cpp: level 0 is the 2x2-binned frame, then factors 2, 4, 4.
// kRadius and the L1 / L2 choice must match the search kernels built (align_program_locked).
constexpr int kLevels = 4, kFactor[kLevels] = {1, 2, 4, 4}, kRadius[kLevels] = {2, 4, 4, 4};
// L2 sums fit 32 bits when no grey value exceeds this: 256 x 4095^2 < 2^32.
constexpr double kNarrowMax = 4095;
const char* const kCandLabel[kLevels] = {"cand 0", "cand 1", "cand 2", "cand 3"};
const char* const kSearchLabel[kLevels] = {"search 0", "search 1", "search 2", "search 3"};
const char* const kPickLabel[kLevels] = {"pick 0", "pick 1", "pick 2", "pick 3"};

int round_up(int n, int q) { return (n + q - 1) / q * q; }

// Level sizes and tile counts for width x height frames; per frame, the most tiles of any level
// and the most search rows (tiles x (2r + 1)). Each grey level holds frame z at z * fs[l] pixels,
// its rows at a pitch of p[l]: multiples of pitch_q and frame_q (Gpu), so that every frame of
// every level can be an image.
struct Pyramid {
    int w[kLevels], h[kLevels], nx[kLevels], ny[kLevels], p[kLevels], fs[kLevels];
    size_t max_tiles = 0, max_rows = 0;
    Pyramid(int width, int height, int pitch_q, int frame_q) {
        w[0] = width / 2;
        h[0] = height / 2;
        for (int l = 1; l < kLevels; l++) {
            w[l] = w[l - 1] / kFactor[l];
            h[l] = h[l - 1] / kFactor[l];
        }
        for (int l = 0; l < kLevels; l++) {
            nx[l] = tiles_for(w[l]);
            ny[l] = tiles_for(h[l]);
            p[l] = round_up(w[l], pitch_q);
            fs[l] = round_up(p[l] * h[l], frame_q);
            const size_t n = static_cast<size_t>(nx[l]) * ny[l];
            max_tiles = std::max(max_tiles, n);
            max_rows = std::max(max_rows, n * (2 * kRadius[l] + 1));
        }
    }
};

// merge_packed_gpu's buffers, kept between merges of frames of the same size and at most count
// frames until merge_gpu_release: the driver allocates up front, which took 55-85 ms per merge for
// these ~330 MB in lumen-cli and up to ~0.5 s in the app under memory pressure. The alignment
// reads the grey levels through images over them, per level and frame: img[l][z] (one pixel per
// texel) on sub[l][z], frame z's part of grey[l], and img4[z] at level 0 (4 pixels per texel).
struct Workspace {
    int width = 0, height = 0, count = 0;
    size_t bytes = 0;
    cl_mem frames = nullptr, out = nullptr, cbest = nullptr, cdist = nullptr, rows = nullptr;
    cl_mem grey[kLevels] = {}, field[kLevels] = {};
    std::vector<cl_mem> sub[kLevels], img[kLevels], img4;
    void release(const ClApi* cl) {
        for (cl_mem m : img4) cl->ReleaseMemObject(m);
        img4.clear();
        for (int l = 0; l < kLevels; l++) {
            for (cl_mem m : img[l]) cl->ReleaseMemObject(m);
            for (cl_mem m : sub[l]) cl->ReleaseMemObject(m);
            img[l].clear();
            sub[l].clear();
        }
        for (cl_mem* m : {&frames, &out, &cbest, &cdist, &rows, &grey[0], &grey[1], &grey[2], &grey[3], &field[0],
                          &field[1], &field[2], &field[3]}) {
            if (*m) cl->ReleaseMemObject(*m);
            *m = nullptr;
        }
        width = height = count = 0;
        bytes = 0;
    }
};

// The OpenCL state, made on first use and kept for the life of the process. A low-priority
// context keeps the viewfinder's GPU work ahead of the merge. pitch_q and frame_q, in grey pixels:
// what images over a buffer need of their row pitch (in RGBA texels of 4 pixels) and of their
// start in it (as a sub-buffer, and in RGBA texels); pitch_q is 0 without such images.
struct Gpu {
    const ClApi* cl = nullptr;
    cl_device_id dev = nullptr;
    cl_context ctx = nullptr;
    cl_command_queue q = nullptr;
    std::string error;
    int pitch_q = 0, frame_q = 1;
    Program merge_plain, merge_stats, align, align_wide;
    Workspace ws;
};

std::string g_cache_dir;   // merge_gpu_cache; under g_mutex

std::mutex g_mutex;
Gpu* g_gpu = nullptr;

// Releases what one merge created, whichever way it returns.
struct Scope {
    const ClApi* cl;
    cl_command_queue q;
    std::vector<cl_mem> mems;
    std::vector<cl_event> events;
    std::vector<const char*> labels;   // per event, for profile()
    ~Scope() {
        cl->Finish(q);
        for (cl_event e : events) cl->ReleaseEvent(e);
        for (cl_mem m : mems) cl->ReleaseMemObject(m);
    }
    cl_mem add(cl_mem m) {
        if (m) mems.push_back(m);
        return m;
    }
    void release(cl_mem m) {
        for (size_t i = 0; i < mems.size(); i++) {
            if (mems[i] == m) {
                cl->ReleaseMemObject(m);
                mems.erase(mems.begin() + i);
                return;
            }
        }
    }
    void push(cl_event e, const char* label) {
        events.push_back(e);
        labels.resize(events.size() - 1, "");
        labels.push_back(label);
    }
    // With LUMEN_CL_PROFILE set: each label's summed device time and count, to stderr.
    void profile() const {
        if (!getenv("LUMEN_CL_PROFILE")) return;
        std::vector<std::pair<std::string, std::pair<double, int>>> sums;
        for (size_t i = 0; i < events.size(); i++) {
            cl_ulong s = 0, f = 0;
            cl->GetEventProfilingInfo(events[i], CL_PROFILING_COMMAND_START, sizeof s, &s, nullptr);
            cl->GetEventProfilingInfo(events[i], CL_PROFILING_COMMAND_END, sizeof f, &f, nullptr);
            const std::string l = i < labels.size() && labels[i][0] ? labels[i] : "?";
            auto it = std::find_if(sums.begin(), sums.end(), [&](const auto& x) { return x.first == l; });
            if (it == sums.end()) {
                sums.push_back({l, {0, 0}});
                it = sums.end() - 1;
            }
            it->second.first += (f - s) / 1e6;
            it->second.second++;
        }
        for (const auto& x : sums) fprintf(stderr, "  %-14s %7.1f ms (%d)\n", x.first.c_str(), x.second.first, x.second.second);
    }
    // Summed device time of the events from index first on.
    double kernel_ms(size_t first) const {
        double ms = 0;
        for (size_t i = first; i < events.size(); i++) {
            cl_ulong s = 0, f = 0;
            cl->GetEventProfilingInfo(events[i], CL_PROFILING_COMMAND_START, sizeof s, &s, nullptr);
            cl->GetEventProfilingInfo(events[i], CL_PROFILING_COMMAND_END, sizeof f, &f, nullptr);
            ms += (f - s) / 1e6;
        }
        return ms;
    }
};

Gpu* gpu_locked() {
    if (g_gpu) return g_gpu;
    Gpu* g = g_gpu = new Gpu;
    const char* where = nullptr;
    const ClApi* cl = g->cl = cl_api(&where);
    if (!cl) {
        g->error = std::string("OpenCL not available: ") + where;
        return g;
    }
    cl_platform_id plat;
    if (!cl_first_gpu(cl, &plat, &g->dev)) {
        g->error = "no OpenCL GPU device";
        return g;
    }
    cl_int e = 0;
    g->ctx = cl_make_context(cl, plat, g->dev, true, &e);
    if (!g->ctx) g->ctx = cl_make_context(cl, plat, g->dev, false, &e);
    if (!g->ctx) {
        g->error = "clCreateContext failed: " + std::to_string(e);
        return g;
    }
    cl_queue_properties qp[] = {CL_QUEUE_PROPERTIES, CL_QUEUE_PROFILING_ENABLE, 0};
    g->q = cl->CreateCommandQueueWithProperties(g->ctx, g->dev, qp, &e);
    if (!g->q) g->error = "clCreateCommandQueue failed: " + std::to_string(e);
    // Images from buffers (core in OpenCL 2.0): row pitch and start alignments, in pixels of the
    // image (an RGBA texel of 16-bit channels is 4 grey pixels, 8 bytes), and sub-buffer origins in
    // bits. All powers of two.
    cl_bool images = CL_FALSE;
    cl_uint pitch_px = 0, base_px = 0, base_bits = 0;
    cl->GetDeviceInfo(g->dev, CL_DEVICE_IMAGE_SUPPORT, sizeof images, &images, nullptr);
    cl->GetDeviceInfo(g->dev, CL_DEVICE_IMAGE_PITCH_ALIGNMENT, sizeof pitch_px, &pitch_px, nullptr);
    cl->GetDeviceInfo(g->dev, CL_DEVICE_IMAGE_BASE_ADDRESS_ALIGNMENT, sizeof base_px, &base_px, nullptr);
    cl->GetDeviceInfo(g->dev, CL_DEVICE_MEM_BASE_ADDR_ALIGN, sizeof base_bits, &base_bits, nullptr);
    if (images && pitch_px) {
        g->pitch_q = 4 * static_cast<int>(pitch_px);
        g->frame_q = static_cast<int>(std::max({1u, 4 * base_px, base_bits / 16}));
    }
    return g;
}

// FNV-1a over a string, continuing from h.
uint64_t fnv1a(uint64_t h, const std::string& s) {
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ULL;
    return (h ^ 0xff) * 0x100000001b3ULL;   // separator
}

std::string device_string(Gpu* g, cl_device_info what) {
    size_t n = 0;
    g->cl->GetDeviceInfo(g->dev, what, 0, nullptr, &n);
    std::string v(n, '\0');
    if (n) g->cl->GetDeviceInfo(g->dev, what, n, &v[0], nullptr);
    return v;
}

// The cache file of a program: <dir>/<stem>-<hash>.bin, stem being the label with anything but
// letters and digits as '-'.
std::string cache_path(Gpu* g, const char* label, const std::string& src, const char* opts, std::string* stem) {
    stem->clear();
    for (const char* p = label; *p; p++) *stem += (isalnum(static_cast<unsigned char>(*p)) ? *p : '-');
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const std::string& part : {src, std::string(opts), device_string(g, CL_DEVICE_NAME),
                                    device_string(g, CL_DEVICE_VERSION), device_string(g, CL_DRIVER_VERSION)})
        h = fnv1a(h, part);
    char name[96];
    snprintf(name, sizeof name, "%s-%016llx.bin", stem->c_str(), static_cast<unsigned long long>(h));
    return g_cache_dir + "/" + name;
}

// A program from the binary at path, built for the device; null if missing or refused.
cl_program load_cached(Gpu* g, const std::string& path, const char* opts) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    std::vector<unsigned char> bin;
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) bin.insert(bin.end(), buf, buf + n);
    fclose(f);
    const ClApi* cl = g->cl;
    const unsigned char* bp = bin.data();
    size_t bn = bin.size();
    cl_int st = CL_SUCCESS, e = CL_SUCCESS;
    cl_program p = bn ? cl->CreateProgramWithBinary(g->ctx, 1, &g->dev, &bn, &bp, &st, &e) : nullptr;
    if (p && st == CL_SUCCESS && e == CL_SUCCESS && cl->BuildProgram(p, 1, &g->dev, opts, nullptr, nullptr) == CL_SUCCESS)
        return p;
    if (p) cl->ReleaseProgram(p);
    unlink(path.c_str());   // stale or damaged: rebuilt and saved again
    return nullptr;
}

// Writes p's binary to path (through a temporary file) and removes the label's older binaries.
void save_cached(Gpu* g, cl_program p, const std::string& path, const std::string& stem) {
    const ClApi* cl = g->cl;
    size_t size = 0;
    if (cl->GetProgramInfo(p, CL_PROGRAM_BINARY_SIZES, sizeof size, &size, nullptr) != CL_SUCCESS || !size) return;
    std::vector<unsigned char> bin(size);
    unsigned char* bp = bin.data();
    if (cl->GetProgramInfo(p, CL_PROGRAM_BINARIES, sizeof bp, &bp, nullptr) != CL_SUCCESS) return;
    mkdir(g_cache_dir.c_str(), 0700);
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    const bool ok = fwrite(bin.data(), 1, size, f) == size;
    if (fclose(f) != 0 || !ok || rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return;
    }
    if (DIR* d = opendir(g_cache_dir.c_str())) {
        const std::string name = path.substr(path.rfind('/') + 1), prefix = stem + "-";
        while (dirent* de = readdir(d)) {
            const std::string other = de->d_name;
            if (other != name && other.compare(0, prefix.size(), prefix) == 0 && other.size() == name.size())
                unlink((g_cache_dir + "/" + other).c_str());
        }
        closedir(d);
    }
}

// Builds pr once from src with opts, or loads it from the cache (merge_gpu_cache), and creates the
// named kernels, each needing at least min_group[k] work items per group; false with the reason in
// pr->error.
bool build_locked(Gpu* g, Program* pr, const char* label, const std::string& src, const char* opts,
                  const std::vector<std::pair<const char*, size_t>>& names) {
    if (pr->built) return pr->error.empty();
    pr->built = true;
    const ClApi* cl = g->cl;
    double t0 = now_ms();
    cl_int e = 0;
    std::string path, stem;
    if (!g_cache_dir.empty()) {
        path = cache_path(g, label, src, opts, &stem);
        pr->prog = load_cached(g, path, opts);
    }
    const bool cached = pr->prog != nullptr;
    if (!cached) {
        const char* srcp = src.c_str();
        pr->prog = cl->CreateProgramWithSource(g->ctx, 1, &srcp, nullptr, &e);
        if (!pr->prog) {
            pr->error = "clCreateProgramWithSource failed: " + std::to_string(e);
            return false;
        }
        e = cl->BuildProgram(pr->prog, 1, &g->dev, opts, nullptr, nullptr);
        if (e != CL_SUCCESS) {
            size_t n = 0;
            cl->GetProgramBuildInfo(pr->prog, g->dev, CL_PROGRAM_BUILD_LOG, 0, nullptr, &n);
            std::string log(n, '\0');
            if (n) cl->GetProgramBuildInfo(pr->prog, g->dev, CL_PROGRAM_BUILD_LOG, n, &log[0], nullptr);
            if (log.size() > 1500) log.resize(1500);
            pr->error = std::string(label) + " build failed (" + std::to_string(e) + "): " + log.c_str();
            return false;
        }
        if (!path.empty()) save_cached(g, pr->prog, path, stem);
    }
    for (const auto& nm : names) {
        cl_kernel k = cl->CreateKernel(pr->prog, nm.first, &e);
        if (!k) {
            pr->error = std::string("clCreateKernel ") + nm.first + " failed: " + std::to_string(e);
            return false;
        }
        size_t wg = 0;
        cl->GetKernelWorkGroupInfo(k, g->dev, CL_KERNEL_WORK_GROUP_SIZE, sizeof wg, &wg, nullptr);
        if (wg < nm.second) {
            pr->error = std::string(nm.first) + " allows only " + std::to_string(wg) + " work items per group";
            return false;
        }
        pr->kernels.emplace_back(nm.first, k);
    }
    pr->build_ms = now_ms() - t0;
    appendf(pr->info, "%s %.0f ms%s (", label, pr->build_ms, cached ? " from cache" : "");
    for (size_t i = 0; i < pr->kernels.size(); i++) {
        cl_ulong priv = 0, local = 0;
        cl->GetKernelWorkGroupInfo(pr->kernels[i].second, g->dev, CL_KERNEL_PRIVATE_MEM_SIZE, sizeof priv, &priv, nullptr);
        cl->GetKernelWorkGroupInfo(pr->kernels[i].second, g->dev, CL_KERNEL_LOCAL_MEM_SIZE, sizeof local, &local, nullptr);
        appendf(pr->info, "%s%s: private %llu B, local %llu B", i ? ", " : "", pr->kernels[i].first.c_str(),
                static_cast<unsigned long long>(priv), static_cast<unsigned long long>(local));
    }
    pr->info += ")";
    return true;
}

cl_kernel merge_kernel_locked(Gpu* g, bool stats, std::string* err) {
    Program* pr = stats ? &g->merge_stats : &g->merge_plain;
    if (!build_locked(g, pr, stats ? "merge+stats" : "merge", kernel_source(),
                      stats ? "-cl-std=CL2.0 -DLUMEN_STATS" : "-cl-std=CL2.0", {{"merge_tiles", kGroup}})) {
        *err = pr->error;
        return nullptr;
    }
    return pr->get("merge_tiles");
}

// mul24(a, a) for 0 <= a <= 65535 as the L2 distances use it, against the exact square; false
// with the reason in *err if any differ.
bool check_mul24_locked(Gpu* g, cl_kernel k, std::string* err) {
    const ClApi* cl = g->cl;
    std::vector<cl_uint> in;
    for (cl_uint a : {0u, 1u, 255u, 256u, 4095u, 4096u, 46340u, 46341u, 50000u, 65534u, 65535u}) in.push_back(a);
    for (cl_uint a = 7; a < 65536; a += 4099) in.push_back(a);
    std::vector<cl_uint> out(in.size());
    cl_int e = 0;
    Scope sc{cl, g->q, {}, {}, {}};
    cl_mem din = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, in.size() * 4, in.data(), &e));
    cl_mem dout = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_WRITE_ONLY, out.size() * 4, nullptr, &e));
    size_t n = in.size();
    if (!din || !dout || cl->SetKernelArg(k, 0, sizeof din, &din) != CL_SUCCESS
        || cl->SetKernelArg(k, 1, sizeof dout, &dout) != CL_SUCCESS
        || (e = cl->EnqueueNDRangeKernel(g->q, k, 1, nullptr, &n, nullptr, 0, nullptr, nullptr)) != CL_SUCCESS
        || (e = cl->EnqueueReadBuffer(g->q, dout, CL_TRUE, 0, n * 4, out.data(), 0, nullptr, nullptr)) != CL_SUCCESS) {
        *err = "mul24 check failed to run: " + std::to_string(e);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (out[i] != in[i] * in[i]) {
            *err = "mul24(" + std::to_string(in[i]) + ") gives " + std::to_string(out[i]) + " on this GPU";
            return false;
        }
    }
    return true;
}

// The alignment program: the pipeline ahead of the merge with the L2 kernels for narrow sums (see
// kNarrowMax). Their 64-bit versions are a second program (align_wide_locked), built only when a
// burst needs them: each kernel adds 60-150 ms to the build.
bool align_program_locked(Gpu* g, std::string* err) {
    Program* pr = &g->align;
    const bool first = !pr->built;
    const std::string src = std::string(kAlignShared) + kAlignSource + cand_source(true, false)
                            + cand_source(false, true) + search_source(kRadius[0], true, false, true)
                            + search_source(kRadius[1], false, true, false);
    const std::vector<std::pair<const char*, size_t>> names = {
        {"align_search_l1_r2", 64}, {"align_cand_l1", 64}, {"align_search_l2_r4_u", 64}, {"align_cand_l2_u", 64},
        {"align_pick", 64}, {"unpack_grey", 1}, {"down", 1}, {"sharpness", 256}, {"check_mul24", 1},
        {"hot_find", 64}, {"hot_value", 1}, {"hot_put", 1}, {"hot_grey", 1}};
    if (!build_locked(g, pr, "align", src, "-cl-std=CL2.0", names)) {
        *err = pr->error;
        return false;
    }
    if (first && !check_mul24_locked(g, pr->get("check_mul24"), &pr->error)) {
        *err = pr->error;
        return false;
    }
    if (!pr->error.empty()) {
        *err = pr->error;
        return false;
    }
    return true;
}

bool align_wide_locked(Gpu* g, std::string* err) {
    Program* pr = &g->align_wide;
    if (!build_locked(g, pr, "align wide",
                      std::string(kAlignShared) + cand_source(false, false)
                          + search_source(kRadius[1], false, false, false),
                      "-cl-std=CL2.0", {{"align_search_l2_r4", 64}, {"align_cand_l2", 64}})) {
        *err = pr->error;
        return false;
    }
    return true;
}

// Build times not yet reported, into stats (once per program).
void report_builds(Gpu* g, MergeStats* stats) {
    for (Program* pr : {&g->merge_plain, &g->merge_stats, &g->align, &g->align_wide}) {
        if (!pr->built || !pr->error.empty() || pr->reported) continue;
        pr->reported = true;
        stats->gpu_build_ms += pr->build_ms;
        if (!stats->gpu_info.empty()) stats->gpu_info += "; ";
        stats->gpu_info += pr->info;
    }
}


// Copies count blocks of bytes each into a new host-visible buffer through a mapping, one thread
// per block: ~50 ms for 8 x 24 MB against ~65-460 ms for clEnqueueWriteBuffer. The mapping is
// uncached for CPU reads (~1.4 GB/s), so nothing reads it back.
cl_mem upload_locked(Gpu* g, Scope& sc, const void* const* src, int count, size_t bytes, cl_int* e) {
    const ClApi* cl = g->cl;
    cl_mem m = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_ALLOC_HOST_PTR, count * bytes, nullptr, e));
    if (!m) return nullptr;
    uint8_t* mapped = static_cast<uint8_t*>(
        cl->EnqueueMapBuffer(g->q, m, CL_TRUE, CL_MAP_WRITE_INVALIDATE_REGION, 0, count * bytes, 0, nullptr, nullptr, e));
    if (!mapped) return nullptr;
    std::vector<std::thread> copies;
    for (int z = 0; z < count; z++) {
        copies.emplace_back([=] { memcpy(mapped + z * bytes, src[z], bytes); });
    }
    for (auto& t : copies) t.join();
    if ((*e = cl->EnqueueUnmapMemObject(g->q, m, mapped, 0, nullptr, nullptr)) != CL_SUCCESS) return nullptr;
    return m;
}

// The merge kernels on frames already on the GPU (count frames of width x height u16) with tile
// offsets doffs (count x ny x nx short2), into out; the shared second half of both entry points.
bool merge_on_gpu_locked(Gpu* g, Scope& sc, cl_kernel k, cl_mem dframes, cl_mem doffs, cl_mem dout, int width, int height,
                         const MergeInput* frames, int count, int ref, int nx, int ny, const MergeParams& p,
                         float* out, MergeStats* stats, std::string* err) {
    const ClApi* cl = g->cl;
    const size_t npx = static_cast<size_t>(width) * height;
    const size_t ntiles = static_cast<size_t>(nx) * ny;
    const size_t nrej = p.stats ? count * ntiles * kStatSlots + 1 : 1;
    cl_int e = 0;
    auto fail = [&](const char* what) {
        *err = std::string(what) + " failed: " + std::to_string(e);
        return false;
    };
    // Per-frame black level and exposure scale; the noise model as in merge.cpp.
    std::vector<float> fpar(static_cast<size_t>(count) * 8, 0.f);
    for (int z = 0; z < count; z++) {
        memcpy(&fpar[8 * z], frames[z].black, sizeof frames[z].black);
        fpar[8 * z + 4] = frames[z].scale;
    }
    double w2 = 0;
    for (int k2 = 0; k2 < 16; k2++) w2 += static_cast<double>(window(k2)) * window(k2);
    const float win2 = static_cast<float>(w2 * w2);
    float npar[8];
    for (int pl = 0; pl < 4; pl++) {
        double range = std::max(1.f, p.white - frames[ref].black[pl]);
        double c = p.temporal * 2.0 * win2;
        npar[pl] = static_cast<float>(c * p.noise_s[pl] * range);
        npar[4 + pl] = static_cast<float>(c * p.noise_o[pl] * range * range);
    }
    cl_mem dfpar = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, fpar.size() * 4,
                                           fpar.data(), &e));
    cl_mem dnpar = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof npar, npar, &e));
    if (!dout) dout = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, npx * 4, nullptr, &e));
    cl_mem drej = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, nrej * 4, nullptr, &e));
    if (!dfpar || !dnpar || !dout || !drej) return fail("buffer");
    const float zero = 0;
    if ((e = cl->EnqueueFillBuffer(g->q, dout, &zero, sizeof zero, 0, npx * 4, 0, nullptr, nullptr)) != CL_SUCCESS
        || (e = cl->EnqueueFillBuffer(g->q, drej, &zero, sizeof zero, 0, nrej * 4, 0, nullptr, nullptr)) != CL_SUCCESS)
        return fail("clEnqueueFillBuffer");

    int a = 0;
    cl->SetKernelArg(k, a++, sizeof dframes, &dframes);
    cl->SetKernelArg(k, a++, sizeof width, &width);
    cl->SetKernelArg(k, a++, sizeof height, &height);
    cl->SetKernelArg(k, a++, sizeof count, &count);
    cl->SetKernelArg(k, a++, sizeof ref, &ref);
    cl->SetKernelArg(k, a++, sizeof dfpar, &dfpar);
    cl->SetKernelArg(k, a++, sizeof dnpar, &dnpar);
    cl->SetKernelArg(k, a++, sizeof doffs, &doffs);
    cl->SetKernelArg(k, a++, sizeof nx, &nx);
    cl->SetKernelArg(k, a++, sizeof ny, &ny);
    const int parity_arg = a;
    cl->SetKernelArg(k, parity_arg + 2, sizeof dout, &dout);
    cl->SetKernelArg(k, parity_arg + 3, sizeof drej, &drej);
    const size_t first_event = sc.events.size();
    double t0 = now_ms();
    for (int pj = 0; pj < 2; pj++) {
        for (int pi = 0; pi < 2; pi++) {
            cl->SetKernelArg(k, parity_arg, sizeof pi, &pi);
            cl->SetKernelArg(k, parity_arg + 1, sizeof pj, &pj);
            size_t gsz[2] = {static_cast<size_t>((nx - pi + 1) / 2) * 2 * kGroup, static_cast<size_t>((ny - pj + 1) / 2)};
            size_t lsz[2] = {kGroup, 1};
            cl_event ev = nullptr;
            e = cl->EnqueueNDRangeKernel(g->q, k, 2, nullptr, gsz, lsz, 0, nullptr, &ev);
            if (e != CL_SUCCESS) return fail("merge kernel");
            sc.push(ev, "merge");
        }
    }
    if ((e = cl->Finish(g->q)) != CL_SUCCESS) return fail("merge kernel run");
    double t1 = now_ms();
    double kernel_ms = sc.kernel_ms(first_event);

    if ((e = cl->EnqueueReadBuffer(g->q, dout, CL_TRUE, 0, npx * 4, out, 0, nullptr, nullptr)) != CL_SUCCESS)
        return fail("result read");
    // Only a successful merge touches stats->rejected: the CPU fallback in merge.cpp fills it.
    std::vector<double> rejected;
    if (p.stats) {
        std::vector<float> rej(nrej);
        if ((e = cl->EnqueueReadBuffer(g->q, drej, CL_TRUE, 0, nrej * 4, rej.data(), 0, nullptr, nullptr))
            != CL_SUCCESS)
            return fail("statistics read");
        float groups = rej[nrej - 1];
        if (count > 1 && (groups < 1 || groups > kStatSlots)) {
            *err = "unexpected sub-group count " + std::to_string(groups);
            return false;
        }
        rejected.assign(count, 0);
        for (int z = 0; z < count; z++) {
            double s = 0;
            for (size_t t = 0; t < ntiles * kStatSlots; t++) s += rej[z * ntiles * kStatSlots + t];
            rejected[z] = s / (4.0 * ntiles);
        }
    }
    stats->rejected = std::move(rejected);
    stats->gpu_kernel_ms = kernel_ms > 0 ? kernel_ms : t1 - t0;
    stats->gpu_read_ms = now_ms() - t1;
    return true;
}

// The workspace for count frames of width x height, made (*made set) if it is missing or too
// small; null with the reason in *err.
Workspace* workspace_locked(Gpu* g, int width, int height, int count, std::string* err, bool* made = nullptr) {
    Workspace& ws = g->ws;
    if (ws.frames && ws.width == width && ws.height == height && ws.count >= count) return &ws;
    if (made) *made = true;
    const ClApi* cl = g->cl;
    ws.release(cl);
    if (!g->pitch_q) {
        *err = "no OpenCL images from buffers on this GPU";
        return nullptr;
    }
    const Pyramid pyr(width, height, g->pitch_q, g->frame_q);
    const size_t npx = static_cast<size_t>(width) * height;
    cl_int e = 0;
    auto make = [&](size_t bytes) {
        cl_mem m = e == CL_SUCCESS ? cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, bytes, nullptr, &e) : nullptr;
        if (m) ws.bytes += bytes;
        return m;
    };
    ws.frames = make(count * npx * 2);
    ws.out = make(npx * 4);
    for (int l = 0; l < kLevels; l++) {
        ws.grey[l] = make(static_cast<size_t>(count) * pyr.fs[l] * 2);
        ws.field[l] = make(static_cast<size_t>(count) * pyr.nx[l] * pyr.ny[l] * 4);
    }
    ws.cbest = make(3 * count * pyr.max_tiles * 4);
    ws.cdist = make(3 * count * pyr.max_tiles * 8);
    ws.rows = make(count * pyr.max_rows * 8);
    if (e != CL_SUCCESS || !ws.rows) {
        *err = "workspace buffers (" + std::to_string(ws.bytes >> 20) + " MB so far) failed: " + std::to_string(e);
        ws.release(cl);
        return nullptr;
    }
    auto image = [&](cl_mem buffer, cl_channel_order order, int w, int h, int pitch) {
        const cl_image_format fmt = {order, CL_UNSIGNED_INT16};
        cl_image_desc desc = {};
        desc.image_type = CL_MEM_OBJECT_IMAGE2D;
        desc.image_width = w;
        desc.image_height = h;
        desc.image_row_pitch = static_cast<size_t>(pitch) * 2;
        desc.buffer = buffer;
        cl_mem m = cl->CreateImage(g->ctx, CL_MEM_READ_ONLY, &fmt, &desc, nullptr, &e);
        return e == CL_SUCCESS ? m : nullptr;
    };
    for (int l = 0; l < kLevels && e == CL_SUCCESS; l++) {
        const size_t fbytes = static_cast<size_t>(pyr.fs[l]) * 2;
        for (int z = 0; z < count && e == CL_SUCCESS; z++) {
            const cl_buffer_region region = {z * fbytes, fbytes};
            cl_mem sub = cl->CreateSubBuffer(ws.grey[l], 0, CL_BUFFER_CREATE_TYPE_REGION, &region, &e);
            if (!sub) break;
            ws.sub[l].push_back(sub);
            if (cl_mem m = image(sub, CL_R, pyr.w[l], pyr.h[l], pyr.p[l])) ws.img[l].push_back(m);
            if (cl_mem m = l == 0 && e == CL_SUCCESS ? image(sub, CL_RGBA, pyr.w[0] / 4, pyr.h[0], pyr.p[0]) : nullptr)
                ws.img4.push_back(m);
        }
    }
    if (e != CL_SUCCESS) {
        *err = "grey level images failed: " + std::to_string(e);
        ws.release(cl);
        return nullptr;
    }
    ws.width = width;
    ws.height = height;
    ws.count = count;
    return &ws;
}

}  // namespace

void merge_gpu_cache(const char* dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cache_dir = dir ? dir : "";
}

void merge_gpu_release() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_gpu && g_gpu->cl) g_gpu->ws.release(g_gpu->cl);
}

bool merge_gpu_warmup(int width, int height, int count, std::string* info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Gpu* g = gpu_locked();
    if (!g->q) {
        *info = g->error;
        return false;
    }
    if (!merge_kernel_locked(g, false, info) || !align_program_locked(g, info)) return false;
    std::string built = "built " + g->merge_plain.info + "; " + g->align.info;
    g->merge_plain.reported = g->align.reported = true;   // not part of a merge's time any more
    if (width > 0 && height > 0 && count > 0) {
        double t0 = now_ms();
        Workspace* ws = workspace_locked(g, width, height, count, info);
        if (!ws) return false;
        appendf(built, "; workspace %zu MB in %.0f ms", ws->bytes >> 20, now_ms() - t0);
    }
    *info = built;
    return true;
}

bool merge_tiles_gpu(int width, int height, const MergeInput* frames, int count, int ref,
                     const int16_t* offsets, int nx, int ny, const MergeParams& p, float* out,
                     MergeStats* stats, std::string* err) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Gpu* g = gpu_locked();
    if (!g->q) {
        *err = g->error;
        return false;
    }
    cl_kernel k = merge_kernel_locked(g, p.stats, err);
    if (!k) return false;
    report_builds(g, stats);
    const ClApi* cl = g->cl;
    double t0 = now_ms();
    const size_t npx = static_cast<size_t>(width) * height;
    Scope sc{cl, g->q, {}, {}, {}};
    cl_int e = 0;
    std::vector<const void*> src(count);
    for (int z = 0; z < count; z++) src[z] = frames[z].raw;
    cl_mem dframes = upload_locked(g, sc, src.data(), count, npx * 2, &e);
    cl_mem doffs = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR,
                                           static_cast<size_t>(count) * nx * ny * 4, const_cast<int16_t*>(offsets), &e));
    if (!dframes || !doffs || (e = cl->Finish(g->q)) != CL_SUCCESS) {
        *err = "frame upload failed: " + std::to_string(e);
        return false;
    }
    stats->gpu_upload_ms = now_ms() - t0;
    return merge_on_gpu_locked(g, sc, k, dframes, doffs, nullptr, width, height, frames, count, ref, nx, ny, p, out, stats,
                               err);
}

bool merge_packed_gpu(const PackedFrames& pf, const MergeInput* meta, int count, const MergeParams& p, float* out,
                      MergeStats* stats, std::string* err) {
    const int width = pf.width, height = pf.height;
    const bool import = !pf.ahb.empty();
    if (width < 64 || height < 64 || width % 4 || height % 2 || count < 1
        || static_cast<int>(import ? pf.ahb.size() : pf.data.size()) != count
        || pf.row_stride < (pf.raw10 ? width * 5 / 4 : width * 2) || (!pf.raw10 && pf.row_stride % 2)) {
        *err = "unsupported frame layout";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Gpu* g = gpu_locked();
    if (!g->q) {
        *err = g->error;
        return false;
    }
    // L2 sums in 32 bits when no grey value can exceed kNarrowMax (frames of the usual 10 bits at
    // their own exposure), else 64 bits: the narrow kernels are 1.6x faster.
    const double raw_max = pf.raw10 ? 1023 : 65535;
    bool narrow = true;
    for (int z = 0; z < count; z++) {
        const double black4 = meta[z].black[0] + meta[z].black[1] + meta[z].black[2] + meta[z].black[3];
        if (!(meta[z].scale > 0) || (4 * raw_max - black4) * meta[z].scale + 0.5 > kNarrowMax) narrow = false;
    }
    cl_kernel kmerge = merge_kernel_locked(g, p.stats, err);
    if (!kmerge || !align_program_locked(g, err) || (!narrow && !align_wide_locked(g, err))) return false;
    report_builds(g, stats);
    const ClApi* cl = g->cl;
    cl_kernel kunpack = g->align.get("unpack_grey"), kdown = g->align.get("down");
    cl_kernel ksharp = g->align.get("sharpness");
    cl_kernel kcand1 = g->align.get("align_cand_l1");
    cl_kernel kcand2 = narrow ? g->align.get("align_cand_l2_u") : g->align_wide.get("align_cand_l2");
    cl_kernel ksearch0 = g->align.get("align_search_l1_r2");
    cl_kernel ksearch = narrow ? g->align.get("align_search_l2_r4_u") : g->align_wide.get("align_search_l2_r4");
    cl_kernel kpick = g->align.get("align_pick");
    Scope sc{cl, g->q, {}, {}, {}};
    cl_int e = 0;
    auto fail = [&](const char* what) {
        *err = std::string(what) + " failed: " + std::to_string(e);
        return false;
    };
    MergeStats st = *stats;

    const double ta = now_ms();
    bool made = false;
    Workspace* ws = workspace_locked(g, width, height, count, err, &made);
    if (!ws) return false;
    if (made) st.gpu_alloc_ms = now_ms() - ta;
    const Pyramid pyr(width, height, g->pitch_q, g->frame_q);
    const int *lw = pyr.w, *lh = pyr.h, *lnx = pyr.nx, *lny = pyr.ny, *lp = pyr.p, *lfs = pyr.fs;

    // 1. The packed frames on the GPU: imported in place (~0.3-0.5 ms per 15 MB frame), or copied
    // into one host-visible buffer. Frame z is at packed[z] + offset[z].
    double t0 = now_ms();
    const size_t frame_bytes = static_cast<size_t>(pf.row_stride) * height;
    std::vector<cl_mem> packed(count);
    std::vector<cl_ulong> offset(count, 0);
    if (import) {
        for (int z = 0; z < count; z++) {
            // IO-coherent: the GPU sees the CPU's cached writes into the pool.
            ClAhbHostPtr hp{CL_MEM_ANDROID_AHARDWAREBUFFER_HOST_PTR_QCOM, CL_MEM_HOST_IOCOHERENT_QCOM, pf.ahb[z]};
            packed[z] = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_USE_HOST_PTR | CL_MEM_EXT_HOST_PTR_QCOM,
                                                frame_bytes, &hp, &e));
            if (!packed[z]) return fail("frame import");
        }
    } else {
        std::vector<const void*> src(pf.data.begin(), pf.data.end());
        cl_mem all = upload_locked(g, sc, src.data(), count, frame_bytes, &e);
        if (!all || (e = cl->Finish(g->q)) != CL_SUCCESS) return fail("frame upload");
        for (int z = 0; z < count; z++) {
            packed[z] = all;
            offset[z] = z * frame_bytes;
        }
    }
    double t1 = now_ms();
    st.gpu_upload_ms = t1 - t0;

    // 2. Unpack and the grey pyramid.
    cl_mem dframes = ws->frames;
    cl_mem* dgrey = ws->grey;
    std::vector<float> gpar(static_cast<size_t>(count) * 2);
    for (int z = 0; z < count; z++) {
        gpar[2 * z] = meta[z].black[0] + meta[z].black[1] + meta[z].black[2] + meta[z].black[3];
        gpar[2 * z + 1] = meta[z].scale;
    }
    cl_mem dgpar = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, gpar.size() * 4,
                                           gpar.data(), &e));
    if (!dgpar) return fail("parameter buffer");
    for (int z = 0; z < count; z++) {
        int rs = pf.row_stride, r10 = pf.raw10 ? 1 : 0;
        int a = 0;
        cl->SetKernelArg(kunpack, a++, sizeof packed[z], &packed[z]);
        cl->SetKernelArg(kunpack, a++, sizeof offset[z], &offset[z]);
        cl->SetKernelArg(kunpack, a++, sizeof rs, &rs);
        cl->SetKernelArg(kunpack, a++, sizeof r10, &r10);
        cl->SetKernelArg(kunpack, a++, sizeof width, &width);
        cl->SetKernelArg(kunpack, a++, sizeof height, &height);
        cl->SetKernelArg(kunpack, a++, sizeof z, &z);
        cl->SetKernelArg(kunpack, a++, sizeof dgpar, &dgpar);
        cl->SetKernelArg(kunpack, a++, sizeof dframes, &dframes);
        cl->SetKernelArg(kunpack, a++, sizeof dgrey[0], &dgrey[0]);
        cl->SetKernelArg(kunpack, a++, sizeof lp[0], &lp[0]);
        cl->SetKernelArg(kunpack, a++, sizeof lfs[0], &lfs[0]);
        size_t gsz[2] = {static_cast<size_t>(width / 4), static_cast<size_t>(height / 2)};
        cl_event ev = nullptr;
        if ((e = cl->EnqueueNDRangeKernel(g->q, kunpack, 2, nullptr, gsz, nullptr, 0, nullptr, &ev)) != CL_SUCCESS)
            return fail("unpack kernel");
        sc.push(ev, "unpack");
    }
    // Hot pixels (hot.h): the listed ones and, with p.hot_find, those this burst shows, replaced in
    // the frames and their grey pixels before the pyramid. dhot: the list, then what hot_find adds.
    const int hot_n0 = p.hot_count, hot_end = hot_n0 + (p.hot_find ? kHotFindMax : 0);
    cl_mem dhot = nullptr, dhotn = nullptr;
    if (hot_end > 0) {
        dhot = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, static_cast<size_t>(hot_end) * 4, nullptr, &e));
        dhotn = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, 4,
                                        const_cast<int*>(&hot_n0), &e));
        cl_mem dvals = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, static_cast<size_t>(hot_end) * count * 2,
                                               nullptr, &e));
        if (!dhot || !dhotn || !dvals) return fail("hot pixel buffers");
        if (hot_n0 > 0
            && (e = cl->EnqueueWriteBuffer(g->q, dhot, CL_TRUE, 0, static_cast<size_t>(hot_n0) * 4, p.hot_list, 0,
                                           nullptr, nullptr)) != CL_SUCCESS)
            return fail("hot pixel list");
        cl_event ev = nullptr;
        if (p.hot_find) {
            cl_kernel k = g->align.get("hot_find");
            int a = 0, t = p.hot_threshold;
            cl->SetKernelArg(k, a++, sizeof dframes, &dframes);
            cl->SetKernelArg(k, a++, sizeof width, &width);
            cl->SetKernelArg(k, a++, sizeof height, &height);
            cl->SetKernelArg(k, a++, sizeof count, &count);
            cl->SetKernelArg(k, a++, sizeof t, &t);
            cl->SetKernelArg(k, a++, sizeof dhot, &dhot);
            cl->SetKernelArg(k, a++, sizeof dhotn, &dhotn);
            cl->SetKernelArg(k, a++, sizeof hot_end, &hot_end);
            size_t gsz[2] = {static_cast<size_t>(((width - 4) / 4 + 63) / 64 * 64), static_cast<size_t>(height - 4)};
            size_t lsz[2] = {64, 1};
            if ((e = cl->EnqueueNDRangeKernel(g->q, k, 2, nullptr, gsz, lsz, 0, nullptr, &ev)) != CL_SUCCESS)
                return fail("hot pixel kernel");
            sc.push(ev, "hot find");
        }
        for (const char* name : {"hot_value", "hot_put", "hot_grey"}) {
            cl_kernel k = g->align.get(name);
            int a = 0;
            cl->SetKernelArg(k, a++, sizeof dframes, &dframes);
            cl->SetKernelArg(k, a++, sizeof width, &width);
            cl->SetKernelArg(k, a++, sizeof height, &height);
            cl->SetKernelArg(k, a++, sizeof count, &count);
            cl->SetKernelArg(k, a++, sizeof dhot, &dhot);
            cl->SetKernelArg(k, a++, sizeof dhotn, &dhotn);
            cl->SetKernelArg(k, a++, sizeof hot_n0, &hot_n0);
            cl->SetKernelArg(k, a++, sizeof hot_end, &hot_end);
            if (name[4] == 'g') {
                cl->SetKernelArg(k, a++, sizeof dgpar, &dgpar);
                cl->SetKernelArg(k, a++, sizeof dgrey[0], &dgrey[0]);
                cl->SetKernelArg(k, a++, sizeof lp[0], &lp[0]);
                cl->SetKernelArg(k, a++, sizeof lfs[0], &lfs[0]);
            } else {
                cl->SetKernelArg(k, a++, sizeof dvals, &dvals);
            }
            size_t gsz[2] = {static_cast<size_t>(hot_end), static_cast<size_t>(count)};
            if ((e = cl->EnqueueNDRangeKernel(g->q, k, 2, nullptr, gsz, nullptr, 0, nullptr, &ev)) != CL_SUCCESS)
                return fail("hot pixel kernel");
            sc.push(ev, "hot fix");
        }
    }
    for (int l = 1; l < kLevels; l++) {
        int a = 0, f = kFactor[l];
        cl->SetKernelArg(kdown, a++, sizeof dgrey[l - 1], &dgrey[l - 1]);
        cl->SetKernelArg(kdown, a++, sizeof lp[l - 1], &lp[l - 1]);
        cl->SetKernelArg(kdown, a++, sizeof lfs[l - 1], &lfs[l - 1]);
        cl->SetKernelArg(kdown, a++, sizeof dgrey[l], &dgrey[l]);
        cl->SetKernelArg(kdown, a++, sizeof lp[l], &lp[l]);
        cl->SetKernelArg(kdown, a++, sizeof lfs[l], &lfs[l]);
        cl->SetKernelArg(kdown, a++, sizeof f, &f);
        size_t gsz[3] = {static_cast<size_t>(lw[l]), static_cast<size_t>(lh[l]), static_cast<size_t>(count)};
        cl_event ev = nullptr;
        if ((e = cl->EnqueueNDRangeKernel(g->q, kdown, 3, nullptr, gsz, nullptr, 0, nullptr, &ev)) != CL_SUCCESS)
            return fail("pyramid kernel");
        sc.push(ev, "down");
    }

    // Released once the unpack has run: an upload buffer (~10 ms, while the GPU works) or the imports.
    for (int z = 0; z < count; z++) {
        if (z == 0 || packed[z] != packed[z - 1]) sc.release(packed[z]);
    }
    // 3. The reference: the sharpest of the newest 3 unless given, as in merge.cpp.
    int ref = p.ref;
    if (ref < 0 || ref >= count) {
        const int z0 = std::max(0, count - 3), nz = count - z0;
        const int w0 = lw[0], h0 = lh[0];
        const int nxs = (w0 * 7 / 8 - w0 / 8 + 1) / 2, nys = (h0 * 7 / 8 - h0 / 8 + 1) / 2;
        const size_t gx = (nxs + 15) / 16, gy = (nys + 15) / 16;
        cl_mem dpart = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, gx * gy * nz * 8, nullptr, &e));
        if (!dpart) return fail("sharpness buffer");
        int a = 0;
        cl->SetKernelArg(ksharp, a++, sizeof dgrey[0], &dgrey[0]);
        cl->SetKernelArg(ksharp, a++, sizeof w0, &w0);
        cl->SetKernelArg(ksharp, a++, sizeof h0, &h0);
        cl->SetKernelArg(ksharp, a++, sizeof lp[0], &lp[0]);
        cl->SetKernelArg(ksharp, a++, sizeof lfs[0], &lfs[0]);
        cl->SetKernelArg(ksharp, a++, sizeof z0, &z0);
        cl->SetKernelArg(ksharp, a++, sizeof dpart, &dpart);
        size_t gsz[3] = {gx * 16, gy * 16, static_cast<size_t>(nz)}, lsz[3] = {16, 16, 1};
        cl_event ev = nullptr;
        if ((e = cl->EnqueueNDRangeKernel(g->q, ksharp, 3, nullptr, gsz, lsz, 0, nullptr, &ev)) != CL_SUCCESS)
            return fail("sharpness kernel");
        sc.push(ev, "sharpness");
        std::vector<cl_ulong> part(gx * gy * nz);
        if ((e = cl->EnqueueReadBuffer(g->q, dpart, CL_TRUE, 0, part.size() * 8, part.data(), 0, nullptr, nullptr))
            != CL_SUCCESS)
            return fail("sharpness read");
        ref = count - 1;
        cl_ulong best = 0;
        bool any = false;
        for (int k = 0; k < nz; k++) {
            cl_ulong s = 0;
            for (size_t t = 0; t < gx * gy; t++) s += part[k * gx * gy + t];
            if (!any || s > best) {
                best = s;
                ref = z0 + k;
                any = true;
            }
        }
    }
    st.ref = ref;
    if ((e = cl->Finish(g->q)) != CL_SUCCESS) return fail("pyramid");
    double t2 = now_ms();
    st.gray_ms = t2 - t1;

    // 4. Alignment, coarse to fine: per level the best candidates and their distances, the search
    // rows' results and the field.
    cl_mem* dfield = ws->field;
    cl_mem dcbest = ws->cbest, dcdist = ws->cdist, drows = ws->rows;
    const size_t align_first = sc.events.size();
    for (int l = kLevels - 1; l >= 0; l--) {
        const bool top = l == kLevels - 1;
        cl_mem coarse = top ? nullptr : dfield[l + 1];
        int cnx = top ? 0 : lnx[l + 1], cny = top ? 0 : lny[l + 1], f = top ? 1 : kFactor[l + 1];
        const int radius = kRadius[l], side = 2 * radius + 1;
        // Groups of 64 along a tile row (the runtime's own choice ran down columns, ~4x slower).
        const size_t gx = static_cast<size_t>((lnx[l] + 63) / 64 * 64);
        size_t tsz[3] = {gx, static_cast<size_t>(lny[l]), static_cast<size_t>(count)};
        size_t csz[3] = {gx, tsz[1], 3}, ssz[2] = {gx, tsz[1] * side}, lsz[3] = {64, 1, 1};
        // L1 at the finest level, L2 above, as merge.cpp; the L1 search reads the reference 4
        // pixels at a time (search_source's r4). Arguments: reference, frame (1), [R4,] z, ...
        cl_kernel kcand = l == 0 ? kcand1 : kcand2, ks = l == 0 ? ksearch0 : ksearch;
        cl_mem rimg = ws->img[l][ref];
        cl->SetKernelArg(kcand, 0, sizeof rimg, &rimg);
        int a = 3;
        cl->SetKernelArg(kcand, a++, sizeof coarse, &coarse);
        cl->SetKernelArg(kcand, a++, sizeof cnx, &cnx);
        cl->SetKernelArg(kcand, a++, sizeof cny, &cny);
        cl->SetKernelArg(kcand, a++, sizeof f, &f);
        cl->SetKernelArg(kcand, a++, sizeof lnx[l], &lnx[l]);
        cl->SetKernelArg(kcand, a++, sizeof lny[l], &lny[l]);
        cl->SetKernelArg(kcand, a++, sizeof count, &count);
        cl->SetKernelArg(kcand, a++, sizeof dcbest, &dcbest);
        cl->SetKernelArg(kcand, a++, sizeof dcdist, &dcdist);
        cl->SetKernelArg(ks, 0, sizeof rimg, &rimg);
        if (l == 0) cl->SetKernelArg(ks, 2, sizeof ws->img4[ref], &ws->img4[ref]);
        const int zs = l == 0 ? 3 : 2;
        a = zs + 1;
        cl->SetKernelArg(ks, a++, sizeof dcbest, &dcbest);
        cl->SetKernelArg(ks, a++, sizeof dcdist, &dcdist);
        cl->SetKernelArg(ks, a++, sizeof lnx[l], &lnx[l]);
        cl->SetKernelArg(ks, a++, sizeof lny[l], &lny[l]);
        cl->SetKernelArg(ks, a++, sizeof count, &count);
        cl->SetKernelArg(ks, a++, sizeof drows, &drows);
        cl_event ev = nullptr;
        for (int z = 0; z < count; z++) {
            if (z == ref) continue;
            cl_mem aimg = ws->img[l][z];
            cl->SetKernelArg(kcand, 1, sizeof aimg, &aimg);
            cl->SetKernelArg(kcand, 2, sizeof z, &z);
            if ((e = cl->EnqueueNDRangeKernel(g->q, kcand, 3, nullptr, csz, lsz, 0, nullptr, &ev)) != CL_SUCCESS)
                return fail("candidate kernel");
            sc.push(ev, kCandLabel[l]);
            // The search: L1 within +-2 at the finest level, L2 within +-4 above (kRadius).
            cl->SetKernelArg(ks, 1, sizeof aimg, &aimg);
            cl->SetKernelArg(ks, zs, sizeof z, &z);
            if ((e = cl->EnqueueNDRangeKernel(g->q, ks, 2, nullptr, ssz, lsz, 0, nullptr, &ev)) != CL_SUCCESS)
                return fail("search kernel");
            sc.push(ev, kSearchLabel[l]);
        }
        a = 0;
        cl->SetKernelArg(kpick, a++, sizeof ref, &ref);
        cl->SetKernelArg(kpick, a++, sizeof radius, &radius);
        cl->SetKernelArg(kpick, a++, sizeof dcbest, &dcbest);
        cl->SetKernelArg(kpick, a++, sizeof dcdist, &dcdist);
        cl->SetKernelArg(kpick, a++, sizeof drows, &drows);
        cl->SetKernelArg(kpick, a++, sizeof lnx[l], &lnx[l]);
        cl->SetKernelArg(kpick, a++, sizeof lny[l], &lny[l]);
        cl->SetKernelArg(kpick, a++, sizeof count, &count);
        cl->SetKernelArg(kpick, a++, sizeof dfield[l], &dfield[l]);
        if ((e = cl->EnqueueNDRangeKernel(g->q, kpick, 3, nullptr, tsz, lsz, 0, nullptr, &ev)) != CL_SUCCESS)
            return fail("pick kernel");
        sc.push(ev, kPickLabel[l]);
    }
    // The finest field: per-frame mean shift, and the offsets themselves with p.stats.
    const size_t ntiles = static_cast<size_t>(lnx[0]) * lny[0];
    std::vector<int16_t> offs(count * ntiles * 2);
    if ((e = cl->EnqueueReadBuffer(g->q, dfield[0], CL_TRUE, 0, offs.size() * 2, offs.data(), 0, nullptr, nullptr))
        != CL_SUCCESS)
        return fail("field read");
    // The hot pixels this burst shows, unless too many were found.
    if (p.hot_find) {
        int total = 0;
        if ((e = cl->EnqueueReadBuffer(g->q, dhotn, CL_TRUE, 0, 4, &total, 0, nullptr, nullptr)) != CL_SUCCESS)
            return fail("hot pixel read");
        st.hot_found.clear();
        if (total > hot_n0 && total <= hot_end) {
            st.hot_found.resize(total - hot_n0);
            if ((e = cl->EnqueueReadBuffer(g->q, dhot, CL_TRUE, static_cast<size_t>(hot_n0) * 4, st.hot_found.size() * 4,
                                           st.hot_found.data(), 0, nullptr, nullptr)) != CL_SUCCESS)
                return fail("hot pixel read");
            std::sort(st.hot_found.begin(), st.hot_found.end());
        }
    }
    double t3 = now_ms();
    st.align_ms = t3 - t2;
    st.gpu_align_ms = sc.kernel_ms(align_first);
    st.mean_shift.assign(count, 0);
    for (int z = 0; z < count; z++) {
        if (z == ref) continue;
        double sum = 0;
        for (size_t t = 0; t < ntiles; t++) {
            double dx = offs[(z * ntiles + t) * 2], dy = offs[(z * ntiles + t) * 2 + 1];
            sum += sqrt(dx * dx + dy * dy);
        }
        st.mean_shift[z] = 2 * sum / ntiles;   // grey pixels are 2 raw pixels
    }
    if (p.stats) st.offsets = std::move(offs);

    // 5. The merge, on the frames and offsets already on the GPU.
    if (!merge_on_gpu_locked(g, sc, kmerge, dframes, dfield[0], ws->out, width, height, meta, count, ref, lnx[0],
                             lny[0], p, out, &st, err))
        return false;
    st.merge_ms = now_ms() - t3;
    sc.profile();
    st.gpu = st.gpu_align = true;
    st.gpu_import = import;
    *stats = st;
    return true;
}

}  // namespace lumen
