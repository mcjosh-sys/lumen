// lumen-cli: runs lumen_core from Termux, on the same sources as the app's liblumen.so.
//   lumen-cli probe
//   lumen-cli bench [width height [iters]]     (default 4000 3000 10: the main camera's RAW size)
//   lumen-cli pool [count bytes [dir]]          (default 8 15000000 $TMPDIR: 8 RAW10 frames)
//   lumen-cli info <burst.lbf>                  burst summary (docs/lbf.md)
//   lumen-cli render <burst.lbf> <frame> <out.png> [render options]
//   lumen-cli merge <burst.lbf> <out-prefix> [--ref i] [--frames n] [--c x] [--threads t] [--cpu] [--hal-noise]
//                   [hot options] [render options]
//       align and merge (roadmap 4.1); writes <out-prefix>-merged.png and <out-prefix>-ref.png
//   lumen-cli dng <burst.lbf> <out.dng> [--frames n] [--ref i] [--c x] [--threads t] [--cpu] [--hal-noise]
//                 [hot options] [--single i]
//       merged DNG (or one frame, --single, -1 = newest) like the app's Merge mode
//   lumen-cli photo <burst.lbf> <out.jpg> [--frames n] [--ref i] [--single i] [--cpu] [--hal-noise] [hot options]
//                   [--ev s] [--key k] [--shadows c] [--highlight h] [--sat s] [--sharpen a] [--quality q]
//                   [--no-rotate]
//       Lumen's rendered photo (native/src/photo.h) of the merge (or one frame, --single), as Merge
//       mode saves it; --key fixes the display level of the scene's key (0..255) instead of
//       following the scene's brightness
//   lumen-cli mergecheck <burst.lbf> [--frames n] [--ref i] [--c x] [--threads t] [--runs r] [--pool[-gpu]]
//                        [--no-cpu] [--plain] [--hal-noise] [hot options]
//       the GPU pipeline against the CPU merge: timings, reference, offsets, hot pixels found and
//       output difference; --pool: the GPU reads the frames from AHardwareBuffers like the app's
//       pool (CPU-only usage; --pool-gpu with GPU usage), imported without a copy; --no-cpu: only
//       the GPU runs, timed; --plain: the merge kernel without statistics, as the app runs it
//       (nothing to compare)
//   lumen-cli hot <dir> <burst.lbf>...
//       learns hot pixels from bursts into the camera's list in dir, as the app's merges do
//   lumen-cli noise [--temporal] [--max f] [--bins] <burst.lbf>...
//       measures the sensor noise (native/src/noise.h): per 2x2 position var = a * level + b in raw
//       units up to f of the range (default 0.6), from single frames or, --temporal, over time (a
//       still burst), against the HAL's noise profile and Lumen's calibration
//   lumen-cli ae [--all] [--key k] [--spot x,y,sigma] <burst.lbf>...
//       Lumen's auto exposure (native/src/ae.h) on the newest frame (--all: every frame): the meter,
//       Lumen's exposure, ISO and boost for it (targets without smoothing; --key: the output key;
//       --spot: meter around x,y with spread sigma, fractions of the frame, as after a tap)
//       against the HAL's, and the output and RAW exposure differences in EV
// The merge runs entirely on the GPU (OpenCL) when it is available; --cpu forces the CPU version.
// --hal-noise: the merge and the DNG's NoiseProfile use the HAL's noise profile even where Lumen
//   has a noise calibration (native/src/noise.h).
// Hot options (native/src/hot.h): the merge replaces the hot pixels the burst shows if the camera
//   moved; --hot <dir> also those of the camera's list in dir, which merge and dng then update (the
//   app keeps it in files/calibration); --no-hot replaces none.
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

#include "ae.h"
#include "lbf.h"
#include "lumen_core.h"
#include "dng.h"
#include "hot.h"
#include "merge.h"
#include "merge_cl.h"
#include "merge_job.h"
#include "noise.h"
#include "photo.h"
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
            "                 [--hal-noise] [--hot dir | --no-hot] [render options]\n"
            "       lumen-cli dng <burst.lbf> <out.dng> [--frames n] [--ref i] [--c x] [--threads t] [--cpu]\n"
            "                 [--hal-noise] [--hot dir | --no-hot] [--single i]\n"
            "       lumen-cli photo <burst.lbf> <out.jpg> [--frames n] [--ref i] [--single i] [--cpu] [--hal-noise]\n"
            "                 [--hot dir | --no-hot] [--ev s] [--key k] [--shadows c] [--highlight h] [--sat s]\n"
            "                 [--sharpen a] [--quality q] [--no-rotate]\n"
            "       lumen-cli mergecheck <burst.lbf> [--frames n] [--ref i] [--c x] [--threads t] [--runs r]"
            " [--pool | --pool-gpu] [--no-cpu] [--plain] [--hal-noise] [--hot dir | --no-hot]\n"
            "       lumen-cli hot <dir> <burst.lbf>...\n"
            "       lumen-cli noise [--temporal] [--max f] [--bins] <burst.lbf>...\n"
            "       lumen-cli ae [--all] [--key k] [--spot x,y,sigma] <burst.lbf>...\n");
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

// Hot-pixel options: --hot <dir> (the camera's list there) and --no-hot.
struct HotOptions {
    const char* dir = nullptr;
    bool off = false;
    HotStore store;
    std::string path;
    std::vector<int32_t> listed;
};

// Takes argv[*i] (and its value) if it is a hot option.
static bool hot_option(int argc, char** argv, int* i, HotOptions* h) {
    if (!strcmp(argv[*i], "--no-hot")) h->off = true;
    else if (!strcmp(argv[*i], "--hot") && *i + 1 < argc) h->dir = argv[++*i];
    else return false;
    return true;
}

// Sets mp's hot-pixel fields for frames first .. first + n - 1, loading the list; false if it
// can't be read.
static bool hot_setup(const Burst& b, int first, int n, HotOptions* h, MergeParams* mp) {
    if (h->off) return true;
    if (h->dir) {
        std::string err;
        h->path = hot_store_path(h->dir, b);
        if (!h->store.load(h->path, b.width, b.height, &err)) {
            fprintf(stderr, "%s\n", err.c_str());
            return false;
        }
        h->listed = h->store.listed();
    }
    hot_params(b, first, n, h->listed, mp);
    return true;
}

// Prints what the merge did with hot pixels and, with learn and a list, updates it.
static void hot_report(const Burst& b, int first, int n, const MergeParams& mp, const MergeStats& st, HotOptions* h,
                       bool learn) {
    if (h->off) return;
    printf("  hot pixels: %zu listed, ", h->listed.size());
    if (mp.hot_find) printf("%zu found (image moved %.1f px)", st.hot_found.size(), burst_travel(b, first, n));
    else if (n < 4) printf("none sought (under 4 frames)");
    else printf("none sought (image moved %.1f px)", burst_travel(b, first, n));
    if (st.hot_ms > 0) printf(", %.0f ms on the CPU", st.hot_ms);
    if (learn && h->dir && mp.hot_find) {
        std::string err;
        h->store.learn(st.hot_found);
        if (h->store.save(h->path, &err)) printf("; %s now lists %zu", h->path.c_str(), h->store.listed().size());
        else printf("; %s", err.c_str());
    }
    printf("\n");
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
    printf("merged %d frames (%d..%d), reference %d, c %.1f, %s noise model: unpack %.0f ms, grey %.0f ms, align %.0f ms,"
           " merge %.0f ms on the %s\n",
           n, first, first + n - 1, run->ref, mp.temporal, run->noise_calibrated ? "calibrated" : "the HAL's",
           run->unpack_ms, st.gray_ms, st.align_ms, st.merge_ms,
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
    HotOptions hot;
    int frames_wanted = 0, single = 0;
    bool want_single = false;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--ref") && i + 1 < argc) mp.ref = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_wanted = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--c") && i + 1 < argc) mp.temporal = static_cast<float>(atof(argv[++i]));
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) mp.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--single") && i + 1 < argc) { single = atoi(argv[++i]); want_single = true; }
        else if (!strcmp(argv[i], "--cpu")) mp.gpu = false;
        else if (!strcmp(argv[i], "--hal-noise")) mp.hal_noise = true;
        else if (!hot_option(argc, argv, &i, &hot)) return usage();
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
        float s[4], no[4];
        if (!mp.hal_noise && noise_calibrated(b, b.frames[meta_frame], s, no)) o.noise_s = s[0], o.noise_o = no[0];
    } else {
        int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
        MergeRun run;
        if (!hot_setup(b, b.count - n, n, &hot, &mp) || !merge_burst(b, b.count - n, n, mp, &run)) return 1;
        hot_report(b, b.count - n, n, mp, run.stats, &hot, true);
        data = std::move(run.out);
        meta_frame = run.ref;
        o.frames_merged = n;
        o.noise_s = run.noise_s[0];
        o.noise_o = run.noise_o[0];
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

// lumen-cli photo: the merge (or one frame) rendered to a JPEG by Lumen's photo pipeline.
static int cmd_photo(int argc, char** argv) {
    if (argc < 4) return usage();
    MergeParams mp;
    HotOptions hot;
    PhotoParams pp;
    pp.rotate = true;
    int frames_wanted = 0, single = 0, quality = 95;
    bool want_single = false;
    double key = 0;
    for (int i = 4; i < argc; i++) {
        const char* a = argv[i];
        bool more = i + 1 < argc;
        if (!strcmp(a, "--ref") && more) mp.ref = atoi(argv[++i]);
        else if (!strcmp(a, "--frames") && more) frames_wanted = atoi(argv[++i]);
        else if (!strcmp(a, "--single") && more) { single = atoi(argv[++i]); want_single = true; }
        else if (!strcmp(a, "--cpu")) mp.gpu = false;
        else if (!strcmp(a, "--hal-noise")) mp.hal_noise = true;
        else if (!strcmp(a, "--ev") && more) pp.ev = atof(argv[++i]);
        else if (!strcmp(a, "--key") && more) key = atof(argv[++i]);
        else if (!strcmp(a, "--shadows") && more) pp.shadows = atof(argv[++i]);
        else if (!strcmp(a, "--highlight") && more) pp.highlight = atof(argv[++i]);
        else if (!strcmp(a, "--sat") && more) pp.saturation = atof(argv[++i]);
        else if (!strcmp(a, "--sharpen") && more) pp.sharpen = atof(argv[++i]);
        else if (!strcmp(a, "--quality") && more) quality = atoi(argv[++i]);
        else if (!strcmp(a, "--no-rotate")) pp.rotate = false;
        else if (!hot_option(argc, argv, &i, &hot)) return usage();
    }
    if (key > 0) pp.level_dark = pp.level_mid = pp.level_bright = key;
    Burst b;
    if (!load(argv[2], &b)) return 1;
    std::vector<float> data;
    int meta_frame;
    if (want_single) {
        meta_frame = single < 0 ? single + b.count : single;
        if (meta_frame < 0 || meta_frame >= b.count) return usage();
        data = frame_float(b, meta_frame);
    } else {
        int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
        MergeRun run;
        if (!hot_setup(b, b.count - n, n, &hot, &mp) || !merge_burst(b, b.count - n, n, mp, &run)) return 1;
        hot_report(b, b.count - n, n, mp, run.stats, &hot, false);
        data = std::move(run.out);
        meta_frame = run.ref;
        pp.frames = n;
        pp.noise_s = run.noise_s[0];
        pp.noise_o = run.noise_o[0];
    }
    Rgb8 img;
    PhotoInfo inf;
    double t0 = now_ms();
    if (!render_photo(b, b.frames[meta_frame], data.data(), pp, &img, &inf)) {
        fprintf(stderr, "render failed\n");
        return 1;
    }
    double t1 = now_ms();
    std::string err;
    if (!write_jpeg(argv[3], img, quality, pp.rotate ? 0 : b.orientation, &err)) {
        fprintf(stderr, "%s: %s\n", argv[3], err.c_str());
        return 1;
    }
    double t2 = now_ms();
    printf("%s: %dx%d from frame %d; key %.4f, scene %.2e, SNR %.1f, display key %.3f, gain %+.2f EV, brightest base"
           " %+.2f EV, compression %.2f, chroma radius %d, sharpen %.2f; %.0f ms (stats %.0f, grid %.0f, render %.0f),"
           " JPEG %.0f ms\n",
           argv[3], img.w, img.h, meta_frame, inf.key, inf.scene, inf.snr, inf.display_key, inf.gain_ev, inf.base_hi,
           inf.compression, inf.chroma_radius, inf.sharpen, t1 - t0, inf.stats_ms, inf.grid_ms, inf.render_ms, t2 - t1);
    return 0;
}

static int cmd_merge(int argc, char** argv) {
    if (argc < 4) return usage();
    MergeParams mp;
    mp.stats = true;
    HotOptions hot;
    int frames_wanted = 0;
    std::vector<char*> rest = {argv[0], argv[1], argv[2], argv[3], argv[3]};
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--ref") && i + 1 < argc) mp.ref = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_wanted = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--c") && i + 1 < argc) mp.temporal = static_cast<float>(atof(argv[++i]));
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) mp.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu")) mp.gpu = false;
        else if (!strcmp(argv[i], "--hal-noise")) mp.hal_noise = true;
        else if (!hot_option(argc, argv, &i, &hot)) rest.push_back(argv[i]);
    }
    RenderOptions o;
    if (!render_options(static_cast<int>(rest.size()), rest.data(), 5, &o)) return usage();
    Burst b;
    if (!load(argv[2], &b)) return 1;
    int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
    int first = b.count - n;   // the newest n frames
    MergeRun run;
    if (!hot_setup(b, first, n, &hot, &mp) || !merge_burst(b, first, n, mp, &run)) return 1;
    hot_report(b, first, n, mp, run.stats, &hot, true);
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
    HotOptions hot;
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
        else if (!strcmp(argv[i], "--hal-noise")) mp.hal_noise = true;
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) mp.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--runs") && i + 1 < argc) runs = std::max(1, atoi(argv[++i]));
        else if (!hot_option(argc, argv, &i, &hot)) return usage();
    }
    Burst b;
    if (!load(argv[2], &b)) return 1;
    int n = frames_wanted > 0 ? std::min(frames_wanted, b.count) : b.count;
    int first = b.count - n;
    if (!hot_setup(b, first, n, &hot, &mp)) return 1;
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
        hot_report(b, first, n, mp, cpu.stats, &hot, false);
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
        if (r == 0) hot_report(b, first, n, mp, gpu.stats, &hot, false);
    }
    if (!cpu_too || !mp.stats) return 0;   // --plain keeps no offsets to compare
    bool ok = true;
    if (gpu.ref != cpu.ref) {
        printf("reference: MISMATCH, CPU %d, GPU %d (the rest compares different merges)\n", cpu.ref, gpu.ref);
        ok = false;
    }
    // Hot pixels found, exactly.
    if (cpu.stats.hot_found != gpu.stats.hot_found) {
        printf("hot pixels found: MISMATCH, CPU %zu, GPU %zu\n", cpu.stats.hot_found.size(), gpu.stats.hot_found.size());
        ok = false;
    } else if (mp.hot_find) {
        printf("hot pixels found: the same %zu\n", cpu.stats.hot_found.size());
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

// lumen-cli hot <dir> <burst.lbf>...: what each burst shows, learned into the camera's list in dir
// as the app's merges do (all of a burst's frames).
static int cmd_hot(int argc, char** argv) {
    if (argc < 4) return usage();
    for (int a = 3; a < argc; a++) {
        Burst b;
        if (!load(argv[a], &b)) return 1;
        HotOptions h;
        h.dir = argv[2];
        MergeParams mp;
        if (!hot_setup(b, 0, b.count, &h, &mp)) return 1;
        const char* base = strrchr(argv[a], '/');
        printf("%s: %d frames, ISO %d, %.1f ms, image moved %.1f px: ", base ? base + 1 : argv[a], b.count,
               b.frames[0].iso, b.frames[0].exposure_ns / 1e6, burst_travel(b, 0, b.count));
        if (!mp.hot_find) {
            printf("none sought (%s); %zu listed\n", b.count < 4 ? "under 4 frames" : "too little", h.listed.size());
            continue;
        }
        const size_t npx = static_cast<size_t>(b.width) * b.height;
        std::vector<std::vector<uint16_t>> raw(b.count, std::vector<uint16_t>(npx));
        std::vector<const uint16_t*> fp(b.count);
        for (int k = 0; k < b.count; k++) {
            unpack_frame(b, k, raw[k].data());
            fp[k] = raw[k].data();
        }
        const double t0 = now_ms();
        const std::vector<int32_t> found = hot_find(fp.data(), b.count, b.width, b.height, mp.hot_threshold, 0);
        const double ms = now_ms() - t0;
        size_t known = 0;
        for (int32_t k : found) known += std::binary_search(h.listed.begin(), h.listed.end(), k);
        h.store.learn(found);
        std::string err;
        if (!h.store.save(h.path, &err)) {
            fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        printf("%zu found above %d (%zu listed already) in %.0f ms; the list now has %zu of %zu pixels seen\n",
               found.size(), mp.hot_threshold, known, ms, h.store.listed().size(), h.store.size());
    }
    return 0;
}

static int cmd_noise(int argc, char** argv) {
    bool temporal = false, show_bins = false;
    double max_frac = 0.6;
    std::vector<const char*> files;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--temporal")) temporal = true;
        else if (!strcmp(argv[i], "--bins")) show_bins = true;
        else if (!strcmp(argv[i], "--max") && i + 1 < argc) max_frac = atof(argv[++i]);
        else if (argv[i][0] == '-') return usage();
        else files.push_back(argv[i]);
    }
    if (files.empty()) return usage();
    for (const char* path : files) {
        Burst b;
        if (!load(path, &b)) return 1;
        // The newest frame with a capture result: bursts of long exposures can lack the oldest.
        int mi = -1;
        for (int z = b.count - 1; z >= 0 && mi < 0; z--) {
            if (b.frames[z].iso > 0) mi = z;
        }
        if (mi < 0) {
            fprintf(stderr, "%s: no frame has a capture result\n", path);
            return 1;
        }
        const FrameMeta& m = b.frames[mi];
        NoiseBins nb(m.white - m.black[0]);
        const size_t npx = static_cast<size_t>(b.width) * b.height;
        const double t0 = now_ms();
        if (temporal) {
            std::vector<std::vector<uint16_t>> raw(b.count, std::vector<uint16_t>(npx));
            std::vector<const uint16_t*> fp(b.count);
            for (int k = 0; k < b.count; k++) {
                unpack_frame(b, k, raw[k].data());
                fp[k] = raw[k].data();
            }
            noise_add_temporal(fp.data(), b.count, b.width, b.height, m.black, &nb);
        } else {
            std::vector<uint16_t> raw(npx);
            for (int k = 0; k < b.count; k++) {
                unpack_frame(b, k, raw.data());
                noise_add_frame(raw.data(), b.width, b.height, m.black, &nb);
            }
        }
        float cs[4], co[4];
        const bool cal = noise_calibrated(b, m, cs, co);
        const char* base = strrchr(path, '/');
        printf("%s: %d frames, ISO %d, %.1f ms, %s in %.0f ms (HAL and calibration as multiples of it)\n",
               base ? base + 1 : path, b.count, m.iso, m.exposure_ns / 1e6,
               temporal ? "variance over time" : "single-frame estimate", now_ms() - t0);
        for (int p = 0; p < 4; p++) {
            const double r = std::max(1.f, m.white - m.black[p]);
            const NoiseLine l = noise_fit(nb, p, max_frac * r);
            printf("  (%d,%d) %c: var = %.4f * level + %.3f (S %.3g O %.3g; %d bins, rms %.1f%%, worst %+.1f%%) | HAL x%.2f, x%.2f",
                   p & 1, p >> 1, "RGB"[b.colour(p & 1, p >> 1)], l.a, l.b, l.a / r, l.b / (r * r), l.bins,
                   100 * l.rms, 100 * l.worst, m.noise_s[p] * r / l.a, m.noise_o[p] * r * r / l.b);
            if (cal) printf(" | calibration x%.2f, x%.2f", cs[p] * r / l.a, co[p] * r * r / l.b);
            printf("\n");
            if (!show_bins) continue;
            for (int i = 0; i < nb.bins(); i++) {
                if (nb.n[p][i] < 2000) continue;
                const double x = nb.level[p][i] / nb.n[p][i], y = nb.var[p][i] / nb.n[p][i];
                printf("      level %7.1f  n %9.0f  var %8.2f  line %8.2f\n", x, nb.n[p][i], y, l.a * x + l.b);
            }
        }
        fflush(stdout);
    }
    return 0;
}

// Lumen's auto exposure (native/src/ae.h) on recorded frames: the meter, and Lumen's choice for
// each frame (targets without smoothing) against what the HAL's AE did.
static int cmd_ae(int argc, char** argv) {
    bool all = false;
    double cx = 0.5, cy = 0.5, sigma = 0.2;
    AeParams p;
    std::vector<const char*> files;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--all")) all = true;
        else if (!strcmp(argv[i], "--key") && i + 1 < argc) p.key = atof(argv[++i]);
        else if (!strcmp(argv[i], "--spot") && i + 1 < argc) {
            if (sscanf(argv[++i], "%lf,%lf,%lf", &cx, &cy, &sigma) != 3 || sigma <= 0) return usage();
        }
        else if (argv[i][0] == '-') return usage();
        else files.push_back(argv[i]);
    }
    if (files.empty()) return usage();
    printf("%-24s %2s | HAL %5s %4s %5s | %6s %5s %5s %5s | %8s | Lumen %5s %4s %5s    | out  raw EV | ms\n",
           "burst", "f", "ms", "ISO", "boost", "key", "p99", "p99.9", "clip%", "scene", "ms", "ISO", "boost");
    for (const char* path : files) {
        Burst b;
        if (!load(path, &b)) return 1;
        if (!b.raw10) {
            fprintf(stderr, "%s: not RAW10\n", path);
            return 1;
        }
        const Json& c = b.manifest["characteristics"];
        const char* base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (!strncmp(base, "burst_", 6)) base += 6;
        for (int z = all ? 0 : b.count - 1; z < b.count; z++) {
            int k = z;
            if (!all) while (k > 0 && b.frames[k].iso == 0) k--;
            const FrameMeta& m = b.frames[k];
            if (m.iso == 0) continue;
            AeSensor s;
            s.width = b.width;
            s.height = b.height;
            s.cfa = b.cfa;
            memcpy(s.black, m.black, sizeof s.black);
            s.white = m.white;
            s.iso_min = static_cast<int>(c["android.sensor.info.sensitivityRange"][size_t{0}].integer(50));
            s.iso_max = static_cast<int>(c["android.sensor.maxAnalogSensitivity"].integer(2000));
            s.exposure_min_s = c["android.sensor.info.exposureTimeRange"][size_t{0}].num(1e5) / 1e9;
            // Timed on a copy (best of 3), as the app meters frames in memory.
            std::vector<uint8_t> frame(b.frame(k), b.frame(k) + b.frame_bytes);
            AeStats st;
            double ms = 1e9;
            for (int run = 0; run < 3; run++) {
                const double t0 = now_ms();
                ae_meter_raw10(frame.data(), b.row_stride, s, cx, cy, sigma, &st);
                ms = std::min(ms, now_ms() - t0);
            }
            // The app's path: the metered rows copied out, then metered. It must agree exactly.
            std::vector<uint8_t> staged(ae_stage_bytes(s));
            ae_stage_raw10(frame.data(), b.row_stride, s, staged.data());
            AeStats ss;
            ae_meter_staged(staged.data(), s, cx, cy, sigma, &ss);
            if (ss.key != st.key || ss.p99 != st.p99 || ss.p999 != st.p999 || ss.clipped != st.clipped) {
                fprintf(stderr, "%s frame %d: the staged meter differs (key %.6f against %.6f)\n", path, k, ss.key,
                        st.key);
                return 1;
            }
            AeFrame f;
            f.exposure_s = m.exposure_ns / 1e9;
            f.iso = m.iso;
            f.boost = m.boost;
            const int flicker = static_cast<int>(
                    b.manifest["frames"][static_cast<size_t>(k)]["result"]["android.statistics.sceneFlicker"].integer(0));
            f.flicker_hz = flicker == 1 ? 50 : flicker == 2 ? 60 : 0;
            AeDecision d;
            if (!ae_target(p, s, st, f, 0, &d)) continue;
            ae_split(p, s, d.e_out, d.e_raw, f.flicker_hz, &d);
            const double hal_raw = f.exposure_s * std::min(m.iso, s.iso_max), hal_out = f.exposure_s * m.iso * m.boost / 100.0;
            const double raw = d.exposure_ns / 1e9 * d.iso, out = raw * d.boost / 100.0;
            printf("%-24.24s %2d | %9.2f %4d %5.2f | %.4f %5.3f %5.3f %5.2f | %8.3g | %11.2f %4d %5.2f %c%c | %+4.1f %+4.1f | %.2f\n",
                   base, k, m.exposure_ns / 1e6, m.iso, m.boost / 100.0, st.key, st.p99, st.p999, st.clipped * 100,
                   d.scene, d.exposure_ns / 1e6, d.iso, d.boost / 100.0, d.highlights ? 'h' : ' ',
                   d.clipped ? 'c' : ' ', log2(out / hal_out), log2(raw / hal_raw), ms);
            if (!all) break;
        }
        fflush(stdout);
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    merge_gpu_cache(getenv("LUMEN_CL_CACHE"));
    if (!strcmp(argv[1], "info")) return argc == 3 ? cmd_info(argv[2]) : usage();
    if (!strcmp(argv[1], "render")) return cmd_render(argc, argv);
    if (!strcmp(argv[1], "merge")) return cmd_merge(argc, argv);
    if (!strcmp(argv[1], "dng")) return cmd_dng(argc, argv);
    if (!strcmp(argv[1], "photo")) return cmd_photo(argc, argv);
    if (!strcmp(argv[1], "mergecheck")) return cmd_mergecheck(argc, argv);
    if (!strcmp(argv[1], "hot")) return cmd_hot(argc, argv);
    if (!strcmp(argv[1], "noise")) return cmd_noise(argc, argv);
    if (!strcmp(argv[1], "ae")) return cmd_ae(argc, argv);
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
