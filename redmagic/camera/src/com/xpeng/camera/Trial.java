package com.xpeng.camera;

import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.util.Log;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.util.Arrays;

/**
 * Test builds only: camera settings from a file, to try them on the phone without a new build. A line is "still|other|session KEY TYPE VALUE",
 * TYPE one of int, long, byte, bool; "-" as the value takes the setting out. Also writes to the log what a picture was asked with.
 */
final class Trial {
    private static final boolean TEST = false;
    private static final Path FILE = Path.of("/sdcard/Android/data/com.android.camera/files/request.txt");

    static void apply(CaptureRequest.Builder b) {
        if (!TEST) {
            return;
        }
        Integer intent = b.get(CaptureRequest.CONTROL_CAPTURE_INTENT);
        boolean still = intent != null && intent == CameraMetadata.CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        read(b, still ? "still" : "other");
        if (still) {
            show("still", b.build());
        }
    }

    static boolean session(CaptureRequest.Builder b) {
        boolean changed = TEST && read(b, "session");
        if (TEST) {
            show("session", b.build());
        }
        return changed;
    }

    private static boolean read(CaptureRequest.Builder b, String what) {
        boolean changed = false;
        try {
            for (String line : Files.readAllLines(FILE)) {
                String[] p = line.trim().split("\\s+");
                if (p.length == 4 && p[0].equals(what)) {
                    set(b, p[1], p[2], p[3]);
                    changed = true;
                }
            }
        } catch (NoSuchFileException e) {
            // nothing to try
        } catch (IOException | IllegalArgumentException e) {
            Log.w(Lenses.TAG, "trial", e);
        }
        return changed;
    }

    private static void show(String what, CaptureRequest q) {
        for (CaptureRequest.Key<?> k : q.getKeys()) {
            Object v = k.equals(CaptureRequest.JPEG_GPS_LOCATION) ? "..." : q.get(k);
            Log.i(Lenses.TAG, what + " " + k.getName() + " = " + (v instanceof int[] a ? Arrays.toString(a) : v instanceof byte[] a ? Arrays.toString(a) : v instanceof long[] a ? Arrays.toString(a) : v));
        }
    }

    private static void set(CaptureRequest.Builder b, String key, String type, String v) {
        boolean out = v.equals("-");
        switch (type) {
            case "int" -> b.set(new CaptureRequest.Key<>(key, Integer.class), out ? null : Integer.valueOf(v));
            case "long" -> b.set(new CaptureRequest.Key<>(key, Long.class), out ? null : Long.valueOf(v));
            case "byte" -> b.set(new CaptureRequest.Key<>(key, Byte.class), out ? null : Byte.valueOf(v));
            case "bool" -> b.set(new CaptureRequest.Key<>(key, Boolean.class), out ? null : Boolean.valueOf(v));
            default -> throw new IllegalArgumentException(type);
        }
    }
}
