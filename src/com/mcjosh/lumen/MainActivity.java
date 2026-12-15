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

import java.util.List;

public class MainActivity extends Activity implements CameraController.Listener, MediaSaver.Callback {
    private static final int REQ_CAMERA = 1;

    private TextureView preview;
    private View focusRing, topBar, bottomBar;
    private TextView info, rawToggle;
    private LinearLayout lensRow;
    private ImageView thumb;

    private CameraManager manager;
    private CameraController camera;
    private SharedPreferences prefs;
    private MediaActionSound sound;
    private OrientationEventListener orientation;

    private List<Lens> allLenses, lenses;
    private Lens current;
    private Uri lastUri;
    private boolean pinnedLens;   // camera chosen by an experiment file; not saved as the user's lens

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.main);
        preview = findViewById(R.id.preview);
        focusRing = findViewById(R.id.focus_ring);
        topBar = findViewById(R.id.top_bar);
        bottomBar = findViewById(R.id.bottom_bar);
        info = findViewById(R.id.info);
        rawToggle = findViewById(R.id.raw);
        lensRow = findViewById(R.id.lens_row);
        thumb = findViewById(R.id.thumb);

        prefs = getSharedPreferences("lumen", MODE_PRIVATE);
        manager = getSystemService(CameraManager.class);
        camera = new CameraController(manager, this, new MediaSaver(getContentResolver(), this),
                new java.io.File(getExternalFilesDir(null), "experiment.txt"));
        sound = new MediaActionSound();
        sound.load(MediaActionSound.SHUTTER_CLICK);
        orientation = new OrientationEventListener(this) {
            @Override public void onOrientationChanged(int o) { camera.setDeviceOrientation(o); }
        };

        getWindow().setDecorFitsSystemWindows(false);
        findViewById(R.id.root).setOnApplyWindowInsetsListener((v, insets) -> {
            int top = Math.max(insets.getInsets(WindowInsets.Type.displayCutout()).top, dp(24));
            topBar.setPadding(topBar.getPaddingLeft(), top + dp(8), topBar.getPaddingRight(), topBar.getPaddingBottom());
            return insets;
        });

        preview.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
            @Override public void onSurfaceTextureAvailable(SurfaceTexture st, int w, int h) { openCurrent(); }
            @Override public void onSurfaceTextureSizeChanged(SurfaceTexture st, int w, int h) { }
            @Override public boolean onSurfaceTextureDestroyed(SurfaceTexture st) { return true; }
            @Override public void onSurfaceTextureUpdated(SurfaceTexture st) { }
        });

        GestureDetector gestures = new GestureDetector(this, new GestureDetector.SimpleOnGestureListener() {
            @Override public boolean onDown(MotionEvent e) { return true; }
            @Override public boolean onSingleTapUp(MotionEvent e) {
                camera.focusAt(e.getX() / preview.getWidth(), e.getY() / preview.getHeight());
                showFocusRing(e.getX(), e.getY());
                return true;
            }
            @Override public void onLongPress(MotionEvent e) {
                camera.resetFocus();
                focusRing.setVisibility(View.INVISIBLE);
                toast("Auto focus");
            }
        });
        preview.setOnTouchListener((v, e) -> gestures.onTouchEvent(e));

        findViewById(R.id.shutter).setOnClickListener(v -> {
            v.animate().scaleX(0.88f).scaleY(0.88f).setDuration(70)
                    .withEndAction(() -> v.animate().scaleX(1).scaleY(1).setDuration(90)).start();
            camera.takePicture();
        });
        rawToggle.setOnClickListener(v -> {
            boolean on = !prefs.getBoolean("raw", false);
            prefs.edit().putBoolean("raw", on).apply();
            updateRawToggle();
            camera.setRaw(on);
            if (on && current != null && current.rawSize == null) toast("This lens has no RAW output");
        });
        thumb.setOnClickListener(v -> {
            if (lastUri == null) return;
            try {
                startActivity(new Intent(Intent.ACTION_VIEW).setDataAndType(lastUri, "image/*")
                        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
            } catch (Exception e) {
                toast("No gallery app");
            }
        });
        info.setOnLongClickListener(v -> { showDiagnostics(); return true; });
        updateRawToggle();
    }

    @Override
    protected void onResume() {
        super.onResume();
        hideSystemBars();
        camera.start();
        orientation.enable();
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[] { Manifest.permission.CAMERA }, REQ_CAMERA);
        } else {
            openCurrent();
        }
    }

    @Override
    protected void onPause() {
        orientation.disable();
        camera.stop();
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
        if (code != REQ_CAMERA) return;
        if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) openCurrent();
        else info.setText("Camera permission is required");
    }

    // ---------------------------------------------------------------- lenses

    private void openCurrent() {
        if (!preview.isAvailable()) return;
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return;
        if (lenses == null) {
            allLenses = Lens.probe(manager);
            lenses = Lens.selectable(allLenses);
            for (Lens l : allLenses) Log.i(CameraController.TAG, l.describe());
            buildLensRow();
        }
        if (lenses.isEmpty()) { info.setText("No usable camera found"); return; }
        // A developer experiment may pin the camera id (any probed id, including logical ones).
        Experiment pinned = Experiment.load(new java.io.File(getExternalFilesDir(null), "experiment.txt"));
        pinnedLens = false;
        if (pinned.cameraId != null) {
            for (Lens l : allLenses) if (l.id.equals(pinned.cameraId)) { current = l; pinnedLens = true; }
        }
        if (current == null) {
            String saved = prefs.getString("lens", "0");
            for (Lens l : lenses) if (l.id.equals(saved)) current = l;
            if (current == null) current = lenses.get(0).isFront() || lenses.size() == 1 ? lenses.get(0) : mainLens();
        }
        selectLens(current);
    }

    private Lens mainLens() {
        for (Lens l : lenses) if ("1×".equals(l.label)) return l;
        return lenses.get(0);
    }

    private void selectLens(Lens l) {
        current = l;
        if (!pinnedLens) prefs.edit().putString("lens", l.id).apply();
        for (int i = 0; i < lensRow.getChildCount(); i++) styleChip((TextView) lensRow.getChildAt(i), lenses.get(i) == l);
        focusRing.setVisibility(View.INVISIBLE);
        camera.open(l, preview.getSurfaceTexture(), prefs.getBoolean("raw", false));
    }

    private void buildLensRow() {
        lensRow.removeAllViews();
        for (Lens l : lenses) {
            TextView chip = new TextView(this);
            chip.setText(l.label);
            chip.setGravity(Gravity.CENTER);
            chip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
            chip.setMinWidth(dp(48));
            chip.setPadding(dp(12), 0, dp(12), 0);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(40));
            lp.setMargins(dp(6), 0, dp(6), 0);
            chip.setOnClickListener(v -> { if (l != current) { pinnedLens = false; selectLens(l); } });
            lensRow.addView(chip, lp);
        }
    }

    private void styleChip(TextView chip, boolean selected) {
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(20));
        bg.setColor(selected ? Color.WHITE : 0x40FFFFFF);
        chip.setBackground(bg);
        chip.setTextColor(selected ? Color.BLACK : Color.WHITE);
    }

    private void updateRawToggle() {
        boolean on = prefs.getBoolean("raw", false);
        rawToggle.setTextColor(on ? Color.BLACK : Color.WHITE);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(16));
        bg.setColor(on ? 0xFFFFD54F : 0x40FFFFFF);
        rawToggle.setBackground(bg);
    }

    private void showDiagnostics() {
        if (allLenses == null) return;
        StringBuilder sb = new StringBuilder();
        for (Lens l : allLenses) sb.append(l.describe()).append("\n\n");
        TextView tv = new TextView(this);
        tv.setText(sb);
        tv.setTextIsSelectable(true);
        tv.setTypeface(android.graphics.Typeface.MONOSPACE);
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
            preview.animate().alpha(0.2f).setDuration(60)
                    .withEndAction(() -> preview.animate().alpha(1).setDuration(120)).start();
        });
    }

    @Override
    public void onError(String message) {
        Log.e(CameraController.TAG, message);
        runOnUiThread(() -> toast(message));
    }

    @Override
    public void onSaved(Uri uri, Bitmap thumbnail) {
        runOnUiThread(() -> {
            lastUri = uri;
            if (thumbnail != null) thumb.setImageBitmap(thumbnail);
        });
    }

    @Override
    public void onSaveError(String message) {
        onError(message);
    }

    // ---------------------------------------------------------------- helpers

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
