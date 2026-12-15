package com.mcjosh.lumen;

import android.hardware.camera2.CaptureResult;

/**
 * What MediaSaver needs to tag a photo that Lumen encodes itself (the HAL writes EXIF into its own
 * JPEGs). The capture result is filled in when it arrives, which may be after the image.
 */
final class ShotInfo {
    /** EXIF ExposureProgram values. */
    static final int PROGRAM_MANUAL = 1, PROGRAM_AUTO = 2, PROGRAM_SHUTTER_PRIORITY = 4;

    final Lens lens;
    final int orientationDeg;
    final long timeMillis;
    final int exposureProgram;
    volatile CaptureResult result;

    ShotInfo(Lens lens, int orientationDeg, long timeMillis, int exposureProgram) {
        this.lens = lens;
        this.orientationDeg = orientationDeg;
        this.timeMillis = timeMillis;
        this.exposureProgram = exposureProgram;
    }
}
