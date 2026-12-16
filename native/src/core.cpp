#include "lumen_core.h"

#include <arm_neon.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include "cl_loader.h"

// ---------------------------------------------------------------- 2x2 binning

void lumen_bin2x2_u16_ref(const uint16_t* in, int w, int h, int in_stride,
                          uint16_t* out, int out_stride) {
    for (int y = 0; y < h / 2; y++) {
        const uint16_t* r0 = in + (size_t)2 * y * in_stride;
        const uint16_t* r1 = r0 + in_stride;
        uint16_t* o = out + (size_t)y * out_stride;
        // Kept scalar (no auto-vectorisation): this is the reference and the baseline.
#pragma clang loop vectorize(disable) interleave(disable)
        for (int x = 0; x < w / 2; x++) {
            uint32_t s = (uint32_t)r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1];
            o[x] = (uint16_t)((s + 2) >> 2);
        }
    }
}

static void bin_rows_neon(const uint16_t* in, int w, int in_stride, uint16_t* out,
                          int out_stride, int y0, int y1) {
    for (int y = y0; y < y1; y++) {
        const uint16_t* r0 = in + (size_t)2 * y * in_stride;
        const uint16_t* r1 = r0 + in_stride;
        uint16_t* o = out + (size_t)y * out_stride;
        int x = 0;
        for (; x + 16 <= w; x += 16) {
            // Pairwise-add horizontal neighbours of both rows into 32 bits, then a rounding
            // shift by 2 narrows back: exactly (a + b + c + d + 2) >> 2.
            uint32x4_t s0 = vpaddlq_u16(vld1q_u16(r0 + x));
            uint32x4_t s1 = vpaddlq_u16(vld1q_u16(r0 + x + 8));
            s0 = vpadalq_u16(s0, vld1q_u16(r1 + x));
            s1 = vpadalq_u16(s1, vld1q_u16(r1 + x + 8));
            vst1q_u16(o + x / 2, vcombine_u16(vrshrn_n_u32(s0, 2), vrshrn_n_u32(s1, 2)));
        }
        for (; x < w; x += 2) {
            uint32_t s = (uint32_t)r0[x] + r0[x + 1] + r1[x] + r1[x + 1];
            o[x / 2] = (uint16_t)((s + 2) >> 2);
        }
    }
}

void lumen_bin2x2_u16(const uint16_t* in, int w, int h, int in_stride, uint16_t* out,
                      int out_stride) {
    bin_rows_neon(in, w, in_stride, out, out_stride, 0, h / 2);
}

static void bin2x2_threads(const uint16_t* in, int w, int h, uint16_t* out, int threads) {
    std::vector<std::thread> pool;
    int rows = h / 2;
    for (int t = 0; t < threads; t++) {
        int y0 = rows * t / threads, y1 = rows * (t + 1) / threads;
        pool.emplace_back(bin_rows_neon, in, w, w, out, w / 2, y0, y1);
    }
    for (auto& th : pool) th.join();
}

// ---------------------------------------------------------------- report helpers

namespace {

void appendf(std::string& s, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void appendf(std::string& s, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    s += buf;
}

char* to_c(const std::string& s) {
    char* p = static_cast<char*>(malloc(s.size() + 1));
    if (p) memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

double now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

std::string device_str(const ClApi* cl, cl_device_id d, cl_device_info what) {
    size_t n = 0;
    if (cl->GetDeviceInfo(d, what, 0, nullptr, &n) != CL_SUCCESS || n == 0) return "?";
    std::string s(n, '\0');
    cl->GetDeviceInfo(d, what, n, &s[0], nullptr);
    if (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}

template <typename T>
T device_val(const ClApi* cl, cl_device_id d, cl_device_info what) {
    T v{};
    cl->GetDeviceInfo(d, what, sizeof v, &v, nullptr);
    return v;
}

// The first GPU device of the first platform that has one.
bool first_gpu(const ClApi* cl, cl_platform_id* plat, cl_device_id* dev) {
    cl_uint np = 0;
    if (cl->GetPlatformIDs(0, nullptr, &np) != CL_SUCCESS || np == 0) return false;
    std::vector<cl_platform_id> ps(np);
    cl->GetPlatformIDs(np, ps.data(), nullptr);
    for (cl_platform_id p : ps) {
        cl_uint nd = 0;
        if (cl->GetDeviceIDs(p, CL_DEVICE_TYPE_GPU, 1, dev, &nd) == CL_SUCCESS && nd > 0) {
            *plat = p;
            return true;
        }
    }
    return false;
}

// A context, optionally with the Qualcomm low-priority hint (falls back to none if refused).
cl_context make_context(const ClApi* cl, cl_platform_id plat, cl_device_id dev, bool low_priority,
                        cl_int* err) {
    cl_context_properties props[] = {
        CL_CONTEXT_PLATFORM, (cl_context_properties)plat,
        CL_CONTEXT_PRIORITY_HINT_QCOM, CL_PRIORITY_HINT_LOW_QCOM,
        0};
    if (!low_priority) props[2] = 0;
    return cl->CreateContext(props, 1, &dev, nullptr, nullptr, err);
}

const char* kBinKernel = R"CLC(
// Each work item averages a 2x8 input block into 4 outputs: (a + b + c + d + 2) >> 2.
__kernel void bin2x2(__global const ushort* in, int in_stride,
                     __global ushort* out, int out_stride) {
    int x = get_global_id(0), y = get_global_id(1);
    __global const ushort* r0 = in + (2 * y) * in_stride + 8 * x;
    ushort8 a = vload8(0, r0), b = vload8(0, r0 + in_stride);
    uint4 s = convert_uint4(a.even) + convert_uint4(a.odd)
            + convert_uint4(b.even) + convert_uint4(b.odd);
    vstore4(convert_ushort4((s + 2u) >> 2), 0, out + y * out_stride + 4 * x);
}
)CLC";

}  // namespace

// ---------------------------------------------------------------- probe

char* lumen_cl_probe(void) {
    std::string r;
    const char* where = nullptr;
    const ClApi* cl = cl_api(&where);
    if (!cl) {
        appendf(r, "OpenCL: not available (%s)\n", where);
        return to_c(r);
    }
    appendf(r, "OpenCL library: %s\n", where);
    cl_platform_id plat;
    cl_device_id dev;
    if (!first_gpu(cl, &plat, &dev)) {
        appendf(r, "no OpenCL GPU device\n");
        return to_c(r);
    }
    appendf(r, "device: %s / %s\n", device_str(cl, dev, CL_DEVICE_NAME).c_str(),
            device_str(cl, dev, CL_DEVICE_VERSION).c_str());
    appendf(r, "driver: %.60s\n", device_str(cl, dev, CL_DRIVER_VERSION).c_str());
    appendf(r, "compute units %u, max alloc %llu MiB, global %llu MiB, local %llu KiB, "
               "max work group %zu\n",
            device_val<cl_uint>(cl, dev, CL_DEVICE_MAX_COMPUTE_UNITS),
            (unsigned long long)(device_val<cl_ulong>(cl, dev, CL_DEVICE_MAX_MEM_ALLOC_SIZE) >> 20),
            (unsigned long long)(device_val<cl_ulong>(cl, dev, CL_DEVICE_GLOBAL_MEM_SIZE) >> 20),
            (unsigned long long)(device_val<cl_ulong>(cl, dev, CL_DEVICE_LOCAL_MEM_SIZE) >> 10),
            device_val<size_t>(cl, dev, CL_DEVICE_MAX_WORK_GROUP_SIZE));
    std::string ext = device_str(cl, dev, CL_DEVICE_EXTENSIONS);
    static const char* kWanted[] = {
        "cl_khr_fp16", "cl_qcom_android_ahardwarebuffer_host_ptr", "cl_qcom_ext_host_ptr",
        "cl_qcom_priority_hint", "cl_qcom_perf_hint", "cl_khr_image2d_from_buffer",
        "cl_qcom_reqd_sub_group_size", "cl_khr_subgroups"};
    appendf(r, "extensions Lumen uses:");
    for (const char* e : kWanted) {
        bool has = (" " + ext + " ").find(std::string(" ") + e + " ") != std::string::npos;
        appendf(r, " %s%s", has ? "+" : "-", e);
    }
    appendf(r, "\n");
    cl_int err = 0;
    cl_context ctx = make_context(cl, plat, dev, true, &err);
    appendf(r, "low-priority context (cl_qcom_priority_hint): %s (%d)\n",
            ctx ? "ok" : "refused", err);
    if (ctx) cl->ReleaseContext(ctx);
    return to_c(r);
}

// ---------------------------------------------------------------- benchmark

char* lumen_bin_bench(int w, int h, int iters) {
    std::string r;
    if (w <= 0 || h <= 0 || w % 16 || h % 2 || iters <= 0) {
        appendf(r, "bench: width must be a multiple of 16, height even, iters > 0\n");
        return to_c(r);
    }
    const int ow = w / 2, oh = h / 2;
    const size_t in_px = (size_t)w * h, out_px = (size_t)ow * oh;
    std::vector<uint16_t> in(in_px), ref(out_px), out(out_px);
    // Synthetic 10-bit mosaic: a gradient plus a hash, so every output differs.
    for (size_t i = 0; i < in_px; i++) {
        uint32_t v = (uint32_t)(i * 2654435761u);
        in[i] = (uint16_t)(((i % w) * 1023 / w + (v >> 22)) & 1023);
    }
    appendf(r, "2x2 binning of a %dx%d 16-bit frame (%.1f MB in, %.1f MB out), median of %d:\n",
            w, h, in_px * 2 / 1e6, out_px * 2 / 1e6, iters);

    auto timeit = [&](const char* label, auto&& fn) {
        std::vector<double> t;
        fn();   // warm-up
        for (int i = 0; i < iters; i++) {
            double t0 = now_ms();
            fn();
            t.push_back(now_ms() - t0);
        }
        appendf(r, "  %-34s %8.2f ms\n", label, median(t));
    };
    auto check = [&](const char* label) {
        size_t bad = 0;
        for (size_t i = 0; i < out_px; i++) bad += out[i] != ref[i];
        if (bad) appendf(r, "  MISMATCH: %s differs in %zu of %zu outputs\n", label, bad, out_px);
        return bad == 0;
    };

    timeit("CPU scalar, 1 thread", [&] { lumen_bin2x2_u16_ref(in.data(), w, h, w, ref.data(), ow); });
    timeit("CPU NEON, 1 thread", [&] { lumen_bin2x2_u16(in.data(), w, h, w, out.data(), ow); });
    bool ok = check("NEON");
    std::fill(out.begin(), out.end(), 0);
    timeit("CPU NEON, 4 threads", [&] { bin2x2_threads(in.data(), w, h, out.data(), 4); });
    ok &= check("NEON 4 threads");
    std::vector<uint16_t> copy(in_px);
    timeit("memcpy of the input (reference)", [&] {
        memcpy(copy.data(), in.data(), in_px * 2);
        asm volatile("" : : "r"(copy.data()) : "memory");   // keep the copy
    });

    const char* where = nullptr;
    const ClApi* cl = cl_api(&where);
    cl_platform_id plat;
    cl_device_id dev;
    if (!cl || !first_gpu(cl, &plat, &dev)) {
        appendf(r, "  GPU: skipped (%s)\n", cl ? "no GPU device" : where);
        appendf(r, "result: %s\n", ok ? "all outputs identical" : "MISMATCH");
        return to_c(r);
    }
    cl_int err = 0;
    cl_context ctx = make_context(cl, plat, dev, true, &err);
    bool low = ctx != nullptr;
    if (!ctx) ctx = make_context(cl, plat, dev, false, &err);
    cl_queue_properties qprops[] = {CL_QUEUE_PROPERTIES, CL_QUEUE_PROFILING_ENABLE, 0};
    cl_command_queue q = ctx ? cl->CreateCommandQueueWithProperties(ctx, dev, qprops, &err) : nullptr;
    cl_program prog = nullptr;
    cl_kernel k = nullptr;
    if (q) {
        prog = cl->CreateProgramWithSource(ctx, 1, &kBinKernel, nullptr, &err);
        if (prog) {
            double t0 = now_ms();
            err = cl->BuildProgram(prog, 1, &dev, "-cl-std=CL2.0", nullptr, nullptr);
            appendf(r, "  GPU kernel build                   %8.2f ms (%s context)\n",
                    now_ms() - t0, low ? "low-priority" : "normal");
            if (err != CL_SUCCESS) {
                char log[2048] = "";
                cl->GetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof log, log, nullptr);
                appendf(r, "  build failed (%d): %.500s\n", err, log);
            } else {
                k = cl->CreateKernel(prog, "bin2x2", &err);
            }
        }
    }
    if (!k) {
        appendf(r, "  GPU: setup failed (%d)\n", err);
    } else {
        const int in_stride = w, out_stride = ow;
        size_t gsz[2] = {(size_t)ow / 4, (size_t)oh};
        // (a) Copy path: plain device buffers, write in, run, read out.
        cl_mem din = cl->CreateBuffer(ctx, CL_MEM_READ_ONLY, in_px * 2, nullptr, &err);
        cl_mem dout = cl->CreateBuffer(ctx, CL_MEM_WRITE_ONLY, out_px * 2, nullptr, &err);
        std::vector<double> kernel_ms;
        auto run = [&](cl_mem a, cl_mem b) {
            cl->SetKernelArg(k, 0, sizeof a, &a);
            cl->SetKernelArg(k, 1, sizeof in_stride, &in_stride);
            cl->SetKernelArg(k, 2, sizeof b, &b);
            cl->SetKernelArg(k, 3, sizeof out_stride, &out_stride);
            cl_event ev = nullptr;
            cl->EnqueueNDRangeKernel(q, k, 2, nullptr, gsz, nullptr, 0, nullptr, &ev);
            if (ev) {
                cl->WaitForEvents(1, &ev);
                cl_ulong s = 0, e = 0;
                cl->GetEventProfilingInfo(ev, CL_PROFILING_COMMAND_START, sizeof s, &s, nullptr);
                cl->GetEventProfilingInfo(ev, CL_PROFILING_COMMAND_END, sizeof e, &e, nullptr);
                kernel_ms.push_back((e - s) / 1e6);
                cl->ReleaseEvent(ev);
            }
        };
        std::fill(out.begin(), out.end(), 0);
        timeit("GPU copy in + kernel + copy out", [&] {
            cl->EnqueueWriteBuffer(q, din, CL_FALSE, 0, in_px * 2, in.data(), 0, nullptr, nullptr);
            run(din, dout);
            cl->EnqueueReadBuffer(q, dout, CL_TRUE, 0, out_px * 2, out.data(), 0, nullptr, nullptr);
        });
        ok &= check("GPU copy path");
        appendf(r, "  %-34s %8.2f ms\n", "  of which kernel alone", median(kernel_ms));
        cl->ReleaseMemObject(din);
        cl->ReleaseMemObject(dout);

        // (b) Mapped path: host-visible buffers; the producer writes in place (here once,
        // before timing), the consumer reads the mapped output. This is the shape the camera
        // path takes with AHardwareBuffer import.
        cl_mem hin = cl->CreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_ALLOC_HOST_PTR, in_px * 2, nullptr, &err);
        cl_mem hout = cl->CreateBuffer(ctx, CL_MEM_WRITE_ONLY | CL_MEM_ALLOC_HOST_PTR, out_px * 2, nullptr, &err);
        void* pin = cl->EnqueueMapBuffer(q, hin, CL_TRUE, CL_MAP_WRITE_INVALIDATE_REGION, 0, in_px * 2,
                                         0, nullptr, nullptr, &err);
        if (pin) {
            memcpy(pin, in.data(), in_px * 2);
            cl->EnqueueUnmapMemObject(q, hin, pin, 0, nullptr, nullptr);
            kernel_ms.clear();
            uint64_t sum = 0;
            timeit("GPU mapped: kernel + map output", [&] {
                run(hin, hout);
                void* po = cl->EnqueueMapBuffer(q, hout, CL_TRUE, CL_MAP_READ, 0, out_px * 2, 0,
                                                nullptr, nullptr, &err);
                if (po) {
                    sum += static_cast<uint16_t*>(po)[out_px - 1];   // touch the result
                    cl->EnqueueUnmapMemObject(q, hout, po, 0, nullptr, nullptr);
                }
            });
            (void)sum;
            void* po = cl->EnqueueMapBuffer(q, hout, CL_TRUE, CL_MAP_READ, 0, out_px * 2, 0,
                                            nullptr, nullptr, &err);
            if (po) {
                memcpy(out.data(), po, out_px * 2);
                cl->EnqueueUnmapMemObject(q, hout, po, 0, nullptr, nullptr);
            }
            cl->Finish(q);
            ok &= check("GPU mapped path");
            appendf(r, "  %-34s %8.2f ms\n", "  of which kernel alone", median(kernel_ms));
        } else {
            appendf(r, "  GPU mapped path: map failed (%d)\n", err);
        }
        cl->ReleaseMemObject(hin);
        cl->ReleaseMemObject(hout);
    }
    if (k) cl->ReleaseKernel(k);
    if (prog) cl->ReleaseProgram(prog);
    if (q) cl->ReleaseCommandQueue(q);
    if (ctx) cl->ReleaseContext(ctx);
    appendf(r, "result: %s\n", ok ? "all outputs identical to the scalar reference" : "MISMATCH");
    return to_c(r);
}

void lumen_free(char* p) { free(p); }
