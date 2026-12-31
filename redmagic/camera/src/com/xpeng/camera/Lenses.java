package com.xpeng.camera;

import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.ShortBuffer;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * This phone's cameras for RedMagic's camera app, which asks its own vendor tags what each one is.
 * 0 main, 1 front, 2 depth, 3 ultrawide, 4 the main one and the ultrawide as one camera (0.5x to 10x); 5 to 7 are 0, 1 and 3 again.
 */
public final class Lenses {
    static final String TAG = "XpengCamera";
    private static final int WIDE = 8, SMOOTH_ZOOM = 2;
    /** The sensors go up to 32 s (Motorola's range); the standard one ends where the preview's frame rate does. */
    private static final CameraCharacteristics.Key<long[]> EXPOSURES =
            new CameraCharacteristics.Key<>("com.lenovo.moto.sensor.info.exposureTimeRange", long[].class);
    /** Above that the driver wants the time here, too. The preview has to go on meanwhile, or the picture never comes. */
    private static final CaptureRequest.Key<Long> LONG_EXPOSURE = new CaptureRequest.Key<>("com.lenovo.moto.control.exp_pri", Long.class);
    private static final long LONG_FROM_NS = 200_000_000L, MAIN_LONGEST_NS = 16_000_000_000L;
    private static final int MAIN_PIXELS = 4008;
    /** One picture with all 108 million pixels of the main camera, instead of nine joined into one */
    private static final CaptureRequest.Key<Byte> FULL_SIZE = new CaptureRequest.Key<>("com.lenovo.moto.quadra_cfa.do_remosaic", Byte.class);
    /**
     * A session for full pictures says that this is a camera like Motorola's, and does without noise reduction from several pictures.
     * Both from the start: asked for steps it has not set up, the driver loses count, hangs, and no app gets a camera until the next restart.
     */
    private static final CaptureRequest.Key<Byte> MOTO_CAMERA = new CaptureRequest.Key<>("com.lenovo.moto.clientapp.is_motcamera2", Byte.class);
    private static final CaptureRequest.Key<Integer> SEVERAL_FRAMES =
            new CaptureRequest.Key<>("org.codeaurora.qcamera3.sessionParameters.enableMFNR", Integer.class);
    private static final CaptureRequest.Key<Byte> SEVERAL_FRAMES_NOW =
            new CaptureRequest.Key<>("org.quic.camera.CustomNoiseReduction.CustomNoiseReduction", Byte.class);
    private static final byte FULL_SIZE_QUALITY = 90;       // 95 takes 85 MB
    /** Sharpening doubles the noise of a full picture in the dark, where its small pixels have nothing sharp to show anyway */
    private static final CaptureRequest.Key<Integer> SHARPNESS =
            new CaptureRequest.Key<>("org.codeaurora.qcamera3.sharpness.strength", Integer.class);
    private static final int DIM_ISO = 400, DARK_ISO = 1000;
    /** The image processor needs another pass for it, which it cannot do at 120 fps and up: it fails and takes the camera service along */
    private static final CaptureRequest.Key<Integer> MORE_ZOOM =
            new CaptureRequest.Key<>("org.codeaurora.qcamera3.sessionParameters.ExtendedMaxZoom", Integer.class);
    private static final int NORMAL_SESSION = 0, HIGH_SPEED_SESSION = 1, FULL_SIZE_SESSION = 0x8012;
    private static final int RAW_LARGEST = 1023, RAW_EXTRA_BITS = 4;
    /** Motion capture: RedMagic's driver keeps short exposures ready. Here the picture gets one, as short as the light allows up to this ISO. */
    static final CaptureRequest.Key<Integer> MOTION = new CaptureRequest.Key<>("com.zte.chi.fastSnapshot.enable", Integer.class);
    private static final long MOTION_SHORTEST_NS = 2_000_000L, MOTION_LONGEST_NS = 33_000_000L;
    private static final int MOTION_ISO = 12800;        // half of what the driver can do, or a room gets too dark
    static volatile boolean motion;
    private static volatile boolean mainAsked, fullSize, highSpeed;
    private static volatile int iso;
    private static volatile long exposure;

    /** Without the depth camera and the doubles, which the app would take for a folding phone's */
    public static String[] list(String[] ids) {
        return ids.length > 4 ? new String[] {"0", "1", "3", "4"} : ids;
    }

    public static int physicalType(String id, int type) {
        return type == 0 && id.equals("3") ? WIDE : type;
    }

    public static int logicalType(String id, int type) {
        return id.equals("4") ? SMOOTH_ZOOM : type;
    }

    /**
     * The exposure times the app may offer. The driver says 32 s for both back cameras, but the main one's sensor library does that only
     * up to 16 s (20 s: it sets no exposure at all, the picture is black). The ultrawide does 30 s.
     */
    public static Range<Long> exposures(CameraCharacteristics camera, Range<Long> standard) {
        try {
            long[] r = camera.get(EXPOSURES);
            if (r != null && r.length == 2 && standard != null && r[1] > standard.getUpper()) {
                Size pixels = camera.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE);
                boolean main = pixels != null && pixels.getWidth() == MAIN_PIXELS;
                return new Range<>(standard.getLower(), main ? Math.min(r[1], MAIN_LONGEST_NS) : r[1]);
            }
        } catch (IllegalArgumentException e) {
            Log.w(TAG, "no exposure range from the driver", e);
        }
        return standard;
    }

    /** Beauty mode's aperture control, on both sides */
    public static boolean hasBlur(String id) {
        return true;
    }

    /** For films and panoramas: left alone, the camera goes down to 14 pictures a second in a room, and what moves gets smeared. */
    public static Range<Integer> steady() {
        return new Range<>(30, 30);
    }

    private static final Set<String> UNKNOWN = ConcurrentHashMap.newKeySet();

    /** A value of RedMagic's driver: Beauty mode asks for one with every picture of the preview, and crashed. */
    public static Object get(CaptureResult r, CaptureResult.Key<?> k) {
        if (UNKNOWN.contains(k.getName())) {
            return null;
        }
        try {
            return r.get(k);
        } catch (IllegalArgumentException e) {      // this phone's driver has no such value
            UNKNOWN.add(k.getName());
            return null;
        }
    }

    /** Every result of the preview */
    public static void preview(CaptureResult r) {
        Integer sensor = r.get(CaptureResult.SENSOR_SENSITIVITY), boost = r.get(CaptureResult.CONTROL_POST_RAW_SENSITIVITY_BOOST);
        if (sensor != null) {
            iso = boost == null ? sensor : sensor * boost / 100;
        }
        Long time = r.get(CaptureResult.SENSOR_EXPOSURE_TIME);
        if (time != null) {
            exposure = time;
        }
    }

    /**
     * Car trail gives the driver its merged picture to develop, as raw of 14 bits. This phone's driver takes 10: what is above them would
     * begin at black again, several times over.
     */
    public static void raw(ByteBuffer to, byte[] from) {
        ShortBuffer in = ByteBuffer.wrap(from).order(ByteOrder.LITTLE_ENDIAN).asShortBuffer();
        ShortBuffer out = to.order(ByteOrder.LITTLE_ENDIAN).asShortBuffer();
        short[] part = new short[1 << 14];
        int largest = 0;
        for (int n; (n = Math.min(part.length, in.remaining())) > 0; ) {
            in.get(part, 0, n);
            for (int i = 0; i < n; i++) {
                largest = Math.max(largest, part[i] & 0xffff);
            }
        }
        Log.i(TAG, "raw up to " + largest);
        int less = largest > RAW_LARGEST ? RAW_EXTRA_BITS : 0, half = 1 << less >> 1;
        in.rewind();
        for (int n; (n = Math.min(part.length, in.remaining())) > 0; ) {
            in.get(part, 0, n);
            for (int i = 0; i < n; i++) {
                part[i] = (short) Math.min((part[i] & 0xffff) + half >> less, RAW_LARGEST);
            }
            out.put(part, 0, n);
        }
    }

    /**
     * Car trail puts the trails on a still picture that a network has cleaned up. Should that one give an empty picture, which it does without
     * its settings in /vendor/etc/camera, everything would be dark: then the still picture as it came, in the network's 14 bits.
     */
    public static void still(byte[] from, byte[] cleaned) {
        for (byte b : cleaned) {
            if (b != 0) {
                return;
            }
        }
        for (int i = 0; i + 1 < Math.min(from.length, cleaned.length); i += 2) {
            int v = ((from[i] & 0xff) | (from[i + 1] & 0xff) << 8) << RAW_EXTRA_BITS;
            cleaned[i] = (byte) v;
            cleaned[i + 1] = (byte) (v >> 8);
        }
    }

    /** The kind of session: this phone's driver refuses the numbers of RedMagic's. */
    public static int session(int mode) {
        fullSize = mode == FULL_SIZE_SESSION && mainAsked;
        highSpeed = mode == HIGH_SPEED_SESSION;
        return highSpeed ? mode : NORMAL_SESSION;
    }

    public static boolean hasFullSize(String id) {
        return "0".equals(id);
    }

    public static Size fullSize(String id, Size largest) {
        mainAsked = hasFullSize(id);      // not the front camera, which the mode has, too
        return mainAsked ? new Size(12000, 9000) : largest;
    }

    /** Settings a session starts with */
    public static CaptureRequest parameters(CameraDevice camera, CaptureRequest theirs) throws CameraAccessException {
        CaptureRequest.Builder b = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        if (theirs != null) {
            for (CaptureRequest.Key<?> k : theirs.getKeys()) {
                copy(b, theirs, k);
            }
        }
        session(b);
        return Trial.session(b) || fullSize || highSpeed ? b.build() : theirs;
    }

    private static void session(CaptureRequest.Builder b) {
        if (fullSize) {
            b.set(MOTO_CAMERA, (byte) 1);
            b.set(SEVERAL_FRAMES, 0);
            b.set(SEVERAL_FRAMES_NOW, (byte) 0);
        }
        if (highSpeed) {
            b.set(MORE_ZOOM, 0);
        }
    }

    private static <T> void copy(CaptureRequest.Builder to, CaptureRequest from, CaptureRequest.Key<T> k) {
        try {
            to.set(k, from.get(k));
        } catch (IllegalArgumentException e) {
            Log.w(TAG, "session: " + k.getName());
        }
    }

    /**
     * Every request of the app, just before it is built. Without targets it is what the next session starts with, see parameters(): it is
     * made while the last mode still counts, and one mode's settings would hang the driver in another one.
     */
    public static void request(CaptureRequest.Builder b, Object[] targets) {
        if (targets != null) {
            request(b);
        }
    }

    public static void request(CaptureRequest.Builder b) {
        settings(b);
        Trial.apply(b);
    }

    private static void settings(CaptureRequest.Builder b) {
        Integer ae = b.get(CaptureRequest.CONTROL_AE_MODE), intent = b.get(CaptureRequest.CONTROL_CAPTURE_INTENT);
        Long time = b.get(CaptureRequest.SENSOR_EXPOSURE_TIME);
        session(b);
        if (highSpeed) {
            return;
        }
        boolean still = intent != null && intent == CameraMetadata.CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        if (still) {
            Finish.taken(b);
        }
        if (still && fullSize) {
            b.set(FULL_SIZE, (byte) 1);
            Byte quality = b.get(CaptureRequest.JPEG_QUALITY);
            if (quality == null || quality > FULL_SIZE_QUALITY) {
                b.set(CaptureRequest.JPEG_QUALITY, FULL_SIZE_QUALITY);
            }
            if (iso >= DIM_ISO) {
                b.set(SHARPNESS, iso >= DARK_ISO ? 0 : 1);
            }
        }
        boolean manual = time != null && ae != null && ae == CameraMetadata.CONTROL_AE_MODE_OFF;
        long quick = Math.max(MOTION_SHORTEST_NS, Math.min(MOTION_LONGEST_NS, exposure * iso / MOTION_ISO));
        try {
            if (still && manual && time >= LONG_FROM_NS) {
                b.set(LONG_EXPOSURE, time);
                b.set(CaptureRequest.SENSOR_FRAME_DURATION, time);
                Log.i(TAG, "long exposure: " + time / 1_000_000 + " ms");
            } else if (still && motion && ae != null && ae == CameraMetadata.CONTROL_AE_MODE_ON && quick < exposure) {
                b.set(LONG_EXPOSURE, quick);        // the driver finds the ISO for it
                b.set(CaptureRequest.CONTROL_ENABLE_ZSL, false);        // not a picture of the preview, which has the usual exposure
                Log.i(TAG, "motion: " + quick / 1000 + " us instead of " + exposure / 1000 + " at ISO " + iso);
            } else {
                // The driver keeps the time until it is told otherwise: the preview would go on with one picture per exposure
                b.set(LONG_EXPOSURE, 0L);
            }
        } catch (IllegalArgumentException e) {
            Log.w(TAG, "long exposure", e);
        }
    }
}
