// lumen-cli: runs lumen_core from Termux, on the same sources as the app's liblumen.so.
//   lumen-cli probe
//   lumen-cli bench [width height [iters]]     (default 4000 3000 10: the main camera's RAW size)
//   lumen-cli pool [count bytes [dir]]          (default 8 15000000 $TMPDIR: 8 RAW10 frames)
//   lumen-cli info <burst.lbf>                  burst summary (docs/lbf.md)
//   lumen-cli render <burst.lbf> <frame> <out.png> [render options]
//   lumen-cli merge <burst.lbf> <out-prefix> [--ref i] [--frames n] [--c x] [--threads t] [--cpu] [render options]
//       align and merge (roadmap 4.1); writes <out-prefix>-merged.png and <out-prefix>-ref.png
//   lumen-cli dng <burst.lbf> <out.dng> [--frames n] [--ref i] [--c x] [--threads t] [--cpu] [--single i]
//       merged DNG (or one frame, --single, -1 = newest) like the app's Merge mode
//   lumen-cli mergecheck <burst.lbf> [--frames n] [--ref i] [--c x] [--threads t] [--runs r] [--pool[-gpu]]
//                        [--no-cpu] [--plain]
//       the GPU pipeline against the CPU merge: timings, reference, offsets and output difference;
//       --pool: the GPU reads the frames from AHardwareBuffers like the app's pool (CPU-only usage;
//       --pool-gpu with GPU usage), imported without a copy; --no-cpu: only the GPU runs, timed;
//       --plain: the merge kernel without statistics, as the app runs it (nothing to compare)
// The merge runs entirely on the GPU (OpenCL) when it is available; --cpu forces the CPU version.
// LUMEN_CL_CACHE=<dir> keeps the compiled GPU kernels there between runs; LUMEN_CL_PROFILE=1 prints
// each GPU kernel's time to stderr.
// Render options: --full (bilinear, full resolution; default 2x2 half resolution),
//   --crop x,y,w,h (sensor pixels), --ev <stops>, --no-boost, --no-rotate, --no-shading.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "lbf.h"
#include "lumen_core.h"
#include "dng.h"
#include "merge.h"
#include "merge_cl.h"
#include "merge_job.h"
#include "pool.h"
#include "preview.h"

using namespace lumen;

static int usage() {
    fprintf(stderr,
            "usage: lumen-cli probe | bench [width height [iters]] | pool [count bytes [dir]]\n"
            "       lumen-cli info <burst.lbf>\n"
            "       lumen-cli render <burst.lbf> <frame> <out.png> [--full] [--crop x,y,w,h] [--ev s]\n"
            "                 [--no-boost] [--no-rotate] [--no-shading]\n"
            "       lumen-cli merge <burst.lbf> <out-prefix> [--ref i] [--frames n] [--c x] [--threads t] [--cpu]\n"
            "                 [render options]\n"
            "       lumen-cli dng <burst.lbf> <out.dng> [--frames n] [--ref i] [--c x] [--threads t] [--cpu]\n"
            "                 [--single i]\n"
            "       lumen-cli mergecheck <burst.lbf> [--frames n] [--ref i] [--c x] [--threads t] [--runs r]"
            " [--pool | --pool-gpu] [--no-cpu] [--plain]\n");
    return 2;
}

// Parses render options from argv[first..]; false on an unknown option.
static bool render_options(int argc, char** argv, int first, RenderOptions* o) {
    for (int i = first; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--full")) o->half = false;
        else if (!strcmp(a, "--no-boost")) o->apply_boost = false;
        else if (!strcmp(a, "--no-rotate")) o->rotate = false;
        else if (!strcmp(a, "--no-shading")) o->shading = false;
        else if (!strcmp(a, "--ev") && i + 1 < argc) o->ev = atof(argv[++i]);
        else if (!strcmp(a, "--crop") && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d,%d,%d", &o->crop_x, &o->crop_y, &o->crop_w, &o->crop_h) != 4) return false;
        } else {
            return false;
        }
    }
    return true;
}

static bool load(const char* path, Burst* b) {
    std::string err;
    if (!open_burst(path, b, &err)) {
        fprintf(stderr, "%s: %s\n", path, err.c_str());
        return false;
    }
    return true;
}

static int cmd_info(const char* path) {
    Burst b;
    if (!load(path, &b)) return 1;
    const Json& j = b.manifest;
    static const char* kCfa[] = {"RGGB", "GRBG", "GBRG", "BGGR"};
    printf("%s\n", path);
    printf("  %s, %s %s, camera %s\n", j["app"].str().c_str(), j["device"]["manufacturer"].str().c_str(),
           j["device"]["model"].str().c_str(), j["camera_id"].str().c_str());
    printf("  %d frames %s %dx%d, row stride %d, CFA %s, orientation %d\n", b.count, b.raw10 ? "RAW10" : "RAW16",
           b.width, b.height, b.row_stride, kCfa[b.cfa], b.orientation);
    for (int i = 0; i < b.count; i++) {
        const FrameMeta& m = b.frames[i];
        double gap = i > 0 ? (m.timestamp - b.frames[i - 1].timestamp) / 1e6 : 0;
        printf("  %d: t %+8.1f ms (gap %5.1f)  exp %6.2f ms  ISO %4d x boost %3d  black %.0f/%.0f/%.0f/%.0f  white %.0f  "
               "wb %.2f/%.2f/%.2f/%.2f  noise S %.3g O %.3g\n",
               i, (m.timestamp - b.shutter_ns) / 1e6, gap, m.exposure_ns / 1e6, m.iso, m.boost, m.black[0], m.black[1],
               m.black[2], m.black[3], m.white, m.wb[0], m.wb[1], m.wb[2], m.wb[3], m.noise_s[0], m.noise_o[0]);
    }
    const FrameMeta& r = b.frames[b.count - 1];
    printf("  ccm (newest) %.3f %.3f %.3f / %.3f %.3f %.3f / %.3f %.3f %.3f, skew %.2f ms\n", r.ccm[0], r.ccm[1],
           r.ccm[2], r.ccm[3], r.ccm[4], r.ccm[5], r.ccm[6], r.ccm[7], r.ccm[8], r.skew_ns / 1e6);
    if (!b.gyro.empty()) {
        double span = (b.gyro.back().t - b.gyro.front().t) / 1e9;
        double mean = 0, peak = 0;
        for (const GyroSample& g : b.gyro) {
            double w = sqrt(g.x * g.x + g.y * g.y + g.z * g.z);
            mean += w;
            peak = std::max(peak, w);
        }
        mean /= b.gyro.size();
        printf("  gyro %s: %zu samples over %.2f s (%.0f Hz), |w| mean %.3f peak %.3f rad/s\n",
               j["gyro"]["sensor"].str().c_str(), b.gyro.size(), span, span > 0 ? (b.gyro.size() - 1) / span : 0, mean,
               peak);
    } else {
        printf("  no gyro samples\n");
    }
    const Json& omitted = j["frames"][static_cast<size_t>(0)]["result"]["omitted_keys"];
    printf("  result keys: %zu (%zu omitted), characteristics keys: %zu\n",
           j["frames"][static_cast<size_t>(0)]["result"].size(), omitted.size(), j["characteristics"].size());
    return 0;
}

// Frame i, unpacked and black-subtracted, as floats.
static std::vector<float> frame_float(const Burst& b, int i) {
    size_t n = static_cast<size_t>(b.width) * b.height;
    std::vector<uint16_t> raw(n);
    unpack_frame(b, i, raw.data());
    std::vector<float> out(n);
    const FrameMeta& m = b.frames[i];
    for (int y = 0; y < b.height; y++) {
        for (int x = 0; x < b.width; x++) {
            size_t k = static_cast<size_t>(y) * b.width + x;
            out[k] = raw[k] - m.black[(x & 1) + 2 * (y & 1)];
        }
    }
    return out;
}

static int cmd_render(int argc, char** argv) {
    if (argc < 5) return usage();
    RenderOptions o;
    if (!render_options(argc, argv, 5, &o)) return usage();
    Burst b;
    if (!load(argv[2], &b)) return 1;
    int i = atoi(argv[3]);
    if (i < 0) i += b.count;
    if (i < 0 || i >= b.count) {
        fprintf(stderr, "frame %s out of range (0..%d)\n", argv[3], b.count - 1);
        return 1;
    }
    std::vector<float> f = frame_float(b, i);
    Rgb8 img = render(b, f.data(), b.frames[i], o);
    std::string err;
    if (!write_png(argv[4], img, &err)) {
        fprintf(stderr, "%s: %s\n", argv[4], err.c_str());
        return 1;
    }
    printf("%s: frame %d, %dx%d\n", argv[4], i, img.w, img.h);
    return 0;
}

// Robust noise estimate on one green plane: MAD of differences between same-colour neighbours two
// pixels apart, as a standard deviation of one sample. Texture adds to it, so compare like regions.
static double green_noise(const Burst& b, const float* bayer, const RenderOptions& o) {
    int x0 = 0, y0 = 0, w = b.width, h = b.height;
    if (o.crop_w > 0 && o.crop_h > 0) {
        x0 = o.crop_x & ~1;
        y0 = o.crop_y & ~1;
        w = std::min(o.crop_w, b.width - x0);
        h = std::min(o.crop_h, b.height - y0);
    }
    int gx = b.colour(0, 0) == 1 ? 0 : 1;   // a green position in row parity 0
    std::vector<float> d;
    for (int y = y0; y < y0 + h; y += 2) {
        const float* r = bayer + static_cast<size_t>(y) * b.width;
        for (int x = x0 + gx; x + 2 < x0 + w; x += 2) d.push_back(r[x] - r[x + 2]);
    }
    if (d.empty()) return 0;
    std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
    float med = d[d.size() / 2];
    for (float& v : d) v = fabsf(v - med);
    std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
    return 1.4826 * d[d.size() / 2] / sqrt(2.0);
}

static void print_gpu(const MergeStats& st) {
    if (st.gpu_align) {
        printf("  GPU: %s %.0f ms, unpack + pyramid %.0f ms, align %.0f ms (kernels %.1f ms), merge kernels %.1f ms,"
               " read back %.0f ms",
               st.gpu_import ? "import" : "upload", st.gpu_upload_ms, st.gray_ms, st.align_ms, st.gpu_align_ms,
               st.gpu_kernel_ms, st.gpu_read_ms);
        if (st.gpu_alloc_ms > 0) printf(", buffers made in %.0f ms", st.gpu_alloc_ms);
        if (st.gpu_build_ms > 0) printf(", program build %.0f ms (first use; %s)", st.gpu_build_ms, st.gpu_info.c_str());
        printf("\n");
    } else if (st.gpu) {
        printf("  GPU: upload %.0f ms, kernels %.1f ms, read back %.0f ms", st.gpu_upload_ms, st.gpu_kernel_ms,
               st.gpu_read_ms);
        if (st.gpu_build_ms > 0) printf(", program build %.0f ms (first use; %s)", st.gpu_build_ms, st.gpu_info.c_str());
        printf("\n");
        if (!st.gpu_error.empty()) printf("  full GPU pipeline failed, aligned on the CPU: %s\n", st.gpu_error.c_str());
    } else if (!st.gpu_error.empty()) {
        printf("  GPU merge unavailable, ran on the CPU: %s\n", st.gpu_error.c_str());
    }
}

static double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// Frames first .. first + n - 1 as packed bytes.
static std::vector<const uint8_t*> packed_frames(const Burst& b, int first, int n) {
    std::vector<const uint8_t*> v(n);
    for (int k = 0; k < n; k++) v[k] = b.frame(first + k);
    return v;
}

// Merges frames first .. first + n - 1 from the packed bytes, printing the statistics.
static bool merge_burst(const Burst& b, int first, int n, const MergeParams& mp, MergeRun* run) {
    if (!merge_packed(b, packed_frames(b, first, n), first, mp, false, run)) {
        fprintf(stderr, "merge failed\n");
        return false;
    }
    const MergeStats& st = run->stats;
    printf("merged %d frames (%d..%d), reference %d, c %.1f: unpack %.0f ms, grey %.0f ms, align %.0f ms, merge %.0f ms"
           " on the %s\n",
           n, first, first + n - 1, run->ref, mp.temporal, run->unpack_ms, st.gray_ms, st.align_ms, st.merge_ms,
           st.gpu_align ? "GPU (all of it)" : st.gpu ? "GPU (merge only)" : "CPU");
    print_gpu(st);
    for (int k = 0; k < n; k++) {
        printf("  frame %d: scale %.3f, mean shift %.1f px", first + k, run->scale[k], st.mean_shift[k]);
        if (!st.rejected.empty()) printf(", mean Wiener weight %.3f", st.rejected[k]);
        printf("%s\n", first + k == run->ref ? " (reference)" : "");
    }
    return true;
}

// lumen-cli dng <burst.lbf> <out.dng> [--frames n] [--ref i] [--c x] [--threads t] [--single i]
static int cmd_dng(int argc, char** argv) {
    if (argc < 4) return usage();
    MergeParams mp;
    int frames_wanted = 0, single = 0;
    bool want_single = false;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--ref") && i + 1 < argc) mp.ref = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_wanted = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--c") && i + 1 < argc) mp.temporal = static_cast<float>(atof(argv[++i]));
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) mp.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--single") && i + 1 < argc) { single = atoi(argv[++i]); want_single = true; }
        else if (!strcmp(argv[i], "--cpu")) mp.gpu = false;
        else return usage();
    }
    Burst b;
    if (!load(argv[2], &b)) return 1;
    DngOptions o;
    std::vector<float> data;
    int meta_frame;
    if (want_single) {
        meta_frame = single < 0 ? single + b.count : single;
        if (meta_frame < 0 || meta_frame >= b.count) return usage();
        data = frame_float(b, meta_frame);
        o.software = "Lumen (single frame)";
    } else {
        int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
        MergeRun run;
        if (!merge_burst(b, b.count - n, n, mp, &run)) return 1;
        data = std::move(run.out);
        meta_frame = run.ref;
        o.frames_merged = n;
        o.software = "Lumen merge (" + std::to_string(n) + " frames)";
    }
    std::string err;
    if (!write_dng(argv[3], b, b.frames[meta_frame], data.data(), o, &err)) {
        fprintf(stderr, "%s: %s\n", argv[3], err.c_str());
        return 1;
    }
    printf("%s: %s, metadata from frame %d\n", argv[3], o.software.c_str(), meta_frame);
    return 0;
}

static int cmd_merge(int argc, char** argv) {
    if (argc < 4) return usage();
    MergeParams mp;
    mp.stats = true;
    int frames_wanted = 0;
    std::vector<char*> rest = {argv[0], argv[1], argv[2], argv[3], argv[3]};
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--ref") && i + 1 < argc) mp.ref = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_wanted = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--c") && i + 1 < argc) mp.temporal = static_cast<float>(atof(argv[++i]));
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) mp.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu")) mp.gpu = false;
        else rest.push_back(argv[i]);
    }
    RenderOptions o;
    if (!render_options(static_cast<int>(rest.size()), rest.data(), 5, &o)) return usage();
    Burst b;
    if (!load(argv[2], &b)) return 1;
    int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
    int first = b.count - n;   // the newest n frames
    MergeRun run;
    if (!merge_burst(b, first, n, mp, &run)) return 1;
    std::vector<float>& merged = run.out;
    std::vector<float> reff = frame_float(b, run.ref);
    double nr = green_noise(b, reff.data(), o), nm = green_noise(b, merged.data(), o);
    printf("  green noise (MAD of same-colour differences): reference %.2f DN, merged %.2f DN, ratio %.2f (sqrt(n) = %.2f)\n",
           nr, nm, nm > 0 ? nr / nm : 0, sqrt(static_cast<double>(n)));
    std::string err, prefix = argv[3];
    const FrameMeta& rm = b.frames[run.ref];
    Rgb8 a = render(b, merged.data(), rm, o), r = render(b, reff.data(), rm, o);
    if (!write_png((prefix + "-merged.png").c_str(), a, &err) || !write_png((prefix + "-ref.png").c_str(), r, &err)) {
        fprintf(stderr, "%s: %s\n", prefix.c_str(), err.c_str());
        return 1;
    }
    printf("  wrote %s-merged.png and %s-ref.png (%dx%d)\n", prefix.c_str(), prefix.c_str(), a.w, a.h);
    return 0;
}

// lumen-cli mergecheck: the same burst merged on the CPU (unpack, align, merge) and by the GPU
// pipeline from the packed frames: the time of each, whether the reference and every tile offset
// agree, and how far apart the outputs are. GPU runs after the first show the time without the
// program builds.
static int cmd_mergecheck(int argc, char** argv) {
    if (argc < 3) return usage();
    MergeParams mp;
    mp.stats = true;
    int frames_wanted = 0, runs = 3, pool_gpu = -1;
    bool cpu_too = true;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--no-cpu")) cpu_too = false;
        else if (!strcmp(argv[i], "--plain")) mp.stats = false;
        else if (!strcmp(argv[i], "--pool")) pool_gpu = 0;
        else if (!strcmp(argv[i], "--pool-gpu")) pool_gpu = 1;
        else if (!strcmp(argv[i], "--ref") && i + 1 < argc) mp.ref = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_wanted = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--c") && i + 1 < argc) mp.temporal = static_cast<float>(atof(argv[++i]));
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) mp.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--runs") && i + 1 < argc) runs = std::max(1, atoi(argv[++i]));
        else return usage();
    }
    Burst b;
    if (!load(argv[2], &b)) return 1;
    int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
    int first = b.count - n;
    size_t npx = static_cast<size_t>(b.width) * b.height;
    MergeRun cpu, gpu;
    if (cpu_too) {
        double t0 = now_ms();
        std::vector<std::vector<uint16_t>> raw(n, std::vector<uint16_t>(npx));
        for (int k = 0; k < n; k++) unpack_frame(b, first + k, raw[k].data());
        double unpack_ms = now_ms() - t0;
        mp.gpu = false;
        if (!merge_frames(b, raw, first, mp, &cpu)) return 1;
        printf("CPU: reference %d; unpack %.0f ms (one thread), grey %.0f ms, align %.0f ms, merge %.0f ms\n", cpu.ref,
               unpack_ms, cpu.stats.gray_ms, cpu.stats.align_ms, cpu.stats.merge_ms);
    }
    mp.gpu = true;
    const std::vector<const uint8_t*> packed = packed_frames(b, first, n);
    // With --pool, the frames in AHardwareBuffers as the app's ring copies them.
    std::unique_ptr<lumen_pool, void (*)(lumen_pool*)> pool(nullptr, lumen_pool_free);
    std::vector<AHardwareBuffer*> ahb;
    if (pool_gpu >= 0) {
        char perr[256];
        const size_t fb = static_cast<size_t>(b.row_stride) * b.height;
        pool.reset(lumen_pool_create(n, fb, pool_gpu, perr, sizeof perr));
        if (!pool) {
            fprintf(stderr, "pool: %s\n", perr);
            return 1;
        }
        for (int k = 0; k < n; k++) {
            if (lumen_pool_copy_in(pool.get(), k, packed[k], fb) != 0) {
                fprintf(stderr, "pool: copy into buffer %d failed\n", k);
                return 1;
            }
            ahb.push_back(pool_buffer(pool.get(), k));
        }
        printf("frames in a pool of %d AHardwareBuffers (%s usage), imported by the GPU\n", n,
               lumen_pool_gpu(pool.get()) ? "GPU" : "CPU-only");
    }
    for (int r = 0; r < runs; r++) {
        double t0 = now_ms();
        if (pool) {
            std::string err;
            if (!merge_ahb_gpu(b, ahb, first, mp, &gpu, &err)) {
                printf("GPU pipeline on the pool failed: %s\n", err.c_str());
                return 1;
            }
        } else if (!merge_packed(b, packed, first, mp, false, &gpu)) {
            return 1;
        }
        double total = now_ms() - t0;
        if (!gpu.stats.gpu_align) {
            printf("GPU pipeline unavailable: %s\n", gpu.stats.gpu_error.c_str());
            return 1;
        }
        printf("GPU run %d: reference %d, %.0f ms in all\n", r + 1, gpu.ref, total);
        print_gpu(gpu.stats);
    }
    if (!cpu_too || !mp.stats) return 0;   // --plain keeps no offsets to compare
    bool ok = true;
    if (gpu.ref != cpu.ref) {
        printf("reference: MISMATCH, CPU %d, GPU %d (the rest compares different merges)\n", cpu.ref, gpu.ref);
        ok = false;
    }
    // Tile offsets, exactly.
    const std::vector<int16_t>& oc = cpu.stats.offsets;
    const std::vector<int16_t>& og = gpu.stats.offsets;
    if (oc.size() != og.size() || oc.empty()) {
        printf("offsets: MISMATCH in size, CPU %zu, GPU %zu\n", oc.size(), og.size());
        ok = false;
    } else {
        size_t tiles = oc.size() / 2 / n, differ = 0, first_bad = 0;
        for (size_t t = 0; t < oc.size() / 2; t++) {
            if (oc[2 * t] != og[2 * t] || oc[2 * t + 1] != og[2 * t + 1]) {
                if (!differ) first_bad = t;
                differ++;
            }
        }
        if (differ) {
            size_t z = first_bad / tiles;
            printf("offsets: MISMATCH in %zu of %zu tiles; first frame %zu tile %zu: CPU (%d, %d), GPU (%d, %d)\n", differ,
                   oc.size() / 2, first + z, first_bad % tiles, oc[2 * first_bad], oc[2 * first_bad + 1],
                   og[2 * first_bad], og[2 * first_bad + 1]);
            ok = false;
        } else {
            printf("offsets: all %zu tiles identical (%d frames x %zu)\n", oc.size() / 2, n, tiles);
        }
    }
    // Differences in raw units (the output is black-subtracted raw values at the newest exposure).
    double max_abs = 0, sum2 = 0, sum_ref2 = 0;
    size_t max_at = 0, over_half = 0, over_tenth = 0;
    for (size_t i = 0; i < npx; i++) {
        double d = static_cast<double>(gpu.out[i]) - cpu.out[i];
        double ad = fabs(d);
        if (ad > max_abs) { max_abs = ad; max_at = i; }
        sum2 += d * d;
        sum_ref2 += static_cast<double>(cpu.out[i]) * cpu.out[i];
        over_half += ad > 0.5;
        over_tenth += ad > 0.1;
    }
    printf("difference GPU - CPU over %zu values: RMS %.3g DN (signal RMS %.1f DN), max %.3g DN at (%zu, %zu) "
           "where the CPU has %.2f\n",
           npx, sqrt(sum2 / npx), sqrt(sum_ref2 / npx), max_abs, max_at % b.width, max_at / b.width, cpu.out[max_at]);
    printf("  values off by more than 0.1 DN: %zu, more than 0.5 DN: %zu\n", over_tenth, over_half);
    printf("  mean shift and mean Wiener weight per frame, CPU / GPU:\n");
    for (int k = 0; k < n; k++) {
        printf("    frame %d: %.2f/%.2f px, %.4f/%.4f%s\n", first + k, cpu.stats.mean_shift[k], gpu.stats.mean_shift[k],
               cpu.stats.rejected[k], gpu.stats.rejected[k], first + k == cpu.ref ? " (reference)" : "");
    }
    // The DNG keeps value x 16, so 1/16 DN is one DNG code.
    ok = ok && max_abs < 0.5;
    printf("result: %s\n", ok ? "GPU matches the CPU (same reference and offsets, all values within 0.5 DN)" : "MISMATCH");
    return ok ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    merge_gpu_cache(getenv("LUMEN_CL_CACHE"));
    if (!strcmp(argv[1], "info")) return argc == 3 ? cmd_info(argv[2]) : usage();
    if (!strcmp(argv[1], "render")) return cmd_render(argc, argv);
    if (!strcmp(argv[1], "merge")) return cmd_merge(argc, argv);
    if (!strcmp(argv[1], "dng")) return cmd_dng(argc, argv);
    if (!strcmp(argv[1], "mergecheck")) return cmd_mergecheck(argc, argv);
    char* out = nullptr;
    if (!strcmp(argv[1], "probe")) {
        out = lumen_cl_probe();
    } else if (!strcmp(argv[1], "bench")) {
        int w = argc > 3 ? atoi(argv[2]) : 4000, h = argc > 3 ? atoi(argv[3]) : 3000;
        int iters = argc > 4 ? atoi(argv[4]) : 10;
        out = lumen_bin_bench(w, h, iters);
    } else if (!strcmp(argv[1], "pool")) {
        int count = argc > 3 ? atoi(argv[2]) : 8;
        long bytes = argc > 3 ? atol(argv[3]) : 15000000;
        const char* dir = argc > 4 ? argv[4] : getenv("TMPDIR");
        out = lumen_pool_bench(count, static_cast<size_t>(bytes), dir);
    } else {
        return usage();
    }
    fputs(out ? out : "out of memory\n", stdout);
    bool bad = !out || strstr(out, "MISMATCH") || strstr(out, "failed") || strstr(out, "not loadable");
    lumen_free(out);
    return bad ? 1 : 0;
}
