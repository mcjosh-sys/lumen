package com.mcjosh.lumen;

import android.util.Log;

/**
 * Lumen's native core (native/, liblumen.so): image kernels on NEON and OpenCL (roadmap 3.1, 3.3).
 * The library is loaded on first use; without it (or without OpenCL) the reports say so.
 *
 * <p>Outside the app, the same JNI can be checked from Termux with the APK on the class path:
 * {@code CLASSPATH=Lumen.apk app_process / com.mcjosh.lumen.NativeCore <dir with liblumen.so>}.
 */
final class NativeCore {
    private NativeCore() { }

    static final boolean AVAILABLE = load();

    private static boolean load() {
        try {
            System.loadLibrary("lumen");
            return true;
        } catch (UnsatisfiedLinkError e) {
            Log.w(CameraController.TAG, "liblumen.so not loaded: " + e.getMessage());
            return false;
        }
    }

    /** The OpenCL platform, device and the extensions Lumen relies on. */
    static native String probe();

    /** 2x2 binning benchmark on a synthetic w x h frame: CPU (scalar, NEON) against GPU. */
    static native String bench(int w, int h, int iters);

    /** Both reports, or why the library is missing. */
    static String report(int w, int h, int iters) {
        if (!AVAILABLE) return "liblumen.so not loaded";
        return probe() + bench(w, h, iters);
    }

    /** app_process entry point: loads libc++_shared.so and liblumen.so from args[0], then reports. */
    public static void main(String[] args) {
        if (!AVAILABLE) {
            System.load(args[0] + "/libc++_shared.so");
            System.load(args[0] + "/liblumen.so");
        }
        System.out.print(probe());
        System.out.print(bench(4000, 3000, 5));
    }
}
