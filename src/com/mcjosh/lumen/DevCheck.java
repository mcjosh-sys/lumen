package com.mcjosh.lumen;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;

import java.io.FileOutputStream;

/**
 * Development checks run outside the app with app_process (root, the APK on the class path):
 *   CLASSPATH=dist/Lumen.apk app_process64 / com.mcjosh.lumen.DevCheck dng <in.dng> <out.png> [sample]
 * decodes a DNG with the platform decoder (Skia's RAW codec, built on the Adobe DNG SDK, so opcode
 * lists and colour tags are applied as galleries do) and saves it as a PNG.
 */
public final class DevCheck {
    private DevCheck() { }

    public static void main(String[] a) throws Exception {
        if (a.length < 3 || !a[0].equals("dng")) {
            System.err.println("usage: DevCheck dng <in.dng> <out.png> [inSampleSize]");
            System.exit(2);
        }
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        BitmapFactory.decodeFile(a[1], o);
        System.out.println("bounds " + o.outWidth + "x" + o.outHeight + " mime " + o.outMimeType);
        o = new BitmapFactory.Options();
        o.inSampleSize = a.length > 3 ? Integer.parseInt(a[3]) : 2;
        long t = System.nanoTime();
        Bitmap b = BitmapFactory.decodeFile(a[1], o);
        if (b == null) {
            System.out.println("decode FAILED");
            System.exit(1);
        }
        long ms = (System.nanoTime() - t) / 1_000_000;
        long r = 0, g = 0, bl = 0;
        int n = 0;
        for (int y = 0; y < b.getHeight(); y += 8) {
            for (int x = 0; x < b.getWidth(); x += 8) {
                int c = b.getPixel(x, y);
                r += (c >> 16) & 255;
                g += (c >> 8) & 255;
                bl += c & 255;
                n++;
            }
        }
        System.out.printf("decoded %dx%d in %d ms, mean RGB %d %d %d%n", b.getWidth(), b.getHeight(), ms,
                r / n, g / n, bl / n);
        try (FileOutputStream out = new FileOutputStream(a[2])) {
            b.compress(Bitmap.CompressFormat.PNG, 100, out);
        }
    }
}
