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
    interface Callback {
        void onSaved(Uri uri, Bitmap thumbnail);
        void onSaveError(String message);
    }

    private interface Writer { void write(OutputStream out) throws IOException; }

    private static final String DIR = "DCIM/Lumen";
    private static final int THUMB_PX = 256;

    private final ContentResolver resolver;
    private final Callback callback;
    private final ExecutorService io = Executors.newSingleThreadExecutor(r -> new Thread(r, "saver"));
    private final SimpleDateFormat stamp = new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US);

    MediaSaver(ContentResolver resolver, Callback callback) {
        this.resolver = resolver;
        this.callback = callback;
    }

    void saveJpeg(byte[] data) {
        io.execute(() -> {
            Uri uri = write("jpg", "image/jpeg", out -> out.write(data));
            if (uri != null) callback.onSaved(uri, thumbnail(data));
        });
    }

    /** Encodes an NV21 frame (e.g. a full-resolution YUV still) and saves it with its orientation. */
    void saveYuvAsJpeg(byte[] nv21, int width, int height, int orientationDeg) {
        io.execute(() -> {
            try {
                java.io.ByteArrayOutputStream jpeg = new java.io.ByteArrayOutputStream(width * height / 4);
                new android.graphics.YuvImage(nv21, android.graphics.ImageFormat.NV21, width, height, null)
                        .compressToJpeg(new android.graphics.Rect(0, 0, width, height), 95, jpeg);
                Uri uri = write("jpg", "image/jpeg", out -> jpeg.writeTo(out));
                if (uri == null) return;
                setOrientation(uri, orientationDeg);
                callback.onSaved(uri, loadThumbnail(uri));
            } catch (OutOfMemoryError e) {
                Log.e(CameraController.TAG, "YUV encode out of memory", e);
                callback.onSaveError("Out of memory encoding " + width + "x" + height);
            }
        });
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

    private void setOrientation(Uri uri, int deg) {
        if (deg == 0) return;
        try (android.os.ParcelFileDescriptor fd = resolver.openFileDescriptor(uri, "rw")) {
            if (fd == null) return;
            ExifInterface exif = new ExifInterface(fd.getFileDescriptor());
            exif.setAttribute(ExifInterface.TAG_ORIENTATION, String.valueOf(exifOrientation(deg)));
            exif.saveAttributes();
        } catch (IOException | RuntimeException e) {
            Log.w(CameraController.TAG, "could not write EXIF orientation", e);
        }
    }

    /** Takes ownership of {@code image} and closes it. */
    void saveDng(CameraCharacteristics chars, CaptureResult result, Image image, int orientationDeg) {
        io.execute(() -> {
            try (DngCreator dng = new DngCreator(chars, result)) {
                dng.setOrientation(exifOrientation(orientationDeg));
                write("dng", "image/x-adobe-dng", out -> dng.writeImage(out, image));
            } catch (RuntimeException e) {
                Log.e(CameraController.TAG, "DNG failed", e);
                callback.onSaveError("RAW save failed: " + e.getMessage());
            } finally {
                image.close();
            }
        });
    }

    private Uri write(String ext, String mime, Writer writer) {
        String name;
        synchronized (stamp) { name = "LUMEN_" + stamp.format(new Date()) + "." + ext; }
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
            v.clear();
            v.put(MediaStore.MediaColumns.IS_PENDING, 0);
            resolver.update(uri, v, null, null);
            return uri;
        } catch (IOException | RuntimeException e) {
            Log.e(CameraController.TAG, "save " + name + " failed", e);
            if (uri != null) resolver.delete(uri, null, null);
            callback.onSaveError("Save failed: " + e.getMessage());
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
