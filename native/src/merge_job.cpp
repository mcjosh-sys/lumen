#include "merge_job.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <string>
#include <thread>

#include "dng.h"
#include "lumen_core.h"
#include "merge_cl.h"

namespace lumen {

bool merge_frames(const Burst& b, const std::vector<std::vector<uint16_t>>& raw, int first, MergeParams mp,
                  MergeRun* run) {
    int n = static_cast<int>(raw.size());
    if (n < 1 || first < 0 || first + n > b.count) return false;
    const FrameMeta& newest = b.frames[first + n - 1];
    double newest_exp = newest.exposure_ns * newest.iso;
    std::vector<MergeInput> in(n);
    run->scale.assign(n, 1.f);
    for (int k = 0; k < n; k++) {
        const FrameMeta& m = b.frames[first + k];
        in[k].raw = raw[k].data();
        memcpy(in[k].black, m.black, sizeof m.black);
        double e = m.exposure_ns * m.iso;
        in[k].scale = e > 0 && newest_exp > 0 ? static_cast<float>(newest_exp / e) : 1.f;
        run->scale[k] = in[k].scale;
    }
    memcpy(mp.noise_s, newest.noise_s, sizeof mp.noise_s);
    memcpy(mp.noise_o, newest.noise_o, sizeof mp.noise_o);
    mp.white = newest.white;
    if (mp.ref >= 0) mp.ref -= first;
    run->out.assign(static_cast<size_t>(b.width) * b.height, 0.f);
    run->first = first;
    if (!merge_bayer(b.width, b.height, in.data(), n, mp, run->out.data(), &run->stats)) return false;
    run->ref = first + run->stats.ref;
    return true;
}

}  // namespace lumen

using namespace lumen;

namespace {

double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

char* dup(const std::string& s) {
    char* p = static_cast<char*>(malloc(s.size() + 1));
    if (p) memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

}  // namespace

extern "C" LUMEN_API char* lumen_merge_warmup(void) {
    std::string info;
    bool ok = merge_gpu_warmup(&info);
    return dup((ok ? "ok: " : "error: ") + info);
}

extern "C" LUMEN_API char* lumen_merge_dng(lumen_pool* pool, int count, const char* manifest, size_t manifest_len,
                                           const char* path, const char* software, int threads, int flags) {
    double t0 = now_ms();
    Burst b;
    std::string err;
    if (!parse_manifest(manifest, manifest_len, count, &b, &err)) return dup("error: " + err);
    size_t npx = static_cast<size_t>(b.width) * b.height;
    std::vector<std::vector<uint16_t>> raw(count, std::vector<uint16_t>(npx));
    // GPU-usable pool buffers are uncached for the CPU: byte-wise unpacking straight from them
    // took ~1.4 s for 8 frames, so those are bulk-copied into cached memory first. One thread per
    // frame.
    const bool uncached = lumen_pool_gpu(pool) != 0;
    std::vector<int> locked(count, 0);
    std::vector<std::thread> workers;
    size_t frame_bytes = static_cast<size_t>(b.row_stride) * b.height;
    for (int i = 0; i < count; i++) {
        workers.emplace_back([&, i] {
            const void* src = lumen_pool_lock(pool, i);
            if (!src) return;
            if (uncached) {
                std::vector<uint8_t> scratch(frame_bytes);
                memcpy(scratch.data(), src, frame_bytes);
                lumen_pool_unlock(pool, i);
                unpack_raw(scratch.data(), b.width, b.height, b.row_stride, b.raw10, raw[i].data());
            } else {
                unpack_raw(static_cast<const uint8_t*>(src), b.width, b.height, b.row_stride, b.raw10,
                           raw[i].data());
                lumen_pool_unlock(pool, i);
            }
            locked[i] = 1;
        });
    }
    for (auto& w : workers) w.join();
    for (int i = 0; i < count; i++) {
        if (!locked[i]) return dup("error: can't lock pool buffer " + std::to_string(i));
    }
    double t1 = now_ms();
    MergeParams mp;
    mp.threads = threads;
    mp.gpu = (flags & LUMEN_MERGE_CPU) == 0;
    MergeRun run;
    if (!merge_frames(b, raw, 0, mp, &run)) return dup("error: merge failed");
    raw.clear();
    double t2 = now_ms();
    DngOptions o;
    o.frames_merged = count;
    o.software = software ? software : "Lumen";
    if (!write_dng(path, b, b.frames[run.ref], run.out.data(), o, &err)) return dup("error: DNG: " + err);
    double t3 = now_ms();
    const MergeStats& st = run.stats;
    char buf[512];
    snprintf(buf, sizeof buf,
             "ok: %d frames, reference %d; unpack %.0f ms, merge %.0f ms (align %.0f, %s %.0f), DNG %.0f ms",
             count, run.ref, t1 - t0, t2 - t1, st.align_ms, st.gpu ? "GPU" : "CPU", st.merge_ms, t3 - t2);
    std::string report = buf;
    if (st.gpu) {
        snprintf(buf, sizeof buf, "; GPU upload %.0f ms, kernels %.0f ms, read %.0f ms", st.gpu_upload_ms,
                 st.gpu_kernel_ms, st.gpu_read_ms);
        report += buf;
        if (st.gpu_build_ms > 0) {
            snprintf(buf, sizeof buf, ", build %.0f ms", st.gpu_build_ms);
            report += buf;
        }
    } else if (mp.gpu) {
        report += "; GPU unavailable: " + st.gpu_error;
    }
    return dup(report);
}
