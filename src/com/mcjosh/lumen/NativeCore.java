package com.mcjosh.lumen;

import android.util.Log;

/**
 * Lumen's native core (native/, liblumen.so): image kernels on NEON and OpenCL (roadmap 3.1, 3.3).
 * The library is loaded on first use; without it (or without OpenCL) the reports say so.
 *
 * <p>Outside the app, the same JNI can be checked from Termux with the APK on the class path:
 * {@code CLASSPATH=Lumen.apk app_process / com.mcjosh.lumen.NativeCore <dir with liblumen.so>}.
 */
final class NativeCore {
    private NativeCore() { }

    static final boolean AVAILABLE = load();

    private static boolean load() {
        try {
            System.loadLibrary("lumen");
            return true;
        } catch (UnsatisfiedLinkError e) {
            Log.w(CameraController.TAG, "liblumen.so not loaded: " + e.getMessage());
            return false;
        }
    }

    /** The OpenCL platform, device and the extensions Lumen relies on. */
    static native String probe();

    /** 2x2 binning benchmark on a synthetic w x h frame: CPU (scalar, NEON) against GPU. */
    static native String bench(int w, int h, int iters);

    /**
     * A pool of {@code count} AHardwareBuffers of {@code bytes} each for frames copied out of the
     * camera (E23, roadmap 3.6). With {@code gpu} the buffers also allow GPU data use, which makes
     * them uncached for CPU reads (~0.9 GB/s), so ask for it only when the GPU will read the frames.
     * Returns a handle, or 0 with the reason in {@code poolDesc(0)}.
     */
    static native long poolCreate(int count, int bytes, boolean gpu);

    /** What the pool holds, or (for 0) why the last poolCreate on this thread failed. */
    static native String poolDesc(long pool);

    /** Copies the first {@code bytes} of a direct buffer into pool buffer {@code index}: 0 or a negative errno. */
    static native int poolCopy(long pool, int index, java.nio.ByteBuffer src, int bytes);

    /** Writes the first {@code bytes} of pool buffer {@code index} to a new file and fsyncs it: 0 or a negative errno. */
    static native int poolWrite(long pool, int index, String path, int bytes);

    static native void poolFree(long pool);

    /**
     * Writes pool buffers 0..count-1 ({@code frameBytes} each) with a UTF-8 JSON manifest as an LBF
     * burst file (docs/lbf.md), atomically through path.tmp: 0 or a negative errno.
     */
    static native int poolWriteLbf(long pool, int count, String path, byte[] manifest, int frameBytes);

    /**
     * Merges pool buffers 0..count-1 (the frames of the LBF manifest, oldest first) with Lumen's
     * align and merge and writes a DNG at {@code path}. Returns a report starting with "ok:" or
     * "error:". {@code threads} 0 = all cores (they inherit the caller's priority). With {@code gpu}
     * the merge runs in OpenCL, falling back to the CPU if that fails. Hot pixels are replaced
     * first: those the camera's list in {@code hotDir} holds (null: no list), and those the burst
     * shows if the camera moved, which the list then counts. With {@code jpegPath} (else null),
     * Lumen's photo of the merge is written there first (native/src/photo.h), its EXIF holding the
     * manifest's orientation; {@code photo} (or null) is { exposure compensation in stops, metering
     * spot x, y and spread as fractions of the frame }. A failed photo leaves no file and the report
     * says why ("photo error: ...").
     */
    static native String mergeDng(long pool, int count, byte[] manifest, String path, String software, int threads,
            boolean gpu, String hotDir, String jpegPath, double[] photo);

    /**
     * Builds the GPU merge and alignment kernels ahead of the first merge, or loads them from
     * {@code cacheDir} (null: no cache) where earlier builds left them, and, with sizes (else 0),
     * makes the GPU buffers for merging {@code count} frames of {@code width} x {@code height}, kept
     * until {@link #mergeRelease}: a report starting with "ok:" or "error:".
     */
    static native String mergeWarmup(int width, int height, int count, String cacheDir);

    /** Frees the GPU merge's buffers; the next merge makes them again. */
    static native void mergeRelease();

    /** The capture result keys {@link #mergeDng} reads from a manifest, one per line. */
    static native String mergeResultKeys();

    /**
     * Lumen's auto exposure (native/src/ae.h) for RAW10 frames of {@code width} x {@code height}:
     * the CFA arrangement, black level per 2x2 position (row-major), white level, the sensitivity
     * range's lower end, the maximum analog sensitivity and the shortest exposure. 0 on bad values.
     */
    static native long aeCreate(int width, int height, int cfa, float[] black, int white, int isoMin, int isoMax,
            long exposureMinNs);

    /**
     * Copies the rows of a RAW10 frame ({@code rowStride} bytes per row) that the meter reads into
     * the AE (~1.9 MB for 12MP), so the frame can go back to the camera: 0 or a negative errno.
     */
    static native int aeStage(long ae, java.nio.ByteBuffer frame, int rowStride);

    /**
     * Meters the last copy into {@code stats}: the key weighted around (cx, cy) in fractions of the
     * frame with spread {@code sigma}, p99 and p99.9 of the brightest channel, the clipped fraction
     * and the milliseconds taken. 0 or a negative errno. Not concurrently with {@link #aeStage}.
     */
    static native int aeMeter(long ae, float cx, float cy, float sigma, double[] stats);

    /**
     * One metered frame and how it was exposed (scene flicker in Hz, -1 = not reported), with
     * {@code ev} of exposure compensation. When the exposure to request changes, fills {@code out}
     * (exposure ns, ISO, boost x100) and returns a line describing the decision; otherwise null.
     */
    static native String aeUpdate(long ae, double[] stats, long exposureNs, int iso, int boost, int flickerHz,
            double ev, long[] out);

    static native void aeFree(long ae);

    /** Both reports, or why the library is missing. */
    static String report(int w, int h, int iters) {
        if (!AVAILABLE) return "liblumen.so not loaded";
        return probe() + bench(w, h, iters);
    }

    /** app_process entry point: loads libc++_shared.so and liblumen.so from args[0], then reports. */
    public static void main(String[] args) {
        if (!AVAILABLE) {
            System.load(args[0] + "/libc++_shared.so");
            System.load(args[0] + "/liblumen.so");
        }
        System.out.print(probe());
        System.out.print(bench(4000, 3000, 5));
    }
}
