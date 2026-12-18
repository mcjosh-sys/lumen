package com.mcjosh.lumen;

import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Handler;
import android.os.HandlerThread;

/**
 * Keeps the last few seconds of gyroscope samples (roadmap 3.9) for LBF bursts. Sensor event
 * timestamps use the elapsedRealtimeNanos clock, the same as camera timestamps when the camera's
 * timestamp source is REALTIME (camera 0 on vili, E23).
 */
final class GyroRecorder implements SensorEventListener {
    private static final int CAPACITY = 4096;   // ~8 s at 500 Hz

    private final SensorManager sm;
    private final Sensor sensor;
    private final HandlerThread thread = new HandlerThread("gyro");
    private final long[] t = new long[CAPACITY];
    private final float[] xyz = new float[CAPACITY * 3];
    private long count;   // samples received; the newest is at (count - 1) % CAPACITY

    /** Null when the device has no gyroscope. */
    static GyroRecorder start(SensorManager sm) {
        Sensor s = sm == null ? null : sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        return s == null ? null : new GyroRecorder(sm, s);
    }

    private GyroRecorder(SensorManager sm, Sensor sensor) {
        this.sm = sm;
        this.sensor = sensor;
        thread.start();
        // 2000 us asks for 500 Hz; the driver may deliver less.
        sm.registerListener(this, sensor, 2000, new Handler(thread.getLooper()));
    }

    String sensorName() {
        return sensor.getVendor() + " " + sensor.getName();
    }

    @Override public synchronized void onSensorChanged(SensorEvent e) {
        int i = (int) (count % CAPACITY);
        t[i] = e.timestamp;
        xyz[3 * i] = e.values[0];
        xyz[3 * i + 1] = e.values[1];
        xyz[3 * i + 2] = e.values[2];
        count++;
    }

    @Override public void onAccuracyChanged(Sensor s, int accuracy) { }

    /** Appends the samples with from <= t <= to as [[t, x, y, z], ...] and returns how many. */
    synchronized int appendJson(StringBuilder sb, long from, long to) {
        long n = Math.min(count, CAPACITY);
        int written = 0;
        sb.append('[');
        for (long k = count - n; k < count; k++) {
            int i = (int) (k % CAPACITY);
            if (t[i] < from || t[i] > to) continue;
            if (written++ > 0) sb.append(',');
            sb.append('[').append(t[i]);
            for (int c = 0; c < 3; c++) {
                sb.append(',');
                MetaJson.number(sb, xyz[3 * i + c]);
            }
            sb.append(']');
        }
        sb.append(']');
        return written;
    }

    void stop() {
        sm.unregisterListener(this);
        thread.quitSafely();
    }
}
