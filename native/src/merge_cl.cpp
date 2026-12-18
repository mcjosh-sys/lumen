#include "merge_cl.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <mutex>
#include <thread>
#include <vector>

#include "cl_loader.h"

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

// The merge kernel. Tuned on the Adreno 660 (8 frames of 12MP): 16-point transforms in registers
// with one work item per row or column took ~1 s because the compiler's register limit left too
// few waves to hide memory latency; splitting each 16-point DFT into two 8-point halves (even and
// odd bins, one work item each) halves the live state and runs in ~0.31 s.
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

// One work-group of 128 merges tile (ti, tj) of all four Bayer planes. Item lid works on plane
// lid / 32 and on row (lid / 2) % 16 in the row passes, column (lid / 2) % 16 in the column passes.
// Each 16-point DFT is split into its even (h = 0) and odd (h = 1) bins, one item each:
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
//   rej     with LUMEN_STATS: per frame, tile and sub-group (4 slots) the sum of the Wiener weights
//           / 256, and after them the number of sub-groups per work-group
__kernel __attribute__((reqd_work_group_size(128, 1, 1)))
void merge_tiles(__global const ushort* frames, int width, int height, int count, int ref,
                 __global const float* fpar, __constant float* npar, __global const short2* offs,
                 int nx, int ny, int pi, int pj, __global float* out, __global float* rej) {
    __local float2 buf[4][16][17];
    __local float red[128];
    const int lid = get_local_id(0), plane = lid >> 5, r = (lid >> 1) & 15, h = lid & 1;
    const float sgn = h ? -1.f : 1.f;
    const int px = plane & 1, py = plane >> 1;
    const int ti = 2 * (int)get_group_id(0) + pi, tj = 2 * (int)get_group_id(1) + pj;
    const int pw = width >> 1, ph = height >> 1;
    const int x0 = ti * 8 - 8, y0 = tj * 8 - 8;
    const size_t npx = (size_t)width * height;
    const float wy = kWin[r];
    TWIDDLES
#define DECL(k) float2 v##k, f##k, a##k;
    R8(DECL)
#define ROW_TO_BUF(m) buf[plane][r][2 * m + h] = v##m;
#define COL_COMB(n) v##n = cmul(buf[plane][n][r] + sgn * buf[plane][n + 8][r], tw##n);

    // The reference, rows then columns. Both halves of a row load all 16 values; the even half
    // also sums them for the tile mean that sets the noise level.
    {
        const float blk = fpar[8 * ref + plane], sc = fpar[8 * ref + 4];
        const int yy = clamp(y0 + r, 0, ph - 1);
        __global const ushort* row = frames + ref * npx + (size_t)(2 * yy + py) * width + px;
        float sum = 0;
#define REFVAL(K) (((float)row[2 * clamp(x0 + (K), 0, pw - 1)] - blk) * sc)
#define REF_ROW(n) { float a_ = REFVAL(n), b_ = REFVAL(n + 8); sum += a_ + b_; \
                     v##n = ((a_ * kWin[n] + sgn * (b_ * kWin[n + 8])) * wy) * tw##n; }
        R8(REF_ROW)
        FFT8(v);
        R8(ROW_TO_BUF)
        red[lid] = h ? 0.f : sum;
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    float mean = 0;
    for (int k = 0; k < 32; k++) mean += red[32 * plane + k];
    mean = max(0.f, mean / 256);
    const float noise = npar[plane] * mean + npar[4 + plane];
    R8(COL_COMB)
    FFT8(v);
#define KEEP(k) f##k = v##k; a##k = v##k;
    R8(KEEP)
    barrier(CLK_LOCAL_MEM_FENCE);

    for (int z = 0; z < count; z++) {
        if (z == ref) continue;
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
                    float A_ = d2_ / (d2_ + noise + 1e-12f); a##k += v##k + A_ * d_; asum += A_; }
        R8(WIENER)
#ifdef LUMEN_STATS
        {
            const float t_ = sub_group_reduce_add(asum);
            if (get_sub_group_local_id() == 0 && get_sub_group_id() < 4)
                rej[(((size_t)z * ny + tj) * nx + ti) * 4 + get_sub_group_id()] = t_ / 256;
            if (lid == 0 && ti == 0 && tj == 0) rej[(size_t)count * ny * nx * 4] = (float)get_num_sub_groups();
        }
#endif
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    // Inverse: columns, then rows, each as two 8-point halves. The window already sums to 1 over
    // the overlapping tiles.
#define ACC_TO_BUF(m) buf[plane][2 * m + h][r] = a##m;
    R8(ACC_TO_BUF)
    barrier(CLK_LOCAL_MEM_FENCE);
#define ICOL_COMB(n) v##n = cmulc(buf[plane][n][r] + sgn * buf[plane][n + 8][r], tw##n);
    R8(ICOL_COMB)
    IFFT8(v);
    barrier(CLK_LOCAL_MEM_FENCE);
#define ICOL_TO_BUF(m) buf[plane][2 * m + h][r] = v##m;
    R8(ICOL_TO_BUF)
    barrier(CLK_LOCAL_MEM_FENCE);
#define IROW_COMB(n) v##n = cmulc(buf[plane][r][n] + sgn * buf[plane][r][n + 8], tw##n);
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

constexpr int kGroup = 128;   // work-group size of merge_tiles
constexpr int kStatSlots = 4; // sub-group slots per tile and frame in rej

// One built variant of the merge kernel.
struct Kernel {
    cl_program prog = nullptr;
    cl_kernel k = nullptr;
    std::string error;
    std::string info;
    double build_ms = 0;
    bool built = false, reported = false;
};

// The OpenCL state, made on first use and kept for the life of the process. A low-priority
// context keeps the viewfinder's GPU work ahead of the merge.
struct Gpu {
    const ClApi* cl = nullptr;
    cl_device_id dev = nullptr;
    cl_context ctx = nullptr;
    cl_command_queue q = nullptr;
    std::string error;
    Kernel plain, stats;
};

std::mutex g_mutex;
Gpu* g_gpu = nullptr;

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
    return g;
}

// Builds the kernel once (with LUMEN_STATS for the statistics variant); null with the reason in
// kn->error on failure.
cl_kernel kernel_locked(Gpu* g, bool stats) {
    Kernel* kn = stats ? &g->stats : &g->plain;
    if (kn->built) return kn->k;
    kn->built = true;
    const ClApi* cl = g->cl;
    double t0 = now_ms();
    std::string src = kernel_source();
    const char* srcp = src.c_str();
    cl_int e = 0;
    kn->prog = cl->CreateProgramWithSource(g->ctx, 1, &srcp, nullptr, &e);
    if (!kn->prog) {
        kn->error = "clCreateProgramWithSource failed: " + std::to_string(e);
        return nullptr;
    }
    e = cl->BuildProgram(kn->prog, 1, &g->dev, stats ? "-cl-std=CL2.0 -DLUMEN_STATS" : "-cl-std=CL2.0", nullptr,
                         nullptr);
    if (e != CL_SUCCESS) {
        size_t n = 0;
        cl->GetProgramBuildInfo(kn->prog, g->dev, CL_PROGRAM_BUILD_LOG, 0, nullptr, &n);
        std::string log(n, '\0');
        if (n) cl->GetProgramBuildInfo(kn->prog, g->dev, CL_PROGRAM_BUILD_LOG, n, &log[0], nullptr);
        if (log.size() > 1500) log.resize(1500);
        kn->error = "merge kernel build failed (" + std::to_string(e) + "): " + log.c_str();
        return nullptr;
    }
    kn->k = cl->CreateKernel(kn->prog, "merge_tiles", &e);
    if (!kn->k) {
        kn->error = "clCreateKernel failed: " + std::to_string(e);
        return nullptr;
    }
    kn->build_ms = now_ms() - t0;
    cl_ulong priv = 0, local = 0;
    size_t wg = 0;
    cl->GetKernelWorkGroupInfo(kn->k, g->dev, CL_KERNEL_PRIVATE_MEM_SIZE, sizeof priv, &priv, nullptr);
    cl->GetKernelWorkGroupInfo(kn->k, g->dev, CL_KERNEL_LOCAL_MEM_SIZE, sizeof local, &local, nullptr);
    cl->GetKernelWorkGroupInfo(kn->k, g->dev, CL_KERNEL_WORK_GROUP_SIZE, sizeof wg, &wg, nullptr);
    appendf(kn->info, "%sprivate %llu B, local %llu B, max work group %zu", stats ? "with statistics, " : "",
            static_cast<unsigned long long>(priv), static_cast<unsigned long long>(local), wg);
    if (wg < static_cast<size_t>(kGroup)) {
        kn->error = "merge kernel allows only " + std::to_string(wg) + " work items per group";
        kn->k = nullptr;
    }
    return kn->k;
}

// Releases what one merge created, whichever way it returns.
struct Scope {
    const ClApi* cl;
    cl_command_queue q;
    std::vector<cl_mem> mems;
    std::vector<cl_event> events;
    ~Scope() {
        cl->Finish(q);
        for (cl_event e : events) cl->ReleaseEvent(e);
        for (cl_mem m : mems) cl->ReleaseMemObject(m);
    }
    cl_mem add(cl_mem m) {
        if (m) mems.push_back(m);
        return m;
    }
};

}  // namespace

bool merge_gpu_warmup(std::string* info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Gpu* g = gpu_locked();
    if (!g->q) {
        *info = g->error;
        return false;
    }
    if (!kernel_locked(g, false)) {
        *info = g->plain.error;
        return false;
    }
    char buf[256];
    snprintf(buf, sizeof buf, "merge kernel built in %.0f ms (%s)", g->plain.build_ms, g->plain.info.c_str());
    *info = buf;
    g->plain.reported = true;   // the build time is not part of a merge any more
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
    cl_kernel k = kernel_locked(g, p.stats);
    Kernel& kn = p.stats ? g->stats : g->plain;
    if (!k) {
        *err = kn.error;
        return false;
    }
    if (!kn.reported) {
        stats->gpu_build_ms = kn.build_ms;
        stats->gpu_info = kn.info;
        kn.reported = true;
    }
    const ClApi* cl = g->cl;
    double t0 = now_ms();
    const size_t npx = static_cast<size_t>(width) * height;
    const size_t ntiles = static_cast<size_t>(nx) * ny;
    const size_t nrej = p.stats ? count * ntiles * kStatSlots + 1 : 1;
    Scope sc{cl, g->q, {}, {}};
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

    // Frames go into a host-visible buffer through a mapping, one copy thread per frame: ~50 ms for
    // 8 x 24 MB against ~65-110 ms for clEnqueueWriteBuffer. The mapping is uncached for CPU reads
    // (~1.4 GB/s), so nothing reads it back.
    cl_mem dframes = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_ALLOC_HOST_PTR, count * npx * 2,
                                             nullptr, &e));
    if (!dframes) return fail("frame buffer");
    uint8_t* mapped = static_cast<uint8_t*>(cl->EnqueueMapBuffer(g->q, dframes, CL_TRUE, CL_MAP_WRITE_INVALIDATE_REGION,
                                                                 0, count * npx * 2, 0, nullptr, nullptr, &e));
    if (!mapped) return fail("frame buffer map");
    {
        std::vector<std::thread> copies;
        for (int z = 0; z < count; z++) {
            copies.emplace_back([&, z] { memcpy(mapped + z * npx * 2, frames[z].raw, npx * 2); });
        }
        for (auto& t : copies) t.join();
    }
    if ((e = cl->EnqueueUnmapMemObject(g->q, dframes, mapped, 0, nullptr, nullptr)) != CL_SUCCESS)
        return fail("frame buffer unmap");
    cl_mem dfpar = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, fpar.size() * 4,
                                           fpar.data(), &e));
    cl_mem dnpar = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof npar, npar, &e));
    cl_mem doffs = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, count * ntiles * 4,
                                           const_cast<int16_t*>(offsets), &e));
    cl_mem dout = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, npx * 4, nullptr, &e));
    cl_mem drej = sc.add(cl->CreateBuffer(g->ctx, CL_MEM_READ_WRITE, nrej * 4, nullptr, &e));
    if (!dfpar || !dnpar || !doffs || !dout || !drej) return fail("buffer");
    const float zero = 0;
    if ((e = cl->EnqueueFillBuffer(g->q, dout, &zero, sizeof zero, 0, npx * 4, 0, nullptr, nullptr)) != CL_SUCCESS
        || (e = cl->EnqueueFillBuffer(g->q, drej, &zero, sizeof zero, 0, nrej * 4, 0, nullptr, nullptr)) != CL_SUCCESS)
        return fail("clEnqueueFillBuffer");
    if ((e = cl->Finish(g->q)) != CL_SUCCESS) return fail("upload");
    double t1 = now_ms();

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
    for (int pj = 0; pj < 2; pj++) {
        for (int pi = 0; pi < 2; pi++) {
            cl->SetKernelArg(k, parity_arg, sizeof pi, &pi);
            cl->SetKernelArg(k, parity_arg + 1, sizeof pj, &pj);
            size_t gsz[2] = {static_cast<size_t>((nx - pi + 1) / 2) * kGroup, static_cast<size_t>((ny - pj + 1) / 2)};
            size_t lsz[2] = {kGroup, 1};
            cl_event ev = nullptr;
            e = cl->EnqueueNDRangeKernel(g->q, k, 2, nullptr, gsz, lsz, 0, nullptr, &ev);
            if (e != CL_SUCCESS) return fail("merge kernel");
            sc.events.push_back(ev);
        }
    }
    if ((e = cl->Finish(g->q)) != CL_SUCCESS) return fail("merge kernel run");
    double t2 = now_ms();
    double kernel_ms = 0;
    for (cl_event ev : sc.events) {
        cl_ulong s = 0, f = 0;
        cl->GetEventProfilingInfo(ev, CL_PROFILING_COMMAND_START, sizeof s, &s, nullptr);
        cl->GetEventProfilingInfo(ev, CL_PROFILING_COMMAND_END, sizeof f, &f, nullptr);
        kernel_ms += (f - s) / 1e6;
    }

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
    double t3 = now_ms();
    stats->gpu_upload_ms = t1 - t0;
    stats->gpu_kernel_ms = kernel_ms > 0 ? kernel_ms : t2 - t1;
    stats->gpu_read_ms = t3 - t2;
    return true;
}

}  // namespace lumen
