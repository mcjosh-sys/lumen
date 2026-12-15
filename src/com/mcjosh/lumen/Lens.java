package com.mcjosh.lumen;

import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.util.Range;
import android.util.Size;
import android.util.SizeF;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/** One camera ID and everything we need to drive it. */
final class Lens {
    /** Preview streams above this many pixels waste bandwidth. */
    private static final int MAX_PREVIEW_AREA = 1920 * 1440;
    /** Highest camera ID to try when probing for IDs the ROM hides from getCameraIdList(). */
    private static final int PROBE_IDS = 16;

    final String id;
    final CameraCharacteristics chars;
    final boolean listed;          // returned by getCameraIdList()
    final int facing;
    final int sensorOrientation;
    final float focal, aperture, eqFocal, minFocusDiopters;
    final Size pixelArray;
    final Rect activeArray;
    final boolean logical, hasAf, hasContinuousAf, rawCapable;
    final int maxAfRegions, maxAeRegions;
    final Size previewSize, jpegSize, rawSize;
    final Size[] highResJpeg;
    /** CONTROL_ZOOM_RATIO range, or null when the camera has none. */
    final Range<Float> zoomRange;
    final Range<Integer> evRange;  // AE compensation steps, (0, 0) when unsupported
    final float evStep;            // EV per compensation step
    /**
     * The physical camera whose frames this camera's RAW stream carries: the camera itself, or for a
     * logical camera the physical camera with the same sensor (the DNG is written with this camera's
     * static metadata, so only that sensor's frames make a valid DNG). Null when none matches.
     */
    String rawSourceId;
    String label = "";

    private Lens(String id, CameraCharacteristics c, boolean listed) {
        this.id = id;
        this.chars = c;
        this.listed = listed;
        facing = orZero(c.get(CameraCharacteristics.LENS_FACING));
        sensorOrientation = orZero(c.get(CameraCharacteristics.SENSOR_ORIENTATION));
        focal = first(c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS));
        aperture = first(c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES));
        Float mfd = c.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
        minFocusDiopters = mfd == null ? 0 : mfd;
        pixelArray = c.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE);
        activeArray = c.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
        SizeF phys = c.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        double diag = phys == null ? 0 : Math.hypot(phys.getWidth(), phys.getHeight());
        eqFocal = diag > 0 ? (float) (focal * 43.27 / diag) : 0;

        int[] caps = c.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
        logical = contains(caps, CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA);
        rawCapable = contains(caps, CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_RAW);
        int[] af = c.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
        hasAf = contains(af, CameraMetadata.CONTROL_AF_MODE_AUTO) && minFocusDiopters > 0;
        hasContinuousAf = hasAf && contains(af, CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        maxAfRegions = orZero(c.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AF));
        maxAeRegions = orZero(c.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AE));

        StreamConfigurationMap map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        jpegSize = largest(map == null ? null : map.getOutputSizes(ImageFormat.JPEG));
        rawSize = rawCapable && map != null ? largest(map.getOutputSizes(ImageFormat.RAW_SENSOR)) : null;
        highResJpeg = map == null ? null : map.getHighResolutionOutputSizes(ImageFormat.JPEG);
        previewSize = choosePreview(map == null ? null : map.getOutputSizes(SurfaceTexture.class), jpegSize);
        zoomRange = c.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        Range<Integer> ev = c.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE);
        evRange = ev != null ? ev : new Range<>(0, 0);
        android.util.Rational step = c.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP);
        evStep = step != null && step.getDenominator() != 0 ? step.floatValue() : 0;
    }

    boolean isFront() { return facing == CameraMetadata.LENS_FACING_FRONT; }

    /** True for a logical back camera that zooms out below 1× (MIUI's SAT camera: ultrawide + wide). */
    boolean isWideZoomLogical() {
        return logical && !isFront() && zoomRange != null && zoomRange.getLower() < 0.99f
                && jpegSize != null && previewSize != null;
    }

    float megapixels() { return pixelArray == null ? 0 : pixelArray.getWidth() * (float) pixelArray.getHeight() / 1e6f; }

    /** Every camera ID the framework will give us characteristics for, sorted by ID. */
    static List<Lens> probe(CameraManager cm) {
        Set<String> listed = new HashSet<>();
        try { listed.addAll(Arrays.asList(cm.getCameraIdList())); } catch (Exception ignored) { }
        Set<String> ids = new java.util.TreeSet<>(Comparator.comparingInt(Lens::numeric).thenComparing(s -> s));
        ids.addAll(listed);
        for (int i = 0; i < PROBE_IDS; i++) ids.add(String.valueOf(i));
        List<Lens> out = new ArrayList<>();
        for (String id : ids) {
            try {
                out.add(new Lens(id, cm.getCameraCharacteristics(id), listed.contains(id)));
            } catch (Exception ignored) {
                // ID doesn't exist or is blocked.
            }
        }
        for (Lens l : out) {
            if (!l.logical) { l.rawSourceId = l.id; continue; }
            for (String pid : l.chars.getPhysicalCameraIds()) {
                Lens p = null;
                for (Lens o : out) if (o.id.equals(pid)) p = o;
                if (p != null && sameSensor(l, p)) { l.rawSourceId = pid; break; }
            }
        }
        return out;
    }

    /** Same sensor geometry and colour filter layout, so RAW metadata of one is valid for the other. */
    private static boolean sameSensor(Lens a, Lens b) {
        return java.util.Objects.equals(a.pixelArray, b.pixelArray)
                && java.util.Objects.equals(a.activeArray, b.activeArray)
                && java.util.Objects.equals(a.chars.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE),
                        b.chars.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE))
                && java.util.Objects.equals(a.chars.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT),
                        b.chars.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT));
    }

    /** One entry per physical lens, labelled and ordered for the lens switcher. */
    static List<Lens> selectable(List<Lens> all) {
        Map<String, Lens> unique = new LinkedHashMap<>();
        for (Lens l : all) {
            if (l.logical || l.jpegSize == null || l.previewSize == null) continue;
            String key = l.facing + "|" + l.pixelArray + "|" + Math.round(l.focal * 100);
            unique.putIfAbsent(key, l);
        }
        Lens main = null;
        for (Lens l : unique.values()) {
            if (l.isFront()) continue;
            if (l.id.equals("0")) { main = l; break; }
            if (main == null || l.megapixels() > main.megapixels()) main = l;
        }
        List<Lens> back = new ArrayList<>(), front = new ArrayList<>();
        for (Lens l : unique.values()) {
            if (l.isFront()) {
                if (front.isEmpty()) { l.label = "Front"; front.add(l); }
                continue;
            }
            float r = main != null && main.eqFocal > 0 ? l.eqFocal / main.eqFocal : 1;
            if (l == main) l.label = "1×";
            else if (l.megapixels() < 8 && (r > 1.3f || l.minFocusDiopters >= 15)) l.label = "Macro";
            else l.label = String.format(Locale.US, r < 1 ? "%.1f×" : "%.0f×", r);
            back.add(l);
        }
        back.sort(Comparator.comparingDouble(l -> l.eqFocal));
        back.addAll(front);
        return back;
    }

    String describe() {
        return String.format(Locale.US,
                "id %s%s%s %s  %s  f=%.2fmm (~%.0fmm eq) f/%.2f  %.1fMP %s  jpeg %s  raw %s%s  preview %s  AF %s minFocus %.1fdpt  zoom %s%s",
                id, listed ? "" : " [hidden]", logical ? " [logical]" : "",
                isFront() ? "front" : "back", label.isEmpty() ? "-" : label,
                focal, eqFocal, aperture, megapixels(), pixelArray, jpegSize, rawSize,
                logical && rawSize != null ? " (sensor of camera " + rawSourceId + ")" : "", previewSize,
                hasAf ? "yes" : "no", minFocusDiopters, zoomRange,
                highResJpeg != null && highResJpeg.length > 0 ? "  highRes " + Arrays.toString(highResJpeg) : "");
    }

    private static Size choosePreview(Size[] sizes, Size target) {
        if (sizes == null || target == null) return null;
        double aspect = target.getWidth() / (double) target.getHeight();
        Size best = null, fallback = null;
        for (Size s : sizes) {
            long area = (long) s.getWidth() * s.getHeight();
            if (area > MAX_PREVIEW_AREA) continue;
            if (Math.abs(s.getWidth() / (double) s.getHeight() - aspect) < 0.01) {
                if (best == null || area > (long) best.getWidth() * best.getHeight()) best = s;
            }
            if (fallback == null || area > (long) fallback.getWidth() * fallback.getHeight()) fallback = s;
        }
        return best != null ? best : fallback;
    }

    private static Size largest(Size[] sizes) {
        Size best = null;
        if (sizes != null) for (Size s : sizes) {
            if (best == null || (long) s.getWidth() * s.getHeight() > (long) best.getWidth() * best.getHeight()) best = s;
        }
        return best;
    }

    private static int numeric(String id) {
        try { return Integer.parseInt(id); } catch (NumberFormatException e) { return Integer.MAX_VALUE; }
    }

    private static boolean contains(int[] a, int v) {
        if (a != null) for (int x : a) if (x == v) return true;
        return false;
    }

    private static int orZero(Integer v) { return v == null ? 0 : v; }

    private static float first(float[] a) { return a == null || a.length == 0 ? 0 : a[0]; }
}
