package com.xpeng.camera;

import android.content.Context;
import android.net.Uri;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import cn.nubia.algorithm.utils.TurboJpegUtil;
import cn.nubia.camera.BitmapProcess;
import cn.nubia.camera.devicecontroller.ByteArrayProxy;
import cn.nubia.exif.CameraExif;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Sharpens zoomed photos with a network on the phone's NPU. That takes about 3 seconds, and the app takes no other picture before it has the
 * last one. So the app stores the photo as it came, and it is sharpened in its file. The app may have turned it and put a frame or text on it;
 * only what the network changed goes into the file.
 */
final class Zoom {
    /** From here on the driver's enlarging can be seen, and it takes less than 3 seconds */
    private static final float FROM = 1.8f;
    private static final int MOST_PIXELS = 20_000_000;
    /** Photos are told apart by the denominator of their digital zoom: MARK and up. The driver writes 100, and always a zoom of 3. */
    private static final int MARK = 1000, MARKS = 1000;
    private static final int MOST_WAITING = 8;
    private static final long WAIT_MS = 90_000;

    private static final class Photo {
        final byte[] jpeg;
        final float enlarged;

        Photo(byte[] jpeg, float enlarged) {
            this.jpeg = jpeg;
            this.enlarged = enlarged;
        }
    }

    private static final Map<Integer, Photo> WAITING = new LinkedHashMap<>() {
        @Override
        protected boolean removeEldestEntry(Map.Entry<Integer, Photo> eldest) {
            return size() > MOST_WAITING;
        }
    };
    private static int last;

    private static final Handler WORK;
    static {
        System.loadLibrary("xpzoom");
        HandlerThread t = new HandlerThread("zoom", Process.THREAD_PRIORITY_BACKGROUND);
        t.start();
        WORK = new Handler(t.getLooper());
    }

    private Zoom() {}

    /** A photo the app is about to get. enlarged: how much the driver did */
    static void taken(ByteArrayProxy picture, float enlarged) {
        byte[] jpeg = picture.get();
        int[] size = Jpeg.size(jpeg);
        if (enlarged < FROM || size[0] * size[1] > MOST_PIXELS || (size[0] & 1) != 0 || (size[1] & 1) != 0) {
            Jpeg.zoom(jpeg, Math.round(enlarged * 100), 100);
            return;
        }
        int mark;
        synchronized (WAITING) {
            mark = MARK + last++ % MARKS;
            if (!Jpeg.zoom(jpeg, Math.round(enlarged * mark), mark)) {
                return;
            }
            WAITING.put(mark, new Photo(jpeg, enlarged));
        }
        WORK.postDelayed(() -> take(mark), WAIT_MS);        // not every photo becomes a file
    }

    private static Photo take(int mark) {
        synchronized (WAITING) {
            return WAITING.remove(mark);
        }
    }

    /** The app has stored a photo. */
    static void stored(Context c, Uri file) {
        synchronized (WAITING) {
            if (WAITING.isEmpty()) {
                return;
            }
        }
        Context app = c.getApplicationContext();
        WORK.post(() -> {
            try (ParcelFileDescriptor d = app.getContentResolver().openFileDescriptor(file, "rw")) {
                byte[] was = new FileInputStream(d.getFileDescriptor()).readAllBytes();
                int[] zoom = Jpeg.zoom(was);
                Photo p = zoom == null || zoom[1] < MARK ? null : take(zoom[1]);
                byte[] now = p == null ? null : sharpened(was, p.jpeg, p.enlarged);
                if (now != null) {
                    FileOutputStream o = new FileOutputStream(d.getFileDescriptor());
                    try {
                        write(o, now);
                    } catch (IOException e) {
                        write(o, was);
                        throw e;
                    }
                }
            } catch (IOException | RuntimeException | LinkageError | OutOfMemoryError e) {      // removed since, for one
                Log.w(Lenses.TAG, "zoom: the photo stays as it is", e);
            }
        });
    }

    private static void write(FileOutputStream o, byte[] all) throws IOException {
        o.getChannel().position(0);
        o.write(all);
        o.getChannel().truncate(all.length);
    }

    /** The photo's file with the sharper picture, or null. photo: what the app made the file of */
    static byte[] sharpened(byte[] file, byte[] photo, float enlarged) throws IOException {
        long start = SystemClock.elapsedRealtime();
        int[] s = Jpeg.size(photo), all = Jpeg.size(file);
        int w = s[0], h = s[1];
        if ((all[0] & 1) != 0 || (all[1] & 1) != 0 || all[0] * all[1] > 2 * MOST_PIXELS) {
            return null;
        }
        byte[] before = new byte[w * h / 2 * 3];
        TurboJpegUtil.turboJpeg2yuv(photo, before, photo.length);
        byte[] after = before.clone();
        int tiles = sharpen(after, w, h, enlarged);
        long sharp = SystemClock.elapsedRealtime();
        if (tiles <= 0) {
            return null;
        }
        byte[] picture = new byte[all[0] * all[1] / 2 * 3];
        TurboJpegUtil.turboJpeg2yuv(file, picture, file.length);
        int same = add(picture, all[0], all[1], before, after, w, h, (turned(photo) - turned(file) + 360) % 360);
        byte[] done = same == 0 ? null : Jpeg.withPicture(file, BitmapProcess.yuvCompressToJpeg(picture, all[0], all[1]));
        Log.i(Lenses.TAG, "zoom " + w + "x" + h + " in " + all[0] + "x" + all[1] + ": enlarged " + enlarged + ", " + tiles + " tiles " + (sharp - start)
                + " ms, " + (same == 0 ? "not found in the file" : same + "% as taken") + ", in all " + (SystemClock.elapsedRealtime() - start) + " ms");
        return done;
    }

    /** Degrees to turn a photo by for it to be upright */
    private static int turned(byte[] jpeg) throws IOException {
        CameraExif info = new CameraExif();
        info.readExif(jpeg);
        Integer o = info.getTagIntValue(CameraExif.TAG_ORIENTATION);
        return o == null ? 0 : o == 6 ? 90 : o == 3 ? 180 : o == 8 ? 270 : 0;
    }

    /** factor: how much the driver enlarged the picture. Returns the number of tiles; 0 or less: the picture is as it was. */
    private static native int sharpen(byte[] nv21, int w, int h, float factor);

    /**
     * Finds a photo, turned by some degrees, in the picture that was made of it, and adds the difference between before and after to it.
     * Returns how much of the photo is unchanged there, in percent; 0: not found, the picture is as it was.
     */
    private static native int add(byte[] picture, int w, int h, byte[] before, byte[] after, int pw, int ph, int turned);
}
