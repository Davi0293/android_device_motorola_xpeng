package org.xpeng.camera.nativelib;

import android.graphics.Bitmap;
import java.nio.ByteBuffer;

/** The burst merge of our own camera (libxpcam.so, apps/camera/app/src/main/cpp): only the part used here. */
public final class NativeLib {
    static {
        System.loadLibrary("xpcam");
    }

    public static native long burstCreate(int width, int height, int maxFrames);
    public static native boolean burstAddFrame(long burst, ByteBuffer y, int yRowStride, ByteBuffer u, ByteBuffer v, int uvRowStride, int uvPixelStride);
    public static native int burstCount(long burst);
    public static native String burstProcess(long burst, Bitmap out, int cropX, int cropY, float strength, float sharpen, float brightenTarget,
            float minGain, float maxGain, int refCandidates, int flip, float localTone, float sharpenMid, float sharpenSigma, float sharpenSlack);
    public static native void burstDestroy(long burst);
}
