package com.mcjosh.lumen;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.SurfaceTexture;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.hardware.camera2.CameraManager;
import android.media.MediaActionSound;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;
import android.util.Size;
import android.util.TypedValue;
import android.view.GestureDetector;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.OrientationEventListener;
import android.view.ScaleGestureDetector;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;

public class MainActivity extends Activity implements CameraController.Listener, MediaSaver.Callback {
    private static final int REQ_CAMERA = 1;

    /** Zoom chips on the logical back camera (kept only if inside its zoom range). */
    private static final float[] ZOOM_PRESETS = { 0.6f, 1f, 2f, 5f };
    private static final int[] ISO_VALUES = { 50, 100, 200, 400, 800, 1600, 3200, 6400 };
    private static final long[] SHUTTER_NS = {
            250_000L, 500_000L, 1_000_000L, 2_000_000L, 4_000_000L, 8_000_000L, 16_666_667L, 33_333_333L,
            66_666_667L, 125_000_000L, 250_000_000L, 500_000_000L, 1_000_000_000L, 2_000_000_000L,
            4_000_000_000L, 8_000_000_000L, 15_000_000_000L, 30_000_000_000L };

    /** One chip in the lens row: a camera plus the zoom ratio to use on it. */
    private static final class Choice {
        final Lens lens;
        final float zoom;
        final String label;

        Choice(Lens lens, float zoom, String label) {
            this.lens = lens;
            this.zoom = zoom;
            this.label = label;
        }
    }

    private TextureView preview;
    private View focusRing, topBar, bottomBar, shutter;
    private TextView info, rawToggle, busyView;
    private LinearLayout lensRow, modeRow;
    private ImageView thumb;

    private CameraManager manager;
    private CameraController camera;
    private MediaSaver saver;
    private SharedPreferences prefs;
    private MediaActionSound sound;
    private OrientationEventListener orientation;
    private File experimentFile;

    private List<Lens> allLenses, physical;
    private Lens sat;              // logical ultrawide+wide camera (MIUI's SAT), or null
    private Lens mainBack;         // the 1× physical back camera
    private Lens current;
    private Mode mode = Mode.PHOTO;
    private float zoom = 1f;
    private final List<Choice> choices = new ArrayList<>();
    private Integer proIso;        // null = auto
    private Long proExposureNs;    // null = auto
    private String picker;         // Pro: null, "iso" or "shutter"
    private boolean resumed;       // between onResume and onPause (the camera thread is running)
    private boolean opened;        // camera opened since the last onResume
    private boolean busy;          // a capture is in flight (shutter press to saved file)
    private int busyToken;         // its token from CameraController, 0 = none
    private boolean pinnedLens;    // camera chosen by an experiment file; not saved as the user's lens
    private boolean experimentActive;  // non-empty experiment file overrides the mode recipes
    private Uri lastUri;
    private CountDownLatch cameraClosed;   // from the last controller's stop(), null before the first
    private int evSteps;           // exposure compensation in current.evStep units
    private float evDrag;          // EV accumulated by the current drag
    private boolean aeLock;        // AE/AF lock requested by a long-press
    private TextView hint;         // "AE/AF LOCK" / "EV +0.7" under the top bar
    private boolean cameraReady;   // the session is configured (taps can focus and lock)
    private int deviceOrientation; // last OrientationEventListener reading, handed to new controllers
    private int phantomToken;      // capture whose viewfinder frame stands in as the thumbnail, 0 = none
    private Drawable thumbBefore;  // the thumbnail to restore if that capture is never saved

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.main);
        preview = findViewById(R.id.preview);
        focusRing = findViewById(R.id.focus_ring);
        topBar = findViewById(R.id.top_bar);
        bottomBar = findViewById(R.id.bottom_bar);
        shutter = findViewById(R.id.shutter);
        info = findViewById(R.id.info);
        rawToggle = findViewById(R.id.raw);
        busyView = findViewById(R.id.busy);
        lensRow = findViewById(R.id.lens_row);
        modeRow = findViewById(R.id.mode_row);
        thumb = findViewById(R.id.thumb);

        prefs = getSharedPreferences("lumen", MODE_PRIVATE);
        try {
            mode = Mode.valueOf(prefs.getString("mode", Mode.PHOTO.name()));
        } catch (IllegalArgumentException e) {
            mode = Mode.PHOTO;
        }
        manager = getSystemService(CameraManager.class);
        experimentFile = new File(getExternalFilesDir(null), "experiment.txt");
        saver = new MediaSaver(getContentResolver(), this);
        camera = new CameraController(manager, this, saver, experimentFile, this);
        sound = new MediaActionSound();
        sound.load(MediaActionSound.SHUTTER_CLICK);
        orientation = new OrientationEventListener(this) {
            @Override public void onOrientationChanged(int o) {
                deviceOrientation = o;
                camera.setDeviceOrientation(o);
            }
        };

        getWindow().setDecorFitsSystemWindows(false);
        findViewById(R.id.root).setOnApplyWindowInsetsListener((v, insets) -> {
            int top = Math.max(insets.getInsets(WindowInsets.Type.displayCutout()).top, dp(24));
            topBar.setPadding(topBar.getPaddingLeft(), top + dp(8), topBar.getPaddingRight(), topBar.getPaddingBottom());
            return insets;
        });

        preview.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
            @Override public void onSurfaceTextureAvailable(SurfaceTexture st, int w, int h) { openInitial(); }
            @Override public void onSurfaceTextureSizeChanged(SurfaceTexture st, int w, int h) { }
            @Override public boolean onSurfaceTextureDestroyed(SurfaceTexture st) { return true; }
            @Override public void onSurfaceTextureUpdated(SurfaceTexture st) { }
        });

        // Tap: focus and meter there. Long-press: AE/AF lock there. Vertical drag: exposure
        // compensation. Tap the focus ring: back to full auto.
        GestureDetector gestures = new GestureDetector(this, new GestureDetector.SimpleOnGestureListener() {
            @Override public boolean onDown(MotionEvent e) {
                evDrag = current == null ? 0 : evSteps * current.evStep;
                return true;
            }
            @Override public boolean onSingleTapUp(MotionEvent e) {
                // The controller only acts on taps in a live, idle preview; keep the UI in step.
                if (!cameraReady || busy) return false;
                if (ringHit(e)) {
                    resetExposure();
                    return true;
                }
                camera.focusAt(e.getX() / preview.getWidth(), e.getY() / preview.getHeight(), false);
                aeLock = false;
                updateHint();
                showFocusRing(e.getX(), e.getY());
                return true;
            }
            @Override public void onLongPress(MotionEvent e) {
                if (!cameraReady || busy) return;
                camera.focusAt(e.getX() / preview.getWidth(), e.getY() / preview.getHeight(), true);
                aeLock = true;
                updateHint();
                showFocusRing(e.getX(), e.getY());
                preview.performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS);
            }
            @Override public boolean onScroll(MotionEvent e1, MotionEvent e2, float dx, float dy) {
                if (!canAdjustEv() || Math.abs(dy) < Math.abs(dx)) return false;
                // Up is brighter; a drag over the full preview height spans 8 EV.
                evDrag += dy / preview.getHeight() * 8f;
                // Clamp the drag itself, so reversing past the end of the range acts at once.
                evDrag = Math.max(current.evRange.getLower() * current.evStep,
                        Math.min(current.evRange.getUpper() * current.evStep, evDrag));
                int steps = Math.round(evDrag / current.evStep);
                steps = Math.max(current.evRange.getLower(), Math.min(current.evRange.getUpper(), steps));
                if (steps != evSteps) {
                    evSteps = steps;
                    camera.setEv(steps);
                    updateHint();
                }
                return true;
            }
        });
        ScaleGestureDetector pinch = new ScaleGestureDetector(this, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override public boolean onScale(ScaleGestureDetector d) {
                if (!canZoom()) return false;
                zoom = clampZoom(zoom * d.getScaleFactor());
                camera.setZoom(zoom);
                refreshChips();
                return true;
            }
        });
        // Double-tap-and-drag zoom would also fire the long-press (AF reset) handler.
        pinch.setQuickScaleEnabled(false);
        preview.setOnTouchListener((v, e) -> {
            pinch.onTouchEvent(e);
            if (!pinch.isInProgress()) gestures.onTouchEvent(e);
            return true;
        });

        shutter.setOnClickListener(v -> {
            if (busy) return;
            v.animate().scaleX(0.88f).scaleY(0.88f).setDuration(70)
                    .withEndAction(() -> v.animate().scaleX(1).scaleY(1).setDuration(90)).start();
            camera.takePicture();
        });
        rawToggle.setOnClickListener(v -> {
            if (busy) return;   // toggling rebuilds the session and would drop the shot in flight
            boolean on = !prefs.getBoolean("raw", false);
            prefs.edit().putBoolean("raw", on).apply();
            updateRawToggle();
            // The rebuilt session starts from continuous AF and whole-frame metering (the
            // controller drops the lock too); EV is kept.
            cameraReady = false;
            aeLock = false;
            focusRing.setVisibility(View.INVISIBLE);
            updateHint();
            camera.setRaw(on);
        });
        thumb.setOnClickListener(v -> {
            if (lastUri == null || phantomToken != 0) return;   // not the shot it shows yet
            try {
                startActivity(new Intent(Intent.ACTION_VIEW).setDataAndType(lastUri, "image/*")
                        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
            } catch (Exception e) {
                toast("No gallery app");
            }
        });
        info.setOnLongClickListener(v -> { showDiagnostics(); return true; });

        hint = new TextView(this);
        hint.setTextColor(0xFFFFD54F);
        hint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        hint.setTypeface(Typeface.DEFAULT_BOLD);
        hint.setLetterSpacing(0.06f);
        hint.setShadowLayer(dp(3), 0, 0, Color.BLACK);
        hint.setVisibility(View.GONE);
        ((FrameLayout) findViewById(R.id.root)).addView(hint,
                new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                        Gravity.TOP | Gravity.CENTER_HORIZONTAL));
    }

    @Override
    protected void onResume() {
        super.onResume();
        hideSystemBars();
        camera.start(cameraClosed);
        resumed = true;
        orientation.enable();
        if (lastUri == null) loadLastThumbnail();
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[] { Manifest.permission.CAMERA }, REQ_CAMERA);
        } else {
            openInitial();
        }
    }

    @Override
    protected void onPause() {
        orientation.disable();
        // The close runs on the camera thread (device.close() can take ~0.6 s); the next controller
        // waits for it before opening the camera again.
        cameraClosed = camera.stop();
        camera = new CameraController(manager, this, saver, experimentFile, this);
        camera.setDeviceOrientation(deviceOrientation);   // the listener only reports changes
        resumed = false;
        opened = false;
        cameraReady = false;
        setBusy(0, null);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        sound.release();
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] perms, int[] results) {
        // On a grant, the onResume that follows the permission dialog opens the camera.
        if (code != REQ_CAMERA) return;
        if (results.length == 0 || results[0] != PackageManager.PERMISSION_GRANTED) info.setText("Camera permission is required");
    }

    // ---------------------------------------------------------------- cameras and modes

    /** First open after resume; both the surface callback and onResume lead here, only one opens. */
    private void openInitial() {
        if (!resumed || opened || !preview.isAvailable()) return;
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return;
        if (allLenses == null) discoverLenses();
        if (physical.isEmpty()) { info.setText("No usable camera found"); return; }
        if (mode.needsMainCamera() && mainBack == null) mode = Mode.PHOTO;
        buildModeRow();
        // A developer experiment may pin the camera id (any probed id, including logical ones).
        Experiment pinned = Experiment.load(experimentFile);
        experimentActive = !pinned.isEmpty();
        pinnedLens = false;
        if (pinned.cameraId != null) {
            for (Lens l : allLenses) {
                if (l.id.equals(pinned.cameraId)) {
                    pinnedLens = true;
                    open(l, 1f);
                    return;
                }
            }
        }
        openForMode();
    }

    private void discoverLenses() {
        allLenses = Lens.probe(manager);
        physical = Lens.selectable(allLenses);
        for (Lens l : allLenses) Log.i(CameraController.TAG, l.describe());
        sat = null;
        for (Lens l : allLenses) if (l.isWideZoomLogical()) { sat = l; break; }
        mainBack = null;
        for (Lens l : physical) if ("1×".equals(l.label)) mainBack = l;
    }

    private void openForMode() {
        if (mode == Mode.PHOTO) open(photoLens(), 1f);
        else open(mainBack, 1f);
    }

    /** The user's Photo-mode camera: the SAT camera by default, else a saved physical lens. */
    private Lens photoLens() {
        String saved = prefs.getString("photoLens", null);
        for (Choice c : photoChoices()) if (c.lens.id.equals(saved)) return c.lens;
        if (sat != null) return sat;
        return mainBack != null ? mainBack : physical.get(0);
    }

    private void open(Lens l, float z) {
        current = l;
        zoom = clampZoom(z);
        picker = null;
        focusRing.setVisibility(View.INVISIBLE);
        evSteps = 0;
        aeLock = false;
        cameraReady = false;
        updateHint();
        buildLensRow();
        updateRawToggle();
        camera.open(l, mode, preview.getSurfaceTexture(), prefs.getBoolean("raw", false), zoom);
        camera.setManual(proIso, proExposureNs);
        opened = true;
    }

    private void setMode(Mode m) {
        if (busy || m == mode) return;
        mode = m;
        prefs.edit().putString("mode", m.name()).apply();
        buildModeRow();
        pinnedLens = false;
        openForMode();
    }

    private void choose(Choice c) {
        if (busy) return;
        pinnedLens = false;
        if (mode == Mode.PHOTO) prefs.edit().putString("photoLens", c.lens.id).apply();
        if (c.lens == current && c.lens.zoomRange != null) {
            zoom = clampZoom(c.zoom);
            camera.setZoom(zoom);
            refreshChips();
        } else {
            open(c.lens, c.zoom);
        }
    }

    private boolean canZoom() {
        return mode == Mode.PHOTO && current != null && current.logical && current.zoomRange != null && !busy;
    }

    private float clampZoom(float z) {
        if (current == null || current.zoomRange == null) return 1f;
        return Math.max(current.zoomRange.getLower(), Math.min(current.zoomRange.getUpper(), z));
    }

    private List<Choice> photoChoices() {
        List<Choice> out = new ArrayList<>();
        if (sat != null) {
            for (float z : ZOOM_PRESETS) {
                if (z >= sat.zoomRange.getLower() - 0.01f && z <= sat.zoomRange.getUpper() + 0.01f) {
                    out.add(new Choice(sat, z, zoomLabel(z)));
                }
            }
            for (Lens l : physical) if (l.isFront() || "Macro".equals(l.label)) out.add(new Choice(l, 1f, l.label));
        } else {
            for (Lens l : physical) out.add(new Choice(l, 1f, l.label));
        }
        return out;
    }

    private static String zoomLabel(float z) {
        return z < 0.99f || Math.abs(z - Math.round(z)) > 0.05f
                ? String.format(Locale.US, "%.1f×", z)
                : String.format(Locale.US, "%d×", Math.round(z));
    }

    // ---------------------------------------------------------------- rows

    private void buildModeRow() {
        modeRow.removeAllViews();
        for (Mode m : Mode.values()) {
            if (m.needsMainCamera() && mainBack == null) continue;
            TextView t = new TextView(this);
            t.setText(m.label.toUpperCase(Locale.US));
            t.setGravity(Gravity.CENTER);
            t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
            t.setLetterSpacing(0.08f);
            t.setPadding(dp(14), 0, dp(14), 0);
            boolean on = m == mode;
            t.setTextColor(on ? 0xFFFFD54F : 0xB3FFFFFF);
            t.setTypeface(Typeface.DEFAULT, on ? Typeface.BOLD : Typeface.NORMAL);
            t.setOnClickListener(v -> setMode(m));
            modeRow.addView(t, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }

    private void buildLensRow() {
        lensRow.removeAllViews();
        choices.clear();
        if (mode == Mode.PHOTO && !pinnedLens) {
            choices.addAll(photoChoices());
            for (Choice c : choices) addChip(c.label, false, v -> choose(c));
            refreshChips();
        } else if (mode == Mode.PRO && !pinnedLens) {
            buildProRow();
        }
    }

    private void buildProRow() {
        if ("iso".equals(picker)) {
            addChip("Auto", proIso == null, v -> setPro(null, proExposureNs));
            for (int iso : ISO_VALUES) addChip(String.valueOf(iso), proIso != null && proIso == iso, v -> setPro(iso, proExposureNs));
        } else if ("shutter".equals(picker)) {
            addChip("Auto", proExposureNs == null, v -> setPro(proIso, null));
            for (long ns : SHUTTER_NS) {
                addChip(shutterLabel(ns), proExposureNs != null && proExposureNs == ns, v -> setPro(proIso, ns));
            }
        } else {
            addChip("ISO " + (proIso == null ? "Auto" : proIso), proIso != null, v -> { picker = "iso"; buildLensRow(); });
            addChip("S " + (proExposureNs == null ? "Auto" : shutterLabel(proExposureNs)), proExposureNs != null,
                    v -> { picker = "shutter"; buildLensRow(); });
        }
    }

    private void setPro(Integer iso, Long exposureNs) {
        proIso = iso;
        proExposureNs = exposureNs;
        picker = null;
        camera.setManual(iso, exposureNs);
        buildLensRow();
    }

    private static String shutterLabel(long ns) {
        if (ns >= 1_000_000_000L) return String.format(Locale.US, "%ds", ns / 1_000_000_000L);
        return "1/" + Math.round(1e9 / ns);
    }

    /** Highlights the Photo chip for the current camera/zoom; the active zoom chip shows the exact ratio. */
    private void refreshChips() {
        if (choices.size() != lensRow.getChildCount()) return;
        int selected = -1;
        double best = Double.MAX_VALUE;
        for (int i = 0; i < choices.size(); i++) {
            Choice c = choices.get(i);
            if (c.lens != current) continue;
            double d = c.lens.zoomRange == null ? 0 : Math.abs(Math.log(zoom / c.zoom));
            if (d < best) { best = d; selected = i; }
        }
        for (int i = 0; i < choices.size(); i++) {
            Choice c = choices.get(i);
            TextView chip = (TextView) lensRow.getChildAt(i);
            boolean on = i == selected;
            chip.setText(on && c.lens.zoomRange != null && c.lens.logical ? zoomLabel(zoom) : c.label);
            styleChip(chip, on);
        }
    }

    private void addChip(String label, boolean selected, View.OnClickListener click) {
        TextView chip = new TextView(this);
        chip.setText(label);
        chip.setGravity(Gravity.CENTER);
        chip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        chip.setMinWidth(dp(48));
        chip.setPadding(dp(12), 0, dp(12), 0);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(40));
        lp.setMargins(dp(5), 0, dp(5), 0);
        chip.setOnClickListener(click);
        styleChip(chip, selected);
        lensRow.addView(chip, lp);
    }

    private void styleChip(TextView chip, boolean selected) {
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(20));
        bg.setColor(selected ? Color.WHITE : 0x40FFFFFF);
        chip.setBackground(bg);
        chip.setTextColor(selected ? Color.BLACK : Color.WHITE);
    }

    private void updateRawToggle() {
        boolean available = current != null && current.rawSize != null
                && !experimentActive && mode.allowsRaw(current);
        rawToggle.setVisibility(available ? View.VISIBLE : View.GONE);
        boolean on = prefs.getBoolean("raw", false);
        rawToggle.setTextColor(on ? Color.BLACK : Color.WHITE);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(16));
        bg.setColor(on ? 0xFFFFD54F : 0x40FFFFFF);
        rawToggle.setBackground(bg);
    }

    /** Shows capture {@code token} as busy; the overlay only when {@code text} is non-empty. */
    private void setBusy(int token, String text) {
        busyToken = token;
        busy = token != 0;
        boolean overlay = busy && text != null && !text.isEmpty();
        busyView.setText(overlay ? text : null);
        busyView.setVisibility(overlay ? View.VISIBLE : View.GONE);
        shutter.setAlpha(overlay ? 0.4f : 1f);
    }

    private void endBusy(int token) {
        if (token != 0 && token == busyToken) setBusy(0, null);
    }

    private void loadLastThumbnail() {
        new Thread(() -> {
            Uri uri = saver.latestPhoto();
            Bitmap bmp = uri == null ? null : saver.loadThumbnail(uri);
            if (bmp == null) return;
            runOnUiThread(() -> {
                if (lastUri != null) return;
                lastUri = uri;
                thumb.setImageBitmap(bmp);
            });
        }, "thumbnail").start();
    }

    private void showDiagnostics() {
        if (allLenses == null) return;
        StringBuilder sb = new StringBuilder();
        for (Lens l : allLenses) sb.append(l.describe()).append("\n\n");
        TextView tv = new TextView(this);
        tv.setText(sb);
        tv.setTextIsSelectable(true);
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        tv.setPadding(dp(16), dp(12), dp(16), dp(12));
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        new AlertDialog.Builder(this).setTitle("Cameras").setView(sv).setPositiveButton("OK", null).show();
    }

    // ---------------------------------------------------------------- callbacks

    @Override
    public void onOpened(Lens lens, Size size) {
        runOnUiThread(() -> {
            cameraReady = true;
            int w = ((View) preview.getParent()).getWidth();
            // Preview buffers are landscape; in portrait the view is their transpose.
            int h = Math.round(w * (float) size.getWidth() / size.getHeight());
            FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) preview.getLayoutParams();
            int root = ((View) preview.getParent()).getHeight();
            int top = topBar.getHeight();
            if (top + h > root - bottomBar.getHeight()) top = Math.max(0, (root - bottomBar.getHeight() - h) / 2);
            if (lp.height != h || lp.topMargin != top) {
                lp.width = w;
                lp.height = h;
                lp.topMargin = top;
                preview.setLayoutParams(lp);
            }
        });
    }

    @Override
    public void onStatus(String text) {
        runOnUiThread(() -> info.setText(text));
    }

    @Override
    public void onShutter() {
        sound.play(MediaActionSound.SHUTTER_CLICK);
        runOnUiThread(() -> {
            // Instant feedback: the viewfinder frame stands in until the saved photo's thumbnail arrives.
            if (preview.isAvailable() && preview.getWidth() > 0) {
                Bitmap frame = preview.getBitmap(Math.max(1, preview.getWidth() / 6), Math.max(1, preview.getHeight() / 6));
                if (frame != null) {
                    if (phantomToken == 0) thumbBefore = thumb.getDrawable();
                    phantomToken = busyToken;
                    thumb.setImageBitmap(frame);
                }
            }
            preview.animate().alpha(0.2f).setDuration(60)
                    .withEndAction(() -> preview.animate().alpha(1).setDuration(120)).start();
        });
    }

    @Override
    public void onBusy(int token, String text) {
        runOnUiThread(() -> {
            if (text == null) endBusy(token);
            else if (opened && (token == busyToken || !busy)) setBusy(token, text);
        });
    }

    @Override
    public void onCaptureLost(int token) {
        runOnUiThread(() -> restoreThumb(token));
    }

    /** Capture {@code token} will not be saved: take its viewfinder frame off the thumbnail. */
    private void restoreThumb(int token) {
        if (token == 0 || token != phantomToken) return;
        phantomToken = 0;
        if (thumbBefore != null) thumb.setImageDrawable(thumbBefore);
        else thumb.setImageDrawable(null);
        thumbBefore = null;
    }

    @Override
    public void onError(String message) {
        Log.e(CameraController.TAG, message);
        runOnUiThread(() -> toast(message));
    }

    @Override
    public void onNotice(String message) {
        Log.i(CameraController.TAG, message);
        runOnUiThread(() -> toast(message));
    }

    @Override
    public void onSaved(Uri uri, Bitmap thumbnail, int token) {
        runOnUiThread(() -> {
            endBusy(token);
            lastUri = uri;
            if (phantomToken != 0 && token != phantomToken) {
                // An earlier shot finished while a newer one's frame is shown: it becomes the
                // fallback should the newer shot be lost.
                if (thumbnail != null) thumbBefore = new android.graphics.drawable.BitmapDrawable(getResources(), thumbnail);
                return;
            }
            phantomToken = 0;
            thumbBefore = null;
            if (thumbnail != null) thumb.setImageBitmap(thumbnail);
        });
    }

    @Override
    public void onSaveError(String message, int token) {
        Log.e(CameraController.TAG, message);
        runOnUiThread(() -> {
            endBusy(token);
            restoreThumb(token);
            toast(message);
        });
    }

    // ---------------------------------------------------------------- helpers

    private boolean canAdjustEv() {
        return current != null && current.evStep > 0 && !busy
                && !(mode == Mode.PRO && proIso != null && proExposureNs != null);
    }

    /** True when the touch lands on the visible focus ring (tap it to return to full auto). */
    private boolean ringHit(MotionEvent e) {
        if (focusRing.getVisibility() != View.VISIBLE) return false;
        float cx = focusRing.getX() + focusRing.getWidth() / 2f - preview.getX();
        float cy = focusRing.getY() + focusRing.getHeight() / 2f - preview.getY();
        return Math.hypot(e.getX() - cx, e.getY() - cy) < focusRing.getWidth() * 0.6f;
    }

    private void resetExposure() {
        camera.resetFocus();
        evSteps = 0;
        aeLock = false;
        focusRing.setVisibility(View.INVISIBLE);
        updateHint();
    }

    private void updateHint() {
        StringBuilder sb = new StringBuilder();
        if (aeLock) sb.append("AE/AF LOCK");
        if (evSteps != 0 && current != null) {
            if (sb.length() > 0) sb.append("   ");
            sb.append(String.format(Locale.US, "EV %+.1f", evSteps * current.evStep));
        }
        hint.setText(sb);
        hint.setVisibility(sb.length() > 0 ? View.VISIBLE : View.GONE);
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) hint.getLayoutParams();
        int top = topBar.getHeight() + dp(10);
        if (lp.topMargin != top) {
            lp.topMargin = top;
            hint.setLayoutParams(lp);
        }
    }

    private void showFocusRing(float x, float y) {
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) focusRing.getLayoutParams();
        lp.leftMargin = Math.round(preview.getX() + x - lp.width / 2f);
        lp.topMargin = Math.round(preview.getY() + y - lp.height / 2f);
        focusRing.setLayoutParams(lp);
        focusRing.setAlpha(1);
        focusRing.setScaleX(1.3f);
        focusRing.setScaleY(1.3f);
        focusRing.setVisibility(View.VISIBLE);
        focusRing.animate().scaleX(1).scaleY(1).setDuration(150).withEndAction(() ->
                focusRing.animate().alpha(0.5f).setStartDelay(1200).setDuration(400).start()).start();
    }

    private void hideSystemBars() {
        WindowInsetsController c = getWindow().getInsetsController();
        if (c == null) return;
        c.hide(WindowInsets.Type.systemBars());
        c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
    }

    private void toast(String s) {
        Toast.makeText(this, s, Toast.LENGTH_SHORT).show();
    }

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }
}
