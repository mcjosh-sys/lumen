package com.mcjosh.lumen;

import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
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
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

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
        /** Capture {@code token} ended without an image (failure, timeout or teardown). */
        void onCaptureLost(int token);
        void onError(String message);
        /** A short message for the user that is not an error (e.g. a background merge finished). */
        void onNotice(String message);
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
    private static final long LUMEN_AE_FRAME_NS = 33_333_333L;   // Lumen's AE runs the preview at 30 fps
    /** Pro limits: ISO through the QTI keys (above 2000 is digital gain) and the longest shutter offered. */
    private static final int MIN_ISO = 50, MAX_ISO = 6400;
    private static final long MIN_EXPOSURE_NS = 125_000L, MAX_EXPOSURE_NS = 30_000_000_000L;

    // Still-capture state machine: lock focus, run AE precapture, then shoot.
    private static final int PREVIEW = 0, WAIT_LOCK = 1, WAIT_PRECAPTURE = 2, WAIT_NON_PRECAPTURE = 3, TAKING = 4;
    private static final long STATE_TIMEOUT_MS = 1500;
    // AE/AF lock: give up waiting for focus and exposure to settle at the pressed point after this.
    private static final long LOCK_TIMEOUT_MS = 3000;
    // A preview frame this long at the analog ISO maximum means the preview AE ran out of range
    // (camera 0's slowest AE target range is 12 fps, ~83 ms).
    private static final long SATURATED_EXPOSURE_NS = 60_000_000L;
    /** Watchdog from shutter press to image (covers the AF/AE lock waits); multi-frame modes get more. */
    private static final long CAPTURE_TIMEOUT_MS = 12_000, SLOW_CAPTURE_TIMEOUT_MS = 25_000;

    private final CameraManager manager;
    private final Listener listener;
    private final MediaSaver saver;

    /** Capture tokens are unique across controllers: a stopped one may still report its last capture. */
    private static final AtomicInteger CAPTURE_SEQ = new AtomicInteger();

    private HandlerThread thread;
    private Handler bg;
    private Executor exec;
    private volatile boolean stopped;

    // Camera-thread state.
    private int generation;          // bumped on close; stale callbacks compare against it
    private Lens lens;
    private Mode mode = Mode.PHOTO;
    private float zoom = 1f;
    private Integer manualIso;       // Pro: null = auto
    private Long manualExposureNs;   // Pro: null = auto
    private double meteredProduct;   // Pro: ISO × seconds of the last settled auto-exposure preview frame, 0 = none
    private boolean meterSaturated;  // that frame hit the preview AE limits: the scene needs at least meteredProduct
    private Integer stillIso;        // Pro: the planned still ISO (see planStill), null = the HAL's choice
    private Long stillExposureNs;    // Pro: the planned still exposure, null = the HAL's choice
    // 3A state from preview results of the current epoch only. The epoch changes whenever the
    // preview's 3A inputs change (tap, lock, EV, manual values); requests already in flight carry
    // the old one, so their AF/AE states say nothing about the new settings.
    private int epoch3a;
    private int freshFrames;         // preview results of the current epoch so far
    private Integer lastAfState, lastAeState;
    private boolean pressQueued;     // shutter pressed after the image arrived but before the result
    private Runnable queuedFocus;    // a tap in that same window, run when the capture ends
    private boolean rawWanted;       // the RAW button (the recipe or file may override it, see wantRaw)
    private boolean afTriggered;     // the capture in flight started an AF scan that unlock() must cancel
    private int evSteps;             // AE compensation in lens.evStep units
    private boolean aeLocked;        // AE/AF lock held at the tapped point
    private boolean lockPending;     // lock AE once focus and exposure settle on the tapped point
    private long lockRequestedAt;
    private ShotInfo currentShot;
    private String activePhysicalId; // logical camera: the physical camera of the latest result (logged)
    private boolean rawSkipNoted;    // told the user this session that a shot had no DNG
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
    private int pendingCapture;      // token of the capture in flight, 0 = none
    private final Runnable captureWatchdog = this::onCaptureTimeout;
    private final Map<Long, Image> rawImages = new HashMap<>();
    private final Map<Long, TotalCaptureResult> rawResults = new HashMap<>();
    private final java.util.Set<Long> rawDropped = new java.util.HashSet<>();   // failed shots' RAW timestamps
    private final List<PhysOut> physOuts = new ArrayList<>();   // experiment: physical camera streams
    private RawRing ring;            // experiment E23: RAW ring on the repeating request
    // Lumen's AE (ring.ae, Merge mode): the ring's latest decision, which preview and stills request
    // with the HAL's AE off. Null until the ring's first decision: the HAL's AE runs until then.
    private Long aeExposureNs;
    private int aeIso, aeBoost;

    /**
     * An experiment stream bound to one physical camera, with the current shot's frame and physical
     * result waiting to pair. Pairing is per shot, not by timestamp: with ZSL the physical result's
     * timestamp is not the frame's (docs/device-results.md E33).
     */
    private static final class PhysOut {
        final Experiment.PhysStream stream;
        final CameraCharacteristics chars;
        final ImageReader reader;
        Image image;
        CaptureResult result;

        /** Drops what an earlier shot left unpaired, so it never holds one of the reader's buffers. */
        void reset() {
            if (image != null) image.close();
            image = null;
            result = null;
        }

        PhysOut(Experiment.PhysStream stream, CameraCharacteristics chars, ImageReader reader) {
            this.stream = stream;
            this.chars = chars;
            this.reader = reader;
        }
    }

    private volatile int deviceOrientation;

    // The active recipe: the mode's built-in one, or a developer experiment file (see Experiment)
    // when that file is non-empty. Reloaded on every camera open.
    static final String EXP_TAG = "LumenExp";
    private final File experimentFile;
    private final File cacheDir;     // internal app storage (E23 write test)
    private final android.content.Context app;
    private Experiment exp = new Experiment();
    private boolean fromFile;
    private boolean dumpedPreview;
    private long stillRequestedNs;

    CameraController(CameraManager manager, Listener listener, MediaSaver saver, File experimentFile,
                     android.content.Context context) {
        this.manager = manager;
        this.listener = listener;
        this.saver = saver;
        this.experimentFile = experimentFile;
        this.app = context.getApplicationContext();
        this.cacheDir = app.getCacheDir();
    }

    /**
     * Merge mode with Lumen's photo: what a press has produced so far. Its HAL JPEG waits here for
     * the merge, and is saved only if the merge or the photo fails. Guarded by {@link #presses}.
     */
    private static final class Press {
        final int token;
        final long createdMs;
        ShotInfo shot;        // for the photo's EXIF: the press's, then the still's (with its result)
        byte[] halJpeg;       // the HAL's JPEG once it is in
        boolean stillDone;    // the still came in (or never will)
        Boolean photoOk;      // null: merging; then whether Lumen's photo was saved
        Press(int token, ShotInfo shot) {
            this.token = token;
            this.shot = shot;
            this.createdMs = System.currentTimeMillis();
        }
    }
    private final java.util.Map<Integer, Press> presses = new java.util.HashMap<>();

    /** Acts on what press p has once both its still and its merge are in (either thread). */
    private void settle(Press p) {
        byte[] fallback = null;
        synchronized (presses) {
            // The still and the merge can both see the press complete: only the first claims it.
            if (p.photoOk == null || !p.stillDone || presses.remove(p.token) != p) return;
            if (p.halJpeg != null) {
                if (!p.photoOk) fallback = p.halJpeg;
                else if (exp.ringHalJpeg) saver.saveJpegCopy(p.halJpeg, "_HAL");
            }
        }
        if (fallback != null) saver.saveJpeg(fallback, p.token);
    }

    /** Merge mode: publishes the ring's merged DNGs and photos (called on the ring's io thread). */
    private final RawRing.MergeSink mergeSink = new RawRing.MergeSink() {
        @Override public void onMergeStarted(int frames) {
            listener.onNotice("Merging " + frames + " frames…");
        }
        @Override public void onMerged(File dng, File jpeg, int frames, long elapsedMs, String report, int id) {
            Press p;
            ShotInfo shot;
            synchronized (presses) {
                p = presses.get(id);
                shot = p != null ? p.shot : null;
            }
            if (p != null) {
                if (jpeg != null) saver.savePhoto(jpeg, shot, p.token);
                synchronized (presses) { p.photoOk = jpeg != null; }
                if (jpeg == null) listener.onNotice("Lumen photo failed, keeping the HAL's JPEG");
                settle(p);
            } else if (jpeg != null) {
                jpeg.delete();
            }
            final boolean photo = jpeg != null;
            saver.saveFile(dng, "_MERGE", "dng", "image/x-adobe-dng", uri -> listener.onNotice(uri != null
                    ? String.format(Locale.US, "Merged %s saved (%d frames, %.1f s)", photo ? "photo and DNG" : "DNG",
                            frames, elapsedMs / 1000.0)
                    : "Merged DNG could not be saved"));
        }
        @Override public void onMergeFailed(String message, int id) {
            listener.onNotice(message);
            Press p;
            synchronized (presses) {
                p = presses.get(id);
                if (p != null) p.photoOk = false;
            }
            if (p != null) settle(p);
        }
    };

    private String appVersion() {
        try {
            return "Lumen " + app.getPackageManager().getPackageInfo(app.getPackageName(), 0).versionName;
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {
            return "Lumen";
        }
    }

    // ---------------------------------------------------------------- public API (any thread)

    /**
     * Starts the camera thread. {@code previousClose} is the latch from the previous controller's
     * {@link #stop()}: the camera is not reopened before that controller has closed it.
     */
    void start(CountDownLatch previousClose) {
        if (thread != null || stopped) return;
        thread = new HandlerThread("camera");
        thread.start();
        Handler h = new Handler(thread.getLooper());
        bg = h;
        exec = h::post;
        if (previousClose != null && previousClose.getCount() > 0) {
            h.post(() -> {
                try {
                    if (!previousClose.await(3, TimeUnit.SECONDS)) Log.w(TAG, "previous camera close still running");
                } catch (InterruptedException ignored) { }
            });
        }
    }

    /**
     * Closes the camera on the camera thread without blocking the caller: device.close() waits for
     * the HAL (about 0.6 s after a 108MP session). The returned latch opens once the camera is closed.
     * A stopped controller cannot be restarted; make a new one.
     */
    CountDownLatch stop() {
        CountDownLatch closed = new CountDownLatch(1);
        if (thread == null || stopped) {
            closed.countDown();
            return closed;
        }
        stopped = true;   // public calls are ignored from now on
        HandlerThread t = thread;
        Handler h = bg;
        h.post(() -> {
            try {
                closeCamera();
            } finally {
                closed.countDown();
            }
            // Late device and session callbacks (onClosed, or onOpened from an open that raced the
            // stop) still land on this thread, where the generation checks close or ignore them.
            h.postDelayed(t::quitSafely, 2000);
        });
        return closed;
    }

    void open(Lens l, Mode m, SurfaceTexture st, boolean useRaw, float zoomRatio) {
        post(() -> {
            closeCamera();
            lens = l;
            mode = m;
            texture = st;
            evSteps = 0;
            aeLocked = false;
            lockPending = false;
            rawSkipNoted = false;
            zoom = clampZoom(zoomRatio);
            loadRecipe();
            rawWanted = useRaw;
            raw = wantRaw();
            openCamera();
        });
    }

    private void loadRecipe() {
        Experiment file = Experiment.load(experimentFile, name -> {
            Mode m = Mode.named(name);
            return m == null ? null : m.recipeText(lens);
        });
        for (String p : file.problems) Log.w(EXP_TAG, "experiment: " + p);
        if (!file.problems.isEmpty()) listener.onError("Experiment file: " + file.problems.get(0));
        fromFile = !file.isEmpty();
        if (fromFile) {
            exp = file;
            Log.i(EXP_TAG, "experiment active for camera " + lens.id + ": " + exp.entryCount() + " entries");
            if (exp.nativeBench) {
                // Off the camera thread: the benchmark takes about a second.
                new Thread(() -> {
                    for (String line : NativeCore.report(4000, 3000, 10).split("\n")) {
                        Log.i(EXP_TAG, "native: " + line);
                    }
                }, "native-bench").start();
            }
        } else {
            exp = mode.recipe(lens);
        }
    }

    /**
     * Rebuilds the session with or without the RAW stream. The new preview starts from continuous
     * AF and whole-frame metering, so an AE/AF lock is dropped (the UI clears its lock too).
     */
    void setRaw(boolean on) {
        post(() -> {
            rawWanted = on;
            if (lens == null || device == null) return;   // applied when the device opens
            boolean want = wantRaw();
            if (want != raw) {
                raw = want;
                aeLocked = false;
                lockPending = false;
                closeSession();
                createSession();   // reports onOpened when configured
                return;
            }
            // Nothing to rebuild (e.g. the experiment file fixes RAW): still drop the lock as the UI
            // did, and tell it the session is ready again.
            clearFocusLock();
            if (session != null) listener.onOpened(lens, exp.previewSize != null ? exp.previewSize : lens.previewSize);
        });
    }

    /**
     * RAW stream wanted for this session: the file's or recipe's setting, else the button where the
     * mode allows RAW. An experiment file gets RAW only from its own "raw = on": a RAW stream next to
     * some vendor sessions crashes the camera HAL (108MP, docs/device-results.md E25).
     */
    private boolean wantRaw() {
        return (exp.raw != null ? exp.raw : !fromFile && rawWanted && mode.allowsRaw(lens)) && lens.rawSize != null;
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
            boolean changed = !java.util.Objects.equals(iso, manualIso) || !java.util.Objects.equals(exposureNs, manualExposureNs);
            boolean wasManual = manualIso != null && manualExposureNs != null;
            boolean nowManual = iso != null && exposureNs != null;
            manualIso = iso;
            manualExposureNs = exposureNs;
            if (wasManual != nowManual) {
                // The preview switches between manual values and full-auto metering: what was
                // metered before says nothing about the scene now.
                meteredProduct = 0;
                meterSaturated = false;
            }
            if (preview == null) return;
            applyManual(preview, true);
            // Only a change of the preview request itself invalidates the AE state.
            if (wasManual != nowManual || (nowManual && changed)) bump3a(false);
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
            if (session == null || pendingCapture != 0) return;
            if (state != PREVIEW) {
                // The last shot's image is in (so the UI re-armed) but its capture result is not:
                // take this one as soon as it is (unlock()).
                if (state == TAKING) pressQueued = true;
                return;
            }
            startCapture();
        });
    }

    private void startCapture() {
        shotOrientation = jpegOrientation();
        pendingCapture = CAPTURE_SEQ.incrementAndGet();
        // E23 bursts: the ring's held frames are from before the press (zero shutter lag).
        if (ring != null) {
            long now = System.currentTimeMillis();
            if (photoFromMerge()) {
                synchronized (presses) {
                    // A press whose still never came (a lost capture) is dropped after a minute.
                    presses.values().removeIf(p -> now - p.createdMs > 60_000);
                    presses.put(pendingCapture, new Press(pendingCapture,
                            new ShotInfo(lens, shotOrientation, now, ShotInfo.PROGRAM_AUTO)));
                }
            }
            ring.burst(android.os.SystemClock.elapsedRealtimeNanos(), shotOrientation, now, pendingCapture);
        }
        listener.onBusy(pendingCapture, "");
        armWatchdog(manualShutter() ? manualExposureNs : 0);
        afTriggered = false;
        // With both Pro values manual, or Lumen's AE in charge, the HAL's AE is off and there is
        // nothing to wait for but focus.
        if (proAllManual() || (focusSettled() && (lumenAe() || exposureSettled()))) {
            // Like MIUI (AF_TRIGGER stays IDLE): no lock sequence when 3A has already settled.
            captureStill();
        } else if (lens.hasAf && !focusSettled()) {
            // Scan for focus. Only results from the trigger on decide: in-flight frames would still
            // report the state before the scan.
            afTriggered = true;
            bump3a(false);
            setState(WAIT_LOCK);
            repeat();
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
            capture(preview.build(), previewCallback);
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
        } else {
            // Focus is held (or there is no AF): wait for exposure only, without restarting AF.
            setState(WAIT_LOCK);
        }
    }

    /** Focus has settled per a result of the current 3A epoch (always true without AF). */
    private boolean focusSettled() {
        return !lens.hasAf || (lastAfState != null
                && (lastAfState == CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED
                    || lastAfState == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED));
    }

    /** Exposure has settled per a result of the current 3A epoch; no result yet means unknown. */
    private boolean exposureSettled() {
        return lastAeState != null && (lastAeState == CaptureResult.CONTROL_AE_STATE_CONVERGED
                || lastAeState == CaptureResult.CONTROL_AE_STATE_LOCKED
                || lastAeState == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED);
    }

    /**
     * The preview's 3A inputs changed: from now on only results of requests built after this call
     * count for 3A decisions (instant capture, AE/AF lock, Pro metering).
     */
    private void bump3a(boolean afInputsChanged) {
        epoch3a++;
        freshFrames = 0;
        if (afInputsChanged) lastAfState = null;
        lastAeState = null;
        if (preview != null) preview.setTag(epoch3a);
    }

    private boolean fresh(CaptureResult r) {
        Object tag = r.getRequest().getTag();
        return tag instanceof Integer && (Integer) tag == epoch3a;
    }

    /** (Re)starts the capture watchdog; multi-frame modes and long exposures get more time. */
    private void armWatchdog(long exposureNs) {
        long timeout = (!fromFile && mode.busyText() != null ? SLOW_CAPTURE_TIMEOUT_MS : CAPTURE_TIMEOUT_MS)
                + exposureNs / 1_000_000L;
        bg.removeCallbacks(captureWatchdog);
        bg.postDelayed(captureWatchdog, timeout);
    }

    /** Exposure compensation in lens.evStep units (clamped to the lens range). */
    void setEv(int steps) {
        post(() -> {
            if (lens == null) return;
            evSteps = Math.max(lens.evRange.getLower(), Math.min(lens.evRange.getUpper(), steps));
            if (preview == null) return;
            preview.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, evSteps);
            bump3a(false);
            if (state == PREVIEW) repeat();
        });
    }

    /**
     * Tap to focus/meter at a normalised point of the portrait preview (0..1). With {@code lock},
     * exposure is locked as soon as focus and exposure have settled there (AE/AF lock).
     */
    void focusAt(float nx, float ny, boolean lock) {
        post(() -> {
            if (session == null) return;
            if (state != PREVIEW) {
                // The UI only allows taps between a shot's image and its result (it re-armed):
                // apply the tap when the capture ends.
                if (state == TAKING && pendingCapture == 0) queuedFocus = () -> doFocus(nx, ny, lock);
                return;
            }
            doFocus(nx, ny, lock);
        });
    }

    private void doFocus(float nx, float ny, boolean lock) {
        aeLocked = false;
        lockPending = lock;
        lockRequestedAt = SystemClock.elapsedRealtime();
        preview.set(CaptureRequest.CONTROL_AE_LOCK, false);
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
        if (lens.hasAf) preview.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO);
        bump3a(true);
        if (lens.hasAf) {
            repeat();
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
            capture(preview.build(), previewCallback);
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
        } else {
            repeat();
        }
    }

    /**
     * Back to continuous AF, whole-frame metering, no lock and no exposure compensation. Applied
     * whatever the state: during a capture the cleared request takes over when it ends (unlock()).
     */
    void resetFocus() {
        post(() -> {
            evSteps = 0;
            queuedFocus = null;
            if (preview != null) preview.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, 0);
            clearFocusLock();
        });
    }

    /** Continuous AF and whole-frame metering without a lock; EV is left alone. */
    private void clearFocusLock() {
        aeLocked = false;
        lockPending = false;
        if (preview == null) return;   // startPreview starts from the cleared state
        boolean live = session != null && state == PREVIEW;
        preview.set(CaptureRequest.CONTROL_AE_LOCK, false);
        preview.set(CaptureRequest.CONTROL_AF_REGIONS, null);
        preview.set(CaptureRequest.CONTROL_AE_REGIONS, null);
        if (lens.hasAf) {
            if (live) {
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
                capture(preview.build(), null);
                preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
            }
            if (lens.hasContinuousAf) {
                preview.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
            }
        }
        bump3a(true);
        if (live) repeat();
    }

    // ---------------------------------------------------------------- camera thread

    private void post(Runnable r) {
        Handler h = bg;
        if (h != null && !stopped) h.post(r);
    }

    private void openCamera() {
        final int gen = generation;
        try {
            manager.openCamera(lens.id, exec, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice d) {
                    if (gen != generation) { d.close(); return; }
                    device = d;
                    raw = wantRaw();   // the RAW button may have changed while opening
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
        aeExposureNs = null;   // a new session starts on the HAL's AE (Lumen's takes over if the ring has it)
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
            for (Experiment.PhysStream ps2 : exp.phys) {
                CameraCharacteristics pc = manager.getCameraCharacteristics(ps2.id);
                Size sz = ps2.size;
                if (sz == null) {
                    StreamConfigurationMap m = pc.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
                    Size[] sizes = m == null ? null : m.getOutputSizes(ps2.format);
                    if (sizes != null) for (Size c : sizes) {
                        if (sz == null || (long) c.getWidth() * c.getHeight() > (long) sz.getWidth() * sz.getHeight()) sz = c;
                    }
                    if (sz == null) throw new IllegalArgumentException("camera " + ps2.id + " has no size for " + ps2);
                }
                ImageReader pr = ImageReader.newInstance(sz.getWidth(), sz.getHeight(), ps2.format, 2);
                PhysOut po = new PhysOut(ps2, pc, pr);
                pr.setOnImageAvailableListener(r -> onPhysImage(po), bg);
                OutputConfiguration oc = new OutputConfiguration(pr.getSurface());
                oc.setPhysicalCameraId(ps2.id);
                outs.add(oc);
                physOuts.add(po);
                Log.i(EXP_TAG, "physical stream " + ps2 + " -> " + sz);
            }
            if (exp.ring) {
                RawRing.Config c = new RawRing.Config();
                c.app = appVersion();
                c.cameraId = lens.id;
                c.chars = lens.chars;
                c.format = exp.ringFormat;
                c.maxImages = exp.ringMaxImages;
                c.hold = exp.ringHold;
                c.seconds = exp.ringSeconds;
                c.snapshotAt = exp.ringSnapshot;
                c.burstDir = exp.ringBurst ? new File(experimentFile.getParentFile(), "bursts") : null;
                c.merge = exp.ringMerge ? mergeSink : null;
                c.photo = exp.ringPhoto;
                c.poolGpu = exp.ringGpu;
                c.mergeGpu = exp.ringMergeGpu;
                c.workDir = cacheDir;
                c.calibrationDir = new File(app.getFilesDir(), "calibration");
                c.sensors = app.getSystemService(android.hardware.SensorManager.class);
                c.writeTestDirs = new File[] {cacheDir, experimentFile.getParentFile()};
                final RawRing[] self = new RawRing[1];
                if (exp.ringAe) {
                    c.ae = (t, iso, boost) -> post(() -> {
                        if (gen == generation && ring != null && ring == self[0]) applyLumenAe(t, iso, boost);
                    });
                }
                ring = RawRing.create(c);
                self[0] = ring;
                if (ring != null) outs.add(new OutputConfiguration(ring.reader.getSurface()));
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
                                        "session configured: type=0x%x preview=%s still=%s fmt=0x%x usage=%s maxImages=%d raw=%b extraYuv=%s phys=%s ring=%b",
                                        sessionType, ps, stillSize, stillFormat,
                                        exp.stillUsage == null ? "default" : "0x" + Long.toHexString(exp.stillUsage),
                                        stillImages, raw, exp.extraYuv, exp.phys, ring != null));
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
        activePhysicalId = null;
        preview.addTarget(previewSurface);
        if (extraYuvReader != null) preview.addTarget(extraYuvReader.getSurface());
        if (ring != null) preview.addTarget(ring.reader.getSurface());
        preview.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
        preview.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON);
        if (lens.hasContinuousAf) {
            preview.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        }
        if (lens.zoomRange != null) preview.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        preview.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, evSteps);
        preview.set(CaptureRequest.CONTROL_AE_LOCK, aeLocked);
        applyManual(preview, true);
        if (lumenAe()) setLumenAe(preview);
        bump3a(true);
        meteredProduct = 0;
        meterSaturated = false;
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

    private boolean proAllManual() {
        return manualShutter() && manualIso != null;
    }

    /** Pro with exactly one of ISO and shutter on auto: Lumen meters and computes the other. */
    private boolean proMetering() {
        return mode == Mode.PRO && !fromFile && (manualIso == null) != (manualExposureNs == null);
    }

    /** Pro keeps metering its auto preview frames (manual frames are skipped in meter()). */
    private boolean proMeters() {
        return mode == Mode.PRO && !fromFile;
    }

    private int analogMaxIso() {
        Integer m = lens.chars.get(android.hardware.camera2.CameraCharacteristics.SENSOR_MAX_ANALOG_SENSITIVITY);
        return m != null && m > 0 ? m : 2000;
    }

    /**
     * MIUI's Pro algorithm (miui-hal-spec.md 3.6): ISO through the Qualcomm priority keys (never
     * SENSOR_SENSITIVITY, which caps at 2000), exposure through CONTROL_MODE=OFF + exposure time.
     *
     * <p>With both values manual the preview uses them, clamping exposure to 125 ms and raising the
     * ISO to keep roughly the same brightness. With one value on auto the preview runs full auto
     * exposure, so Lumen can meter the scene, and the still gets the other value computed from that
     * metering ({@link #planStill}). The HAL's own priority modes fall short: ISO priority stops at
     * ~83 ms (the slowest AE range is 12 fps) and shutter priority at ISO 2000 (device-results.md).
     */
    private void applyManual(CaptureRequest.Builder b, boolean forPreview) {
        if (mode != Mode.PRO || fromFile) return;
        Integer iso;
        Long exposure;
        if (forPreview) {
            boolean bothManual = manualIso != null && manualExposureNs != null;
            iso = bothManual ? manualIso : null;
            exposure = bothManual ? manualExposureNs : null;
            if (exposure != null && exposure > PREVIEW_MAX_EXPOSURE_NS) {
                iso = (int) Math.min(MAX_ISO, iso * (double) exposure / PREVIEW_MAX_EXPOSURE_NS);
                exposure = PREVIEW_MAX_EXPOSURE_NS;
            }
        } else {
            iso = stillIso;
            exposure = stillExposureNs;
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

    private boolean lumenAe() {
        return aeExposureNs != null;
    }

    /** Merge mode's picture is Lumen's photo of the merge (the HAL's JPEG is the fallback). */
    private boolean photoFromMerge() {
        return ring != null && exp.ringMerge && exp.ringPhoto && NativeCore.AVAILABLE;
    }

    /** Lumen's AE decided new values (camera thread): the preview requests them from now on. */
    private void applyLumenAe(long exposureNs, int iso, int boost) {
        boolean first = aeExposureNs == null;
        aeExposureNs = exposureNs;
        aeIso = iso;
        aeBoost = boost;
        if (first) {
            Log.i(TAG, String.format(Locale.US, "Lumen AE takes over: %.2f ms, ISO %d, boost %.2f",
                    exposureNs / 1e6, iso, boost / 100.0));
        }
        if (preview == null) return;
        setLumenAe(preview);
        // During a capture the request is re-sent when it ends (unlock()).
        if (state == PREVIEW) repeat();
    }

    /** The HAL's AE off, Lumen's exposure, ISO and post-RAW boost on, at 30 fps. */
    private void setLumenAe(CaptureRequest.Builder b) {
        b.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_OFF);
        b.set(CaptureRequest.SENSOR_EXPOSURE_TIME, aeExposureNs);
        b.set(CaptureRequest.SENSOR_SENSITIVITY, aeIso);
        b.set(CaptureRequest.SENSOR_FRAME_DURATION, Math.max(LUMEN_AE_FRAME_NS, aeExposureNs));
        b.set(CaptureRequest.CONTROL_POST_RAW_SENSITIVITY_BOOST, aeBoost);
    }

    /**
     * Hands the ring what Lumen's AE takes from the UI: exposure compensation, the tapped metering
     * point (else the frame's centre, widely weighted) and the AE lock.
     */
    private void pushAeControls() {
        float cx = 0.5f, cy = 0.5f, sigma = 0.2f;
        MeteringRectangle[] m = preview.get(CaptureRequest.CONTROL_AE_REGIONS);
        Rect a = lens.activeArray;
        // A tap's region (doFocus); the template's default is the whole frame with no weight.
        if (m != null && m.length > 0 && m[0].getMeteringWeight() > 0 && a != null
                && m[0].getWidth() < a.width() / 2 && m[0].getHeight() < a.height() / 2) {
            Rect r = m[0].getRect();
            cx = (r.exactCenterX() - a.left) / a.width();
            cy = (r.exactCenterY() - a.top) / a.height();
            sigma = 0.06f;
        }
        ring.setAeControls(evSteps * lens.evStep, cx, cy, sigma, aeLocked);
    }

    /**
     * Sets {@link #stillIso} and {@link #stillExposureNs} for the next Pro still: manual values as
     * set, and a value left on auto computed so that ISO × exposure matches the metered auto
     * exposure. Without a metering yet, the auto value stays with the HAL.
     */
    private void planStill() {
        stillIso = manualIso;
        stillExposureNs = manualExposureNs;
        if (!proMetering() || meteredProduct <= 0) return;
        if (manualIso != null) {
            // ISO priority. A saturated metering is a lower bound, so the shot may be dark; the
            // status line marks the shutter with "≥".
            stillExposureNs = Math.max(MIN_EXPOSURE_NS,
                    Math.min(MAX_EXPOSURE_NS, Math.round(meteredProduct / manualIso * 1e9)));
        } else {
            long iso = Math.round(meteredProduct * 1e9 / manualExposureNs);
            // Shutter priority. When the preview AE ran out of range the metering only says "at
            // least"; the HAL's own exposure priority still gets the ISO right up to its analog
            // maximum (device-results.md), so leave the ISO to it unless even the lower bound
            // needs more.
            if (meterSaturated && iso <= analogMaxIso()) {
                stillIso = null;
                return;
            }
            stillIso = (int) Math.max(MIN_ISO, Math.min(MAX_ISO, iso));
        }
    }

    /**
     * Records ISO × exposure of a settled auto-exposure preview frame (digital boost included), and
     * whether the preview AE was at its limits (then the scene needs at least that much).
     */
    private void meter(CaptureResult r) {
        Integer control = r.getRequest().get(CaptureRequest.CONTROL_MODE);
        if (control == null || control != CaptureRequest.CONTROL_MODE_AUTO) return;   // a manual frame
        Integer ae = r.get(CaptureResult.CONTROL_AE_STATE);
        if (ae != null && ae != CaptureResult.CONTROL_AE_STATE_CONVERGED
                && ae != CaptureResult.CONTROL_AE_STATE_LOCKED
                && ae != CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED) return;
        Integer iso = r.get(CaptureResult.SENSOR_SENSITIVITY);
        Long t = r.get(CaptureResult.SENSOR_EXPOSURE_TIME);
        if (iso == null || t == null || iso <= 0 || t <= 0) return;
        Integer boost = r.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST);
        double gain = boost != null && boost > 100 ? boost / 100.0 : 1;
        meteredProduct = iso * gain * t / 1e9;
        meterSaturated = (ae != null && ae == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED)
                || (iso >= analogMaxIso() * 0.95 && t >= SATURATED_EXPOSURE_NS);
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
        if (ring != null) pushAeControls();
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
            if (ring != null) ring.onResult(result);
            process(result);
        }
        @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {
            if (ring != null) ring.onFailed();
        }
        @Override public void onCaptureBufferLost(CameraCaptureSession s, CaptureRequest r, Surface target, long frame) {
            if (ring != null && target == ring.reader.getSurface()) ring.onLost();
        }
    };

    private void process(CaptureResult r) {
        Integer ae = r.get(CaptureResult.CONTROL_AE_STATE);
        boolean total = r instanceof TotalCaptureResult;
        if (total && lens.logical) {
            String pid = r.get(CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID);
            if (pid != null && !pid.equals(activePhysicalId)) {
                Log.i(TAG, String.format(Locale.US, "camera %s: physical camera %s active at %.2f×", lens.id, pid, zoom));
                activePhysicalId = pid;
            }
        }
        boolean fresh = fresh(r);
        // Pro metering continues through the lock/precapture wait, so a shot that waited for AE
        // is planned from the converged exposure rather than from before the press.
        if (total && fresh && state != PREVIEW && state != TAKING && proMeters()) meter(r);
        // The lock/precapture waits decide on whole results of the current epoch only, so the
        // frame that releases the shot has been metered and is not from before the press.
        if ((state == WAIT_LOCK || state == WAIT_PRECAPTURE || state == WAIT_NON_PRECAPTURE)
                && !(total && fresh) && !timedOut()) return;
        switch (state) {
            case PREVIEW:
                if (total) {
                    if (fresh) {
                        freshFrames++;
                        Integer af = r.get(CaptureResult.CONTROL_AF_STATE);
                        if (af != null) lastAfState = af;
                        if (ae != null) lastAeState = ae;
                        if (proMeters()) meter(r);
                    }
                    if (lockPending && ((fresh && lockReady(ae))
                            || SystemClock.elapsedRealtime() - lockRequestedAt > LOCK_TIMEOUT_MS)) {
                        Log.i(TAG, String.format(Locale.US, "AE/AF lock after %d ms (%s, %d fresh frames)",
                                SystemClock.elapsedRealtime() - lockRequestedAt,
                                fresh && lockReady(ae) ? "settled" : "timeout", freshFrames));
                        lockPending = false;
                        aeLocked = true;
                        preview.set(CaptureRequest.CONTROL_AE_LOCK, true);
                        repeat();
                    }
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
                boolean locked = !lens.hasAf || !afTriggered || af == null
                        || af == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED
                        || af == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED
                        || timedOut();
                if (!locked) break;
                if (lumenAe() || ae == null || ae == CaptureResult.CONTROL_AE_STATE_CONVERGED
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
                if (ae == null || ae != CaptureResult.CONTROL_AE_STATE_PRECAPTURE || timedOut()) {
                    boolean settled = total && fresh && ae != null && (ae == CaptureResult.CONTROL_AE_STATE_CONVERGED
                            || ae == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED
                            || ae == CaptureResult.CONTROL_AE_STATE_LOCKED);
                    // AE never settled: a Pro metering from before the press may be of another
                    // scene, so leave the auto value to the HAL.
                    if (!settled && proMetering()) meteredProduct = 0;
                    captureStill();
                }
                break;
            default:
                break;
        }
    }

    /**
     * AE/AF lock evidence from a result of the current epoch: the tap's AF scan has finished
     * (AUTO mode, so a LOCKED state) and AE has re-converged on the tapped point. A few frames are
     * required because AE reports on stats a frame or two behind the new metering region.
     */
    private boolean lockReady(Integer ae) {
        boolean focused = !lens.hasAf || (lastAfState != null
                && (lastAfState == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED
                    || lastAfState == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED));
        // Lumen's AE reports no state: give it a few frames on the new metering point instead.
        if (lumenAe()) return focused && freshFrames >= 8;
        return focused && freshFrames >= 3 && ae != null && (ae == CaptureResult.CONTROL_AE_STATE_CONVERGED
                || ae == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED);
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
        // On a logical camera the RAW frame may come from another sensor than the photo (vili camera 4
        // at 0.6×). It is captured anyway, which E24 showed costs the HAL graph nothing, and the
        // still's own result decides whether it becomes a DNG (writeDngIfReady): a camera id from
        // the preview can be stale right after a zoom change.
        if (raw) {
            b.addTarget(rawReader.getSurface());
            b.set(CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE, CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE_ON);
        }
        for (PhysOut po : physOuts) po.reset();
        if (!exp.physSeparate) for (PhysOut po : physOuts) b.addTarget(po.reader.getSurface());
        b.set(CaptureRequest.CONTROL_AF_MODE, preview.get(CaptureRequest.CONTROL_AF_MODE));
        b.set(CaptureRequest.CONTROL_AF_REGIONS, preview.get(CaptureRequest.CONTROL_AF_REGIONS));
        b.set(CaptureRequest.CONTROL_AE_REGIONS, preview.get(CaptureRequest.CONTROL_AE_REGIONS));
        b.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, evSteps);
        b.set(CaptureRequest.CONTROL_AE_LOCK, aeLocked);
        b.set(CaptureRequest.JPEG_ORIENTATION, shotOrientation);
        b.set(CaptureRequest.JPEG_QUALITY, (byte) 95);
        if (lens.zoomRange != null) b.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        planStill();
        applyManual(b, false);
        if (lumenAe()) {
            setLumenAe(b);
            Log.i(TAG, String.format(Locale.US, "Lumen AE still: %.2f ms, ISO %d, boost %.2f",
                    aeExposureNs / 1e6, aeIso, aeBoost / 100.0));
        }
        if (!exp.still.isEmpty()) {
            List<String> errors = new ArrayList<>();
            Experiment.apply(b, exp.still, errors);
            logErrors("still", errors);
        }
        stillRequestedNs = SystemClock.elapsedRealtimeNanos();
        final boolean logStill = fromFile;
        boolean pro = mode == Mode.PRO && !fromFile;
        long exposureNs = pro && stillExposureNs != null ? stillExposureNs : 0;
        armWatchdog(exposureNs);
        final ShotInfo shot = new ShotInfo(lens, shotOrientation, System.currentTimeMillis(),
                !pro || (manualIso == null && manualExposureNs == null) ? ShotInfo.PROGRAM_AUTO
                        : manualExposureNs != null && manualIso == null ? ShotInfo.PROGRAM_SHUTTER_PRIORITY
                        : ShotInfo.PROGRAM_MANUAL);
        currentShot = shot;
        String busy = fromFile ? null : mode.busyText();
        if (busy == null && exposureNs >= 1_000_000_000L) {
            busy = String.format(Locale.US, "Exposing %.0f s…", exposureNs / 1e9);
        }
        if (busy != null) listener.onBusy(token, busy);
        if (pro && (stillIso != null || stillExposureNs != null)) {
            Log.i(TAG, String.format(Locale.US, "Pro plan: ISO %s%s, exposure %s ns%s (metered %.4f ISO·s)",
                    stillIso, manualIso == null ? " (auto)" : "", stillExposureNs,
                    manualExposureNs == null ? " (auto)" : "", meteredProduct));
        }
        final long[] startedAt = {0};   // the frame's sensor timestamp: its RAW image has the same
        capture(b.build(), new CameraCaptureSession.CaptureCallback() {
            @Override public void onCaptureStarted(CameraCaptureSession s, CaptureRequest r, long ts, long frame) {
                startedAt[0] = ts;
                listener.onShutter();
            }
            @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult result) {
                if (s != session) return;   // a superseded session (e.g. RAW toggled); its state is gone
                shot.result = result;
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
                    if (!physOuts.isEmpty()) onPhysResults(result);
                }
                if (raw) {
                    Long ts = result.get(CaptureResult.SENSOR_TIMESTAMP);
                    if (ts != null) { rawResults.put(ts, result); writeDngIfReady(ts); }
                }
                unlock();
            }
            @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {
                if (s != session) return;
                // No result will pair with this shot's RAW frame: release it (now or when it comes).
                if (raw && startedAt[0] != 0) dropRaw(startedAt[0]);
                endCapture(token, "Capture failed (reason " + f.getReason() + ")");
                unlock();
            }
            @Override public void onCaptureBufferLost(CameraCaptureSession s, CaptureRequest r, Surface target, long frame) {
                if (s != session || jpegReader == null || target != jpegReader.getSurface()) return;
                endCapture(token, "The camera dropped the photo");
            }
        });
        if (exp.physSeparate && !physOuts.isEmpty()) capturePhysSeparately();
    }

    /**
     * Experiment (phys.separate): the physical streams from their own request right after the still,
     * with the preview's recipe keys, so the HAL's still graph never sees them.
     */
    private void capturePhysSeparately() {
        CaptureRequest.Builder rb;
        try {
            rb = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
        } catch (CameraAccessException | RuntimeException e) {
            Log.e(EXP_TAG, "separate physical request: " + e.getMessage());
            return;
        }
        for (PhysOut po : physOuts) rb.addTarget(po.reader.getSurface());
        rb.set(CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE, CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE_ON);
        rb.set(CaptureRequest.CONTROL_AF_MODE, preview.get(CaptureRequest.CONTROL_AF_MODE));
        rb.set(CaptureRequest.CONTROL_AF_REGIONS, preview.get(CaptureRequest.CONTROL_AF_REGIONS));
        rb.set(CaptureRequest.CONTROL_AE_REGIONS, preview.get(CaptureRequest.CONTROL_AE_REGIONS));
        rb.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, evSteps);
        rb.set(CaptureRequest.CONTROL_AE_LOCK, aeLocked);
        if (lens.zoomRange != null) rb.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        List<String> errors = new ArrayList<>();
        Experiment.apply(rb, exp.preview, errors);
        logErrors("separate physical request", errors);
        capture(rb.build(), new CameraCaptureSession.CaptureCallback() {
            @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult result) {
                if (s != session) return;
                Log.i(EXP_TAG, String.format(Locale.US, "separate physical request: result after %d ms",
                        (SystemClock.elapsedRealtimeNanos() - stillRequestedNs) / 1_000_000));
                onPhysResults(result);
            }
            @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {
                Log.e(EXP_TAG, "separate physical request FAILED (reason " + f.getReason() + ")");
            }
        });
    }

    /** Ends capture {@code token} without an image (no-op if it already ended). */
    private void endCapture(int token, String error) {
        if (token == 0 || token != pendingCapture) return;
        pendingCapture = 0;
        bg.removeCallbacks(captureWatchdog);
        listener.onCaptureLost(token);
        listener.onBusy(token, null);
        if (error != null) listener.onError(error);
    }

    /** The watchdog: the image, or the result after an early image, never came. */
    private void onCaptureTimeout() {
        if (pendingCapture != 0) {
            Log.w(TAG, "capture " + pendingCapture + " timed out in state " + state);
            endCapture(pendingCapture, "Capture timed out");
        } else if (state == PREVIEW) {
            return;
        } else {
            Log.w(TAG, "capture result timed out in state " + state);
        }
        if (state != PREVIEW) unlock();
    }

    private void unlock() {
        if (session == null) return;
        // Only cancel a scan this capture started: a cancel in continuous AF restarts the search.
        if (lens.hasAf && afTriggered) {
            afTriggered = false;
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
            capture(preview.build(), null);
            preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
        }
        if (pendingCapture == 0) bg.removeCallbacks(captureWatchdog);   // image and result both in
        setState(PREVIEW);
        repeat();
        if (queuedFocus != null) {
            Runnable f = queuedFocus;
            queuedFocus = null;
            f.run();
        }
        if (pressQueued) {
            pressQueued = false;
            if (pendingCapture == 0) startCapture();
        }
    }

    private void onStill(ImageReader r) {
        int token = 0;
        try (Image img = r.acquireNextImage()) {
            if (img == null) return;
            // The image is here: the saver reports the end of this capture with the same token.
            token = pendingCapture;
            pendingCapture = 0;
            // Before the capture result, the watchdog keeps guarding it (see onCaptureTimeout).
            if (state == PREVIEW) bg.removeCallbacks(captureWatchdog);
            if (fromFile) {
                Log.i(EXP_TAG, String.format(Locale.US, "still image %dx%d fmt=0x%x after %d ms",
                        img.getWidth(), img.getHeight(), img.getFormat(),
                        (SystemClock.elapsedRealtimeNanos() - stillRequestedNs) / 1_000_000));
            }
            ShotInfo shot = currentShot != null ? currentShot
                    : new ShotInfo(lens, shotOrientation, System.currentTimeMillis(), ShotInfo.PROGRAM_AUTO);
            if (img.getFormat() == ImageFormat.YUV_420_888) {
                // Lumen encodes these itself: the shutter stays busy until the encode is done, so at
                // most one large frame is in memory.
                int w = img.getWidth(), h = img.getHeight();
                // The 108MP remosaic still needs Lumen's colour shading fix (HiresShading).
                boolean fixShading = exp.lumenShading && HiresShading.calibratedFor(w, h);
                if (exp.lumenShading && !fixShading) Log.w(TAG, "no shading table for a " + w + "x" + h + " still");
                saver.saveYuvAsJpeg(toNv21(img, exp.swapChroma), w, h, shot, token, fixShading);
                return;
            }
            ByteBuffer buf = img.getPlanes()[0].getBuffer();
            byte[] data = new byte[buf.remaining()];
            buf.get(data);
            Press press;
            synchronized (presses) {
                press = presses.get(token);
                if (press != null) {
                    // Lumen's photo of the merge is this press's picture: the HAL's waits as its fallback.
                    press.halJpeg = data;
                    press.shot = shot;
                    press.stillDone = true;
                }
            }
            if (press != null) settle(press);
            else saver.saveJpeg(data, token);
            // A HAL JPEG is small and already encoded: re-arm the shutter now rather than after the
            // write (a press before this shot's result arrives is queued, see takePicture). With RAW
            // on, wait for the save so the DNG of this shot is not cut off.
            if (!raw) listener.onBusy(token, null);
        } catch (OutOfMemoryError e) {
            Log.e(TAG, "still too large for memory", e);
            if (token != 0) {
                listener.onCaptureLost(token);
                listener.onBusy(token, null);
            }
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
        Image img;
        try {
            img = r.acquireNextImage();
        } catch (IllegalStateException e) {
            Log.e(TAG, "RAW frame dropped: all RAW buffers are held", e);
            return;
        }
        if (img == null) return;
        long ts = img.getTimestamp();
        if (rawDropped.remove(ts)) { img.close(); return; }
        // Shots run one at a time, so an older frame or result still waiting for its partner belongs
        // to a capture that failed or timed out; it would hold one of the reader's buffers for good.
        for (java.util.Iterator<Map.Entry<Long, Image>> it = rawImages.entrySet().iterator(); it.hasNext(); ) {
            Map.Entry<Long, Image> e = it.next();
            if (e.getKey() < ts) { e.getValue().close(); it.remove(); }
        }
        rawResults.keySet().removeIf(k -> k < ts);
        rawImages.put(ts, img);
        writeDngIfReady(ts);
    }

    /** Releases the RAW frame of a failed shot, or marks it to be released when it arrives. */
    private void dropRaw(long ts) {
        rawResults.remove(ts);
        Image img = rawImages.remove(ts);
        if (img != null) img.close();
        else rawDropped.add(ts);
    }

    private void writeDngIfReady(long ts) {
        Image img = rawImages.get(ts);
        TotalCaptureResult res = rawResults.get(ts);
        if (img == null || res == null) return;
        rawImages.remove(ts);
        rawResults.remove(ts);
        // Experiments keep every RAW frame, matching or not (that is what they look at).
        if (!fromFile && !rawMatchesPhoto(res)) {
            img.close();
            noteRawSkipped(res);
            return;
        }
        saver.saveDng(lens.chars, res, img, shotOrientation);
    }

    /** Experiment: an image from a physical camera stream (see Experiment#phys). */
    private void onPhysImage(PhysOut po) {
        Image img;
        try {
            img = po.reader.acquireNextImage();
        } catch (IllegalStateException e) {
            Log.e(EXP_TAG, "physical " + po.stream.id + " frame dropped: all buffers are held", e);
            return;
        }
        if (img == null) return;
        Log.i(EXP_TAG, String.format(Locale.US, "physical %s image %dx%d fmt=0x%x ts=%d after %d ms",
                po.stream.id, img.getWidth(), img.getHeight(), img.getFormat(), img.getTimestamp(),
                (SystemClock.elapsedRealtimeNanos() - stillRequestedNs) / 1_000_000));
        if (po.stream.format != ImageFormat.RAW_SENSOR) { img.close(); return; }
        if (po.image != null) {
            Log.w(EXP_TAG, "physical " + po.stream.id + ": a second frame in one shot; keeping the newer");
            po.image.close();
        }
        po.image = img;
        pairPhys(po);
    }

    /** Experiment: the physical camera results of a still, logged and paired with physical RAW frames. */
    private void onPhysResults(TotalCaptureResult result) {
        Map<String, CaptureResult> all = result.getPhysicalCameraResults();
        Log.i(EXP_TAG, "still physical results: " + all.keySet() + ", active "
                + result.get(CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID));
        for (Map.Entry<String, CaptureResult> e : all.entrySet()) {
            CaptureResult r = e.getValue();
            Log.i(EXP_TAG, String.format(Locale.US, "physical %s result: ts=%s ISO %s exp %s ns focal %s shading map %s",
                    e.getKey(), r.get(CaptureResult.SENSOR_TIMESTAMP), r.get(CaptureResult.SENSOR_SENSITIVITY),
                    r.get(CaptureResult.SENSOR_EXPOSURE_TIME), r.get(CaptureResult.LENS_FOCAL_LENGTH),
                    r.get(CaptureResult.STATISTICS_LENS_SHADING_CORRECTION_MAP) != null));
        }
        for (PhysOut po : physOuts) {
            if (po.stream.format != ImageFormat.RAW_SENSOR) continue;
            CaptureResult r = all.get(po.stream.id);
            if (r == null) {
                Log.w(EXP_TAG, "no physical result for camera " + po.stream.id + ": its RAW gets no DNG");
                continue;
            }
            po.result = r;
            pairPhys(po);
        }
    }

    /** Writes the DNG once this shot's physical frame and result are both in. */
    private void pairPhys(PhysOut po) {
        if (po.image == null || po.result == null) return;
        Long rts = po.result.get(CaptureResult.SENSOR_TIMESTAMP);
        if (rts == null || rts != po.image.getTimestamp()) {
            Log.w(EXP_TAG, "physical " + po.stream.id + ": frame ts " + po.image.getTimestamp() + " != result ts " + rts
                    + " (the DNG's metadata is from the result's frame)");
        }
        saver.saveDng(po.chars, po.result, po.image, shotOrientation);
        po.image = null;   // the saver closes it
        po.result = null;
    }

    /**
     * True when the RAW frame of the shot with result {@code r} shows what its photo shows. A
     * physical camera always; a logical one only while the physical camera that its RAW stream
     * reads was the active one (vili camera 4: RAW is always the main sensor, so not at 0.6×, see
     * docs/device-results.md E24).
     */
    private boolean rawMatchesPhoto(CaptureResult r) {
        if (!lens.logical) return true;
        if (lens.rawSourceId == null) return false;
        String id = r.get(CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID);
        if (id != null) return id.equals(lens.rawSourceId);
        Float z = r.get(CaptureResult.CONTROL_ZOOM_RATIO);
        return (z != null ? z : zoom) >= 1f;   // no report: the wide camera from 1× (the SAT switch-over)
    }

    private void noteRawSkipped(CaptureResult r) {
        Log.i(TAG, String.format(Locale.US, "no DNG: camera %s active at %s×, RAW is camera %s",
                r.get(CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID),
                r.get(CaptureResult.CONTROL_ZOOM_RATIO), lens.rawSourceId));
        if (rawSkipNoted) return;
        rawSkipNoted = true;
        listener.onError("No DNG at this zoom: RAW comes from the main camera only");
    }

    /** Clockwise rotation that makes the sensor image upright for the current device orientation. */
    private int jpegOrientation() {
        int o = deviceOrientation;
        if (o == OrientationEventListener.ORIENTATION_UNKNOWN) o = 0;
        int d = (o + 45) / 90 * 90 % 360;
        if (lens.isFront()) d = -d;
        return (lens.sensorOrientation + d + 360) % 360;
    }

    private static String shutterText(Long ns) {
        if (ns == null) return "?";
        return ns >= 500_000_000L ? String.format(Locale.US, "%.1fs", ns / 1e9) : "1/" + Math.round(1e9 / ns);
    }

    private String status(CaptureResult r) {
        Integer iso = r.get(CaptureResult.SENSOR_SENSITIVITY);
        Long exp = r.get(CaptureResult.SENSOR_EXPOSURE_TIME);
        Float fd = r.get(CaptureResult.LENS_FOCUS_DISTANCE);
        String shutter = shutterText(exp);
        String isoText = iso == null ? "?" : String.valueOf(iso);
        Integer boost = r.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST);
        if (lumenAe() && boost != null && boost > 100) isoText += String.format(Locale.US, " ×%.1f", boost / 100.0);
        if (proMetering() && meteredProduct > 0) {
            // One value on auto: show what the still will use ("A" marks the computed value, "≥"
            // a metering at the preview's limits) and how far a clamped value leaves the shot from
            // the metered exposure.
            planStill();
            isoText = stillIso == null ? "auto" : stillIso + (manualIso == null ? " A" : "");
            shutter = shutterText(stillExposureNs) + (manualExposureNs == null ? " A" : "");
            if (meterSaturated && manualIso != null) shutter = "≥" + shutter;
            if (stillIso != null && stillExposureNs != null) {
                double ev = Math.log(stillIso * (stillExposureNs / 1e9) / meteredProduct) / Math.log(2);
                if (Math.abs(ev) >= 0.3) shutter += String.format(Locale.US, " %+.1f EV", ev);
            }
        }
        Float z = r.get(CaptureResult.CONTROL_ZOOM_RATIO);
        String where = lens.logical
                ? String.format(Locale.US, "%.1f×", z != null ? z : zoom)
                : lens.label;
        return String.format(Locale.US, "%s %s · id %s · ISO %s · %s%s",
                fromFile ? "Exp" : mode.label, where, lens.id, isoText, shutter,
                fd == null || !lens.hasAf ? "" : String.format(Locale.US, " · %.0fcm", fd > 0 ? 100 / fd : 999));
    }

    private void closeSession() {
        endCapture(pendingCapture, null);   // its image can no longer arrive
        pressQueued = false;
        queuedFocus = null;
        bg.removeCallbacks(captureWatchdog);
        if (session != null) { session.close(); session = null; }
        if (jpegReader != null) { jpegReader.close(); jpegReader = null; }
        if (rawReader != null) {
            // Closing a reader closes its images, and the saver may still be writing one to a DNG:
            // close it on the saver thread, after the queued saves.
            rawReader.setOnImageAvailableListener(null, null);
            saver.closeAfterSaves(rawReader);
            rawReader = null;
        }
        if (extraYuvReader != null) { extraYuvReader.close(); extraYuvReader = null; }
        if (ring != null) { ring.close(); ring = null; }
        for (Image i : rawImages.values()) i.close();
        rawImages.clear();
        rawResults.clear();
        rawDropped.clear();
        for (PhysOut po : physOuts) {
            po.reader.setOnImageAvailableListener(null, null);
            po.reset();
            saver.closeAfterSaves(po.reader);
        }
        physOuts.clear();
        if (previewSurface != null) { previewSurface.release(); previewSurface = null; }
        setState(PREVIEW);
    }

    private void closeCamera() {
        generation++;
        closeSession();
        if (device != null) { device.close(); device = null; }
    }
}
