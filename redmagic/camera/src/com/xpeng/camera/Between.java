package com.xpeng.camera;

import android.media.MediaCodec;
import android.media.MediaCodecInfo.CodecCapabilities;
import android.media.MediaFormat;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import java.nio.ByteBuffer;

/**
 * Slow motion with 960 pictures a second. The camera takes 240, and to make its film the app shows each of them four times. This puts calculated
 * pictures there, from where everything was in the one before to where it is now.
 */
public final class Between {
    private static final long DONE_MS = 3000;       // no more pictures for so long: the film is finished
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final Runnable DONE = Between::done;

    private static MediaCodec of;
    private static byte[] last;
    private static byte[][] made;
    private static int count, ms;

    private Between() {}

    /** The app is about to write a picture n more times: what to write the i-th time */
    public static synchronized ByteBuffer picture(ByteBuffer now, MediaCodec from, int i, int n) {
        try {
            if (i == 0) {
                made = of == from && last != null && last.length == now.array().length ? make(last, now.array(), from, n) : null;
                of = from;
                last = now.array();
                MAIN.removeCallbacks(DONE);
                MAIN.postDelayed(DONE, DONE_MS);
            }
            return made == null ? now : ByteBuffer.wrap(made[i]);
        } catch (RuntimeException | LinkageError | OutOfMemoryError e) {
            Log.w(Lenses.TAG, "between: the picture itself", e);
            made = null;
            return now;
        }
    }

    private static byte[][] make(byte[] before, byte[] after, MediaCodec from, int n) {
        long start = SystemClock.elapsedRealtime();
        MediaFormat f = from.getOutputFormat();
        int w = f.getInteger(MediaFormat.KEY_WIDTH), h = f.getInteger(MediaFormat.KEY_HEIGHT);
        if (f.containsKey("crop-right")) {
            w = f.getInteger("crop-right") + 1 - f.getInteger("crop-left");
            h = f.getInteger("crop-bottom") + 1 - f.getInteger("crop-top");
        }
        int stride = f.getInteger(MediaFormat.KEY_STRIDE, w), lines = f.getInteger(MediaFormat.KEY_SLICE_HEIGHT, h);
        if (stride * lines / 2 * 3 > after.length) {        // the app has cut it to what the encoder takes
            stride = w + 15 & ~15;
            lines = after.length / 3 * 2 / stride;
        }
        if (f.getInteger(MediaFormat.KEY_COLOR_FORMAT, 0) == CodecCapabilities.COLOR_FormatYUV420Planar) {
            return null;
        }
        byte[][] all = new byte[n][after.length];           // the app keeps them until they are encoded
        if (!Library.THERE || !fill(before, after, all, stride, lines, w, h)) {
            return null;
        }
        count += n;
        ms += (int) (SystemClock.elapsedRealtime() - start);
        return all;
    }

    private static synchronized void done() {
        Log.i(Lenses.TAG, "between: " + count + " pictures in " + ms + " ms");
        of = null;
        last = null;
        made = null;
        count = ms = 0;
        if (Library.THERE) {
            free();
        }
    }

    private static final class Library {
        static final boolean THERE = load();

        private static boolean load() {
            try {
                System.loadLibrary("xpbetween");
                return true;
            } catch (LinkageError e) {
                Log.e(Lenses.TAG, "between: not there", e);
                return false;
            }
        }
    }

    /** NV12 pictures, lines: rows in them before the colors */
    private static native boolean fill(byte[] before, byte[] after, byte[][] to, int stride, int lines, int w, int h);

    private static native void free();
}
