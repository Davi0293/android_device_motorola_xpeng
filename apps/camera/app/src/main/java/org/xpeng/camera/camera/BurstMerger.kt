package org.xpeng.camera.camera

import android.graphics.Bitmap
import android.media.Image
import org.xpeng.camera.nativelib.NativeLib

/**
 * Native burst align-and-merge (app/src/main/cpp/burst.cpp) for YUV_420_888 frames. Frames are copied in
 * [add], so the camera's images can be closed right away.
 */
class BurstMerger(val width: Int, val height: Int, maxFrames: Int) : AutoCloseable {
    private var handle = NativeLib.burstCreate(width, height, maxFrames)

    val count: Int get() = if (handle != 0L) NativeLib.burstCount(handle) else 0

    fun add(image: Image): Boolean {
        if (handle == 0L || image.width != width || image.height != height) return false
        val p = image.planes
        return NativeLib.burstAddFrame(
            handle, p[0].buffer, p[0].rowStride, p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride,
        )
    }

    /** HDR: an underexposed frame, merged separately and fused with the normal set. */
    fun addShort(image: Image): Boolean {
        if (handle == 0L || image.width != width || image.height != height) return false
        val p = image.planes
        return NativeLib.burstAddShortFrame(
            handle, p[0].buffer, p[0].rowStride, p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride,
        )
    }

    /** After [process]: the picture's noise at its median level (8-bit codes): what is left for [Denoise]. */
    val residualNoise: Float get() = if (handle != 0L) NativeLib.burstResidualNoise(handle) else 0f

    /** Share of clipped highlights in the last frame added. */
    val lastClip: Float get() = if (handle != 0L) NativeLib.burstLastClip(handle) else 0f

    /** Merged picture cropped to [cropW] x [cropH] (centred). Returns the bitmap and the native log line. */
    fun process(
        cropW: Int = width,
        cropH: Int = height,
        strength: Float = 8f,
        sharpen: Float = 0.3f,
        brightenTarget: Float = 80f,
        minGain: Float = 1f,
        maxGain: Float = 4f,
        refCandidates: Int = 3,
        flip: Int = 0,
        /** Shadows lifted locally (dark foreground under a bright sky) by up to this linear gain; <= 1 = off. */
        localTone: Float = 0f,
        /** Unsharp mask at the medium scale (frames the camera did not sharpen), and its Gaussian's sigma. */
        sharpenMid: Float = 0f,
        sharpenSigma: Float = 1.6f,
        /** Overshoot allowed past the local range, as a share of that range. */
        sharpenSlack: Float = 0.1f,
    ): Pair<Bitmap, String>? {
        if (handle == 0L || count == 0) return null
        val out = Bitmap.createBitmap(cropW, cropH, Bitmap.Config.ARGB_8888)
        val log = NativeLib.burstProcess(handle, out, ((width - cropW) / 2) and 1.inv(), ((height - cropH) / 2) and 1.inv(), strength, sharpen, brightenTarget, minGain, maxGain, refCandidates, flip, localTone, sharpenMid, sharpenSigma, sharpenSlack)
        if (log == null) {
            out.recycle()
            return null
        }
        return out to log
    }

    /** Development aid: writes the frames (before processing) to [dir]. */
    fun dump(dir: java.io.File): Boolean = handle != 0L && dir.mkdirs().let { true } && NativeLib.burstDump(handle, dir.absolutePath)

    override fun close() {
        if (handle != 0L) NativeLib.burstDestroy(handle)
        handle = 0L
    }
}
