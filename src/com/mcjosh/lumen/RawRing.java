package com.mcjosh.lumen;

import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Debug;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.Pair;
import android.util.Size;

import java.io.File;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Experiment E23 (roadmap 3.4): a RAW ring on the repeating preview request. It keeps the newest
 * {@code hold} frames and releases older ones. Every 5 s it logs the frame rate and gaps from the
 * sensor timestamps, buffers the camera lost, failed requests, how late frames reach the app and
 * whether the results carry the noise model and dynamic black level; every 10 s the memory.
 * At {@code snapshot} seconds it copies the held frames into a pool of AHardwareBuffers and writes
 * the pool to app storage (internal, then shared), timing both while the ring keeps running.
 * The ring has its own thread, so camera-thread work cannot delay frame handling.
 */
final class RawRing {
    private static final String TAG = CameraController.EXP_TAG;
    private static final long REPORT_MS = 5000, MEMORY_MS = 10000;

    final ImageReader reader;
    private final String label;
    private final int hold, seconds, snapshotAt;
    private final boolean realtime;
    private final File[] dirs;
    private final HandlerThread thread = new HandlerThread("raw-ring"), ioThread = new HandlerThread("raw-ring-io");
    private final Handler h, io;
    private final long startMs = SystemClock.elapsedRealtime();

    // Ring thread only.
    private final ArrayDeque<Image> held = new ArrayDeque<>();
    private long[] gaps = new long[512], lates = new long[512];
    private int nGaps, nLates, windowImages, acquireFails;
    private long lastTs, firstTs, totalImages, totalDropped, maxGap;
    private int frameBytes;
    private boolean snapped, finished;
    private int lastResults, lastLost, lastFailed;

    // Native pool, created on the io thread once the frame size is known.
    private volatile long pool;
    private volatile boolean poolReady;

    // Camera thread (results), read by the ring thread.
    private final AtomicInteger results = new AtomicInteger(), lost = new AtomicInteger(), failed = new AtomicInteger();
    private final AtomicInteger withNoise = new AtomicInteger(), withBlack = new AtomicInteger(), withWhite = new AtomicInteger();

    /** The ring for this lens, or null (logged) when the camera has no stream of that format. */
    static RawRing create(CameraCharacteristics chars, String format, Integer maxImages, int hold,
                          int seconds, int snapshotAt, File... dirs) {
        int fmt = "raw16".equals(format) ? ImageFormat.RAW_SENSOR : ImageFormat.RAW10;
        StreamConfigurationMap m = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size[] sizes = m == null ? null : m.getOutputSizes(fmt);
        Size size = null;
        if (sizes != null) for (Size s : sizes) {
            if (size == null || (long) s.getWidth() * s.getHeight() > (long) size.getWidth() * size.getHeight()) size = s;
        }
        if (size == null) {
            Log.e(TAG, "ring: the camera has no " + format + " stream");
            return null;
        }
        int images = maxImages != null ? maxImages : hold + 5;
        Integer src = chars.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE);
        boolean realtime = src != null && src == CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME;
        Log.i(TAG, String.format(Locale.US,
                "ring: %s %s, min frame %.1f ms, stall %.1f ms, maxImages %d, hold %d, %d s, snapshot at %d s, timestamps %s",
                format, size, m.getOutputMinFrameDuration(fmt, size) / 1e6, m.getOutputStallDuration(fmt, size) / 1e6,
                images, hold, seconds, snapshotAt, realtime ? "realtime" : "monotonic"));
        return new RawRing(size, fmt, format, images, hold, seconds, snapshotAt, realtime, dirs);
    }

    private RawRing(Size size, int fmt, String label, int maxImages, int hold, int seconds, int snapshotAt,
                    boolean realtime, File[] dirs) {
        this.label = label;
        this.hold = hold;
        this.seconds = seconds;
        this.snapshotAt = snapshotAt;
        this.realtime = realtime;
        this.dirs = dirs;
        thread.start();
        ioThread.start();
        h = new Handler(thread.getLooper());
        io = new Handler(ioThread.getLooper());
        reader = ImageReader.newInstance(size.getWidth(), size.getHeight(), fmt, maxImages);
        reader.setOnImageAvailableListener(r -> onImage(), h);
        h.postDelayed(this::report, REPORT_MS);
        io.postDelayed(this::memory, MEMORY_MS);
    }

    // ---------------------------------------------------------------- camera thread

    void onResult(TotalCaptureResult r) {
        int n = results.incrementAndGet();
        if (r.get(CaptureResult.SENSOR_NOISE_PROFILE) != null) withNoise.incrementAndGet();
        if (r.get(CaptureResult.SENSOR_DYNAMIC_BLACK_LEVEL) != null) withBlack.incrementAndGet();
        if (r.get(CaptureResult.SENSOR_DYNAMIC_WHITE_LEVEL) != null) withWhite.incrementAndGet();
        if (n == 30) describe(r);   // once 3A has settled a little
    }

    void onLost() { lost.incrementAndGet(); }

    void onFailed() { failed.incrementAndGet(); }

    private static void describe(CaptureResult r) {
        Pair<Double, Double>[] noise = r.get(CaptureResult.SENSOR_NOISE_PROFILE);
        StringBuilder np = new StringBuilder();
        if (noise == null) np.append("none");
        else for (Pair<Double, Double> p : noise) np.append(String.format(Locale.US, "(S %.3g, O %.3g) ", p.first, p.second));
        float[] black = r.get(CaptureResult.SENSOR_DYNAMIC_BLACK_LEVEL);
        Long exp = r.get(CaptureResult.SENSOR_EXPOSURE_TIME), fd = r.get(CaptureResult.SENSOR_FRAME_DURATION),
                skew = r.get(CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW);
        Log.i(TAG, String.format(Locale.US,
                "ring result 30: exposure %s ms, frame %s ms, ISO %s x boost %s, fps range %s, skew %s ms, black %s, white %s, noise %s",
                exp == null ? "?" : String.format(Locale.US, "%.2f", exp / 1e6),
                fd == null ? "?" : String.format(Locale.US, "%.2f", fd / 1e6),
                r.get(CaptureResult.SENSOR_SENSITIVITY), r.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST),
                r.get(CaptureResult.CONTROL_AE_TARGET_FPS_RANGE),
                skew == null ? "?" : String.format(Locale.US, "%.2f", skew / 1e6),
                black == null ? "none" : Arrays.toString(black), r.get(CaptureResult.SENSOR_DYNAMIC_WHITE_LEVEL),
                np.toString().trim()));
    }

    // ---------------------------------------------------------------- ring thread

    private void onImage() {
        Image img;
        try {
            img = reader.acquireNextImage();
        } catch (IllegalStateException e) {
            acquireFails++;
            return;
        }
        if (img == null) return;
        long now = realtime ? SystemClock.elapsedRealtimeNanos() : System.nanoTime();
        long ts = img.getTimestamp();
        lates = add(lates, nLates++, now - ts);
        if (lastTs != 0) gaps = add(gaps, nGaps++, ts - lastTs);
        else firstTs = ts;
        lastTs = ts;
        windowImages++;
        totalImages++;
        if (frameBytes == 0) {
            Image.Plane p = img.getPlanes()[0];
            frameBytes = p.getBuffer().remaining();
            Log.i(TAG, String.format(Locale.US, "ring: first frame %dx%d, plane %d bytes, row stride %d, pixel stride %d",
                    img.getWidth(), img.getHeight(), frameBytes, p.getRowStride(), p.getPixelStride()));
            if (snapshotAt > 0) io.post(this::makePool);
        }
        held.addLast(img);
        while (held.size() > hold) held.removeFirst().close();
        if (!snapped && poolReady && SystemClock.elapsedRealtime() - startMs >= snapshotAt * 1000L) snapshot();
    }

    private static long[] add(long[] a, int i, long v) {
        if (i >= a.length) a = Arrays.copyOf(a, a.length * 2);
        a[i] = v;
        return a;
    }

    private void report() {
        long t = (SystemClock.elapsedRealtime() - startMs) / 1000;
        long[] g = Arrays.copyOf(gaps, nGaps), l = Arrays.copyOf(lates, nLates);
        Arrays.sort(g);
        Arrays.sort(l);
        long med = g.length > 0 ? g[g.length / 2] : 0;
        long dropped = 0;
        if (med > 0) for (long d : g) dropped += Math.max(0, Math.round((double) d / med) - 1);
        long max = g.length > 0 ? g[g.length - 1] : 0;
        totalDropped += dropped;
        maxGap = Math.max(maxGap, max);
        int res = results.get(), lo = lost.get(), fa = failed.get();
        Log.i(TAG, String.format(Locale.US,
                "ring t=%ds: %d frames, %.1f fps (median gap %.1f ms, max %.1f), %d dropped, %d lost, %d failed, %d results, late %.0f/%.0f ms (median/p95), held %d%s",
                t, windowImages, med > 0 ? 1e9 / med : 0, med / 1e6, max / 1e6, dropped, lo - lastLost, fa - lastFailed,
                res - lastResults, l.length > 0 ? l[l.length / 2] / 1e6 : 0, l.length > 0 ? l[l.length * 95 / 100] / 1e6 : 0,
                held.size(), acquireFails > 0 ? ", " + acquireFails + " acquire failures" : ""));
        lastResults = res;
        lastLost = lo;
        lastFailed = fa;
        nGaps = nLates = windowImages = 0;
        acquireFails = 0;
        if (!finished && t >= seconds) {
            finished = true;
            double span = (lastTs - firstTs) / 1e9;
            Log.i(TAG, String.format(Locale.US,
                    "ring done: %s, %d frames in %.1f s (%.2f fps), %d dropped, max gap %.1f ms, %d lost, %d failed; results %d, with noise profile %d, dynamic black %d, dynamic white %d",
                    label, totalImages, span, span > 0 ? (totalImages - 1) / span : 0, totalDropped, maxGap / 1e6, lo, fa,
                    res, withNoise.get(), withBlack.get(), withWhite.get()));
        }
        if (!finished) h.postDelayed(this::report, REPORT_MS);
    }

    /** Copies the held frames into the pool, then has the io thread write them out. */
    private void snapshot() {
        snapped = true;
        Image[] frames = held.toArray(new Image[0]);
        long[] each = new long[frames.length];
        int errors = 0;
        long t0 = System.nanoTime();
        for (int i = 0; i < frames.length; i++) {
            long a = System.nanoTime();
            ByteBuffer b = frames[i].getPlanes()[0].getBuffer();
            int rc = NativeCore.poolCopy(pool, i, b, Math.min(frameBytes, b.capacity()));
            each[i] = System.nanoTime() - a;
            if (rc != 0) errors++;
        }
        long total = System.nanoTime() - t0;
        Arrays.sort(each);
        Log.i(TAG, String.format(Locale.US,
                "ring snapshot at %.1f s: copied %d frames (%.0f MB) into the pool in %.1f ms (per frame %.2f/%.2f/%.2f ms min/median/max)%s",
                (SystemClock.elapsedRealtime() - startMs) / 1e3, frames.length, frames.length * (double) frameBytes / 1e6,
                total / 1e6, each[0] / 1e6, each[each.length / 2] / 1e6, each[each.length - 1] / 1e6,
                errors > 0 ? ", " + errors + " errors" : ""));
        final int n = frames.length;
        io.post(() -> write(n));
    }

    // ---------------------------------------------------------------- io thread

    private void makePool() {
        if (!NativeCore.AVAILABLE) {
            Log.w(TAG, "ring: liblumen.so not loaded, no snapshot");
            return;
        }
        long t0 = System.nanoTime();
        long p = NativeCore.poolCreate(hold, frameBytes);
        long ms = (System.nanoTime() - t0) / 1000000;
        Log.i(TAG, "ring pool: " + NativeCore.poolDesc(p) + (p != 0 ? ", allocated in " + ms + " ms" : ""));
        if (p == 0) return;
        pool = p;
        poolReady = true;
    }

    private void write(int n) {
        for (File dir : dirs) {
            if (dir == null) continue;
            File d = new File(dir, "ring-test");
            if (!d.isDirectory() && !d.mkdirs()) {
                Log.w(TAG, "ring write: can't create " + d);
                continue;
            }
            long t0 = System.nanoTime();
            int errors = 0;
            for (int i = 0; i < n; i++) {
                int rc = NativeCore.poolWrite(pool, i, new File(d, "frame" + i + ".raw").getPath(), frameBytes);
                if (rc != 0) {
                    errors++;
                    Log.w(TAG, "ring write: frame " + i + " to " + d + " failed: " + rc);
                }
            }
            double ms = (System.nanoTime() - t0) / 1e6, mb = n * (double) frameBytes / 1e6;
            Log.i(TAG, String.format(Locale.US, "ring write: %d frames (%.0f MB) to %s in %.0f ms (%.0f MB/s, fsync per file)%s",
                    n, mb, dir, ms, mb / (ms / 1e3), errors > 0 ? ", " + errors + " errors" : ""));
            File[] files = d.listFiles();
            if (files != null) for (File f : files) f.delete();
            d.delete();
        }
    }

    private void memory() {
        Debug.MemoryInfo mi = new Debug.MemoryInfo();
        Debug.getMemoryInfo(mi);
        Log.i(TAG, String.format(Locale.US, "ring memory t=%ds: PSS %.0f MB (graphics %s, native %s, java %s KB)",
                (SystemClock.elapsedRealtime() - startMs) / 1000, mi.getTotalPss() / 1024.0,
                mi.getMemoryStat("summary.graphics"), mi.getMemoryStat("summary.native-heap"),
                mi.getMemoryStat("summary.java-heap")));
        if (SystemClock.elapsedRealtime() - startMs < seconds * 1000L) io.postDelayed(this::memory, MEMORY_MS);
    }

    // ---------------------------------------------------------------- any thread

    /**
     * Stops the ring: closes its frames and reader, then frees the pool after any write in progress.
     * The free is queued from the ring thread, so a snapshot copy still running there finishes first
     * and its write (queued before the free) sees a valid pool.
     */
    void close() {
        reader.setOnImageAvailableListener(null, null);
        h.post(() -> {
            for (Image i : held) i.close();
            held.clear();
            reader.close();
            io.post(() -> {
                long p = pool;
                pool = 0;
                if (p != 0) NativeCore.poolFree(p);
            });
            ioThread.quitSafely();
        });
        thread.quitSafely();
    }
}
