package com.mcjosh.lumen;

import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.SensorManager;
import android.media.Image;
import android.media.ImageReader;
import android.os.Build;
import android.os.Debug;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.Pair;
import android.util.Size;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Date;
import java.util.HashSet;
import java.util.Locale;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Experiment E23 (roadmap 3.4): a RAW ring on the repeating preview request. It keeps the newest
 * {@code hold} frames and releases older ones. Every 5 s it logs the frame rate and gaps from the
 * sensor timestamps, buffers the camera lost, failed requests, how late frames reach the app and
 * whether the results carry the noise model and dynamic black level; every 10 s the memory.
 * At {@code snapshot} seconds it copies the held frames into a pool of AHardwareBuffers and writes
 * the pool to app storage (internal, then shared), timing both while the ring keeps running.
 * With bursts on, a shutter press copies the held frames into the pool and writes them, with their
 * capture results, the camera characteristics and the gyro samples, as an LBF file (docs/lbf.md).
 * With merging on (Merge mode), the press instead (or also) merges the held frames with Lumen's
 * align and merge (liblumen.so) into a DNG, handed to a {@link MergeSink}.
 * The ring has its own thread, so camera-thread work cannot delay frame handling. Bursts are
 * written and merged on a background-priority io thread (the merge's worker threads inherit it).
 */
final class RawRing {
    /** Receives merged DNGs (io thread). */
    interface MergeSink {
        /** A press was taken: merging has started. */
        void onMergeStarted(int frames);
        /** {@code dng} is a temporary file the sink publishes (and deletes). */
        void onMerged(File dng, int frames, long elapsedMs, String report);
        void onMergeFailed(String message);
    }

    /** What a ring records and does at the shutter. */
    static final class Config {
        String app = "Lumen";
        String cameraId;
        CameraCharacteristics chars;
        String format = "raw10";
        Integer maxImages;           // null: hold + 5
        int hold = 8;
        int seconds = 60;            // statistics reports until then
        int snapshotAt;              // E23 copy and write test at this second, 0 = never
        boolean poolGpu;             // pool buffers usable by the GPU (uncached for the CPU)
        boolean mergeGpu = true;     // merge in OpenCL (falls back to the CPU)
        File burstDir;               // LBF bursts, null = off
        MergeSink merge;             // merged DNGs, null = off
        File workDir;
        File calibrationDir;         // this phone's calibration (the hot-pixel lists), null = none
        SensorManager sensors;
        File[] writeTestDirs = new File[0];
    }

    private static final String TAG = CameraController.EXP_TAG;
    private static final long REPORT_MS = 5000, MEMORY_MS = 10000;

    final ImageReader reader;
    private final String label;
    private final int hold, seconds, snapshotAt;
    private final boolean realtime, poolGpu, mergeGpu;
    private final File[] dirs;
    private final String cameraId;
    private final CameraCharacteristics chars;
    private final File burstDir;      // null: LBF bursts off
    private final MergeSink merge;    // null: merging off
    private final File workDir;       // temporary files (the merged DNG before it is published)
    private final File calibrationDir; // null: no hot-pixel lists
    private final GyroRecorder gyro;  // null without a gyroscope or with bursts and merging off
    private final String app;         // "Lumen <version>" for the manifest
    // The io thread copies, writes and merges bursts. Not THREAD_PRIORITY_BACKGROUND: that moves a
    // thread (and the merge's worker threads, which inherit it) into the background cpuset, the
    // four little cores here, and a merge took 6-9 s instead of ~3.5 s. Nice 4 keeps all eight
    // cores while the ring and UI threads (nice 0 and below) still win when they compete.
    private static final int IO_PRIORITY = 4;
    private final HandlerThread thread = new HandlerThread("raw-ring"),
            ioThread = new HandlerThread("raw-ring-io", IO_PRIORITY);
    private final Handler h, io;
    private final long startMs = SystemClock.elapsedRealtime();

    // Ring thread only.
    private final ArrayDeque<Image> held = new ArrayDeque<>();
    private long[] gaps = new long[512], lates = new long[512];
    private int nGaps, nLates, windowImages, acquireFails;
    private long lastTs, firstTs, totalImages, totalDropped, maxGap;
    private int frameBytes, rowStride, frameWidth, frameHeight;
    private boolean snapped, finished;
    private int lastResults, lastLost, lastFailed;

    // Native pool, created on the io thread once the frame size is known.
    private volatile long pool;
    private volatile boolean poolReady;
    private volatile boolean burstBusy;   // a burst is being copied or written
    private String charsJson;             // io thread: the characteristics as JSON, made once
    private final MetaJson.ResultKeys resultKeys;   // io thread
    /** Capture results by sensor timestamp (camera thread in, io thread out), the last ~2 s. */
    private final ConcurrentHashMap<Long, TotalCaptureResult> resultsByTs = new ConcurrentHashMap<>();

    // Camera thread (results), read by the ring thread.
    private final AtomicInteger results = new AtomicInteger(), lost = new AtomicInteger(), failed = new AtomicInteger();
    private final AtomicInteger withNoise = new AtomicInteger(), withBlack = new AtomicInteger(), withWhite = new AtomicInteger();

    /** The ring for this lens, or null (logged) when the camera has no stream of that format. */
    static RawRing create(Config c) {
        int fmt = "raw16".equals(c.format) ? ImageFormat.RAW_SENSOR : ImageFormat.RAW10;
        StreamConfigurationMap m = c.chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size[] sizes = m == null ? null : m.getOutputSizes(fmt);
        Size size = null;
        if (sizes != null) for (Size s : sizes) {
            if (size == null || (long) s.getWidth() * s.getHeight() > (long) size.getWidth() * size.getHeight()) size = s;
        }
        if (size == null) {
            Log.e(TAG, "ring: the camera has no " + c.format + " stream");
            return null;
        }
        int images = c.maxImages != null ? c.maxImages : c.hold + 5;
        Integer src = c.chars.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE);
        boolean realtime = src != null && src == CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME;
        Log.i(TAG, String.format(Locale.US,
                "ring: %s %s, min frame %.1f ms, stall %.1f ms, maxImages %d, hold %d, %d s, snapshot at %d s, timestamps %s, bursts %s, merge %s",
                c.format, size, m.getOutputMinFrameDuration(fmt, size) / 1e6, m.getOutputStallDuration(fmt, size) / 1e6,
                images, c.hold, c.seconds, c.snapshotAt, realtime ? "realtime" : "monotonic",
                c.burstDir == null ? "off" : c.burstDir.toString(), c.merge == null ? "off" : "on"));
        return new RawRing(c, size, fmt, images, realtime);
    }

    private RawRing(Config c, Size size, int fmt, int maxImages, boolean realtime) {
        this.app = c.app;
        this.cameraId = c.cameraId;
        this.chars = c.chars;
        this.burstDir = c.burstDir;
        this.merge = c.merge;
        this.workDir = c.workDir;
        this.calibrationDir = c.calibrationDir;
        // A manifest made only for merging (no LBF saved) needs only the result keys the merge reads:
        // 113 KB of JSON instead of ~910 KB, ~15 ms less to write here and 20-35 ms less to parse.
        this.resultKeys = new MetaJson.ResultKeys(c.burstDir == null && c.merge != null && NativeCore.AVAILABLE
                ? new HashSet<>(Arrays.asList(NativeCore.mergeResultKeys().split("\n"))) : null);
        this.gyro = c.burstDir != null || c.merge != null ? GyroRecorder.start(c.sensors) : null;
        this.label = c.format;
        this.hold = c.hold;
        this.seconds = c.seconds;
        this.snapshotAt = c.snapshotAt;
        this.realtime = realtime;
        this.poolGpu = c.poolGpu;
        this.mergeGpu = c.mergeGpu;
        this.dirs = c.writeTestDirs;
        thread.start();
        ioThread.start();
        h = new Handler(thread.getLooper());
        io = new Handler(ioThread.getLooper());
        reader = ImageReader.newInstance(size.getWidth(), size.getHeight(), fmt, maxImages);
        reader.setOnImageAvailableListener(r -> onImage(), h);
        h.postDelayed(this::report, REPORT_MS);
        io.postDelayed(this::memory, MEMORY_MS);
    }

    private boolean savesBursts() { return burstDir != null || merge != null; }

    // ---------------------------------------------------------------- camera thread

    void onResult(TotalCaptureResult r) {
        int n = results.incrementAndGet();
        Long ts = r.get(CaptureResult.SENSOR_TIMESTAMP);
        if (ts != null && savesBursts()) {
            resultsByTs.put(ts, r);
            resultsByTs.keySet().removeIf(k -> k < ts - 2_000_000_000L);
        }
        if (r.get(CaptureResult.SENSOR_NOISE_PROFILE) != null) withNoise.incrementAndGet();
        if (r.get(CaptureResult.SENSOR_DYNAMIC_BLACK_LEVEL) != null) withBlack.incrementAndGet();
        if (r.get(CaptureResult.SENSOR_DYNAMIC_WHITE_LEVEL) != null) withWhite.incrementAndGet();
        if (n == 30) {   // once 3A has settled a little
            describe(r);
            if (savesBursts()) io.post(() -> prepareJson(r));
        }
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
            rowStride = p.getRowStride();
            frameWidth = img.getWidth();
            frameHeight = img.getHeight();
            Log.i(TAG, String.format(Locale.US, "ring: first frame %dx%d, plane %d bytes, row stride %d, pixel stride %d",
                    img.getWidth(), img.getHeight(), frameBytes, p.getRowStride(), p.getPixelStride()));
            if (snapshotAt > 0 || savesBursts()) io.post(this::makePool);
        }
        held.addLast(img);
        while (held.size() > hold) held.removeFirst().close();
        if (snapshotAt > 0 && !snapped && poolReady && SystemClock.elapsedRealtime() - startMs >= snapshotAt * 1000L) snapshot();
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

    /**
     * Shutter press (any thread): saves the held frames as an LBF burst. False (logged) when the
     * pool is not ready or the previous burst is still being written.
     */
    boolean burst(long shutterNs, int orientation, long createdMs) {
        if (!savesBursts()) return false;
        if (!poolReady || burstBusy) {
            String why = poolReady ? "the previous burst is still being processed" : "the frame buffer is not ready yet";
            Log.w(TAG, "burst skipped: " + why);
            if (merge != null) merge.onMergeFailed("Merge skipped: " + why);
            return false;
        }
        if (merge != null) merge.onMergeStarted(hold);
        burstBusy = true;
        h.post(() -> copyBurst(shutterNs, orientation, createdMs));
        return true;
    }

    private void copyBurst(long shutterNs, int orientation, long createdMs) {
        Image[] frames = held.toArray(new Image[0]);
        if (frames.length == 0) {
            if (merge != null) merge.onMergeFailed("Merge skipped: no frames yet");
            burstBusy = false;
            return;
        }
        long[] ts = new long[frames.length];
        long t0 = System.nanoTime();
        for (int i = 0; i < frames.length; i++) {
            ts[i] = frames[i].getTimestamp();
            ByteBuffer b = frames[i].getPlanes()[0].getBuffer();
            int rc = NativeCore.poolCopy(pool, i, b, Math.min(frameBytes, b.capacity()));
            if (rc != 0) {
                Log.e(TAG, "burst: copy of frame " + i + " failed: " + rc);
                if (merge != null) merge.onMergeFailed("Merge failed: frame copy error " + rc);
                burstBusy = false;
                return;
            }
        }
        double copyMs = (System.nanoTime() - t0) / 1e6;
        io.post(() -> processBurst(ts, copyMs, shutterNs, orientation, createdMs));
    }

    // ---------------------------------------------------------------- io thread

    private void processBurst(long[] ts, double copyMs, long shutterNs, int orientation, long createdMs) {
        try {
            long t0 = System.nanoTime();
            // The newest frame's result can trail its image a little.
            TotalCaptureResult[] rs = new TotalCaptureResult[ts.length];
            for (int wait = 0; wait < 100; wait++) {
                int missing = 0;
                for (int i = 0; i < ts.length; i++) {
                    if (rs[i] == null) rs[i] = resultsByTs.get(ts[i]);
                    if (rs[i] == null) missing++;
                }
                if (missing == 0) break;
                SystemClock.sleep(10);
            }
            long tWait = System.nanoTime();
            TotalCaptureResult newest = null;
            for (TotalCaptureResult r : rs) if (r != null) newest = r;
            prepareJson(newest);
            StringBuilder sb = new StringBuilder(1 << 20);
            sb.append("{\"format\":\"lbf\",\"version\":1,\"app\":");
            MetaJson.string(sb, app);
            sb.append(",\"created_ms\":").append(createdMs).append(",\"device\":{\"manufacturer\":");
            MetaJson.string(sb, Build.MANUFACTURER);
            sb.append(",\"model\":");
            MetaJson.string(sb, Build.MODEL);
            sb.append(",\"device\":");
            MetaJson.string(sb, Build.DEVICE);
            sb.append(",\"build\":");
            MetaJson.string(sb, Build.FINGERPRINT);
            sb.append("},\"camera_id\":");
            MetaJson.string(sb, cameraId);
            sb.append(",\"orientation\":").append(orientation)
                    .append(",\"raw_format\":\"").append(label.toUpperCase(Locale.US))
                    .append("\",\"width\":").append(reader.getWidth()).append(",\"height\":").append(reader.getHeight())
                    .append(",\"row_stride\":").append(rowStride)
                    .append(",\"shutter_ns\":").append(shutterNs)
                    .append(",\"timestamp_source\":\"").append(realtime ? "realtime" : "unknown")
                    .append("\",\"frames\":[");
            int missing = 0;
            long tHead = System.nanoTime();
            for (int i = 0; i < ts.length; i++) {
                if (i > 0) sb.append(',');
                sb.append("{\"timestamp\":").append(ts[i]).append(",\"result\":");
                if (rs[i] != null) MetaJson.result(sb, rs[i], resultKeys);
                else { sb.append("null"); missing++; }
                sb.append('}');
            }
            long tResults = System.nanoTime();
            sb.append("],\"characteristics\":").append(charsJson);
            int gyroSamples = 0;
            if (gyro != null) {
                sb.append(",\"gyro\":{\"sensor\":");
                MetaJson.string(sb, gyro.sensorName());
                sb.append(",\"clock\":\"").append(realtime ? "realtime" : "unknown").append("\",\"samples\":");
                // From before the first frame's exposure to after the last frame's readout.
                gyroSamples = gyro.appendJson(sb, ts[0] - 200_000_000L, ts[ts.length - 1] + 200_000_000L);
                sb.append('}');
            }
            sb.append('}');
            long tGyro = System.nanoTime();
            byte[] manifest = sb.toString().getBytes(StandardCharsets.UTF_8);
            long tEnd = System.nanoTime();
            double jsonMs = (tEnd - t0) / 1e6;
            String jsonParts = String.format(Locale.US, "wait %.0f, chars %.0f, results %.0f, gyro %.0f, bytes %.0f; %d KB",
                    (tWait - t0) / 1e6, (tHead - tWait) / 1e6, (tResults - tHead) / 1e6, (tGyro - tResults) / 1e6,
                    (tEnd - tGyro) / 1e6, manifest.length / 1024);
            String stamp = new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(new Date(createdMs));
            if (burstDir != null) {
                File dir = burstDir;
                if (!dir.isDirectory() && !dir.mkdirs()) {
                    Log.e(TAG, "burst: can't create " + dir);
                } else {
                    File f = new File(dir, "burst_" + stamp + ".lbf");
                    long w0 = System.nanoTime();
                    int rc = NativeCore.poolWriteLbf(pool, ts.length, f.getPath(), manifest, frameBytes);
                    double writeMs = (System.nanoTime() - w0) / 1e6;
                    if (rc != 0) {
                        Log.e(TAG, "burst: writing " + f + " failed: " + rc);
                    } else {
                        Log.i(TAG, String.format(Locale.US,
                                "burst saved: %s, %d frames %s, manifest %d KB (%d results missing, %d gyro samples), shutter - newest frame %.1f ms; copy %.0f ms, json %.0f ms, write %.0f ms",
                                f, ts.length, label, manifest.length / 1024, missing, gyroSamples,
                                (shutterNs - ts[ts.length - 1]) / 1e6, copyMs, jsonMs, writeMs));
                    }
                }
            }
            if (merge != null) {
                if (missing > 0) {
                    merge.onMergeFailed("Merge failed: " + missing + " frames have no capture result");
                } else {
                    File out = new File(workDir, "merge_" + stamp + ".dng");
                    long m0 = System.nanoTime();
                    String report = NativeCore.mergeDng(pool, ts.length, manifest, out.getPath(),
                            app + " merge (" + ts.length + " frames)", 0, mergeGpu,
                            calibrationDir != null ? calibrationDir.getPath() : null);
                    long ms = (System.nanoTime() - m0) / 1_000_000;
                    Log.i(TAG, "merge: " + report + "; total " + ms + " ms (json " + Math.round(jsonMs) + " ms: " + jsonParts + ")");
                    if (report != null && report.startsWith("ok")) merge.onMerged(out, ts.length, ms, report);
                    else {
                        out.delete();
                        merge.onMergeFailed("Merge failed: " + report);
                    }
                }
            }
            // Off the shutter path: keys that turned up since the ring started are written from the next burst on.
            if (newest != null && !resultKeys.complete()) {
                int before = resultKeys.size();
                resultKeys.learn(newest, null);
                if (resultKeys.size() > before) {
                    Log.i(TAG, "burst: " + (resultKeys.size() - before) + " new result keys, written from the next burst on");
                }
            }
        } catch (RuntimeException e) {
            Log.e(TAG, "burst failed", e);
        } finally {
            burstBusy = false;
        }
    }

    /**
     * The characteristics JSON and the result keys (from r, may be null), made once. Result 30 posts
     * this so that bursts don't pay for it; a burst before then makes them itself.
     */
    private void prepareJson(TotalCaptureResult r) {
        long t0 = System.nanoTime();
        boolean made = false;
        if (charsJson == null) {
            StringBuilder c = new StringBuilder(1 << 16);
            MetaJson.characteristics(c, chars);
            charsJson = c.toString();
            made = true;
        }
        if (r != null && resultKeys.isEmpty()) {
            resultKeys.learn(r, chars.getAvailableCaptureResultKeys());
            made = true;
        }
        if (made) {
            Log.i(TAG, String.format(Locale.US, "json: characteristics and %d result keys in %.0f ms", resultKeys.size(),
                    (System.nanoTime() - t0) / 1e6));
        }
    }

    private void makePool() {
        if (!NativeCore.AVAILABLE) {
            Log.w(TAG, "ring: liblumen.so not loaded, no snapshot");
            return;
        }
        long t0 = System.nanoTime();
        long p = NativeCore.poolCreate(hold, frameBytes, poolGpu);
        long ms = (System.nanoTime() - t0) / 1000000;
        Log.i(TAG, "ring pool: " + NativeCore.poolDesc(p) + (p != 0 ? ", allocated in " + ms + " ms" : ""));
        if (p == 0) return;
        pool = p;
        poolReady = true;
        if (merge != null && mergeGpu) {
            // Build the GPU kernels and make the merge's GPU buffers now rather than in the first
            // shot's merge: before the first shot is the least harmful moment. The buffers stay
            // until close(), like the pool.
            long w0 = System.nanoTime();
            // Compiled kernels are kept in the cache dir: only the first start after an update compiles.
            String cl = workDir != null ? new File(workDir, "cl").getPath() : null;
            String r = NativeCore.mergeWarmup(frameWidth, frameHeight, hold, cl);
            Log.i(TAG, "merge warm-up: " + r + "; " + (System.nanoTime() - w0) / 1_000_000 + " ms");
        }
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
        if (gyro != null) gyro.stop();
        h.post(() -> {
            for (Image i : held) i.close();
            held.clear();
            reader.close();
            io.post(() -> {
                long p = pool;
                pool = 0;
                if (p != 0) NativeCore.poolFree(p);
                if (merge != null && mergeGpu && NativeCore.AVAILABLE) NativeCore.mergeRelease();
            });
            ioThread.quitSafely();
        });
        thread.quitSafely();
    }
}
