package com.xpeng.camera;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.PointF;
import android.graphics.Rect;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CaptureRequest;
import android.media.FaceDetector;
import android.net.Uri;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import cn.nubia.algorithm.camera.ArcsoftNewPrettyAlgorithm;
import cn.nubia.algorithm.camera.EffectAlgorithm;
import cn.nubia.algorithm.utils.TurboJpegUtil;
import cn.nubia.camera.BitmapProcess;
import cn.nubia.camera.devicecontroller.ByteArrayProxy;
import cn.nubia.camera.devicecontroller.IPictureCallback;
import cn.nubia.camera.devicecontroller.RequestSettingSet;
import cn.nubia.cameraframework.CameraDeviceProxy;
import cn.nubia.exif.CameraExif;
import java.io.ByteArrayOutputStream;
import java.io.IOException;

/**
 * What RedMagic's camera driver does to a picture before the app gets it: retouching, portrait blur, filters, and selfies as in a mirror.
 * The app asks for them with every picture in its driver's own settings, which this phone's driver does not know. So the finished picture
 * passes here on its way to the app, and the libraries the app has for the same steps do them. Zoomed photos go on to Zoom from here.
 */
public final class Finish {
    private static final CaptureRequest.Key<String> FILTER = new CaptureRequest.Key<>("com.nubia.chi.nubia_effect", String.class);
    private static final CaptureRequest.Key<Boolean> MIRROR = new CaptureRequest.Key<>("com.nubia.chi.snapshotFlip", Boolean.class);
    private static final CaptureRequest.Key<Integer> BLUR = new CaptureRequest.Key<>("com.zte.chi.depthbokeh.mode", Integer.class);
    /** 0 to 100 by the aperture control's f-number (SettingKeys.BIGAPER_BOKEH_LEVEL): the picture's in the upper byte, the preview's in the lower */
    private static final CaptureRequest.Key<Integer> BLUR_LEVEL = new CaptureRequest.Key<>("com.zte.chi.depthbokeh.level", Integer.class);
    private static final CaptureRequest.Key<Integer> BEAUTY = new CaptureRequest.Key<>("com.zte.chi.skinbeautiful.skinbeautify_mode", Integer.class);
    private static final CaptureRequest.Key<Integer> BEAUTY_LEVEL = new CaptureRequest.Key<>("com.zte.chi.skinbeautiful.ajust_level", Integer.class);
    private static final CaptureRequest.Key<int[]> BEAUTY_RECIPE = new CaptureRequest.Key<>("com.zte.chi.skinbeautiful.fn_level", int[].class);
    /** The app does these itself: filters made from the user's own pictures */
    private static final String OWN_FILTER = "Effect_CTF_CUSTOM";
    private static final int MOST_PIXELS = 20_000_000;      // retouching and blur, not for the 108 million
    private static final int FACE_SEARCH_WIDTH = 480;
    private static final int UPRIGHT = 1, ON_ITS_SIDE_FROM = 5;     // EXIF

    private static final Handler WORK;
    static {
        System.loadLibrary("xpfinish");
        HandlerThread t = new HandlerThread("finish");
        t.start();
        WORK = new Handler(t.getLooper());
    }

    private static volatile Finish asked;
    private static int waiting;

    /** Zoom, and the part of the sensor's picture it is counted from */
    private volatile float zoom = 1;
    private volatile Rect part;
    private final String filter;
    private final boolean mirror;
    private final int blur;
    private final int[] beauty;

    private Finish(RequestSettingSet s) {
        String f = (String) s.get(FILTER);
        filter = f == null || f.equals("none") || f.contains(OWN_FILTER) ? "" : f;
        mirror = Boolean.TRUE.equals(s.get(MIRROR));
        Integer blurOn = (Integer) s.get(BLUR), blurLevel = (Integer) s.get(BLUR_LEVEL);
        blur = blurOn != null && blurOn == 1 && blurLevel != null ? Math.min(blurLevel >> 8 & 255, 100) : 0;
        Integer on = (Integer) s.get(BEAUTY), level = (Integer) s.get(BEAUTY_LEVEL);
        beauty = on != null && on == 1 && level != null && level > 0 ? (int[]) s.get(BEAUTY_RECIPE) : null;
    }

    private boolean nothing() {
        return filter.isEmpty() && !mirror && blur == 0 && beauty == null;
    }

    /** For Zoom */
    private void taken(ByteArrayProxy picture) {
        Rect p = part;
        if (p != null && !p.isEmpty()) {
            try {
                int[] size = Jpeg.size(picture.get());
                Zoom.taken(picture, zoom * Math.max((float) size[0] / p.width(), (float) size[1] / p.height()));
            } catch (RuntimeException | LinkageError e) {
                Log.e(Lenses.TAG, "finish: no zoom", e);
            }
        }
    }

    /** The app has stored a photo. */
    public static void stored(Context c, Uri file) {
        try {
            Zoom.stored(c, file);
        } catch (RuntimeException | LinkageError e) {
            Log.e(Lenses.TAG, "finish: no zoom", e);
        }
    }

    /** The app's settings for a request it is about to make */
    public static void asked(RequestSettingSet settings, int template) {
        if (template == CameraDevice.TEMPLATE_PREVIEW) {
            Integer motion = (Integer) settings.get(Lenses.MOTION);
            Lenses.motion = motion != null && motion == 1;
        } else if (template != CameraDevice.TEMPLATE_RECORD) {
            asked = new Finish(settings);
        }
    }

    /** The request made of them, for a picture: Android adds the part of the sensor's picture that the app's settings leave open. */
    static void taken(CaptureRequest.Builder b) {
        Finish f = asked;
        Float ratio = b.get(CaptureRequest.CONTROL_ZOOM_RATIO);
        if (f != null) {
            f.part = b.get(CaptureRequest.SCALER_CROP_REGION);
            f.zoom = ratio == null ? 1 : ratio;
        }
    }

    /** A picture from the driver, on its way to the app */
    public static void deliver(IPictureCallback app, Object picture, CameraDeviceProxy camera) {
        Finish now = asked, f = now;
        boolean ours = f != null && picture instanceof ByteArrayProxy && !(app instanceof Night);      // that comes back with its merged picture
        boolean direct = !ours || f.nothing();
        synchronized (Finish.class) {
            if (direct && waiting == 0) {
                f = null;
            } else {
                waiting++;
            }
        }
        if (f == null) {
            if (ours) {
                now.taken((ByteArrayProxy) picture);
            }
            app.onPictureTaken(picture, camera);
            return;
        }
        Finish how = f;
        Looper l = Looper.myLooper();
        WORK.post(() -> {
            Object done = picture;
            if (!direct) {
                try {
                    done = how.finish((ByteArrayProxy) picture);
                } catch (RuntimeException | IOException | LinkageError | OutOfMemoryError e) {
                    Log.e(Lenses.TAG, "finish: the picture stays as it came", e);
                }
            }
            if (ours) {
                how.taken((ByteArrayProxy) done);
            }
            Object out = done;
            Runnable give = () -> app.onPictureTaken(out, camera);
            if (l == null || !l.getThread().isAlive() || !new Handler(l).post(give)) {
                give.run();
            }
            synchronized (Finish.class) {
                waiting--;
            }
        });
    }

    private ByteArrayProxy finish(ByteArrayProxy p) throws IOException {
        byte[] jpeg = p.get();
        int[] size = Jpeg.size(jpeg);
        int w = size[0], h = size[1];
        if (w < 2 || h < 2 || (w & 1) != 0 || (h & 1) != 0) {
            return p;
        }
        long[] t = new long[6];
        t[0] = SystemClock.elapsedRealtime();
        byte[] yuv = new byte[w * h / 2 * 3];
        TurboJpegUtil.turboJpeg2yuv(jpeg, yuv, jpeg.length);
        CameraExif info = new CameraExif();
        info.readExif(jpeg);
        Integer turned = info.getTagIntValue(CameraExif.TAG_ORIENTATION);
        int orientation = turned == null ? UPRIGHT : turned, degrees = orientation == 6 ? 90 : orientation == 3 ? 180 : orientation == 8 ? 270 : 0;
        t[1] = SystemClock.elapsedRealtime();
        boolean small = w * h <= MOST_PIXELS;
        if (beauty != null && small) {
            ArcsoftNewPrettyAlgorithm.pretty(yuv, w, h, beauty, degrees);
        }
        t[2] = SystemClock.elapsedRealtime();
        int blurred = 0;
        int[] face = null;
        if (blur > 0 && small) {
            face = face(jpeg, w, h);
            blurred = blur(yuv, w, h, blur, face);
        }
        t[3] = SystemClock.elapsedRealtime();
        for (String one : filter.split("&")) {          // the colours of the main menu and a filter
            if (!one.isEmpty() && !one.equals("none")) {
                EffectAlgorithm.Effect(yuv, w, h, one, degrees);
            }
        }
        if (mirror) {
            mirror(yuv, w, h, orientation >= ON_ITS_SIDE_FROM);
        }
        t[4] = SystemClock.elapsedRealtime();
        byte[] picture = withInfoOf(info, jpeg, BitmapProcess.yuvCompressToJpeg(yuv, w, h));
        t[5] = SystemClock.elapsedRealtime();
        Log.i(Lenses.TAG, "finish " + w + "x" + h + ": opened " + (t[1] - t[0]) + " ms, beauty " + (beauty == null ? "off " : "") + (t[2] - t[1])
                + ", blur " + blur + (face == null ? "" : " with face") + " (" + blurred + ") " + (t[3] - t[2]) + ", filter " + filter + (mirror ? " mirror " : " ")
                + (t[4] - t[3]) + ", stored " + (t[5] - t[4]));
        return new ByteArrayProxy(picture, p.getWidth(), p.getHeight(), p.getTimeStamp());
    }

    private static byte[] withInfoOf(CameraExif info, byte[] jpeg, byte[] picture) {
        try {
            info.removeCompressedThumbnail();           // still shows the picture as it was
            ByteArrayOutputStream out = new ByteArrayOutputStream(picture.length + (1 << 16));
            info.writeExif(picture, out);
            return out.toByteArray();
        } catch (IOException | RuntimeException e) {    // it stops at a picture without any, for one
            Log.w(Lenses.TAG, "finish: photo information copied as it is", e);
            return Jpeg.withInfoOf(jpeg, picture);
        }
    }

    /** The largest face, as left, top, right, bottom; null without one */
    private static int[] face(byte[] jpeg, int w, int h) {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inPreferredConfig = Bitmap.Config.RGB_565;
        o.inSampleSize = Integer.highestOneBit(Math.max(1, Math.min(w, h) / FACE_SEARCH_WIDTH));
        Bitmap b = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, o);
        if (b == null) {
            return null;
        }
        if ((b.getWidth() & 1) != 0) {
            b = Bitmap.createBitmap(b, 0, 0, b.getWidth() & ~1, b.getHeight());
        }
        FaceDetector.Face[] found = new FaceDetector.Face[4];
        int n = new FaceDetector(b.getWidth(), b.getHeight(), found.length).findFaces(b, found);
        float eyes = 0, scale = (float) w / b.getWidth();
        PointF middle = new PointF();
        for (int i = 0; i < n; i++) {
            if (found[i].confidence() >= FaceDetector.Face.CONFIDENCE_THRESHOLD && found[i].eyesDistance() > eyes) {
                eyes = found[i].eyesDistance();
                found[i].getMidPoint(middle);
            }
        }
        if (eyes == 0) {
            return null;
        }
        float x = middle.x * scale, y = middle.y * scale, e = eyes * scale;
        return new int[] {(int) Math.max(0, x - e), (int) Math.max(0, y - e), (int) Math.min(w, x + e), (int) Math.min(h, y + 1.5f * e)};
    }

    private static native int blur(byte[] nv21, int w, int h, int strength, int[] face);
    private static native void mirror(byte[] nv21, int w, int h, boolean topToBottom);
}
