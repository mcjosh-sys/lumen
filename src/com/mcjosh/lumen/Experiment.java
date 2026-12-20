package com.mcjosh.lumen;

import android.graphics.ImageFormat;
import android.hardware.camera2.CaptureRequest;
import android.util.Size;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * A camera configuration in a small text format: the built-in mode recipes (see {@link Mode}) and
 * developer experiments loaded from a file each time a camera opens, so vendor-tag hypotheses can
 * be tested on the device without rebuilding. Lines:
 *
 * <pre>
 * # comment
 * session.type = 0x8001                      operating mode passed as the SessionConfiguration type
 * still.size   = 12000x9000                  still stream size override
 * still.format = jpeg | yuv                  still stream format override
 * still.usage  = cpu_read_often,video_encode  ImageReader usage flags (video_encode makes the
 *                                             consumer non-flexible, so cameraserver won't round it)
 * still.maxImages = 1
 * still.withPreview = on | off              also target the preview surface in the still request
 * still.template = still | zsl | preview | manual   capture template for the still request
 * preview.size = 1440x1080                   preview stream size override
 * extra.yuv    = 1600x1200                   extra YUV stream in the session, fed by the preview
 * still.swapChroma = on                      the HAL's YUV still has Cb/Cr swapped (vili night mode)
 * still.lumenShading = on                    Lumen's 108MP shading fix on a 12000x9000 YUV still
 *                                             (HiresShading; the 108MP recipe turns it on)
 * native.bench = on                          log NativeCore's OpenCL probe and binning benchmark
 *                                             when the experiment loads (no camera streams)
 * ring         = on                          E23: RAW ring on the repeating preview request (RawRing)
 * ring.format  = raw10 | raw16               ring stream format (default raw10, the largest size)
 * ring.maxImages = 13                        ring ImageReader buffers (default hold + 5)
 * ring.hold    = 8                           newest frames the ring keeps (default 8)
 * ring.seconds = 60                          final report after this long (default 60)
 * ring.snapshot = 20                         at this second copy the held frames into an
 *                                             AHardwareBuffer pool and write them to app storage
 *                                             (0 = never; default 20)
 * ring.burst   = on                          each shutter press saves the held frames, their
 *                                             results, the characteristics and gyro samples as an
 *                                             LBF burst in files/bursts (docs/lbf.md)
 * ring.merge   = on                          each shutter press also merges the held frames into a
 *                                             DNG in DCIM/Lumen (Merge mode)
 * ring.mergeGpu = off                        merge on the CPU instead of the GPU (OpenCL; default on)
 * ring.photo   = on                          with ring.merge: the photo is Lumen's JPEG of the merge
 *                                             (native/src/photo.h); the HAL's JPEG of the press is
 *                                             saved only if the merge or the photo fails
 * ring.halJpeg = on                          with ring.photo: also save the HAL's JPEG of each press
 *                                             as LUMEN_<time>_HAL.jpg (for comparisons)
 * ring.ae      = on                          Lumen's auto exposure from the ring's RAW10 frames
 *                                             (native/src/ae.h) instead of the HAL's: preview and
 *                                             stills get its exposure, ISO and post-RAW boost
 * ring.gpu     = on                          frame pool buffers also allow GPU use (uncached for
 *                                             CPU reads, which slows a CPU merge; default off)
 * base         = photo | night | pro | hires  start from that mode's built-in recipe; the file's
 *                                             lines are added after it (later lines win)
 * camera       = 0                           open this camera id (overrides the lens chips)
 * raw          = on | off                    RAW stream on/off (experiments ignore the RAW button)
 * phys.2.raw   = on | 3280x2464              extra stream bound to physical camera 2 of a logical
 * phys.2.yuv   = 1600x1200                    camera (largest size for "on"); still requests target
 *                                             it, a RAW one is saved as a DNG with camera 2's metadata
 * phys.separate = on                         target the phys streams from a second request sent right
 *                                             after the still (preview settings) instead of the still
 * all.&lt;key&gt;:&lt;type&gt; = &lt;value&gt;               session parameter AND every preview/still request
 * session.&lt;key&gt;:&lt;type&gt; = &lt;value&gt;           session parameter
 * preview.&lt;key&gt;:&lt;type&gt; = &lt;value&gt;           added to every preview request
 * still.&lt;key&gt;:&lt;type&gt;   = &lt;value&gt;           added to the still capture request
 * </pre>
 *
 * Types follow the HAL storage type: byte, int, long, float, double, bool (marshals to a byte),
 * int[] / long[] / float[] / byte[] (comma-separated), str (UTF-8 bytes plus a NUL, as byte[]).
 */
final class Experiment {
    static final class Entry {
        final CaptureRequest.Key<Object> key;
        final Object value;
        final String text;

        Entry(CaptureRequest.Key<Object> key, Object value, String text) {
            this.key = key;
            this.value = value;
            this.text = text;
        }
    }

    final List<Entry> session = new ArrayList<>();
    final List<Entry> preview = new ArrayList<>();
    final List<Entry> still = new ArrayList<>();
    final List<String> problems = new ArrayList<>();
    /** Streams bound to one physical camera of a logical camera (OutputConfiguration#setPhysicalCameraId). */
    final List<PhysStream> phys = new ArrayList<>();

    static final class PhysStream {
        final String id;
        final int format;   // ImageFormat.RAW_SENSOR or YUV_420_888
        final Size size;    // null: the largest the physical camera offers

        PhysStream(String id, int format, Size size) {
            this.id = id;
            this.format = format;
            this.size = size;
        }

        @Override public String toString() {
            return id + ":" + (format == ImageFormat.RAW_SENSOR ? "raw" : "yuv") + (size == null ? "" : "@" + size);
        }
    }
    Integer sessionType;
    Size stillSize;
    Integer stillFormat;
    Long stillUsage;
    Integer stillMaxImages;
    Size previewSize;
    String cameraId;
    String base;
    Boolean raw;
    Boolean stillWithPreview;
    Integer stillTemplate;
    Size extraYuv;
    boolean swapChroma;
    boolean lumenShading;
    boolean physSeparate;
    boolean nativeBench;
    boolean ring;
    String ringFormat = "raw10";
    Integer ringMaxImages;
    int ringHold = 8, ringSeconds = 60, ringSnapshot = 20;
    boolean ringBurst, ringMerge, ringGpu;
    boolean ringMergeGpu = true;
    boolean ringAe;
    boolean ringPhoto, ringHalJpeg;

    boolean isEmpty() {
        return session.isEmpty() && preview.isEmpty() && still.isEmpty() && sessionType == null
                && stillSize == null && stillFormat == null && stillUsage == null && stillMaxImages == null
                && previewSize == null && cameraId == null && base == null && raw == null
                && stillWithPreview == null && stillTemplate == null && extraYuv == null && !swapChroma && !lumenShading
                && phys.isEmpty() && !physSeparate && !nativeBench && !ring;
    }

    int entryCount() {
        return session.size() + preview.size() + still.size()
                + (sessionType != null ? 1 : 0) + (stillSize != null ? 1 : 0) + (stillFormat != null ? 1 : 0)
                + (stillUsage != null ? 1 : 0) + (stillMaxImages != null ? 1 : 0) + (previewSize != null ? 1 : 0)
                + (cameraId != null ? 1 : 0) + (base != null ? 1 : 0) + (raw != null ? 1 : 0)
                + (stillWithPreview != null ? 1 : 0) + (stillTemplate != null ? 1 : 0) + (extraYuv != null ? 1 : 0)
                + (swapChroma ? 1 : 0) + (lumenShading ? 1 : 0) + phys.size() + (physSeparate ? 1 : 0)
                + (nativeBench ? 1 : 0) + (ring ? 1 : 0);
    }

    static Experiment load(File file) {
        Experiment e = new Experiment();
        if (file == null || !file.isFile()) return e;
        try (BufferedReader r = new BufferedReader(new FileReader(file, StandardCharsets.UTF_8))) {
            e.parse(r);
        } catch (IOException ex) {
            e.problems.add(file + ": " + ex.getMessage());
        }
        return e;
    }

    /**
     * Loads an experiment file whose "base = &lt;mode&gt;" line (if any) is resolved by
     * {@code baseRecipe} (mode name to recipe text, null if unknown): the base recipe's lines come
     * first, so the file only lists what it adds or overrides.
     */
    static Experiment load(File file, java.util.function.Function<String, String> baseRecipe) {
        Experiment e = new Experiment();
        if (file == null || !file.isFile()) return e;
        String text;
        try {
            text = new String(java.nio.file.Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
        } catch (IOException ex) {
            e.problems.add(file + ": " + ex.getMessage());
            return e;
        }
        e.parseText(text);
        if (e.base == null) return e;
        String prefix;
        try {
            prefix = baseRecipe.apply(e.base);
        } catch (RuntimeException ex) {
            prefix = null;
        }
        if (prefix == null) {
            e.problems.add("base '" + e.base + "' is unknown or not available on this camera; ignored");
            return e;
        }
        // Base first, then the file (a bad file line only skips that line, as without a base).
        // Parsed separately so problems keep the file's own line numbers.
        Experiment combined = new Experiment();
        combined.parseText(prefix);
        combined.parseText(text);
        return combined;
    }

    private void parseText(String text) {
        try {
            parse(new BufferedReader(new java.io.StringReader(text)));
        } catch (IOException ex) {
            throw new IllegalStateException(ex);
        }
    }

    /** Parses a built-in recipe. Recipes are fixed text, so any problem is a programming error. */
    static Experiment parse(String text) {
        Experiment e = new Experiment();
        try {
            e.parse(new BufferedReader(new java.io.StringReader(text)));
        } catch (IOException ex) {
            throw new IllegalStateException(ex);
        }
        if (!e.problems.isEmpty()) throw new IllegalArgumentException("recipe: " + e.problems);
        return e;
    }

    private void parse(BufferedReader r) throws IOException {
        String line;
        int n = 0;
        while ((line = r.readLine()) != null) {
            n++;
            int hash = line.indexOf('#');
            if (hash >= 0) line = line.substring(0, hash);
            line = line.trim();
            if (line.isEmpty()) continue;
            try {
                parseLine(line);
            } catch (RuntimeException ex) {
                problems.add("line " + n + ": " + ex.getMessage());
            }
        }
    }

    private void parseLine(String line) {
        int eq = line.indexOf('=');
        if (eq < 0) throw new IllegalArgumentException("missing '='");
        String lhs = line.substring(0, eq).trim(), rhs = line.substring(eq + 1).trim();
        switch (lhs) {
            case "session.type":
                sessionType = Integer.decode(rhs);
                return;
            case "still.size":
                stillSize = parseSize(rhs);
                return;
            case "preview.size":
                previewSize = parseSize(rhs);
                return;
            case "extra.yuv":
                extraYuv = parseSize(rhs);
                return;
            case "still.lumenShading":
                lumenShading = parseBool(rhs);
                return;
            case "native.bench":
                nativeBench = parseBool(rhs);
                return;
            case "ring":
                ring = parseBool(rhs);
                return;
            case "ring.format":
                ringFormat = rhs.toLowerCase(Locale.US);
                if (!ringFormat.equals("raw10") && !ringFormat.equals("raw16")) {
                    throw new IllegalArgumentException("ring.format must be raw10 or raw16");
                }
                return;
            case "ring.maxImages":
                ringMaxImages = Integer.decode(rhs);
                return;
            case "ring.hold":
                ringHold = Integer.decode(rhs);
                return;
            case "ring.seconds":
                ringSeconds = Integer.decode(rhs);
                return;
            case "ring.snapshot":
                ringSnapshot = Integer.decode(rhs);
                return;
            case "ring.burst":
                ringBurst = parseBool(rhs);
                return;
            case "ring.merge":
                ringMerge = parseBool(rhs);
                return;
            case "ring.gpu":
                ringGpu = parseBool(rhs);
                return;
            case "ring.mergeGpu":
                ringMergeGpu = parseBool(rhs);
                return;
            case "ring.ae":
                ringAe = parseBool(rhs);
                return;
            case "ring.photo":
                ringPhoto = parseBool(rhs);
                return;
            case "ring.halJpeg":
                ringHalJpeg = parseBool(rhs);
                return;
            case "still.swapChroma":
                swapChroma = parseBool(rhs);
                return;
            case "camera":
                cameraId = rhs;
                return;
            case "base":
                base = rhs;
                return;
            case "raw":
                raw = parseBool(rhs);
                return;
            case "phys.separate":
                physSeparate = parseBool(rhs);
                return;
            case "still.maxImages":
                stillMaxImages = Integer.decode(rhs);
                return;
            case "still.withPreview":
                stillWithPreview = parseBool(rhs);
                return;
            case "still.template":
                switch (rhs.toLowerCase(Locale.US)) {
                    case "still": stillTemplate = android.hardware.camera2.CameraDevice.TEMPLATE_STILL_CAPTURE; return;
                    case "zsl": stillTemplate = android.hardware.camera2.CameraDevice.TEMPLATE_ZERO_SHUTTER_LAG; return;
                    case "preview": stillTemplate = android.hardware.camera2.CameraDevice.TEMPLATE_PREVIEW; return;
                    case "manual": stillTemplate = android.hardware.camera2.CameraDevice.TEMPLATE_MANUAL; return;
                    default: throw new IllegalArgumentException("still.template must be still, zsl, preview or manual");
                }
            case "still.usage":
                stillUsage = parseUsage(rhs);
                return;
            case "still.format":
                switch (rhs.toLowerCase(Locale.US)) {
                    case "jpeg": stillFormat = ImageFormat.JPEG; return;
                    case "yuv": stillFormat = ImageFormat.YUV_420_888; return;
                    default: throw new IllegalArgumentException("still.format must be jpeg or yuv");
                }
            default:
                break;
        }
        if (lhs.startsWith("phys.")) {
            parsePhys(lhs, rhs);
            return;
        }
        int dot = lhs.indexOf('.'), colon = lhs.lastIndexOf(':');
        if (dot < 0 || colon < dot) throw new IllegalArgumentException("expected <target>.<key>:<type> = <value>");
        String target = lhs.substring(0, dot), name = lhs.substring(dot + 1, colon).trim(), type = lhs.substring(colon + 1).trim();
        Entry entry = entry(name, type, rhs, line);
        switch (target) {
            case "all": session.add(entry); preview.add(entry); still.add(entry); break;
            case "session": session.add(entry); break;
            case "preview": preview.add(entry); break;
            case "still": still.add(entry); break;
            default: throw new IllegalArgumentException("unknown target '" + target + "'");
        }
    }

    /** {@code phys.<id>.raw = on | off | WxH} or {@code phys.<id>.yuv = WxH}; a later line for the same stream wins. */
    private void parsePhys(String lhs, String rhs) {
        String[] parts = lhs.split("\\.");
        if (parts.length != 3 || parts[1].isEmpty()) throw new IllegalArgumentException("expected phys.<camera id>.raw|yuv");
        int format;
        switch (parts[2]) {
            case "raw": format = ImageFormat.RAW_SENSOR; break;
            case "yuv": format = ImageFormat.YUV_420_888; break;
            default: throw new IllegalArgumentException("phys streams are raw or yuv");
        }
        String id = parts[1];
        phys.removeIf(p -> p.id.equals(id) && p.format == format);
        String v = rhs.toLowerCase(Locale.US);
        if (v.equals("off") || v.equals("0") || v.equals("false")) return;
        Size size = v.equals("on") || v.equals("1") || v.equals("true") ? null : parseSize(rhs);
        if (size == null && format == ImageFormat.YUV_420_888) throw new IllegalArgumentException("phys yuv needs a size");
        phys.add(new PhysStream(id, format, size));
    }

    @SuppressWarnings({ "unchecked", "rawtypes" })
    private static Entry entry(String name, String type, String v, String text) {
        Class cls;
        Object value;
        switch (type) {
            case "byte": cls = Byte.class; value = (byte) (int) Integer.decode(v); break;
            case "bool": cls = Boolean.class; value = parseBool(v); break;
            case "int": cls = Integer.class; value = Integer.decode(v); break;
            case "long": cls = Long.class; value = Long.decode(v); break;
            case "float": cls = Float.class; value = Float.parseFloat(v); break;
            case "double": cls = Double.class; value = Double.parseDouble(v); break;
            case "str": {
                byte[] s = v.getBytes(StandardCharsets.UTF_8);
                byte[] z = new byte[s.length + 1];
                System.arraycopy(s, 0, z, 0, s.length);
                cls = byte[].class;
                value = z;
                break;
            }
            case "byte[]": {
                String[] p = split(v);
                byte[] a = new byte[p.length];
                for (int i = 0; i < p.length; i++) a[i] = (byte) (int) Integer.decode(p[i]);
                cls = byte[].class;
                value = a;
                break;
            }
            case "int[]": {
                String[] p = split(v);
                int[] a = new int[p.length];
                for (int i = 0; i < p.length; i++) a[i] = Integer.decode(p[i]);
                cls = int[].class;
                value = a;
                break;
            }
            case "long[]": {
                String[] p = split(v);
                long[] a = new long[p.length];
                for (int i = 0; i < p.length; i++) a[i] = Long.decode(p[i]);
                cls = long[].class;
                value = a;
                break;
            }
            case "float[]": {
                String[] p = split(v);
                float[] a = new float[p.length];
                for (int i = 0; i < p.length; i++) a[i] = Float.parseFloat(p[i]);
                cls = float[].class;
                value = a;
                break;
            }
            default:
                throw new IllegalArgumentException("unknown type '" + type + "'");
        }
        return new Entry(new CaptureRequest.Key<Object>(name, cls), value, text);
    }

    private static Size parseSize(String v) {
        String[] wh = v.toLowerCase(Locale.US).split("x");
        if (wh.length != 2) throw new IllegalArgumentException("size must be WxH");
        return new Size(Integer.parseInt(wh[0].trim()), Integer.parseInt(wh[1].trim()));
    }

    private static long parseUsage(String v) {
        long usage = 0;
        for (String f : split(v)) {
            switch (f.toLowerCase(Locale.US)) {
                case "cpu_read_often": usage |= android.hardware.HardwareBuffer.USAGE_CPU_READ_OFTEN; break;
                case "cpu_read_rarely": usage |= android.hardware.HardwareBuffer.USAGE_CPU_READ_RARELY; break;
                case "video_encode": usage |= android.hardware.HardwareBuffer.USAGE_VIDEO_ENCODE; break;
                case "gpu_sampled": usage |= android.hardware.HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE; break;
                default: usage |= Long.decode(f);
            }
        }
        return usage;
    }

    private static boolean parseBool(String v) {
        switch (v.toLowerCase(Locale.US)) {
            case "1": case "true": case "on": return true;
            case "0": case "false": case "off": return false;
            default: throw new IllegalArgumentException("bad bool '" + v + "'");
        }
    }

    private static String[] split(String v) {
        String[] p = v.split(",");
        for (int i = 0; i < p.length; i++) p[i] = p[i].trim();
        return p;
    }

    /** Applies entries; a key the framework rejects is reported instead of aborting the request. */
    static void apply(CaptureRequest.Builder b, List<Entry> entries, List<String> errors) {
        for (Entry e : entries) {
            try {
                b.set(e.key, e.value);
            } catch (RuntimeException ex) {
                errors.add(e.text + " -> " + ex.getClass().getSimpleName() + ": " + ex.getMessage());
            }
        }
    }
}
