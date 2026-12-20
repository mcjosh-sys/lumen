package com.mcjosh.lumen;

import android.util.Size;

import java.util.Locale;

/**
 * Capture modes. Each mode turns into a recipe (the {@link Experiment} text format) for the camera
 * it runs on. The key lists are the ones confirmed on the device; see docs/device-results.md.
 */
enum Mode {
    NIGHT("Night"), PHOTO("Photo"), MERGE("Merge"), PRO("Pro"), HIRES("108MP");

    final String label;

    Mode(String label) { this.label = label; }

    /** Modes other than Photo run on the main back camera only. */
    boolean needsMainCamera() { return this != PHOTO; }

    /**
     * RAW (DNG) output is offered only where it was verified not to disturb the HAL pipeline: Pro,
     * and Photo, where HAL MFNR on the logical camera keeps running next to a RAW stream (E24).
     * Night is not: any RAW stream replaces its night graph with a single frame (E15).
     */
    boolean allowsRaw(Lens lens) { return this == PRO || this == PHOTO; }

    /** Text shown while a slow multi-frame capture is running, or null for normal captures. */
    String busyText() {
        switch (this) {
            case NIGHT: return "Hold still…";
            case HIRES: return "Capturing 108MP…";
            default: return null;
        }
    }

    Experiment recipe(Lens lens) {
        return Experiment.parse(recipeText(lens));
    }

    /** The recipe in the Experiment text format (also the base of a "base = <mode>" experiment). */
    String recipeText(Lens lens) {
        switch (this) {
            case PHOTO: return lens.logical ? PHOTO_SAT : "";
            case NIGHT: return String.format(Locale.US, NIGHT_MAIN, size(lens.jpegSize));
            case MERGE: return MERGE_MAIN;
            case PRO: return PRO_MAIN;
            case HIRES: return HIRES_MAIN;
            default: throw new AssertionError(this);
        }
    }

    /** The mode with this enum name or label ("photo", "night", "pro", "hires", "108mp"), or null. */
    static Mode named(String name) {
        for (Mode m : values()) {
            if (m.name().equalsIgnoreCase(name) || m.label.equalsIgnoreCase(name)) return m;
        }
        return null;
    }

    private static String size(Size s) { return s.getWidth() + "x" + s.getHeight(); }

    private static final String MIUI_SESSION =
            "session.xiaomi.pro.video.movie.enabled:byte = 0\n"
            + "session.xiaomi.ai.misd.motionCaptureEnabled:byte = 0\n";

    /** Logical (SAT) back camera, MIUI photo mode: the HAL merges 5-8 RAW frames (MFNR) per shot. */
    private static final String PHOTO_SAT =
            "session.type = 0x8001\n"
            + "all.xiaomi.app.module:int = 163\n"
            + MIUI_SESSION
            + "preview.xiaomi.mfnr.enabled:byte = 0\n"
            + "still.android.control.enableZsl:bool = 1\n"
            + "still.xiaomi.mfnr.enabled:byte = 1\n"
            + "still.xiaomi.hdr.enabled:byte = 0\n"
            + "still.xiaomi.superResolution.enabled:byte = 0\n"
            + "still.xiaomi.supernight.enabled:byte = 0\n"
            + "still.xiaomi.mivi.supernight.mode:byte = 0\n";

    /** Main camera, MIUI night mode: 12 bracketed RAW frames merged in the HAL, YUV output. */
    private static final String NIGHT_MAIN =
            "session.type = 0x800A\n"
            + "all.xiaomi.app.module:int = 173\n"
            + MIUI_SESSION
            + "still.format = yuv\n"
            + "still.size = %s\n"
            + "still.swapChroma = on\n"
            + "preview.xiaomi.ai.asd.enabled:byte = 1\n"
            + "preview.xiaomi.supernight.enabled:byte = 0\n"
            + "preview.xiaomi.mivi.supernight.mode:byte = 0\n"
            + "still.xiaomi.multiframe.inputNum:int = 1\n"
            + "still.xiaomi.hdr.enabled:byte = 0\n"
            + "still.xiaomi.superResolution.enabled:byte = 0\n"
            + "still.xiaomi.mfnr.enabled:byte = 0\n"
            + "still.xiaomi.supernight.enabled:byte = 1\n"
            + "still.xiaomi.mivi.supernight.mode:byte = 0\n";

    /**
     * Main camera, Lumen's own multi-frame merge (roadmap 4.1): a RAW10 ring on the preview request
     * keeps the newest 8 frames; each press merges the 8 frames from before the press into a DNG
     * and renders Lumen's photo of it (RawRing, liblumen.so, native/src/photo.h). The HAL's
     * single-frame JPEG is saved only if that fails. Lumen's AE exposes the frames
     * (native/src/ae.h): highlights kept in the RAW, brightness from the post-RAW boost. The lens
     * shading map is requested for the DNG's GainMap and the photo.
     */
    private static final String MERGE_MAIN =
            "ring = on\n"
            + "ring.format = raw10\n"
            + "ring.hold = 8\n"
            + "ring.maxImages = 13\n"
            + "ring.seconds = 0\n"
            + "ring.snapshot = 0\n"
            + "ring.merge = on\n"
            + "ring.ae = on\n"
            + "ring.photo = on\n"
            + "preview.android.statistics.lensShadingMapMode:byte = 1\n";

    /** Main camera, MIUI manual mode; the manual ISO/shutter keys are added per shot. */
    private static final String PRO_MAIN =
            "session.type = 0x8003\n"
            + "all.xiaomi.app.module:int = 167\n"
            + MIUI_SESSION
            + "still.android.control.enableZsl:bool = 0\n"
            + "still.xiaomi.mfnr.enabled:byte = 0\n"
            + "still.xiaomi.superResolution.enabled:byte = 0\n";

    /** Main camera full-resolution remosaic (12000x9000) through a non-flexible YUV reader. */
    private static final String HIRES_MAIN =
            "session.type = 0x80F3\n"
            + "all.xiaomi.app.module:int = 175\n"
            + MIUI_SESSION
            + "preview.size = 1440x1080\n"
            + "still.format = yuv\n"
            + "still.size = 12000x9000\n"
            + "still.maxImages = 1\n"
            + "still.usage = cpu_read_often,0x100000\n"
            + "still.lumenShading = on\n"
            + "still.xiaomi.remosaic.enabled:byte = 1\n"
            + "still.xiaomi.multiframe.inputNum:int = 1\n"
            + "still.xiaomi.hdr.enabled:byte = 0\n"
            + "still.xiaomi.superResolution.enabled:byte = 0\n"
            + "still.xiaomi.mfnr.enabled:byte = 0\n";
}
