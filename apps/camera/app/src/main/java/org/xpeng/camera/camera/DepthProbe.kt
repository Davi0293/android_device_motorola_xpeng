package org.xpeng.camera.camera

import android.content.Context
import android.graphics.ImageFormat
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Size
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import java.io.File
import java.util.concurrent.Executor
import java.util.concurrent.atomic.AtomicInteger
import kotlin.coroutines.resume

/**
 * Development probe (`setprop debug.xpcam.probe depth[:N]`, unset afterwards): stream combinations on the logical
 * back camera (4 = {3, 0, 2}) for a Portrait mode. Logs frame counts and saves a luma frame (and a JPEG) per
 * experiment to the app's external files directory.
 *
 * Findings (2026-12-10, dark room): the depth sensor (2: 1600x1200 mono, f 1183 px, 1 cm from the main) gives no
 * frames as a physical stream; main + depth physical streams configure but stall the HAL (drain timeout), and
 * preview + depth physical with app_rtb crashed the camera provider: those two are not in the list any more.
 * Session key com.lenovo.moto.control.app_rtb = 1 (+ clientapp.is_motcamera2) switches to the HAL's
 * MultiCameraRTB0 pipeline (ArcSoft realtimebokeh node): preview and 4000x3000 JPEG work, framing differs, but
 * ArcSoft logs "No Camera Index found for camera id: 2" (depth probably not fed); blur not verified yet.
 */
object DepthProbe {
    private const val TAG = "DepthProbe"
    private const val LOGICAL = "4"

    /** [only]: index of the single combination to try (a stalled one would block the rest), or all when null. */
    suspend fun run(context: Context, only: Int? = null): Unit = withContext(Dispatchers.IO) {
        val mgr = context.getSystemService(CameraManager::class.java)
        val thread = HandlerThread("xpcam-probe").apply { start() }
        val handler = Handler(thread.looper)
        val executor = Executor { handler.post(it) }
        val outDir = context.getExternalFilesDir("probe")!!.apply { mkdirs() }
        val dev = suspendCancellableCoroutine<CameraDevice?> { cont ->
            try {
                mgr.openCamera(LOGICAL, executor, object : CameraDevice.StateCallback() {
                    override fun onOpened(camera: CameraDevice) = cont.resume(camera)
                    override fun onDisconnected(camera: CameraDevice) {
                        camera.close()
                        if (cont.isActive) cont.resume(null)
                    }
                    override fun onError(camera: CameraDevice, error: Int) {
                        Log.e(TAG, "open error $error")
                        camera.close()
                        if (cont.isActive) cont.resume(null)
                    }
                })
            } catch (e: Exception) {
                Log.e(TAG, "open failed", e)
                cont.resume(null)
            }
        }
        if (dev == null) {
            thread.quitSafely()
            return@withContext
        }
        fun yuvSizes(id: String): List<Size> =
            mgr.getCameraCharacteristics(id)[CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP]
                ?.getOutputSizes(ImageFormat.YUV_420_888)?.toList().orEmpty()
        for (id in listOf("0", "2", "3")) Log.i(TAG, "physical $id YUV sizes: ${yuvSizes(id).joinToString()}")
        Log.i(TAG, "logical $LOGICAL YUV sizes: ${yuvSizes(LOGICAL).joinToString()}")
        // (physical id or null for the logical stream, size) per output; rtb: Moto's real-time bokeh session keys
        class Exp(val outs: List<Pair<String?, Size>>, val rtb: Boolean = false, val jpeg: Size? = null)
        val s1600 = Size(1600, 1200)
        val prev = Size(1440, 1080)
        val full = Size(4000, 3000)
        val exps = listOf(
            Exp(listOf("2" to s1600)), // configures, 0 frames
            Exp(listOf(null to prev, null to full), rtb = true), // configure fails
            Exp(listOf(null to prev, null to full)),
            Exp(listOf(null to prev), rtb = true),
            Exp(listOf(null to prev), rtb = true, jpeg = full),
            Exp(listOf(null to prev), jpeg = full),
            Exp(listOf(null to prev), rtb = true, jpeg = Size(4000, 2250)),
        )
        val appRtb = android.hardware.camera2.CaptureRequest.Key("com.lenovo.moto.control.app_rtb", Int::class.javaObjectType)
        val motCam = android.hardware.camera2.CaptureRequest.Key("com.lenovo.moto.clientapp.is_motcamera2", Byte::class.javaObjectType)
        fun android.hardware.camera2.CaptureRequest.Builder.rtb(on: Boolean) = apply {
            if (on) {
                set(appRtb, 1)
                set(motCam, 1.toByte())
            }
        }
        try {
            for ((n, exp) in exps.withIndex()) {
                if (only != null && n != only) continue
                val combo = exp.outs.map { it.first }
                val readers = exp.outs.map { (_, size) ->
                    ImageReader.newInstance(size.width, size.height, ImageFormat.YUV_420_888, 4)
                }
                val counts = combo.map { AtomicInteger() }
                readers.forEachIndexed { i, r ->
                    r.setOnImageAvailableListener({ rd ->
                        val img = rd.acquireLatestImage() ?: return@setOnImageAvailableListener
                        val c = counts[i].incrementAndGet()
                        if (c == 20) {
                            // one luma frame for offline tests
                            val p = img.planes[0]
                            val buf = p.buffer
                            val out = ByteArray(img.width * img.height)
                            for (row in 0 until img.height) {
                                buf.position(row * p.rowStride)
                                buf.get(out, row * img.width, img.width)
                            }
                            File(outDir, "exp$n-${combo[i] ?: "L"}-${img.width}x${img.height}.y").writeBytes(out)
                        }
                        img.close()
                    }, handler)
                }
                val jpegReader = exp.jpeg?.let { ImageReader.newInstance(it.width, it.height, ImageFormat.JPEG, 2) }
                jpegReader?.setOnImageAvailableListener({ rd ->
                    val img = rd.acquireNextImage() ?: return@setOnImageAvailableListener
                    val b = img.planes[0].buffer
                    val bytes = ByteArray(b.remaining()).also { b.get(it) }
                    File(outDir, "exp$n-jpeg-${img.width}x${img.height}.jpg").writeBytes(bytes)
                    Log.i(TAG, "exp $n: jpeg ${bytes.size} bytes")
                    img.close()
                }, handler)
                val outputs = combo.mapIndexed { i, phys ->
                    OutputConfiguration(readers[i].surface).apply { if (phys != null) setPhysicalCameraId(phys) }
                } + listOfNotNull(jpegReader?.let { OutputConfiguration(it.surface) })
                val label = combo.mapIndexed { i, p -> "${p ?: "logical"} ${readers[i].width}x${readers[i].height}" } +
                    if (exp.rtb) " rtb" else ""
                val params = dev.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).rtb(exp.rtb).build()
                val supported = runCatching {
                    dev.isSessionConfigurationSupported(
                        SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor, object :
                            CameraCaptureSession.StateCallback() {
                            override fun onConfigured(session: CameraCaptureSession) {}
                            override fun onConfigureFailed(session: CameraCaptureSession) {}
                        }).apply { sessionParameters = params },
                    )
                }.getOrElse { "error: ${it.message}" }
                val session = suspendCancellableCoroutine<CameraCaptureSession?> { cont ->
                    dev.createCaptureSession(
                        SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor, object :
                            CameraCaptureSession.StateCallback() {
                            override fun onConfigured(session: CameraCaptureSession) = cont.resume(session)
                            override fun onConfigureFailed(session: CameraCaptureSession) = cont.resume(null)
                        }).apply { sessionParameters = params },
                    )
                }
                if (session == null) {
                    Log.i(TAG, "exp $n $label: configure failed (supported=$supported)")
                } else {
                    val req = dev.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).rtb(exp.rtb).apply {
                        readers.forEach { addTarget(it.surface) }
                    }
                    session.setRepeatingRequest(req.build(), null, handler)
                    delay(3000)
                    jpegReader?.let { jr ->
                        val still = dev.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE).rtb(exp.rtb).apply {
                            readers.forEach { addTarget(it.surface) }
                            addTarget(jr.surface)
                        }
                        session.capture(still.build(), null, handler)
                    }
                    delay(3000)
                    Log.i(TAG, "exp $n $label: frames in 6 s = ${counts.map { it.get() }} (supported=$supported)")
                    runCatching { session.stopRepeating() }
                    session.close()
                    delay(500)
                }
                readers.forEach { it.close() }
                jpegReader?.close()
            }
        } catch (e: Exception) {
            Log.e(TAG, "probe failed", e)
        } finally {
            dev.close()
            thread.quitSafely()
            Log.i(TAG, "done; frames in $outDir")
        }
    }
}
