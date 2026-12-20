package com.mcjosh.lumen;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Matrix;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.DngCreator;
import android.media.ExifInterface;
import android.media.Image;
import android.net.Uri;
import android.provider.MediaStore;
import android.util.Log;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Writes photos to DCIM/Lumen on its own thread so the camera thread never blocks on storage. */
final class MediaSaver {
    /** {@code token} is the capture token passed to the save call (0 when there is none). */
    interface Callback {
        void onSaved(Uri uri, Bitmap thumbnail, int token);
        void onSaveError(String message, int token);
    }

    private interface Writer { void write(OutputStream out) throws IOException; }

    /** Runs on the written file before it is published (IS_PENDING cleared). */
    private interface Fixup { void apply(Uri uri) throws IOException; }

    private static final String DIR = "DCIM/Lumen";
    private static final int THUMB_PX = 256;

    private final ContentResolver resolver;
    private final Callback callback;
    private final ExecutorService io = Executors.newSingleThreadExecutor(r -> new Thread(r, "saver"));
    private final SimpleDateFormat stamp = new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US);
    // Used on the saver thread only.
    private final SimpleDateFormat exifTime = new SimpleDateFormat("yyyy:MM:dd HH:mm:ss", Locale.US);

    MediaSaver(ContentResolver resolver, Callback callback) {
        this.resolver = resolver;
        this.callback = callback;
    }

    void saveJpeg(byte[] data, int token) {
        io.execute(() -> {
            Uri uri = write("jpg", "image/jpeg", out -> out.write(data), token);
            if (uri != null) callback.onSaved(uri, thumbnail(data), token);
        });
    }

    /**
     * Encodes an NV21 frame (e.g. a full-resolution YUV still) and saves it with full EXIF;
     * {@code fixShading} first applies the 108MP shading fix (HiresShading) in place, as far as
     * the shot's light calls for it.
     */
    void saveYuvAsJpeg(byte[] nv21, int width, int height, ShotInfo shot, int token, boolean fixShading) {
        io.execute(() -> {
            try {
                if (fixShading) applyShadingFix(nv21, width, height, shot);
                java.io.ByteArrayOutputStream jpeg = new java.io.ByteArrayOutputStream(width * height / 4);
                new android.graphics.YuvImage(nv21, android.graphics.ImageFormat.NV21, width, height, null)
                        .compressToJpeg(new android.graphics.Rect(0, 0, width, height), 95, jpeg);
                Uri uri = write("jpg", "image/jpeg", out -> jpeg.writeTo(out), u -> writeExif(u, shot, width, height), token);
                if (uri == null) return;
                callback.onSaved(uri, loadThumbnail(uri), token);
            } catch (OutOfMemoryError e) {
                Log.e(CameraController.TAG, "YUV encode out of memory", e);
                callback.onSaveError("Out of memory encoding " + width + "x" + height, token);
            }
        });
    }

    /**
     * The 108MP shading fix, scaled by {@link HiresShading#weight} from the shot's white balance and
     * light level; skipped when the weight is negligible (daylight) or the result never comes.
     */
    private static void applyShadingFix(byte[] nv21, int width, int height, ShotInfo shot) {
        // The result normally arrives before a 108MP image; allow it a second if not.
        CaptureResult r = shot.result;
        for (int i = 0; r == null && i < 100; i++) {
            android.os.SystemClock.sleep(10);
            r = shot.result;
        }
        if (r == null) {
            Log.w(CameraController.TAG, "108MP shading fix skipped: no capture result");
            return;
        }
        android.hardware.camera2.params.RggbChannelVector gains = r.get(CaptureResult.COLOR_CORRECTION_GAINS);
        float gainR = gains != null ? gains.getRed() : Float.NaN;
        float gainB = gains != null ? gains.getBlue() : Float.NaN;
        Long ns = r.get(CaptureResult.SENSOR_EXPOSURE_TIME);
        Integer iso = r.get(CaptureResult.SENSOR_SENSITIVITY);
        Integer boost = r.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST);
        Float n = r.get(CaptureResult.LENS_APERTURE);
        double fNumber = n != null && n > 0 ? n : shot.lens.aperture;
        float ev100 = Float.NaN;
        if (ns != null && ns > 0 && iso != null && iso > 0 && fNumber > 0) {
            double total = boost != null && boost > 100 ? iso * boost / 100.0 : iso;
            ev100 = (float) (Math.log(fNumber * fNumber * 1e9 / ns * 100 / total) / Math.log(2));
        }
        float weight = HiresShading.weight(gainR, gainB, ev100);
        String why = String.format(Locale.US, "weight %.2f (gains R %.3f B %.3f, ln(R/B) %.2f, EV %.1f)",
                weight, gainR, gainB, Math.log(gainR / gainB), ev100);
        if (!(weight >= HiresShading.MIN_WEIGHT)) {
            Log.i(CameraController.TAG, "108MP shading fix skipped: " + why);
            return;
        }
        long t0 = android.os.SystemClock.elapsedRealtime();
        HiresShading.apply(nv21, width, height, weight);
        Log.i(CameraController.TAG, "108MP shading fix: " + why + ", "
                + (android.os.SystemClock.elapsedRealtime() - t0) + " ms");
    }

    /** Thumbnail of a saved image via MediaStore (which applies the EXIF orientation). */
    Bitmap loadThumbnail(Uri uri) {
        try {
            return resolver.loadThumbnail(uri, new android.util.Size(THUMB_PX, THUMB_PX), null);
        } catch (IOException | RuntimeException e) {
            Log.w(CameraController.TAG, "thumbnail " + uri, e);
            return null;
        }
    }

    /** The newest photo Lumen saved, or null. Lets the thumbnail survive app restarts. */
    Uri latestPhoto() {
        Uri collection = MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY);
        android.os.Bundle q = new android.os.Bundle();
        q.putString(android.content.ContentResolver.QUERY_ARG_SQL_SELECTION,
                MediaStore.MediaColumns.RELATIVE_PATH + " LIKE ? AND " + MediaStore.MediaColumns.MIME_TYPE + " = ?");
        q.putStringArray(android.content.ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS, new String[] { DIR + "%", "image/jpeg" });
        q.putString(android.content.ContentResolver.QUERY_ARG_SQL_SORT_ORDER,
                MediaStore.MediaColumns.DATE_ADDED + " DESC, " + MediaStore.MediaColumns._ID + " DESC");
        q.putInt(android.content.ContentResolver.QUERY_ARG_LIMIT, 1);
        try (android.database.Cursor c = resolver.query(collection, new String[] { MediaStore.MediaColumns._ID }, q, null)) {
            if (c != null && c.moveToFirst()) return android.content.ContentUris.withAppendedId(collection, c.getLong(0));
        } catch (RuntimeException e) {
            Log.w(CameraController.TAG, "latest photo query", e);
        }
        return null;
    }

    /**
     * Tags a JPEG that Lumen encoded: orientation, camera, time and the exposure from the still's
     * capture result (when it has arrived). The HAL writes the same tags into its own JPEGs.
     */
    private void writeExif(Uri uri, ShotInfo shot, int width, int height) throws IOException {
        try (android.os.ParcelFileDescriptor fd = resolver.openFileDescriptor(uri, "rw")) {
            if (fd == null) throw new IOException("no file descriptor");
            ExifInterface exif = new ExifInterface(fd.getFileDescriptor());
            exif.setAttribute(ExifInterface.TAG_ORIENTATION, String.valueOf(exifOrientation(shot.orientationDeg)));
            exif.setAttribute(ExifInterface.TAG_MAKE, android.os.Build.MANUFACTURER);
            exif.setAttribute(ExifInterface.TAG_MODEL, android.os.Build.MODEL);
            exif.setAttribute(ExifInterface.TAG_SOFTWARE, "Lumen");
            exif.setAttribute(ExifInterface.TAG_IMAGE_WIDTH, String.valueOf(width));
            exif.setAttribute(ExifInterface.TAG_IMAGE_LENGTH, String.valueOf(height));
            exif.setAttribute(ExifInterface.TAG_PIXEL_X_DIMENSION, String.valueOf(width));
            exif.setAttribute(ExifInterface.TAG_PIXEL_Y_DIMENSION, String.valueOf(height));
            exif.setAttribute(ExifInterface.TAG_COLOR_SPACE, "1");
            Date when = new Date(shot.timeMillis);
            String time = exifTime.format(when);
            // EXIF wants "+HH:MM" (never "Z" for UTC).
            int offMin = java.util.TimeZone.getDefault().getOffset(shot.timeMillis) / 60_000;
            String offset = String.format(Locale.US, "%c%02d:%02d", offMin < 0 ? '-' : '+',
                    Math.abs(offMin) / 60, Math.abs(offMin) % 60);
            String subsec = String.format(Locale.US, "%03d", shot.timeMillis % 1000);
            for (String[] t : new String[][] {
                    { ExifInterface.TAG_DATETIME, ExifInterface.TAG_OFFSET_TIME, ExifInterface.TAG_SUBSEC_TIME },
                    { ExifInterface.TAG_DATETIME_ORIGINAL, ExifInterface.TAG_OFFSET_TIME_ORIGINAL, ExifInterface.TAG_SUBSEC_TIME_ORIGINAL },
                    { ExifInterface.TAG_DATETIME_DIGITIZED, ExifInterface.TAG_OFFSET_TIME_DIGITIZED, ExifInterface.TAG_SUBSEC_TIME_DIGITIZED } }) {
                exif.setAttribute(t[0], time);
                exif.setAttribute(t[1], offset);
                exif.setAttribute(t[2], subsec);
            }
            Lens lens = shot.lens;
            // FNumber and ExposureTime take decimal strings: the framework ExifInterface parses them
            // as doubles (stored as n/10000) and silently drops "a/b".
            exif.setAttribute(ExifInterface.TAG_F_NUMBER, String.format(Locale.US, "%.2f", lens.aperture));
            exif.setAttribute(ExifInterface.TAG_FOCAL_LENGTH, rational(lens.focal, 100));
            exif.setAttribute(ExifInterface.TAG_FOCAL_LENGTH_IN_35MM_FILM, String.valueOf(Math.round(lens.eqFocal)));
            exif.setAttribute(ExifInterface.TAG_EXPOSURE_PROGRAM, String.valueOf(shot.exposureProgram));
            exif.setAttribute(ExifInterface.TAG_EXPOSURE_MODE, shot.exposureProgram == ShotInfo.PROGRAM_AUTO ? "0" : "1");
            exif.setAttribute(ExifInterface.TAG_WHITE_BALANCE, "0");
            exif.setAttribute(ExifInterface.TAG_FLASH, "16");   // did not fire (none used)
            CaptureResult r = shot.result;
            if (r != null) {
                Long ns = r.get(CaptureResult.SENSOR_EXPOSURE_TIME);
                Integer iso = r.get(CaptureResult.SENSOR_SENSITIVITY);
                Integer boost = r.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST);
                if (ns != null && ns > 0) {
                    exif.setAttribute(ExifInterface.TAG_EXPOSURE_TIME, String.format(Locale.US, "%.6f", Math.max(1e-4, ns / 1e9)));
                }
                if (iso != null) {
                    int total = boost != null && boost > 100 ? Math.round(iso * boost / 100f) : iso;
                    exif.setAttribute(ExifInterface.TAG_ISO_SPEED_RATINGS, String.valueOf(total));
                }
            }
            exif.saveAttributes();
        }
    }

    /** An EXIF rational string with the given denominator. */
    private static String rational(float value, int denominator) {
        return Math.round(value * denominator) + "/" + denominator;
    }

    /** Closes {@code c} on the saver thread once every save queued before this call has finished. */
    void closeAfterSaves(AutoCloseable c) {
        io.execute(() -> {
            try {
                c.close();
            } catch (Exception e) {
                Log.w(CameraController.TAG, "close after saves", e);
            }
        });
    }

    /**
     * Publishes Lumen's photo (a JPEG file made by native code, with only the orientation in its
     * EXIF) as LUMEN_&lt;time&gt;.jpg with the shot's EXIF, deletes the file and reports it like any
     * saved shot ({@code token} as passed).
     */
    void savePhoto(java.io.File src, ShotInfo shot, int token) {
        io.execute(() -> {
            BitmapFactory.Options o = new BitmapFactory.Options();
            o.inJustDecodeBounds = true;
            BitmapFactory.decodeFile(src.getPath(), o);
            final int w = o.outWidth, h = o.outHeight;
            Uri uri = write("jpg", "image/jpeg", out -> java.nio.file.Files.copy(src.toPath(), out),
                    u -> writeExif(u, shot, w, h), token);
            if (!src.delete()) Log.w(CameraController.TAG, "could not delete " + src);
            if (uri != null) callback.onSaved(uri, loadThumbnail(uri), token);
        });
    }

    /** Saves a JPEG as LUMEN_&lt;time&gt;&lt;suffix&gt;.jpg without reporting it as a shot (a comparison copy). */
    void saveJpegCopy(byte[] data, String suffix) {
        io.execute(() -> write("jpg", "image/jpeg", out -> out.write(data), null, 0, suffix));
    }

    /** Takes ownership of {@code image} and closes it. */
    void saveDng(CameraCharacteristics chars, CaptureResult result, Image image, int orientationDeg) {
        io.execute(() -> {
            try (DngCreator dng = new DngCreator(chars, result)) {
                dng.setOrientation(exifOrientation(orientationDeg));
                write("dng", "image/x-adobe-dng", out -> dng.writeImage(out, image), 0);
            } catch (RuntimeException e) {
                Log.e(CameraController.TAG, "DNG failed", e);
                callback.onSaveError("RAW save failed: " + e.getMessage(), 0);
            } finally {
                image.close();
            }
        });
    }

    /**
     * Publishes a finished file (e.g. a merged DNG made by native code) as
     * LUMEN_&lt;time&gt;&lt;suffix&gt;.&lt;ext&gt;, deletes it, then calls {@code done} with the new
     * Uri or null.
     */
    void saveFile(java.io.File src, String suffix, String ext, String mime, java.util.function.Consumer<Uri> done) {
        io.execute(() -> {
            Uri uri = write(ext, mime, out -> java.nio.file.Files.copy(src.toPath(), out), null, 0, suffix);
            if (!src.delete()) Log.w(CameraController.TAG, "could not delete " + src);
            done.accept(uri);
        });
    }

    private Uri write(String ext, String mime, Writer writer, int token) {
        return write(ext, mime, writer, null, token, "");
    }

    private Uri write(String ext, String mime, Writer writer, Fixup fixup, int token) {
        return write(ext, mime, writer, fixup, token, "");
    }

    private Uri write(String ext, String mime, Writer writer, Fixup fixup, int token, String suffix) {
        String name;
        synchronized (stamp) { name = "LUMEN_" + stamp.format(new Date()) + suffix + "." + ext; }
        ContentValues v = new ContentValues();
        v.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
        v.put(MediaStore.MediaColumns.MIME_TYPE, mime);
        v.put(MediaStore.MediaColumns.RELATIVE_PATH, DIR);
        v.put(MediaStore.MediaColumns.IS_PENDING, 1);
        Uri collection = MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY);
        Uri uri = null;
        try {
            uri = resolver.insert(collection, v);
            if (uri == null) throw new IOException("MediaStore insert returned null");
            try (OutputStream out = resolver.openOutputStream(uri)) {
                if (out == null) throw new IOException("no output stream");
                writer.write(out);
            }
            if (fixup != null) {
                try {
                    fixup.apply(uri);
                } catch (IOException | RuntimeException e) {
                    Log.w(CameraController.TAG, "EXIF for " + name + " failed; keeping the photo", e);
                }
            }
            v.clear();
            v.put(MediaStore.MediaColumns.IS_PENDING, 0);
            resolver.update(uri, v, null, null);
            return uri;
        } catch (IOException | RuntimeException e) {
            Log.e(CameraController.TAG, "save " + name + " failed", e);
            if (uri != null) resolver.delete(uri, null, null);
            callback.onSaveError("Save failed: " + e.getMessage(), token);
            return null;
        }
    }

    private static Bitmap thumbnail(byte[] jpeg) {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, o);
        int sample = 1;
        while (Math.min(o.outWidth, o.outHeight) / (sample * 2) >= THUMB_PX) sample *= 2;
        o = new BitmapFactory.Options();
        o.inSampleSize = sample;
        Bitmap bmp = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, o);
        if (bmp == null) return null;
        try {
            int rot = degrees(new ExifInterface(new ByteArrayInputStream(jpeg))
                    .getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL));
            if (rot != 0) {
                Matrix m = new Matrix();
                m.postRotate(rot);
                bmp = Bitmap.createBitmap(bmp, 0, 0, bmp.getWidth(), bmp.getHeight(), m, true);
            }
        } catch (IOException ignored) { }
        return bmp;
    }

    private static int degrees(int exif) {
        switch (exif) {
            case ExifInterface.ORIENTATION_ROTATE_90: return 90;
            case ExifInterface.ORIENTATION_ROTATE_180: return 180;
            case ExifInterface.ORIENTATION_ROTATE_270: return 270;
            default: return 0;
        }
    }

    private static int exifOrientation(int deg) {
        switch (deg) {
            case 90: return ExifInterface.ORIENTATION_ROTATE_90;
            case 180: return ExifInterface.ORIENTATION_ROTATE_180;
            case 270: return ExifInterface.ORIENTATION_ROTATE_270;
            default: return ExifInterface.ORIENTATION_NORMAL;
        }
    }
}
