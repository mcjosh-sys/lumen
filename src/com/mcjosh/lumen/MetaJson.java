package com.mcjosh.lumen;

import android.graphics.Point;
import android.graphics.Rect;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.params.BlackLevelPattern;
import android.hardware.camera2.params.ColorSpaceTransform;
import android.hardware.camera2.params.LensShadingMap;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.RggbChannelVector;
import android.util.Base64;
import android.util.Pair;
import android.util.Range;
import android.util.Rational;
import android.util.Size;

import java.lang.reflect.Array;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Set;

/**
 * Camera metadata as JSON for LBF manifests (docs/lbf.md): every key of a capture result or of the
 * camera characteristics, public and vendor, by name. Types without a JSON form are left out and
 * listed under "omitted_keys".
 */
final class MetaJson {
    private MetaJson() { }

    static final int MAX_BLOB = 64 * 1024;

    /**
     * The keys a camera's results carry, learned from a few results. CaptureResult.getKeys() costs
     * ~10 ms a result here (it reflects over CaptureResult's fields, rebuilds every vendor key and
     * reads every value to see which are set), while get() on a known key takes microseconds.
     * Not thread-safe.
     */
    static final class ResultKeys {
        private final Set<String> only;
        private final LinkedHashMap<String, CaptureResult.Key<?>> byName = new LinkedHashMap<>();
        private CaptureResult.Key<?>[] keys = new CaptureResult.Key<?>[0];

        /** only: the key names to keep, or null for all. */
        ResultKeys(Set<String> only) { this.only = only; }

        boolean isEmpty() { return byName.isEmpty(); }

        int size() { return keys.length; }

        /** Whether every key in only has been seen (never, without only). */
        boolean complete() { return only != null && byName.size() == only.size(); }

        /** Adds the keys set in r (slow, as above), then any others in also (may be null). */
        void learn(CaptureResult r, List<CaptureResult.Key<?>> also) {
            boolean added = add(r.getKeys());
            if (also != null) added |= add(also);
            if (added) keys = byName.values().toArray(new CaptureResult.Key<?>[0]);
        }

        private boolean add(List<CaptureResult.Key<?>> ks) {
            boolean added = false;
            for (CaptureResult.Key<?> k : ks) {
                if (only == null || only.contains(k.getName())) added |= byName.putIfAbsent(k.getName(), k) == null;
            }
            return added;
        }
    }

    /** Every key in keys that r has set. */
    static void result(StringBuilder sb, CaptureResult r, ResultKeys keys) {
        List<String> names = new ArrayList<>(keys.keys.length);
        List<Object> values = new ArrayList<>(keys.keys.length);
        for (CaptureResult.Key<?> k : keys.keys) {
            Object v = safeGet(() -> r.get(k));
            if (v == null) continue;
            names.add(k.getName());
            values.add(v);
        }
        object(sb, names, values);
    }

    static void characteristics(StringBuilder sb, CameraCharacteristics c) {
        List<String> names = new ArrayList<>();
        List<Object> values = new ArrayList<>();
        for (CameraCharacteristics.Key<?> k : c.getKeys()) {
            names.add(k.getName());
            values.add(safeGet(() -> c.get(k)));
        }
        object(sb, names, values);
    }

    private interface Getter { Object get(); }

    /** Some vendor keys throw when read (unknown or malformed types): they become omitted. */
    private static Object safeGet(Getter g) {
        try {
            return g.get();
        } catch (RuntimeException e) {
            return OMIT;
        }
    }

    private static final Object OMIT = new Object();

    private static void object(StringBuilder sb, List<String> names, List<Object> values) {
        sb.append('{');
        List<String> omitted = new ArrayList<>();
        boolean first = true;
        for (int i = 0; i < names.size(); i++) {
            int mark = sb.length();
            if (!first) sb.append(',');
            string(sb, names.get(i));
            sb.append(':');
            if (!value(sb, values.get(i))) {
                sb.setLength(mark);
                omitted.add(names.get(i));
                continue;
            }
            first = false;
        }
        if (!omitted.isEmpty()) {
            if (!first) sb.append(',');
            sb.append("\"omitted_keys\":[");
            for (int i = 0; i < omitted.size(); i++) {
                if (i > 0) sb.append(',');
                string(sb, omitted.get(i));
            }
            sb.append(']');
        }
        sb.append('}');
    }

    /** Appends v as JSON; false (with partial output for the caller to cut) when it has no JSON form. */
    static boolean value(StringBuilder sb, Object v) {
        if (v == OMIT) return false;
        if (v == null) { sb.append("null"); return true; }
        if (v instanceof Boolean) { sb.append(((Boolean) v) ? "true" : "false"); return true; }
        if (v instanceof Rational) {   // a Number too: before the Number cases
            Rational r = (Rational) v;
            sb.append('[').append(r.getNumerator()).append(',').append(r.getDenominator()).append(']');
            return true;
        }
        if (v instanceof Float || v instanceof Double) { number(sb, ((Number) v).doubleValue()); return true; }
        if (v instanceof Number) { sb.append(((Number) v).longValue()); return true; }
        if (v instanceof String) { string(sb, (String) v); return true; }
        if (v instanceof byte[]) {
            byte[] b = (byte[]) v;
            if (b.length > MAX_BLOB) {
                sb.append("{\"bytes\":").append(b.length).append(",\"omitted\":true}");
            } else {
                sb.append("{\"base64\":\"").append(Base64.encodeToString(b, Base64.NO_WRAP)).append("\"}");
            }
            return true;
        }
        if (v instanceof Size) {
            Size s = (Size) v;
            sb.append('[').append(s.getWidth()).append(',').append(s.getHeight()).append(']');
            return true;
        }
        if (v instanceof Point) {
            Point p = (Point) v;
            sb.append('[').append(p.x).append(',').append(p.y).append(']');
            return true;
        }
        if (v instanceof Rect) {
            Rect r = (Rect) v;
            sb.append('[').append(r.left).append(',').append(r.top).append(',').append(r.right).append(',')
                    .append(r.bottom).append(']');
            return true;
        }
        if (v instanceof Range) {
            Range<?> r = (Range<?>) v;
            return pair(sb, r.getLower(), r.getUpper());
        }
        if (v instanceof Pair) {
            Pair<?, ?> p = (Pair<?, ?>) v;
            return pair(sb, p.first, p.second);
        }
        if (v instanceof ColorSpaceTransform) {
            ColorSpaceTransform t = (ColorSpaceTransform) v;
            sb.append('[');
            for (int i = 0; i < 9; i++) {
                if (i > 0) sb.append(',');
                value(sb, t.getElement(i % 3, i / 3));
            }
            sb.append(']');
            return true;
        }
        if (v instanceof RggbChannelVector) {
            RggbChannelVector g = (RggbChannelVector) v;
            sb.append('[');
            number(sb, g.getRed()); sb.append(',');
            number(sb, g.getGreenEven()); sb.append(',');
            number(sb, g.getGreenOdd()); sb.append(',');
            number(sb, g.getBlue());
            sb.append(']');
            return true;
        }
        if (v instanceof BlackLevelPattern) {
            BlackLevelPattern b = (BlackLevelPattern) v;
            sb.append('[').append(b.getOffsetForIndex(0, 0)).append(',').append(b.getOffsetForIndex(1, 0))
                    .append(',').append(b.getOffsetForIndex(0, 1)).append(',').append(b.getOffsetForIndex(1, 1))
                    .append(']');
            return true;
        }
        if (v instanceof MeteringRectangle) {
            MeteringRectangle m = (MeteringRectangle) v;
            sb.append('[').append(m.getX()).append(',').append(m.getY()).append(',').append(m.getWidth())
                    .append(',').append(m.getHeight()).append(',').append(m.getMeteringWeight()).append(']');
            return true;
        }
        if (v instanceof LensShadingMap) {
            LensShadingMap m = (LensShadingMap) v;
            float[] g = new float[m.getGainFactorCount()];
            m.copyGainFactors(g, 0);
            sb.append("{\"columns\":").append(m.getColumnCount()).append(",\"rows\":").append(m.getRowCount())
                    .append(",\"gains\":");
            value(sb, g);
            sb.append('}');
            return true;
        }
        if (primitiveArray(sb, v)) return true;
        if (v.getClass().isArray()) {
            int n = Array.getLength(v);
            sb.append('[');
            for (int i = 0; i < n; i++) {
                if (i > 0) sb.append(',');
                if (!value(sb, Array.get(v, i))) return false;
            }
            sb.append(']');
            return true;
        }
        return false;
    }

    /**
     * Arrays of primitives without boxing each element through reflection (the same text as the
     * generic path): a result's Qualcomm statistics grids alone are ~20,000 ints.
     */
    private static boolean primitiveArray(StringBuilder sb, Object v) {
        if (v instanceof int[]) {
            int[] a = (int[]) v;
            sb.append('[');
            for (int i = 0; i < a.length; i++) {
                if (i > 0) sb.append(',');
                sb.append(a[i]);
            }
        } else if (v instanceof long[]) {
            long[] a = (long[]) v;
            sb.append('[');
            for (int i = 0; i < a.length; i++) {
                if (i > 0) sb.append(',');
                sb.append(a[i]);
            }
        } else if (v instanceof short[]) {
            short[] a = (short[]) v;
            sb.append('[');
            for (int i = 0; i < a.length; i++) {
                if (i > 0) sb.append(',');
                sb.append(a[i]);
            }
        } else if (v instanceof float[]) {
            float[] a = (float[]) v;
            sb.append('[');
            for (int i = 0; i < a.length; i++) {
                if (i > 0) sb.append(',');
                number(sb, a[i]);
            }
        } else if (v instanceof double[]) {
            double[] a = (double[]) v;
            sb.append('[');
            for (int i = 0; i < a.length; i++) {
                if (i > 0) sb.append(',');
                number(sb, a[i]);
            }
        } else if (v instanceof boolean[]) {
            boolean[] a = (boolean[]) v;
            sb.append('[');
            for (int i = 0; i < a.length; i++) {
                if (i > 0) sb.append(',');
                sb.append(a[i] ? "true" : "false");
            }
        } else {
            return false;
        }
        sb.append(']');
        return true;
    }

    private static boolean pair(StringBuilder sb, Object a, Object b) {
        sb.append('[');
        if (!value(sb, a)) return false;
        sb.append(',');
        if (!value(sb, b)) return false;
        sb.append(']');
        return true;
    }

    static void number(StringBuilder sb, double d) {
        if (Double.isNaN(d) || Double.isInfinite(d)) sb.append("null");
        else if (d == Math.rint(d) && Math.abs(d) < 1e15) sb.append((long) d);
        else sb.append(d);
    }

    static void string(StringBuilder sb, String s) {
        sb.append('"');
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"': sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (c < 0x20) sb.append(String.format("\\u%04x", (int) c));
                    else sb.append(c);
            }
        }
        sb.append('"');
    }
}
