// lumen_core: Lumen's native image-processing core (roadmap 3.1/3.3).
// Plain C API so the same code serves the app (through JNI, liblumen.so) and lumen-cli.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUMEN_API __attribute__((visibility("default")))

// 2x2 box average of a 16-bit frame (e.g. a RAW16 Bayer mosaic, one value per photosite):
// out[y][x] = (in[2y][2x] + in[2y][2x+1] + in[2y+1][2x] + in[2y+1][2x+1] + 2) >> 2.
// w and h must be even; in_stride and out_stride are in pixels. Scalar reference and NEON
// versions give identical results.
LUMEN_API void lumen_bin2x2_u16_ref(const uint16_t* in, int w, int h, int in_stride,
                                    uint16_t* out, int out_stride);
LUMEN_API void lumen_bin2x2_u16(const uint16_t* in, int w, int h, int in_stride,
                                uint16_t* out, int out_stride);

// Reports. Each returns a malloc'd UTF-8 text the caller releases with lumen_free.
// lumen_cl_probe: the OpenCL platform and device (loaded with dlopen, so the library works on
// devices without OpenCL), the extensions Lumen relies on and whether a low-priority context
// can be made.
LUMEN_API char* lumen_cl_probe(void);
// lumen_bin_bench: 2x2 binning of a synthetic w x h frame (median of iters runs) on the CPU
// (scalar, NEON on 1 and 4 threads) and on the GPU (copy-in/copy-out and mapped buffers),
// with an exact comparison of every result against the scalar reference.
LUMEN_API char* lumen_bin_bench(int w, int h, int iters);
LUMEN_API void lumen_free(char* p);

// Frame pool: count AHardwareBuffers (BLOB, bytes each) for CPU reads and writes and, when gpu is
// set and the allocator allows, GPU data use (roadmap 3.6, experiment E23). GPU-usable buffers are
// uncached for the CPU (reads ~0.9 GB/s against ~7.7 GB/s), so ask for GPU use only when the GPU
// will read the frames. lumen_pool_create returns null and
// a reason in err on failure. copy_in and write return 0 or a negative errno/status; write creates
// path, writes the first bytes of the buffer and fsyncs it.
typedef struct lumen_pool lumen_pool;
LUMEN_API lumen_pool* lumen_pool_create(int count, size_t bytes, int gpu, char* err, size_t errlen);
LUMEN_API int lumen_pool_count(const lumen_pool* p);
LUMEN_API size_t lumen_pool_bytes(const lumen_pool* p);
LUMEN_API int lumen_pool_gpu(const lumen_pool* p);
LUMEN_API int lumen_pool_copy_in(lumen_pool* p, int index, const void* src, size_t bytes);
LUMEN_API int lumen_pool_write(lumen_pool* p, int index, const char* path, size_t bytes);
LUMEN_API void lumen_pool_free(lumen_pool* p);
// Writes pool buffers 0..count-1 (frame_bytes each) and the JSON manifest as an LBF file
// (docs/lbf.md) at path, through path.tmp, fsync and rename. 0 or a negative errno/status.
LUMEN_API int lumen_pool_write_lbf(lumen_pool* p, int count, const char* path, const char* manifest,
                                   size_t manifest_len, size_t frame_bytes);
// CPU read access to pool buffer index: a pointer valid until lumen_pool_unlock, or null.
LUMEN_API const void* lumen_pool_lock(lumen_pool* p, int index);
LUMEN_API void lumen_pool_unlock(lumen_pool* p, int index);
// Merges pool buffers 0..count-1 (the frames of an LBF manifest, oldest first) with Lumen's align
// and merge and writes the result as a DNG at path. Returns a malloc'd report starting with "ok:"
// or "error:" (release with lumen_free). threads 0 = all cores. The merge runs on the GPU (OpenCL)
// unless flags has LUMEN_MERGE_CPU, and falls back to the CPU if the GPU fails (the report says so).
// Hot pixels are replaced first: those the camera's list in hot_dir holds (null: no list), and
// those the burst shows if the camera moved, which the list then counts (native/src/hot.h).
// With jpeg_path (else null), Lumen's photo of the merge (native/src/photo.h) is written there
// first, as a JPEG with the manifest's orientation in EXIF. photo (or null) holds
// LUMEN_PHOTO_PARAMS values: the exposure compensation in stops, then the metering spot's centre
// x, y and spread (fractions of the frame). A failed photo leaves no file; the report says why
// ("photo error: ...") and the DNG is still written.
#define LUMEN_MERGE_CPU 1
#define LUMEN_PHOTO_PARAMS 4
LUMEN_API char* lumen_merge_dng(lumen_pool* p, int count, const char* manifest, size_t manifest_len,
                                const char* path, const char* software, int threads, int flags,
                                const char* hot_dir, const char* jpeg_path, const double* photo);
// Sets up OpenCL and builds the GPU merge and alignment kernels (~1 s, once per process), so the
// first merge does not pay for it. With cache_dir (else null), compiled kernels are kept there and
// later processes load them in a few ms. With sizes (else 0), also makes the GPU buffers for
// merging count frames of width x height (~330 MB for 8 of 12MP), kept between merges until
// lumen_merge_release. Returns a malloc'd report starting with "ok:" or "error:".
LUMEN_API char* lumen_merge_warmup(int width, int height, int count, const char* cache_dir);
// Frees the GPU merge's buffers; the next merge makes them again.
LUMEN_API void lumen_merge_release(void);
// The capture result keys lumen_merge_dng reads from a manifest, one per line (a static string).
LUMEN_API const char* lumen_merge_result_keys(void);
// lumen_pool_bench: for a pool with GPU use and one without, allocate it, copy a synthetic frame
// into every buffer, read every buffer back and, when dir is not null, write the pool to files in
// dir (deleted afterwards), timing each step.
LUMEN_API char* lumen_pool_bench(int count, size_t bytes, const char* dir);

// Lumen's auto exposure for the RAW ring (native/src/ae.h). lumen_ae_create takes the frame size,
// the CFA arrangement (android.sensor.info.colorFilterArrangement), the black level per 2x2
// position (row-major), the white level, the sensitivity range's lower end, the maximum analog
// sensitivity and the shortest exposure; null on bad arguments.
typedef struct lumen_ae lumen_ae;
LUMEN_API lumen_ae* lumen_ae_create(int width, int height, int cfa, const float black[4], float white, int iso_min,
                                    int iso_max, int64_t exposure_min_ns);
// Copies the rows of a packed RAW10 frame (bytes long, row_stride bytes per row) that the meter reads
// into ae (~0.5 ms for 12MP), so the frame can go back to the camera before metering. 0 or -EINVAL.
// lumen_ae_meter_staged then meters that copy, the key weighted around (cx, cy) in fractions of the
// frame with spread sigma (0.5, 0.5, 0.2: the whole frame): stats gets the key, p99 and p99.9 of the
// brightest channel, the clipped fraction and the milliseconds taken. Stage and meter may run on
// different threads, one at a time.
#define LUMEN_AE_STATS 5
LUMEN_API int lumen_ae_stage_raw10(lumen_ae* ae, const void* data, size_t bytes, int row_stride);
LUMEN_API int lumen_ae_meter_staged(const lumen_ae* ae, float cx, float cy, float sigma,
                                    double stats[LUMEN_AE_STATS]);
// One metered frame and what the camera did for it (exposure, ISO, boost x100, the scene flicker in
// Hz: 50, 60, 0 none, -1 not reported), with ev of exposure compensation. out gets the exposure in
// ns, ISO and boost x100 to request and report (if not null) a line describing the decision.
// Returns 1 when they changed, 0 when not (or the frame had nothing usable), -EINVAL.
LUMEN_API int lumen_ae_update(lumen_ae* ae, const double stats[LUMEN_AE_STATS], int64_t exposure_ns, int iso,
                              int boost, int flicker_hz, double ev, int64_t out[3], char* report, size_t report_len);
LUMEN_API void lumen_ae_free(lumen_ae* ae);

#ifdef __cplusplus
}
#endif
