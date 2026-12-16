package org.xpeng.camera.nativelib

import android.graphics.Bitmap
import java.nio.ByteBuffer

/** Native processing library (app/src/main/cpp, libxpcam.so). */
object NativeLib {
    init {
        System.loadLibrary("xpcam")
    }

    @JvmStatic external fun version(): String

    @JvmStatic external fun burstCreate(width: Int, height: Int, maxFrames: Int): Long

    @JvmStatic external fun burstAddFrame(
        handle: Long, y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    @JvmStatic external fun burstAddShortFrame(
        handle: Long, y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    /** Share of clipped highlights in the last frame added. */
    @JvmStatic external fun burstLastClip(handle: Long): Float

    @JvmStatic external fun burstCount(handle: Long): Int

    /** After burstProcess: the picture's noise at its median level (3x3-mean sigma, 8-bit codes, brightening included). */
    @JvmStatic external fun burstResidualNoise(handle: Long): Float

    /** Returns a log line, or null on failure. */
    @JvmStatic external fun burstProcess(
        handle: Long, out: Bitmap, cropX: Int, cropY: Int, strength: Float, sharpen: Float, brightenTarget: Float,
        minGain: Float, maxGain: Float, refCandidates: Int, flip: Int, localTone: Float, sharpenMid: Float,
        sharpenSigma: Float, sharpenSlack: Float,
    ): String?

    @JvmStatic external fun burstDump(handle: Long, dir: String): Boolean

    @JvmStatic external fun burstDestroy(handle: Long)

    // super slow motion
    /** gpu: warp with OpenCL when the device has it (CPU otherwise, and after any GPU error). */
    @JvmStatic external fun interpCreate(width: Int, height: Int, gpu: Boolean): Long

    /** Copies the next frame; returns true once there are two frames to interpolate between. */
    @JvmStatic external fun interpPush(
        handle: Long, y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    /** Writes the frame at time t (0..1) between the last two pushed; t >= 1 writes the last pushed frame. */
    @JvmStatic external fun interpWrite(
        handle: Long, t: Float, y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    /** Hint after a push: the next frames are at k / factor (k = 1 until factor); the GPU renders them ahead. */
    @JvmStatic external fun interpPrepare(handle: Long, factor: Int)

    /** Enables NPU-first mode (skips GPU block-matching pyramid construction on push). */
    @JvmStatic external fun interpSetNeuralMode(handle: Long, on: Boolean)

    /** Downsamples prev (which=0) or cur (which=1) into [out] as [ow] x [oh] RGBA8888 for the NPU VFI model. */
    @JvmStatic external fun interpPackRgba(handle: Long, which: Int, out: ByteBuffer, ow: Int, oh: Int): Boolean

    /** Supplies NPU optical flow + occlusion mask (5 x [fw] x [fh] float32 planes) for neural warping. */
    @JvmStatic external fun interpSetFlowMask(handle: Long, flowMask: ByteBuffer, fw: Int, fh: Int): Boolean

    @JvmStatic external fun interpClearFlowMask(handle: Long)

    @JvmStatic external fun interpDestroy(handle: Long)

    // pipelined slow-motion frame pool + zero-copy direct YUV transfer
    @JvmStatic external fun yuvPoolCreate(width: Int, height: Int, count: Int): Long

    @JvmStatic external fun yuvPoolPush(
        pool: Long, slot: Int, y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    @JvmStatic external fun yuvPoolPackRgba(pool: Long, slot: Int, out: ByteBuffer, ow: Int, oh: Int): Boolean

    @JvmStatic external fun yuvPoolWrite(
        pool: Long, slot: Int, y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    @JvmStatic external fun yuvPoolPrepareFlow(pool: Long, flowMask: ByteBuffer, fw: Int, fh: Int): Boolean

    @JvmStatic external fun yuvPoolWarpNeural(
        pool: Long, slot0: Int, slot1: Int, t: Float,
        y: ByteBuffer, yRowStride: Int, u: ByteBuffer, v: ByteBuffer, uvRowStride: Int, uvPixelStride: Int,
    ): Boolean

    @JvmStatic external fun yuvPoolDestroy(pool: Long)

    @JvmStatic external fun copyYuvDirect(
        width: Int, height: Int,
        sy: ByteBuffer, syRowStride: Int, su: ByteBuffer, sv: ByteBuffer, suvRowStride: Int, suvPixelStride: Int,
        dy: ByteBuffer, dyRowStride: Int, du: ByteBuffer, dv: ByteBuffer, duvRowStride: Int, duvPixelStride: Int,
    ): Boolean

    // portrait (cpp/portrait.cpp)
    /** The depth model's input: [bitmap] stretched to [ow] x [oh] RGBA and turned upright ([rotation] degrees clockwise). */
    @JvmStatic external fun portraitInput(bitmap: Bitmap, rotation: Int, out: ByteBuffer, ow: Int, oh: Int): Boolean

    /**
     * Blurs [bitmap] in place by its depth ([dw] x [dh] floats, upright, larger = nearer). [faces]: 4 floats per face
     * (normalized left, top, right, bottom); [tune]: development overrides (behind, front, range, highlights, colour
     * sigma, minimum span; NaN = default); [dumpDir]: inputs and intermediate maps for tools/portrait_host. Returns a log line or null.
     */
    @JvmStatic external fun portraitRender(
        bitmap: Bitmap, depth: ByteBuffer, dw: Int, dh: Int, rotation: Int, blur: Float, focusX: Float, focusY: Float,
        faces: FloatArray?, tune: FloatArray?, dumpDir: String?,
    ): String?

    // AI denoise (cpp/denoise.cpp)
    /** [bitmap] box-downscaled by [s] into [out]: [ow] x [oh] (= width / s x height / s) RGBA, rows ow * 4 bytes. */
    @JvmStatic external fun denoiseDown(bitmap: Bitmap, s: Int, out: ByteBuffer, ow: Int, oh: Int): Boolean

    /** Adds [strength] * ([den] - [low]) ([lw] x [lh] RGBA, the downscale by [s]), upsampled, to [bitmap] in place. */
    @JvmStatic external fun denoiseApply(
        bitmap: Bitmap, s: Int, low: ByteBuffer, den: ByteBuffer, lw: Int, lh: Int, strength: Float,
    ): Boolean

    // gyro video stabilizer (cpp/stab_runtime.cpp)
    /**
     * [params]: visible, sigma, future (s), knee, gyro offset (ms), mode, fx, cx, cy (active-array pixels), active width,
     * active height, focal scale, fps, then the camera <- device matrix (9, row-major). 0 when it cannot run.
     */
    @JvmStatic external fun stabCreate(
        encoder: android.view.Surface, inW: Int, inH: Int, outW: Int, outH: Int, maxImages: Int, params: DoubleArray,
        logDir: String?,
    ): Long

    @JvmStatic external fun stabInputSurface(handle: Long): android.view.Surface?

    @JvmStatic external fun stabResult(
        handle: Long, ts: Long, skew: Long, exposure: Long, cropL: Int, cropT: Int, cropW: Int, cropH: Int, zoom: Float,
    )

    @JvmStatic external fun stabStats(handle: Long, reset: Boolean): String

    /** The surface's consumer still exists (false once it was abandoned). */
    @JvmStatic external fun surfaceConnected(surface: android.view.Surface): Boolean

    @JvmStatic external fun stabRequestThumbnail(handle: Long)

    /** Thumbnails are 320 px wide, this high. */
    @JvmStatic external fun stabThumbnailHeight(handle: Long): Int

    @JvmStatic external fun stabThumbnail(handle: Long, bitmap: android.graphics.Bitmap): Boolean

    @JvmStatic external fun stabRelease(handle: Long)
}
