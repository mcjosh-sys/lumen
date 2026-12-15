package com.mcjosh.lumen;

import java.nio.file.Files;
import java.nio.file.Paths;

/**
 * Runs HiresShading on the desktop JVM (Termux openjdk), for comparison with applyfix.py:
 *   javac -d /tmp/sc src/com/mcjosh/lumen/HiresShading.java tools/calib/ShadingCheck.java
 *   java -cp /tmp/sc com.mcjosh.lumen.ShadingCheck <in.nv21> <w> <h> <out.nv21> [weight]
 *   java -cp /tmp/sc com.mcjosh.lumen.ShadingCheck --time      (12000x9000 synthetic frame)
 */
public final class ShadingCheck {
    public static void main(String[] a) throws Exception {
        if (a[0].equals("--time")) {
            int w = HiresShading.WIDTH, h = HiresShading.HEIGHT;
            byte[] f = new byte[w * h * 3 / 2];
            for (int i = 0; i < f.length; i++) f[i] = (byte) (i * 31 + (i >> 7));
            for (int run = 0; run < 3; run++) {
                long t = System.nanoTime();
                HiresShading.apply(f, w, h, 1f);
                System.out.printf("12000x9000: %d ms%n", (System.nanoTime() - t) / 1_000_000);
            }
            return;
        }
        byte[] buf = Files.readAllBytes(Paths.get(a[0]));
        HiresShading.apply(buf, Integer.parseInt(a[1]), Integer.parseInt(a[2]),
                a.length > 4 ? Float.parseFloat(a[4]) : 1f);
        Files.write(Paths.get(a[3]), buf);
    }
}
