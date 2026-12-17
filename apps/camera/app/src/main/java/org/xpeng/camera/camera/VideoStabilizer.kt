package org.xpeng.camera.camera

import android.graphics.ImageFormat
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.TotalCaptureResult
import android.util.Log
import android.util.Size
import android.view.Surface
import org.xpeng.camera.nativelib.NativeLib
import java.io.File
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.sin

/**
 * Gyro video stabilization for what the HAL's EIS does not cover: 60 fps and 8K run on the lenses' own cameras (the
 * logical camera's EIS pipeline aborts at 60 fps, and there is none at 8K). The camera's record stream goes to
 * [inputSurface]; each frame is warped on the GPU by the rotation between the camera's real orientation (gyroscope,
 * per row band: rolling shutter) and a smoothed one, into the encoder's surface (cpp/stab.cpp, cpp/stab_runtime.cpp).
 * The output shows the central [visibleFor] of the stream while the camera is still; the stream is taken larger than
 * the video where the camera allows it (1080p60 from 3264x1836), else the crop is scaled up (4K60, 8K).
 *
 * The smoothing waits for 250 ms of the gyroscope after each frame (a straight line through 0.9 s of path, sigma
 * 0.6 s: pans are followed without lag). Replayed on a walking 8K clip (2026-12-10, with its true focal length):
 * shake above 1 Hz 1.07 -> 0.44 deg across, 0.45 -> 0.21 deg up and down at 7.5 % margin per side; sway below 1 Hz
 * (the phone's slow nodding while walking, ~2 deg) mostly stays: removing it would take far more margin. At 5 %
 * the limiter cut the correction often, and the picture jumped where it did.
 *
 * Development (debug.xpcam.*): stab = 0 (off) / raw (fixed crop, for calibration clips); stab_visible, stab_sigma,
 * stab_future, stab_knee, stab_offset_ms, stab_f (focal length scale); stab_log = 1 (gyro, results and per-frame
 * corrections to files/stab-<time>/); stab_black = 1 (black frames and no audio: the encoder path tested without
 * recording anything).
 */
class VideoStabilizer private constructor(private var handle: Long, val key: Key, val visible: Double) : AutoCloseable {
    /** What the stabilizer was made for: another session reuses it only when all of this is the same. */
    data class Key(val cameraId: String, val stream: Size, val out: Size, val fps: Int, val encoder: Surface, val tuning: Map<String, String>)

    val inputSurface: Surface = NativeLib.stabInputSurface(handle) ?: run {
        NativeLib.stabRelease(handle)
        handle = 0
        error("no input surface")
    }

    fun onResult(r: TotalCaptureResult) {
        val ts = r[CaptureResult.SENSOR_TIMESTAMP] ?: return
        val crop = r[CaptureResult.SCALER_CROP_REGION]
        synchronized(this) {
            if (handle == 0L) return
            NativeLib.stabResult(
                handle, ts, r[CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW] ?: 0L, r[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0L,
                crop?.left ?: 0, crop?.top ?: 0, crop?.width() ?: 0, crop?.height() ?: 0, r[CaptureResult.CONTROL_ZOOM_RATIO] ?: 1f,
            )
        }
    }

    /** The next frame drawn (a recording's first) is kept small for the video's thumbnail. */
    fun requestThumbnail() = synchronized(this) { if (handle != 0L) NativeLib.stabRequestThumbnail(handle) }

    /**
     * The requested thumbnail, turned by [orientationHint] like the video plays: the gallery button needs no decoder
     * (MediaProvider decoding a new 8K file takes the video hardware from the session's encoder).
     */
    fun thumbnail(orientationHint: Int): android.graphics.Bitmap? = synchronized(this) {
        if (handle == 0L) return null
        val h = NativeLib.stabThumbnailHeight(handle)
        if (h <= 0) return null
        val b = android.graphics.Bitmap.createBitmap(320, h, android.graphics.Bitmap.Config.ARGB_8888)
        if (!NativeLib.stabThumbnail(handle, b)) return null
        if (orientationHint % 360 == 0) return b
        val m = android.graphics.Matrix().apply { postRotate(orientationHint.toFloat()) }
        return android.graphics.Bitmap.createBitmap(b, 0, 0, b.width, b.height, m, true)
    }

    /** Counters since the last call (one recording). */
    fun stats(): String = synchronized(this) { if (handle != 0L) NativeLib.stabStats(handle, true) else "" }

    /**
     * Only once the camera no longer streams to [inputSurface]. The native side joins its GL thread, which can be
     * waiting for one of the encoder's buffers: normally for a frame or two, up to the stabilizer's dequeue timeout
     * (1 s) when the encoder died. So it is released on a worker thread, waited for at most [CLOSE_WAIT_MS], and never
     * under this object's lock (the camera thread's [onResult] takes it): the caller (the UI thread) cannot freeze.
     */
    override fun close() {
        val h = synchronized(this) {
            val h = handle
            handle = 0
            h
        }
        if (h != 0L) {
            Log.i(TAG, NativeLib.stabStats(h, false))
            val done = java.util.concurrent.CountDownLatch(1)
            Thread({
                try {
                    NativeLib.stabRelease(h)
                } finally {
                    done.countDown()
                }
            }, "xpcam-stab-close").start()
            if (!done.await(CLOSE_WAIT_MS, java.util.concurrent.TimeUnit.MILLISECONDS)) {
                Log.w(TAG, "stabilizer still stopping after $CLOSE_WAIT_MS ms (encoder gone?): finishing in the background")
            }
        }
        inputSurface.release()
    }

    companion object {
        private const val TAG = "VideoStabilizer"
        /** The longest [close] waits for the native side (a live encoder: milliseconds; a dead one: about 1 s). */
        private const val CLOSE_WAIT_MS = 2500L
        /**
         * Share of the stream the video shows: 10 % margin per side where a larger stream costs nothing (1080p), 7.5 %
         * where the crop is scaled up (4K, 8K).
         */
        fun visibleFor(out: Size): Double = if (out.height <= 1080) 0.8 else 0.85

        /** Whether this camera and video can be stabilized here (back cameras: the gyroscope mapping is theirs). */
        fun supports(info: CameraDeviceInfo): Boolean = info.facing == CameraMetadata.LENS_FACING_BACK && !info.isLogical

        /**
         * The record stream for a [out] video at [fps]: the smallest 16:9 size the camera streams at that rate that
         * leaves the margin without scaling up (2304x1296 for 1080p60 on the main camera), else the largest one up to
         * twice the video's width, else the video's own size (8K: the stream map has no larger size).
         */
        fun streamSize(info: CameraDeviceInfo, out: Size, fps: Int): Size {
            val frameNs = 1_000_000_000L / fps
            val sizes = info.outputSizes(ImageFormat.PRIVATE).filter {
                abs(it.width * out.height - it.height * out.width) <= out.height * 4 && it.width >= out.width &&
                    it.width <= out.width * 2 && info.minFrameDurationNs(ImageFormat.PRIVATE, it) in 1..frameNs + frameNs / 50
            }
            val needed = ceil(out.width / visibleFor(out)).toInt()
            return sizes.filter { it.width >= needed }.minByOrNull { it.width }
                ?: sizes.maxByOrNull { it.width }
                ?: out
        }

        fun create(
            info: CameraDeviceInfo, stream: Size, out: Size, fps: Int, encoder: Surface, dbg: Map<String, String>, logRoot: File?,
        ): VideoStabilizer? {
            if (!supports(info)) return null
            val tuning = dbg.filterKeys { it.startsWith("stab") && it != "stab_dump" }
            val chars = info.chars
            val active = info.activeArray
            val intr = chars[CameraCharacteristics.LENS_INTRINSIC_CALIBRATION]
            val phys = chars[CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE]
            // focal length in active-array pixels: the calibration, else the lens and the sensor's size
            val fx = intr?.getOrNull(0)?.takeIf { it > 0f }?.toDouble()
                ?: if (phys != null && phys.width > 0f) info.focalLength / phys.width * active.width().toDouble() else return null
            val cx = intr?.getOrNull(2)?.takeIf { it > 0f }?.toDouble() ?: (active.width() / 2.0)
            val cy = intr?.getOrNull(3)?.takeIf { it > 0f }?.toDouble() ?: (active.height() / 2.0)
            // camera <- device for a back camera whose picture is turned by the sensor orientation to be upright
            val th = Math.toRadians(info.sensorOrientation.toDouble())
            val m = doubleArrayOf(cos(th), -sin(th), 0.0, -sin(th), -cos(th), 0.0, 0.0, 0.0, -1.0)
            // 8K: a shorter look-ahead (each frame held is 50 MB)
            val huge = stream.width.toLong() * stream.height > 3840L * 2160
            val future = tuning["stab_future"]?.toDoubleOrNull() ?: if (huge) 0.17 else 0.25
            val visible = (tuning["stab_visible"]?.toDoubleOrNull() ?: visibleFor(out)).coerceIn(0.5, 1.0)
            // A stream wider than the binned array (8K: 7680 of 4000) is a 1:1 crop of the full-resolution one (QCFA,
            // 12000): its focal length is 3x the array's, not the 1.92x the reported crop region implies. Measured on
            // a walking 8K clip: image motion 1.60x the gyro's at the assumed focal length (expected 1.5625).
            val pixelScale = info.qcfaSize?.takeIf { stream.width > active.width() }?.let { it.width.toDouble() / stream.width } ?: 1.0
            val params = doubleArrayOf(
                visible,
                tuning["stab_sigma"]?.toDoubleOrNull() ?: if (huge) 0.5 else 0.6,
                future,
                tuning["stab_knee"]?.toDoubleOrNull() ?: 0.6,
                tuning["stab_offset_ms"]?.toDoubleOrNull() ?: 0.0,
                if (tuning["stab"] == "raw") 1.0 else 0.0,
                fx, cx, cy, active.width().toDouble(), active.height().toDouble(),
                pixelScale * (tuning["stab_f"]?.toDoubleOrNull() ?: 1.0),
                fps.toDouble(),
            ) + m + doubleArrayOf(if (tuning["stab_black"] == "1") 1.0 else 0.0)
            // A frame waits until the gyroscope covers its exposure, readout and the future (8K at 24 fps: up to 41 + 39
            // + 250 ms, 8 frames), plus the one being drawn and those the GPU still reads.
            val maxImages = ceil((future + 0.1) * fps).toInt() + 3
            val logDir = if (tuning["stab_log"] == "1" && logRoot != null) {
                File(logRoot, "stab-${System.currentTimeMillis()}").takeIf { it.mkdirs() }
            } else {
                null
            }
            val h = NativeLib.stabCreate(encoder, stream.width, stream.height, out.width, out.height, maxImages, params, logDir?.path)
            if (h == 0L) {
                Log.w(TAG, "stabilizer unavailable for ${info.id} $stream -> $out @$fps")
                return null
            }
            Log.i(TAG, "camera ${info.id}: $stream -> $out @$fps, visible %.2f, fx %.1f x %.4f, %d images%s".format(visible, fx, pixelScale, maxImages, logDir?.let { ", log $it" } ?: ""))
            return try {
                VideoStabilizer(h, Key(info.id, stream, out, fps, encoder, tuning), visible)
            } catch (e: IllegalStateException) {
                Log.w(TAG, "stabilizer: ${e.message}")
                null
            }
        }
    }
}
