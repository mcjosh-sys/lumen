#include "merge_job.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <string>
#include <thread>

#include "dng.h"
#include "hot.h"
#include "lumen_core.h"
#include "merge_cl.h"
#include "noise.h"
#include "photo.h"
#include "pool.h"

namespace lumen {

namespace {

double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// The merge inputs for burst frames first .. first + n - 1 (raw left null), with mp's noise model,
// white level and reference set for them; sets up run.
std::vector<MergeInput> merge_inputs(const Burst& b, int first, int n, MergeParams* mp, MergeRun* run) {
    const FrameMeta& newest = b.frames[first + n - 1];
    double newest_exp = newest.exposure_ns * newest.iso;
    std::vector<MergeInput> in(n);
    run->scale.assign(n, 1.f);
    for (int k = 0; k < n; k++) {
        const FrameMeta& m = b.frames[first + k];
        memcpy(in[k].black, m.black, sizeof m.black);
        double e = m.exposure_ns * m.iso;
        in[k].scale = e > 0 && newest_exp > 0 ? static_cast<float>(newest_exp / e) : 1.f;
        run->scale[k] = in[k].scale;
    }
    run->noise_calibrated = !mp->hal_noise && noise_calibrated(b, newest, mp->noise_s, mp->noise_o);
    if (!run->noise_calibrated) {
        memcpy(mp->noise_s, newest.noise_s, sizeof mp->noise_s);
        memcpy(mp->noise_o, newest.noise_o, sizeof mp->noise_o);
    }
    memcpy(run->noise_s, mp->noise_s, sizeof run->noise_s);
    memcpy(run->noise_o, mp->noise_o, sizeof run->noise_o);
    mp->white = newest.white;
    if (mp->ref >= 0) mp->ref -= first;
    run->out.assign(static_cast<size_t>(b.width) * b.height, 0.f);
    run->first = first;
    return in;
}

}  // namespace

bool merge_frames(const Burst& b, std::vector<std::vector<uint16_t>>& raw, int first, MergeParams mp,
                  MergeRun* run) {
    int n = static_cast<int>(raw.size());
    if (n < 1 || first < 0 || first + n > b.count) return false;
    std::vector<MergeInput> in = merge_inputs(b, first, n, &mp, run);
    // Hot pixels: the listed ones and those this burst shows, as merge_packed_gpu does.
    const double t0 = now_ms();
    std::vector<uint16_t*> fp(n);
    for (int k = 0; k < n; k++) fp[k] = raw[k].data();
    std::vector<int32_t> found, fix(mp.hot_list, mp.hot_list + mp.hot_count);
    if (mp.hot_find) {
        found = hot_find(fp.data(), n, b.width, b.height, mp.hot_threshold, mp.threads);
        fix.insert(fix.end(), found.begin(), found.end());
    }
    hot_fix(fp.data(), n, b.width, b.height, fix.data(), fix.size());
    const double hot_ms = now_ms() - t0;
    for (int k = 0; k < n; k++) in[k].raw = raw[k].data();
    if (!merge_bayer(b.width, b.height, in.data(), n, mp, run->out.data(), &run->stats)) return false;
    run->stats.hot_found = std::move(found);
    run->stats.hot_ms = hot_ms;
    run->ref = first + run->stats.ref;
    return true;
}

bool merge_ahb_gpu(const Burst& b, const std::vector<AHardwareBuffer*>& ahb, int first, MergeParams mp,
                   MergeRun* run, std::string* err) {
    int n = static_cast<int>(ahb.size());
    if (n < 1 || first < 0 || first + n > b.count) {
        *err = "bad frame range";
        return false;
    }
    std::vector<MergeInput> in = merge_inputs(b, first, n, &mp, run);
    PackedFrames pf;
    pf.width = b.width;
    pf.height = b.height;
    pf.row_stride = b.row_stride;
    pf.raw10 = b.raw10;
    pf.ahb = ahb;
    MergeStats st;
    if (!merge_packed_gpu(pf, in.data(), n, mp, run->out.data(), &st, err)) return false;
    run->stats = std::move(st);
    run->ref = first + run->stats.ref;
    run->unpack_ms = 0;
    return true;
}

bool merge_packed(const Burst& b, const std::vector<const uint8_t*>& packed, int first, MergeParams mp,
                  bool uncached, MergeRun* run) {
    int n = static_cast<int>(packed.size());
    if (n < 1 || first < 0 || first + n > b.count) return false;
    std::string gpu_error;
    if (mp.gpu) {
        MergeParams gp = mp;
        std::vector<MergeInput> in = merge_inputs(b, first, n, &gp, run);
        PackedFrames pf;
        pf.width = b.width;
        pf.height = b.height;
        pf.row_stride = b.row_stride;
        pf.raw10 = b.raw10;
        pf.data = packed;
        MergeStats st;
        if (merge_packed_gpu(pf, in.data(), n, gp, run->out.data(), &st, &gpu_error)) {
            run->stats = std::move(st);
            run->ref = first + run->stats.ref;
            run->unpack_ms = 0;
            return true;
        }
    }
    // One thread per frame. Byte-wise unpacking straight from uncached memory took ~1.4 s for 8
    // frames, so such frames are bulk-copied into cached memory first.
    double t0 = now_ms();
    const size_t npx = static_cast<size_t>(b.width) * b.height, frame_bytes = static_cast<size_t>(b.row_stride) * b.height;
    std::vector<std::vector<uint16_t>> raw(n, std::vector<uint16_t>(npx));
    std::vector<std::thread> workers;
    for (int k = 0; k < n; k++) {
        workers.emplace_back([&, k] {
            if (uncached) {
                std::vector<uint8_t> scratch(packed[k], packed[k] + frame_bytes);
                unpack_raw(scratch.data(), b.width, b.height, b.row_stride, b.raw10, raw[k].data());
            } else {
                unpack_raw(packed[k], b.width, b.height, b.row_stride, b.raw10, raw[k].data());
            }
        });
    }
    for (auto& w : workers) w.join();
    double unpack_ms = now_ms() - t0;
    if (!merge_frames(b, raw, first, mp, run)) return false;
    run->unpack_ms = unpack_ms;
    // The full pipeline's failure, and the merge-only GPU attempt's if that failed differently.
    std::string& e = run->stats.gpu_error;
    if (!gpu_error.empty()) e = e.empty() || e == gpu_error ? gpu_error : gpu_error + "; merge alone: " + e;
    return true;
}

}  // namespace lumen

using namespace lumen;

namespace {

char* dup(const std::string& s) {
    char* p = static_cast<char*>(malloc(s.size() + 1));
    if (p) memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

}  // namespace

extern "C" LUMEN_API char* lumen_merge_warmup(int width, int height, int count, const char* cache_dir) {
    std::string info;
    merge_gpu_cache(cache_dir);
    bool ok = merge_gpu_warmup(width, height, count, &info);
    return dup((ok ? "ok: " : "error: ") + info);
}

extern "C" LUMEN_API void lumen_merge_release(void) { merge_gpu_release(); }

extern "C" LUMEN_API const char* lumen_merge_result_keys(void) { return kMergeResultKeys; }

extern "C" LUMEN_API char* lumen_merge_dng(lumen_pool* pool, int count, const char* manifest, size_t manifest_len,
                                           const char* path, const char* software, int threads, int flags,
                                           const char* hot_dir, const char* jpeg_path, const double* photo) {
    double t0 = now_ms();
    Burst b;
    std::string err;
    if (!parse_manifest(manifest, manifest_len, count, &b, &err)) return dup("error: " + err);
    MergeParams mp;
    mp.threads = threads;
    mp.gpu = (flags & LUMEN_MERGE_CPU) == 0;
    // Hot pixels: the camera's list, and those this burst shows if the camera moved.
    HotStore hot;
    std::string hot_path, hot_error;
    std::vector<int32_t> listed;
    if (hot_dir && *hot_dir) {
        hot_path = hot_store_path(hot_dir, b);
        if (hot.load(hot_path, b.width, b.height, &hot_error)) listed = hot.listed();
        else hot_path.clear();   // left as it is
    }
    hot_params(b, 0, count, listed, &mp);
    MergeRun run;
    bool merged = false;
    std::string import_error;
    double t1 = now_ms();
    if (mp.gpu && lumen_pool_bytes(pool) >= static_cast<size_t>(b.row_stride) * b.height) {
        // The GPU reads the pool buffers in place: no lock, no copy.
        std::vector<AHardwareBuffer*> ahb(count);
        for (int i = 0; i < count; i++) ahb[i] = pool_buffer(pool, i);
        merged = merge_ahb_gpu(b, ahb, 0, mp, &run, &import_error);
    }
    if (!merged) {
        // Otherwise the CPU reads them: locked for the whole merge.
        std::vector<const uint8_t*> packed(count);
        for (int i = 0; i < count; i++) {
            packed[i] = static_cast<const uint8_t*>(lumen_pool_lock(pool, i));
            if (!packed[i]) {
                for (int k = 0; k < i; k++) lumen_pool_unlock(pool, k);
                return dup("error: can't lock pool buffer " + std::to_string(i));
            }
        }
        t1 = now_ms();
        merged = merge_packed(b, packed, 0, mp, lumen_pool_gpu(pool) != 0, &run);
        for (int i = 0; i < count; i++) lumen_pool_unlock(pool, i);
        if (!merged) return dup("error: merge failed");
        if (!import_error.empty()) {
            std::string& e = run.stats.gpu_error;
            e = "pool import: " + import_error + (e.empty() ? "" : "; " + e);
        }
    }
    double t2 = now_ms();
    // The photo first: it is what the user sees.
    std::string photo_report;
    if (jpeg_path && *jpeg_path) {
        PhotoParams pp;
        pp.threads = threads;
        pp.frames = count;
        pp.noise_s = run.noise_s[0];
        pp.noise_o = run.noise_o[0];
        if (photo) {
            pp.ev = photo[0];
            pp.meter_cx = photo[1];
            pp.meter_cy = photo[2];
            pp.meter_sigma = photo[3];
        }
        Rgb8 img;
        PhotoInfo pi;
        std::string perr;
        char pb[320];
        if (!render_photo(b, b.frames[run.ref], run.out.data(), pp, &img, &pi)) {
            photo_report = "; photo error: render failed";
        } else {
            double j0 = now_ms();
            if (!write_jpeg(jpeg_path, img, 95, b.orientation, &perr)) {
                remove(jpeg_path);
                photo_report = "; photo error: " + perr;
            } else {
                snprintf(pb, sizeof pb,
                         "; photo %.0f ms (stats %.0f, grid %.0f, render %.0f; key %.4f, scene %.2e, SNR %.1f, gain %+.2f EV,"
                         " highlights %.2f, chroma radius %d), JPEG %.0f ms",
                         j0 - t2, pi.stats_ms, pi.grid_ms, pi.render_ms, pi.key, pi.scene, pi.snr, pi.gain_ev,
                         pi.compression, pi.chroma_radius, now_ms() - j0);
                photo_report = pb;
            }
        }
    }
    const double tp = now_ms();
    DngOptions o;
    o.frames_merged = count;
    o.software = software ? software : "Lumen";
    o.noise_s = run.noise_s[0];
    o.noise_o = run.noise_o[0];
    if (!write_dng(path, b, b.frames[run.ref], run.out.data(), o, &err)) return dup("error: DNG: " + err + photo_report);
    double t3 = now_ms();
    const MergeStats& st = run.stats;
    char buf[512];
    std::string report;
    if (!hot_path.empty() && mp.hot_find) {
        hot.learn(st.hot_found);
        if (!hot.save(hot_path, &hot_error)) hot_path.clear();
    }
    if (mp.hot_find) {
        snprintf(buf, sizeof buf, "; hot pixels %zu listed, %zu found", listed.size(), st.hot_found.size());
    } else {
        snprintf(buf, sizeof buf, "; hot pixels %zu listed%s", listed.size(), count >= 4 ? " (image still)" : "");
    }
    std::string hot_report = buf;
    if (!hot_path.empty()) {
        snprintf(buf, sizeof buf, ", %zu now from %d bursts", hot.listed().size(), hot.bursts());
        hot_report += buf;
    }
    if (!hot_error.empty()) hot_report += " (list: " + hot_error + ")";
    hot_report += run.noise_calibrated ? "; noise model calibrated" : "; noise model from the HAL";
    if (st.gpu_align) {
        snprintf(buf, sizeof buf,
                 "ok: %d frames, reference %d; %s %.0f ms, merge %.0f ms all on the GPU (%s %.0f, unpack %.0f, "
                 "align %.0f, merge %.0f), DNG %.0f ms; GPU align kernels %.0f ms, merge kernels %.0f ms, read %.0f ms",
                 count, run.ref, st.gpu_import ? "manifest" : "manifest + lock", t1 - t0, t2 - t1,
                 st.gpu_import ? "import" : "upload", st.gpu_upload_ms, st.gray_ms, st.align_ms, st.merge_ms, t3 - tp,
                 st.gpu_align_ms, st.gpu_kernel_ms, st.gpu_read_ms);
        report = buf;
        if (st.gpu_build_ms > 0) {
            snprintf(buf, sizeof buf, ", build %.0f ms", st.gpu_build_ms);
            report += buf;
        }
        if (st.gpu_alloc_ms > 0) {
            snprintf(buf, sizeof buf, ", buffers made %.0f ms", st.gpu_alloc_ms);
            report += buf;
        }
        if (!import_error.empty()) report += "; pool import failed: " + import_error;
        return dup(report + photo_report + hot_report);
    }
    snprintf(buf, sizeof buf,
             "ok: %d frames, reference %d; unpack %.0f ms, merge %.0f ms (align %.0f, %s %.0f), DNG %.0f ms",
             count, run.ref, t1 - t0 + run.unpack_ms, t2 - t1 - run.unpack_ms, st.align_ms, st.gpu ? "GPU" : "CPU",
             st.merge_ms, t3 - tp);
    report = buf;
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
    if (st.gpu && !st.gpu_error.empty()) report += "; full GPU pipeline failed: " + st.gpu_error;
    return dup(report + photo_report + hot_report);
}
