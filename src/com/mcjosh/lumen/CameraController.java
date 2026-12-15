package com.mcjosh.lumen;

import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.Size;
import android.view.OrientationEventListener;
import android.view.Surface;

import java.io.File;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.Executor;

/**
 * Owns the Camera2 device and session. Every method hops onto one background thread,
 * so camera state is only ever touched from that thread.
 */
final class CameraController {
    static final String TAG = "Lumen";

    interface Listener {
        void onOpened(Lens lens, Size previewSize);
        void onStatus(String text);
        void onShutter();
        /**
         * Capture {@code token} is in flight: {@code text} is the overlay message ("" for none), or
         * null when the capture ended without an image (failure, timeout, teardown). A successful
         * capture ends when MediaSaver reports the save with the same token.
         */
        void onBusy(int token, String text);
        void onError(String message);
    }

    // Qualcomm ISO/exposure priority (what MIUI's Pro mode drives; see miui-hal-spec.md 3.6).
    private static final CaptureRequest.Key<Integer> QTI_SELECT_PRIORITY = new CaptureRequest.Key<>(
            "org.codeaurora.qcamera3.iso_exp_priority.select_priority", Integer.class);
    private static final CaptureRequest.Key<Long> QTI_ISO_EXP_PRIORITY = new CaptureRequest.Key<>(
            "org.codeaurora.qcamera3.iso_exp_priority.use_iso_exp_priority", Long.class);
    private static final CaptureRequest.Key<Integer> QTI_ISO_VALUE = new CaptureRequest.Key<>(
            "org.codeaurora.qcamera3.iso_exp_priority.use_iso_value", Integer.class);
    /** Longest exposure the Pro preview uses; longer shutter speeds apply to the still only. */
    private static final long PREVIEW_MAX_EXPOSURE_NS = 125_000_000L;

    // Still-capture state machine: lock focus, run AE precapture, then shoot.
    private static final int PREVIEW = 0, WAIT_LOCK = 1, WAIT_PRECAPTURE = 2, WAIT_NON_PRECAPTURE = 3, TAKING = 4;
    private static final long STATE_TIMEOUT_MS = 1500;
    /** Watchdog from shutter press to image (covers the AF/AE lock waits); multi-frame modes get more. */
    private static final long CAPTURE_TIMEOUT_MS = 12_000, SLOW_CAPTURE_TIMEOUT_MS = 25_000;

    private final CameraManager manager;
    private final Listener listener;
    private final MediaSaver saver;

    private HandlerThread thread;
    private Handler bg;
    private Executor exec;

    // Camera-thread state.
    private int generation;          // bumped on close; stale callbacks compare against it
    private Lens lens;
    private Mode mode = Mode.PHOTO;
    private float zoom = 1f;
    private Integer manualIso;       // Pro: null = auto
    private Long manualExposureNs;   // Pro: null = auto
    private SurfaceTexture texture;
    private boolean raw;
    private CameraDevice device;
    private CameraCaptureSession session;
    private Surface previewSurface;
    private ImageReader jpegReader, rawReader, extraYuvReader;
    private CaptureRequest.Builder preview;
    private int state = PREVIEW;
    private long stateSince;
    private int frames;
    private int shotOrientation;
    private int captureSeq;
    private int pendingCapture;      // token of the capture in flight, 0 = none
    private final Runnable captureWatchdog = this::onCaptureTimeout;
    private final Map<Long, Image> rawImages = new HashMap<>();
    private final Map<Long, TotalCaptureResult> rawResults = new HashMap<>();

    private volatile int deviceOrientation;

    // The active recipe: the mode's built-in one, or a developer experiment file (see Experiment)
    // when that file is non-empty. Reloaded on every camera open.
    static final String EXP_TAG = "LumenExp";
    private final File experimentFile;
    private Experiment exp = new Experiment();
    private boolean fromFile;
    private boolean dumpedPreview;
    private long stillRequestedNs;

    CameraController(CameraManager manager, Listener listener, MediaSaver saver, File experimentFile) {
        this.manager = manager;
        this.listener = listener;
        this.saver = saver;
        this.experimentFile = experimentFile;
    }

    // ---------------------------------------------------------------- public API (any thread)

    void start() {
        if (thread != null) return;
        thread = new HandlerThread("camera");
        thread.start();
        bg = new Handler(thread.getLooper());
        exec = bg::post;
    }

    void stop() {
        if (thread == null) return;
        bg.post(this::closeCamera);
        thread.quitSafely();
        try { thread.join(); } catch (InterruptedException ignored) { }
        thread = null;
        bg = null;
    }

    void open(Lens l, Mode m, SurfaceTexture st, boolean useRaw, float zoomRatio) {
        post(() -> {
            closeCamera();
            lens = l;
            mode = m;
            texture = st;
            zoom = clampZoom(zoomRatio);
            loadRecipe();
            raw = (exp.raw != null ? exp.raw : useRaw && (fromFile || mode.allowsRaw(l))) && l.rawSize != null;
            openCamera();
        });
    }

    private void loadRecipe() {
        Experiment file = Experiment.load(experimentFile);
        for (String p : file.problems) Log.w(EXP_TAG, "experiment: " + p);
        if (!file.problems.isEmpty()) listener.onError("Experiment file: " + file.problems.get(0));
        fromFile = !file.isEmpty();
        if (fromFile) {
            exp = file;
            Log.i(EXP_TAG, "experiment active for camera " + lens.id + ": " + exp.entryCount() + " entries");
        } else {
            exp = mode.recipe(lens);
        }
    }

    void setRaw(boolean on) {
        post(() -> {
            if (lens == null || device == null) return;
            boolean want = on && lens.rawSize != null && (fromFile || mode.allowsRaw(lens));
            if (want == raw) return;
            raw = want;
            closeSession();
            createSession();
        });
    }

    /** Zoom ratio for lenses with CONTROL_ZOOM_RATIO (the logical back camera spans 0.6-10×). */
    void setZoom(float ratio) {
        post(() -> {
            if (lens == null) return;
            zoom = clampZoom(ratio);
            if (preview == null || lens.zoomRange == null) return;
            preview.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
            if (state == PREVIEW) repeat();
        });
    }

    /** Pro mode ISO and shutter; null means auto. Kept across camera re-opens. */
    void setManual(Integer iso, Long exposureNs) {
        post(() -> {
            manualIso = iso;
            manualExposureNs = exposureNs;
            if (preview == null) return;
            applyManual(preview, true);
            if (state == PREVIEW) repeat();
        });
    }

    private float clampZoom(float z) {
        if (lens == null || lens.zoomRange == null) return 1f;
        return Math.max(lens.zoomRange.getLower(), Math.min(lens.zoomRange.getUpper(), z));
    }

    void setDeviceOrientation(int degrees) { deviceOrientation = degrees; }

    void takePicture() {
        post(() -> {
            if (session == null || state != PREVIEW || pendingCapture != 0) return;
            shotOrientation = jpegOrientation();
            pendingCapture = ++captureSeq;
            listener.onBusy(pendingCapture, "");
            long timeout = (!fromFile && mode.busyText() != null ? SLOW_CAPTURE_TIMEOUT_MS : CAPTURE_TIMEOUT_MS)
                    + (manualShutter() ? manualExposureNs / 1_000_000L : 0);
            bg.postDelayed(captureWatchdog, timeout);
            if (manualShutter()) {
                captureStill();
            } else if (lens.hasAf) {
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
                setState(WAIT_LOCK);
                capture(preview.build(), previewCallback);
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
            } else {
                setState(WAIT_LOCK);
            }
        });
    }

    /** Tap to focus/meter at a normalised point of the portrait preview (0..1). */
    void focusAt(float nx, float ny) {
        post(() -> {
            if (session == null || state != PREVIEW) return;
            Rect a = lens.activeArray;
            float x = lens.isFront() ? 1 - nx : nx;   // front preview is mirrored
            float sx, sy;
            switch (lens.sensorOrientation) {
                case 90: sx = ny; sy = 1 - x; break;
                case 180: sx = 1 - x; sy = 1 - ny; break;
                case 270: sx = 1 - ny; sy = x; break;
                default: sx = x; sy = ny;
            }
            int half = (int) (Math.min(a.width(), a.height()) * 0.08f);
            int cx = a.left + (int) (sx * a.width()), cy = a.top + (int) (sy * a.height());
            Rect r = new Rect(Math.max(a.left, cx - half), Math.max(a.top, cy - half),
                    Math.min(a.right, cx + half), Math.min(a.bottom, cy + half));
            MeteringRectangle[] m = { new MeteringRectangle(r, MeteringRectangle.METERING_WEIGHT_MAX - 1) };
            if (lens.maxAfRegions > 0) preview.set(CaptureRequest.CONTROL_AF_REGIONS, m);
            if (lens.maxAeRegions > 0) preview.set(CaptureRequest.CONTROL_AE_REGIONS, m);
            if (lens.hasAf) {
                preview.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO);
                repeat();
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
                capture(preview.build(), previewCallback);
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
            } else {
                repeat();
            }
        });
    }

    /** Back to continuous AF and whole-frame metering. */
    void resetFocus() {
        post(() -> {
            if (session == null || state != PREVIEW) return;
            preview.set(CaptureRequest.CONTROL_AF_REGIONS, null);
            preview.set(CaptureRequest.CONTROL_AE_REGIONS, null);
            if (lens.hasAf) {
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
                capture(preview.build(), null);
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
                if (lens.hasContinuousAf) {
                    preview.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
                }
            }
            repeat();
        });
    }

    // ---------------------------------------------------------------- camera thread

    private void post(Runnable r) {
        Handler h = bg;
        if (h != null) h.post(r);
    }

    private void openCamera() {
        final int gen = generation;
        try {
            manager.openCamera(lens.id, exec, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice d) {
                    if (gen != generation) { d.close(); return; }
                    device = d;
                    createSession();
                }
                @Override public void onDisconnected(CameraDevice d) {
                    d.close();
                    if (device == d) { device = null; endCapture(pendingCapture, null); }
                }
                @Override public void onError(CameraDevice d, int error) {
                    d.close();
                    if (device == d) { device = null; endCapture(pendingCapture, null); }
                    listener.onError("Camera " + lens.id + " error " + error);
                }
            });
        } catch (CameraAccessException | SecurityException | IllegalArgumentException e) {
            Log.e(TAG, "open " + lens.id, e);
            listener.onError("Can't open camera " + lens.id + ": " + e.getMessage());
        }
    }

    private void createSession() {
        final int gen = generation;
        Size ps = exp.previewSize != null ? exp.previewSize : lens.previewSize;
        Size stillSize = exp.stillSize != null ? exp.stillSize : lens.jpegSize;
        int stillFormat = exp.stillFormat != null ? exp.stillFormat : ImageFormat.JPEG;
        int stillImages = exp.stillMaxImages != null ? exp.stillMaxImages : 2;
        try {
            texture.setDefaultBufferSize(ps.getWidth(), ps.getHeight());
            previewSurface = new Surface(texture);
            jpegReader = exp.stillUsage != null
                    ? ImageReader.newInstance(stillSize.getWidth(), stillSize.getHeight(), stillFormat, stillImages, exp.stillUsage)
                    : ImageReader.newInstance(stillSize.getWidth(), stillSize.getHeight(), stillFormat, stillImages);
            jpegReader.setOnImageAvailableListener(this::onStill, bg);
            List<OutputConfiguration> outs = new ArrayList<>();
            outs.add(new OutputConfiguration(previewSurface));
            outs.add(new OutputConfiguration(jpegReader.getSurface()));
            if (raw) {
                rawReader = ImageReader.newInstance(lens.rawSize.getWidth(), lens.rawSize.getHeight(), ImageFormat.RAW_SENSOR, 2);
                rawReader.setOnImageAvailableListener(this::onRaw, bg);
                outs.add(new OutputConfiguration(rawReader.getSurface()));
            }
            if (exp.extraYuv != null) {
                // Experiment: an extra YUV stream (like MIUI's analysis callback) that the preview feeds.
                extraYuvReader = ImageReader.newInstance(exp.extraYuv.getWidth(), exp.extraYuv.getHeight(),
                        ImageFormat.YUV_420_888, 3);
                extraYuvReader.setOnImageAvailableListener(r -> {
                    Image img = r.acquireLatestImage();
                    if (img != null) img.close();
                }, bg);
                outs.add(new OutputConfiguration(extraYuvReader.getSurface()));
            }
            // A vendor operating mode (>= 0x8000) is passed straight through as the session type.
            int sessionType = exp.sessionType != null ? exp.sessionType : SessionConfiguration.SESSION_REGULAR;
            SessionConfiguration cfg = new SessionConfiguration(sessionType, outs, exec,
                    new CameraCaptureSession.StateCallback() {
                        @Override public void onConfigured(CameraCaptureSession s) {
                            if (gen != generation) { s.close(); return; }
                            session = s;
                            if (fromFile) {
                                Log.i(EXP_TAG, String.format(Locale.US,
                                        "session configured: type=0x%x preview=%s still=%s fmt=0x%x usage=%s maxImages=%d raw=%b extraYuv=%s",
                                        sessionType, ps, stillSize, stillFormat,
                                        exp.stillUsage == null ? "default" : "0x" + Long.toHexString(exp.stillUsage),
                                        stillImages, raw, exp.extraYuv));
                            }
                            startPreview();
                            listener.onOpened(lens, ps);
                        }
                        @Override public void onConfigureFailed(CameraCaptureSession s) {
                            Log.e(EXP_TAG, String.format(Locale.US, "session configuration FAILED: type=0x%x still=%s fmt=0x%x",
                                    sessionType, stillSize, stillFormat));
                            listener.onError("Camera " + lens.id + ": session configuration failed");
                        }
                    });
            if (!exp.session.isEmpty()) {
                CaptureRequest.Builder params = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                List<String> errors = new ArrayList<>();
                Experiment.apply(params, exp.session, errors);
                logErrors("session", errors);
                cfg.setSessionParameters(params.build());
            }
            dumpedPreview = false;
            device.createCaptureSession(cfg);
        } catch (CameraAccessException | RuntimeException e) {
            Log.e(TAG, "session " + lens.id, e);
            listener.onError("Session failed: " + e.getMessage());
        }
    }

    private void startPreview() {
        try {
            preview = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        } catch (CameraAccessException e) {
            listener.onError("Preview failed: " + e.getMessage());
            return;
        }
        preview.addTarget(previewSurface);
        if (extraYuvReader != null) preview.addTarget(extraYuvReader.getSurface());
        preview.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
        preview.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON);
        if (lens.hasContinuousAf) {
            preview.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        }
        if (lens.zoomRange != null) preview.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        applyManual(preview, true);
        if (!exp.preview.isEmpty()) {
            List<String> errors = new ArrayList<>();
            Experiment.apply(preview, exp.preview, errors);
            logErrors("preview", errors);
        }
        setState(PREVIEW);
        repeat();
    }

    private boolean manualShutter() {
        return mode == Mode.PRO && !fromFile && manualExposureNs != null;
    }

    /**
     * MIUI's Pro algorithm (miui-hal-spec.md 3.6): ISO through the Qualcomm priority keys (never
     * SENSOR_SENSITIVITY, which caps at 2000), exposure through CONTROL_MODE=OFF + exposure time,
     * and exposure priority with auto ISO. The preview clamps exposure to 125 ms and raises a manual
     * ISO to keep roughly the same brightness.
     */
    private void applyManual(CaptureRequest.Builder b, boolean forPreview) {
        if (mode != Mode.PRO || fromFile) return;
        Integer iso = manualIso;
        Long exposure = manualExposureNs;
        if (forPreview && exposure != null && exposure > PREVIEW_MAX_EXPOSURE_NS) {
            if (iso != null) iso = (int) Math.min(6400, iso * (double) exposure / PREVIEW_MAX_EXPOSURE_NS);
            exposure = PREVIEW_MAX_EXPOSURE_NS;
        }
        int select = 0;
        long priority = 0;
        Integer isoValue = null;
        if (iso != null) {
            priority = isoPriorityCode(iso);
            if (priority == 8) isoValue = iso;
        } else if (exposure != null) {
            select = 1;
            priority = exposure;
        }
        try {
            b.set(QTI_SELECT_PRIORITY, select);
            b.set(QTI_ISO_EXP_PRIORITY, priority);
            b.set(QTI_ISO_VALUE, isoValue);
        } catch (IllegalArgumentException e) {
            Log.w(TAG, "ISO/exposure priority keys not supported", e);
        }
        b.set(CaptureRequest.CONTROL_MODE, exposure != null ? CaptureRequest.CONTROL_MODE_OFF : CaptureRequest.CONTROL_MODE_AUTO);
        b.set(CaptureRequest.SENSOR_EXPOSURE_TIME, exposure);
    }

    /** Qualcomm iso_exp_priority codes: 2..7 = ISO 100..3200, 8 = the value in use_iso_value. */
    private static long isoPriorityCode(int iso) {
        switch (iso) {
            case 100: return 2;
            case 200: return 3;
            case 400: return 4;
            case 800: return 5;
            case 1600: return 6;
            case 3200: return 7;
            default: return 8;
        }
    }

    private void logErrors(String where, List<String> errors) {
        for (String e : errors) Log.e(EXP_TAG, where + ": " + e);
        if (!errors.isEmpty()) listener.onError(where + ": " + errors.get(0));
    }

    /** Logs every vendor key in a result (values truncated), one line each. */
    private static void dumpVendorKeys(String label, CaptureResult r) {
        int n = 0;
        for (CaptureResult.Key<?> k : r.getKeys()) {
            String name = k.getName();
            if (!(name.startsWith("xiaomi.") || name.startsWith("com.xiaomi.")
                    || name.startsWith("org.codeaurora.") || name.startsWith("com.qti."))) continue;
            String v;
            try {
                v = valueToString(r.get(k));
            } catch (RuntimeException e) {
                v = "<" + e.getClass().getSimpleName() + ">";
            }
            Log.i(EXP_TAG, label + " " + name + " = " + v);
            n++;
        }
        Log.i(EXP_TAG, label + ": " + n + " vendor keys");
    }

    private static String valueToString(Object v) {
        if (v == null) return "null";
        if (!v.getClass().isArray()) return String.valueOf(v);
        int len = java.lang.reflect.Array.getLength(v);
        StringBuilder sb = new StringBuilder("[");
        for (int i = 0; i < len && i < 32; i++) {
            if (i > 0) sb.append(',');
            sb.append(java.lang.reflect.Array.get(v, i));
        }
        if (len > 32) sb.append(",… (").append(len).append(')');
        return sb.append(']').toString();
    }

    private void repeat() {
        if (session == null) return;
        try {
            session.setRepeatingRequest(preview.build(), previewCallback, bg);
        } catch (CameraAccessException | IllegalStateException e) {
            Log.w(TAG, "repeat", e);
        }
    }

    private void capture(CaptureRequest req, CameraCaptureSession.CaptureCallback cb) {
        if (session == null) return;
        try {
            session.capture(req, cb, bg);
        } catch (CameraAccessException | IllegalStateException e) {
            Log.w(TAG, "capture", e);
        }
    }

    private void setState(int s) {
        state = s;
        stateSince = SystemClock.elapsedRealtime();
    }

    private boolean timedOut() {
        return SystemClock.elapsedRealtime() - stateSince > STATE_TIMEOUT_MS;
    }

    private final CameraCaptureSession.CaptureCallback previewCallback = new CameraCaptureSession.CaptureCallback() {
        @Override public void onCaptureProgressed(CameraCaptureSession s, CaptureRequest r, CaptureResult partial) {
            process(partial);
        }
        @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult result) {
            process(result);
        }
    };

    private void process(CaptureResult r) {
        Integer ae = r.get(CaptureResult.CONTROL_AE_STATE);
        switch (state) {
            case PREVIEW:
                if (r instanceof TotalCaptureResult) {
                    frames++;
                    if (fromFile && !dumpedPreview && frames > 10) {
                        // What the HAL reports by default, once per session (after 3A settles a little).
                        dumpedPreview = true;
                        dumpVendorKeys("preview[" + lens.id + "]", r);
                    }
                    if (frames % 15 == 0) listener.onStatus(status(r));
                }
                break;
            case WAIT_LOCK: {
                Integer af = r.get(CaptureResult.CONTROL_AF_STATE);
                boolean locked = !lens.hasAf || af == null
                        || af == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED
                        || af == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED
                        || timedOut();
                if (!locked) break;
                if (ae == null || ae == CaptureResult.CONTROL_AE_STATE_CONVERGED
                        || ae == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED
                        || ae == CaptureResult.CONTROL_AE_STATE_LOCKED) {
                    captureStill();
                } else {
                    runPrecapture();
                }
                break;
            }
            case WAIT_PRECAPTURE:
                if (ae == null || ae == CaptureResult.CONTROL_AE_STATE_PRECAPTURE
                        || ae == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED || timedOut()) {
                    setState(WAIT_NON_PRECAPTURE);
                }
                break;
            case WAIT_NON_PRECAPTURE:
                if (ae == null || ae != CaptureResult.CONTROL_AE_STATE_PRECAPTURE || timedOut()) captureStill();
                break;
            default:
                break;
        }
    }

    private void runPrecapture() {
        preview.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_START);
        setState(WAIT_PRECAPTURE);
        capture(preview.build(), previewCallback);
        preview.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    }

    private void captureStill() {
        setState(TAKING);
        CaptureRequest.Builder b;
        try {
            b = device.createCaptureRequest(exp.stillTemplate != null ? exp.stillTemplate : CameraDevice.TEMPLATE_STILL_CAPTURE);
        } catch (CameraAccessException | RuntimeException e) {
            endCapture(pendingCapture, "Capture failed: " + e.getMessage());
            unlock();
            return;
        }
        final int token = pendingCapture;
        b.addTarget(jpegReader.getSurface());
        if (Boolean.TRUE.equals(exp.stillWithPreview)) b.addTarget(previewSurface);
        if (raw) {
            b.addTarget(rawReader.getSurface());
            b.set(CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE, CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE_ON);
        }
        b.set(CaptureRequest.CONTROL_AF_MODE, preview.get(CaptureRequest.CONTROL_AF_MODE));
        b.set(CaptureRequest.CONTROL_AF_REGIONS, preview.get(CaptureRequest.CONTROL_AF_REGIONS));
        b.set(CaptureRequest.CONTROL_AE_REGIONS, preview.get(CaptureRequest.CONTROL_AE_REGIONS));
        b.set(CaptureRequest.JPEG_ORIENTATION, shotOrientation);
        b.set(CaptureRequest.JPEG_QUALITY, (byte) 95);
        if (lens.zoomRange != null) b.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        applyManual(b, false);
        if (!exp.still.isEmpty()) {
            List<String> errors = new ArrayList<>();
            Experiment.apply(b, exp.still, errors);
            logErrors("still", errors);
        }
        stillRequestedNs = SystemClock.elapsedRealtimeNanos();
        final boolean logStill = fromFile;
        String busy = fromFile ? null : mode.busyText();
        if (busy == null && manualExposureNs != null && manualShutter() && manualExposureNs >= 1_000_000_000L) {
            busy = String.format(Locale.US, "Exposing %.0f s…", manualExposureNs / 1e9);
        }
        if (busy != null) listener.onBusy(token, busy);
        capture(b.build(), new CameraCaptureSession.CaptureCallback() {
            @Override public void onCaptureStarted(CameraCaptureSession s, CaptureRequest r, long ts, long frame) {
                listener.onShutter();
            }
            @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult result) {
                if (s != session) return;   // a superseded session (e.g. RAW toggled); its state is gone
                Log.i(TAG, String.format(Locale.US, "%s still on camera %s: result after %d ms, ISO %s, %s ns",
                        mode.label, lens.id, (SystemClock.elapsedRealtimeNanos() - stillRequestedNs) / 1_000_000,
                        result.get(CaptureResult.SENSOR_SENSITIVITY), result.get(CaptureResult.SENSOR_EXPOSURE_TIME)));
                if (logStill) {
                    Log.i(EXP_TAG, String.format(Locale.US, "still result after %d ms: ISO %s exp %s ns frame %s ns boost %s",
                            (SystemClock.elapsedRealtimeNanos() - stillRequestedNs) / 1_000_000,
                            result.get(CaptureResult.SENSOR_SENSITIVITY), result.get(CaptureResult.SENSOR_EXPOSURE_TIME),
                            result.get(CaptureResult.SENSOR_FRAME_DURATION),
                            result.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST)));
                    dumpVendorKeys("still[" + lens.id + "]", result);
                }
                if (raw) {
                    Long ts = result.get(CaptureResult.SENSOR_TIMESTAMP);
                    if (ts != null) { rawResults.put(ts, result); writeDngIfReady(ts); }
                }
                unlock();
            }
            @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {
                if (s != session) return;
                endCapture(token, "Capture failed (reason " + f.getReason() + ")");
                unlock();
            }
            @Override public void onCaptureBufferLost(CameraCaptureSession s, CaptureRequest r, Surface target, long frame) {
                if (s != session || jpegReader == null || target != jpegReader.getSurface()) return;
                endCapture(token, "The camera dropped the photo");
            }
        });
    }

    /** Ends capture {@code token} without an image (no-op if it already ended). */
    private void endCapture(int token, String error) {
        if (token == 0 || token != pendingCapture) return;
        pendingCapture = 0;
        bg.removeCallbacks(captureWatchdog);
        listener.onBusy(token, null);
        if (error != null) listener.onError(error);
    }

    private void onCaptureTimeout() {
        if (pendingCapture == 0) return;
        Log.w(TAG, "capture " + pendingCapture + " timed out in state " + state);
        endCapture(pendingCapture, "Capture timed out");
        if (state != PREVIEW) unlock();
    }

    private void unlock() {
        if (session == null) return;
        if (lens.hasAf) {
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
            capture(preview.build(), null);
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
        }
        setState(PREVIEW);
        repeat();
    }

    private void onStill(ImageReader r) {
        int token = 0;
        try (Image img = r.acquireNextImage()) {
            if (img == null) return;
            // The image is here: the saver reports the end of this capture with the same token.
            token = pendingCapture;
            pendingCapture = 0;
            bg.removeCallbacks(captureWatchdog);
            if (fromFile) {
                Log.i(EXP_TAG, String.format(Locale.US, "still image %dx%d fmt=0x%x after %d ms",
                        img.getWidth(), img.getHeight(), img.getFormat(),
                        (SystemClock.elapsedRealtimeNanos() - stillRequestedNs) / 1_000_000));
            }
            if (img.getFormat() == ImageFormat.YUV_420_888) {
                saver.saveYuvAsJpeg(toNv21(img, exp.swapChroma), img.getWidth(), img.getHeight(), shotOrientation, token);
                return;
            }
            ByteBuffer buf = img.getPlanes()[0].getBuffer();
            byte[] data = new byte[buf.remaining()];
            buf.get(data);
            saver.saveJpeg(data, token);
        } catch (OutOfMemoryError e) {
            Log.e(TAG, "still too large for memory", e);
            if (token != 0) listener.onBusy(token, null);
            listener.onError("Out of memory handling the still image");
        }
    }

    /**
     * Packs a YUV_420_888 image into NV21 (Y plane, then interleaved V/U), honouring strides.
     * {@code swapChroma} corrects HAL output whose Cb and Cr planes are exchanged.
     */
    private static byte[] toNv21(Image img, boolean swapChroma) {
        int w = img.getWidth(), h = img.getHeight();
        byte[] out = new byte[w * h * 3 / 2];
        Image.Plane[] p = img.getPlanes();
        ByteBuffer y = p[0].getBuffer();
        int yRow = p[0].getRowStride();
        for (int row = 0; row < h; row++) {
            y.position(row * yRow);
            y.get(out, row * w, w);
        }
        ByteBuffer u = p[1].getBuffer(), v = p[2].getBuffer();
        if (swapChroma) { ByteBuffer t = u; u = v; v = t; }
        int uvRow = p[1].getRowStride(), uvPix = p[1].getPixelStride();
        int o = w * h;
        for (int row = 0; row < h / 2; row++) {
            int base = row * uvRow;
            for (int col = 0; col < w / 2; col++) {
                int i = base + col * uvPix;
                out[o++] = v.get(i);
                out[o++] = u.get(i);
            }
        }
        return out;
    }

    private void onRaw(ImageReader r) {
        Image img = r.acquireNextImage();
        if (img == null) return;
        rawImages.put(img.getTimestamp(), img);
        writeDngIfReady(img.getTimestamp());
    }

    private void writeDngIfReady(long ts) {
        Image img = rawImages.get(ts);
        TotalCaptureResult res = rawResults.get(ts);
        if (img == null || res == null) return;
        rawImages.remove(ts);
        rawResults.remove(ts);
        saver.saveDng(lens.chars, res, img, shotOrientation);
    }

    /** Clockwise rotation that makes the sensor image upright for the current device orientation. */
    private int jpegOrientation() {
        int o = deviceOrientation;
        if (o == OrientationEventListener.ORIENTATION_UNKNOWN) o = 0;
        int d = (o + 45) / 90 * 90 % 360;
        if (lens.isFront()) d = -d;
        return (lens.sensorOrientation + d + 360) % 360;
    }

    private String status(CaptureResult r) {
        Integer iso = r.get(CaptureResult.SENSOR_SENSITIVITY);
        Long exp = r.get(CaptureResult.SENSOR_EXPOSURE_TIME);
        Float fd = r.get(CaptureResult.LENS_FOCUS_DISTANCE);
        String shutter = exp == null ? "?" : exp >= 500_000_000L
                ? String.format(Locale.US, "%.1fs", exp / 1e9)
                : "1/" + Math.round(1e9 / exp);
        Float z = r.get(CaptureResult.CONTROL_ZOOM_RATIO);
        String where = lens.logical
                ? String.format(Locale.US, "%.1f×", z != null ? z : zoom)
                : lens.label;
        return String.format(Locale.US, "%s %s · id %s · ISO %s · %s%s",
                fromFile ? "Exp" : mode.label, where, lens.id, iso == null ? "?" : iso, shutter,
                fd == null || !lens.hasAf ? "" : String.format(Locale.US, " · %.0fcm", fd > 0 ? 100 / fd : 999));
    }

    private void closeSession() {
        endCapture(pendingCapture, null);   // its image can no longer arrive
        if (session != null) { session.close(); session = null; }
        if (jpegReader != null) { jpegReader.close(); jpegReader = null; }
        if (rawReader != null) { rawReader.close(); rawReader = null; }
        if (extraYuvReader != null) { extraYuvReader.close(); extraYuvReader = null; }
        for (Image i : rawImages.values()) i.close();
        rawImages.clear();
        rawResults.clear();
        if (previewSurface != null) { previewSurface.release(); previewSurface = null; }
        setState(PREVIEW);
    }

    private void closeCamera() {
        generation++;
        closeSession();
        if (device != null) { device.close(); device = null; }
    }
}
