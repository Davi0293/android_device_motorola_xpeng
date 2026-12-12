package org.xpeng.camera.camera

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.TotalCaptureResult
import android.media.Image
import android.os.Handler
import android.os.HandlerThread
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream

/**
 * Development (`debug.xpcam.stab_dump=1`, Video mode): while recording, logs what gyro stabilization needs for its
 * offline calibration, in the app's files dir under stab-<ms>/:
 * - frames.y: the small analysis stream's luma, frame after frame (size.txt: width height); frames.txt: each frame's
 *   sensor timestamp;
 * - results.txt: per capture result: timestamp, exposure, rolling shutter skew, frame duration (ns), crop region,
 *   zoom ratio, focal length, active physical camera;
 * - gyro.txt: the gyroscope at its full rate (timestamp ns, x y z rad/s; the same clock as the camera's REALTIME
 *   timestamps);
 * - info.txt: the camera's geometry (written by the caller).
 */
class StabDump(context: Context, private val sensors: SensorManager?, info: String) {
    val dir = File(context.getExternalFilesDir(null), "stab-${System.currentTimeMillis()}").apply { mkdirs() }
    private val thread = HandlerThread("xpcam-stabdump").apply { start() }
    private val handler = Handler(thread.looper)
    private val frames = BufferedOutputStream(FileOutputStream(File(dir, "frames.y")), 1 shl 20)
    private val frameLog = File(dir, "frames.txt").bufferedWriter()
    private val resultLog = File(dir, "results.txt").bufferedWriter()
    private val gyroLog = File(dir, "gyro.txt").bufferedWriter()
    @Volatile private var open = true
    private var sized = false

    private val gyro = object : SensorEventListener {
        override fun onSensorChanged(e: SensorEvent) {
            if (open) gyroLog.write("${e.timestamp} ${e.values[0]} ${e.values[1]} ${e.values[2]}\n")
        }

        override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
    }

    init {
        File(dir, "info.txt").writeText(info)
        sensors?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)?.let {
            sensors.registerListener(gyro, it, SensorManager.SENSOR_DELAY_FASTEST, handler)
        }
    }

    /** Camera thread: copies the luma now (the caller closes the image). */
    fun onFrame(img: Image) {
        if (!open) return
        val p = img.planes[0]
        val w = img.width
        val h = img.height
        val y = ByteArray(w * h)
        val buf = p.buffer
        for (r in 0 until h) {
            buf.position(r * p.rowStride)
            buf.get(y, r * w, w)
        }
        val ts = img.timestamp
        handler.post {
            if (!open) return@post
            if (!sized) {
                sized = true
                File(dir, "size.txt").writeText("$w $h\n")
            }
            frames.write(y)
            frameLog.write("$ts\n")
        }
    }

    fun onResult(r: TotalCaptureResult) {
        if (!open) return
        val crop = r[CaptureResult.SCALER_CROP_REGION]
        val line = "${r[CaptureResult.SENSOR_TIMESTAMP]} ${r[CaptureResult.SENSOR_EXPOSURE_TIME]} " +
            "${r[CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW]} ${r[CaptureResult.SENSOR_FRAME_DURATION]} " +
            "${crop?.left} ${crop?.top} ${crop?.width()} ${crop?.height()} ${r[CaptureResult.CONTROL_ZOOM_RATIO]} " +
            "${r[CaptureResult.LENS_FOCAL_LENGTH]} ${r[CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID]}\n"
        handler.post { if (open) resultLog.write(line) }
    }

    fun stop() {
        sensors?.unregisterListener(gyro)
        handler.post {
            open = false
            runCatching { frames.close() }
            runCatching { frameLog.close() }
            runCatching { resultLog.close() }
            runCatching { gyroLog.close() }
        }
        thread.quitSafely()
    }
}
