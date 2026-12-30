package org.xpeng.camera.camera

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.ImageFormat
import android.graphics.PointF
import android.graphics.Rect
import android.graphics.RectF
import android.hardware.camera2.CameraAccessException
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.CaptureFailure
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.DngCreator
import android.hardware.camera2.TotalCaptureResult
import android.hardware.camera2.params.Face
import android.hardware.camera2.params.MeteringRectangle
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.Image
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Surface
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.withContext
import kotlinx.coroutines.android.asCoroutineDispatcher
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import kotlinx.coroutines.Job
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeout
import kotlinx.coroutines.withTimeoutOrNull
import org.xpeng.camera.camera.VendorKeys.setVendor
import org.xpeng.camera.model.FlashMode
import org.xpeng.camera.model.ProSettings
import org.xpeng.camera.model.WhiteBalance
import java.io.ByteArrayOutputStream
import java.util.concurrent.Executor
import kotlin.coroutines.resume
import kotlin.math.abs
import kotlin.coroutines.resumeWithException
import kotlin.math.max
import kotlin.math.roundToInt

/** What a camera session is made of. Sizes are sensor-oriented (landscape). */
data class SessionSpec(
    val cameraId: String,
    val kind: Kind,
    val previewSize: Size,
    val stillSize: Size? = null,
    val rawSize: Size? = null,
    val recordSize: Size? = null,
    val fps: Range<Int>,
    /** Quad-CFA full-resolution session (108 MP). */
    val qcfa: Boolean = false,
    /** Close-focus tuning on the ultrawide. */
    val macro: Boolean = false,
    /** 1:1 pictures: the centre square of [stillSize] is kept (cropped after capture; the HAL's JPEG crop keys are ignored). */
    val squareCrop: Boolean = false,
    /** Full-size YUV stream for multi-frame processing (burst merge), or null. */
    val burstSize: Size? = null,
    /** Small YUV stream for live analysis (Pro mode histogram), or null. */
    val analysisSize: Size? = null,
    /**
     * Gyro stabilization (VideoStabilizer): the record stream's size (at least [recordSize]); the stream then goes
     * to the stabilizer, which draws into the encoder. Null: the camera feeds the encoder (the HAL's EIS, if any).
     */
    val stabStream: Size? = null,
) {
    enum class Kind { PHOTO, VIDEO, HIGH_SPEED }
}

/** Per-request controls, changed at any time while a session runs. */
data class Controls(
    val zoom: Float = 1f,
    val flash: FlashMode = FlashMode.OFF,
    val pro: ProSettings? = null,
    val evSteps: Int = 0,
    val stabilization: Boolean = false,
    /** Tap-to-focus region in active-array coordinates; null = continuous auto focus over the whole frame. */
    val meteringRegion: MeteringRectangle? = null,
    /** Zero shutter lag: the preview also streams the burst (YUV) output into a ring of recent frames. */
    val zsl: Boolean = false,
    /** Pro aids from the analysis stream: focus peaking and zebra (clipped highlights). */
    val peaking: Boolean = false,
    val zebra: Boolean = false,
    /** Face detection (Portrait mode: the subject); faces come with the capture results. */
    val faceDetect: Boolean = false,
)

/** Live 3A readout for the UI (Pro mode values, focus feedback). */
data class LiveInfo(
    val iso: Int = 0,
    val exposureNs: Long = 0,
    val focusDiopters: Float = 0f,
    val afState: Int = CaptureResult.CONTROL_AF_STATE_INACTIVE,
    val aeState: Int = CaptureResult.CONTROL_AE_STATE_INACTIVE,
    val zoom: Float = 1f,
)

class StillResult(val jpeg: ByteArray, val dng: ByteArray?, val size: Size, val result: TotalCaptureResult? = null)

/** Fixed exposure for every frame of a burst (Night mode). */
data class ManualExposure(val iso: Int, val exposureNs: Long)

/**
 * Camera2 engine: one open device and one session at a time, all camera calls serialized by [mutex] and all
 * callbacks on the "xpcam-camera" thread.
 */
class CameraEngine(context: Context) {
    private val manager = context.getSystemService(CameraManager::class.java)!!
    val catalog = CameraCatalog(manager)

    private val thread = HandlerThread("xpcam-camera").apply { start() }
    private val handler = Handler(thread.looper)
    private val executor = Executor { handler.post(it) }
    private val mutex = Mutex()

    private var device: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var spec: SessionSpec? = null
    private var previewSurface: Surface? = null
    private var recordSurface: Surface? = null
    private var jpegReader: ImageReader? = null
    private var rawReader: ImageReader? = null
    private var yuvReader: ImageReader? = null
    private var analysisReader: ImageReader? = null

    /** Development taps ([StabDump]): every analysis frame (instead of the histogram), every repeating result. */
    @Volatile var frameTap: ((Image) -> Unit)? = null
    @Volatile var resultTap: ((TotalCaptureResult) -> Unit)? = null
    /**
     * The record stream runs while not recording too (into the stabilizer, the encoder suspended: its warm-up, or
     * debug.xpcam.stab_feed). Set before [configure], or with [setFeedRecord].
     */
    @Volatile var feedRecord = false

    suspend fun setFeedRecord(on: Boolean) = mutex.withLock {
        if (feedRecord != on) {
            feedRecord = on
            startRepeatingLocked()
        }
    }
    private var analysed = 0

    /** Luma histogram (64 bins, normalised to the fullest bin) of the analysis stream, ~10 times a second. */
    private val _histogram = MutableStateFlow<FloatArray?>(null)
    val histogram: StateFlow<FloatArray?> = _histogram

    /** Pro aids overlay (peaking/zebra) in sensor orientation, or null. */
    private val _aids = MutableStateFlow<android.graphics.Bitmap?>(null)
    val aids: StateFlow<android.graphics.Bitmap?> = _aids

    private fun analyse(img: Image) {
        if (analysed++ % 3 != 0) return
        val p = img.planes[0]
        val buf = p.buffer
        val bins = IntArray(64)
        for (y in 0 until img.height step 4) {
            val row = y * p.rowStride
            for (x in 0 until img.width step 4) bins[(buf.get(row + x * p.pixelStride).toInt() and 0xff) shr 2]++
        }
        val max = bins.max().coerceAtLeast(1).toFloat()
        _histogram.value = FloatArray(64) { bins[it] / max }
        val c = controls
        _aids.value = if (c.peaking || c.zebra) aidsMask(img, c.peaking, c.zebra) else null
    }

    /**
     * Focus peaking (red on the frame's strongest edges) and zebra (stripes on clipped highlights) at half the
     * analysis resolution, in sensor orientation.
     */
    private fun aidsMask(img: Image, peaking: Boolean, zebra: Boolean): android.graphics.Bitmap {
        val p = img.planes[0]
        val buf = p.buffer
        val rs = p.rowStride
        val ps = p.pixelStride
        val w = img.width / 2
        val h = img.height / 2
        fun lum(x: Int, y: Int) = buf.get(y.coerceIn(0, img.height - 1) * rs + x.coerceIn(0, img.width - 1) * ps).toInt() and 0xff
        val grad = IntArray(w * h)
        var gmax = 1
        if (peaking) {
            for (y in 0 until h) for (x in 0 until w) {
                val sx = 2 * x
                val sy = 2 * y
                val g = kotlin.math.abs(lum(sx + 1, sy) - lum(sx - 1, sy)) + kotlin.math.abs(lum(sx, sy + 1) - lum(sx, sy - 1))
                grad[y * w + x] = g
                if (g > gmax) gmax = g
            }
        }
        // the frame's strongest edges, never below a noise floor
        val threshold = maxOf(28, (gmax * 0.45f).toInt())
        val px = IntArray(w * h)
        for (y in 0 until h) for (x in 0 until w) {
            val i = y * w + x
            px[i] = when {
                zebra && lum(2 * x, 2 * y) >= 250 && ((x + y) / 3) % 2 == 0 -> 0xC0FFFFFF.toInt()
                peaking && grad[i] >= threshold -> 0xFFFF3B30.toInt()
                else -> 0
            }
        }
        return android.graphics.Bitmap.createBitmap(px, w, h, android.graphics.Bitmap.Config.ARGB_8888)
    }
    private var recording = false

    @Volatile private var controls = Controls()
    @Volatile private var lastResult: TotalCaptureResult? = null

    /**
     * When a burst frame was exposed: sensor timestamp (CLOCK_BOOTTIME ns, first row), exposure, rolling-shutter skew;
     * and where the lens was (diopters, -1 unknown) and whether it moved.
     */
    class FrameTime(val timestamp: Long, val exposureNs: Long, val skewNs: Long, val focusDiopters: Float, val lensMoving: Boolean)
    private var burstTs: List<Long> = emptyList()
    private var burstTiming: Map<Long, LongArray> = emptyMap()
    private var burstClockOffset = 0L

    /** The last burst's frames in the order they were handed to the sink (results that came late included). */
    fun burstFrameTimes(): List<FrameTime> = burstTs.map { ts ->
        val t = burstTiming[ts]
        FrameTime(
            ts + burstClockOffset, t?.get(0) ?: 0L, t?.get(1) ?: 0L,
            t?.let { java.lang.Float.intBitsToFloat(it[2].toInt()) } ?: -1f, t?.get(3) == 1L,
        )
    }

    sealed interface Status {
        data object Closed : Status
        data object Opening : Status
        data class Ready(val spec: SessionSpec) : Status
        data class Error(val message: String) : Status
    }

    private val _status = MutableStateFlow<Status>(Status.Closed)
    val status: StateFlow<Status> = _status
    private val _live = MutableStateFlow(LiveInfo())
    val live: StateFlow<LiveInfo> = _live

    /** Counts sessions that delivered their first frame (the viewfinder is live again). */
    private val _streamEpoch = MutableStateFlow(0)
    val streamEpoch: StateFlow<Int> = _streamEpoch

    /** Repeating requests are tagged with their session's generation; high-speed results do not carry our session. */
    private var sessionGen = 0
    @Volatile private var awaitingGen = -1

    /** Zero shutter lag ring: the newest full-size YUV frames, and their results by sensor timestamp. */
    private val zslRing = ArrayDeque<Image>()
    private val zslResults = java.util.concurrent.ConcurrentHashMap<Long, TotalCaptureResult>()
    @Volatile private var zslActive = false

    /** The preview's frame rate while the screen is the front camera's flash; null: the session's. */
    @Volatile private var flashFps: Range<Int>? = null
    @Volatile private var zslHalfRate = false
    /** During a burst on top of the ring: takes the burst's own frames (returns true when it took the image). */
    @Volatile private var burstRouter: ((Image) -> Boolean)? = null

    /** Night set the vendor exposure priority in this session (it persists in the HAL until reset). */
    @Volatile private var priorityUsed = false
    /** Geotag of the still being captured (for its DNG). */
    private var stillLocation: android.location.Location? = null
    private var liveFrames = 0
    private var lastAfState = -1

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val cam = handler.asCoroutineDispatcher("xpcam-camera")
    private var preopen: Job? = null
    private var preopenId: String? = null

    private val resultCallback = object : CameraCaptureSession.CaptureCallback() {
        override fun onCaptureCompleted(s: CameraCaptureSession, r: CaptureRequest, result: TotalCaptureResult) {
            lastResult = result
            resultTap?.invoke(result)
            if (zslActive) {
                // frames shorter than ~45 ms (bright light): the ring at half rate; hysteresis to 60 ms
                val fd = result[CaptureResult.SENSOR_FRAME_DURATION] ?: 0L
                val half = if (flashFps != null) false else if (zslHalfRate) fd in 1 until 60_000_000L else fd in 1 until 45_000_000L
                if (half != zslHalfRate) {
                    zslHalfRate = half
                    handler.post { synchronizedRepeating() }
                }
            }
            if (zslActive) result[CaptureResult.SENSOR_TIMESTAMP]?.let { ts ->
                zslResults[ts] = result
                if (zslResults.size > 48) zslResults.keys.filter { it < ts - 3_000_000_000L }.forEach { zslResults.remove(it) }
            }
            // also on every autofocus state change: focus hunting in the dark shows up
            val af = result[CaptureResult.CONTROL_AF_STATE] ?: -1
            val afChanged = af != lastAfState
            lastAfState = af
            if (++liveFrames % 150 == 0 || afChanged) {
                Log.d(TAG, "live: exposure ${(result[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0) / 1_000_000} ms, " +
                    "frame ${(result[CaptureResult.SENSOR_FRAME_DURATION] ?: 0) / 1_000_000} ms, " +
                    "iso ${result[CaptureResult.SENSOR_SENSITIVITY]}, ${focusInfo(result)}")
            }
            if (awaitingGen >= 0 && r.tag == awaitingGen) {
                awaitingGen = -1
                _streamEpoch.value += 1
            }
            _live.value = LiveInfo(
                iso = result[CaptureResult.SENSOR_SENSITIVITY] ?: 0,
                exposureNs = result[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0,
                focusDiopters = result[CaptureResult.LENS_FOCUS_DISTANCE] ?: 0f,
                afState = result[CaptureResult.CONTROL_AF_STATE] ?: CaptureResult.CONTROL_AF_STATE_INACTIVE,
                aeState = result[CaptureResult.CONTROL_AE_STATE] ?: CaptureResult.CONTROL_AE_STATE_INACTIVE,
                zoom = result[CaptureResult.CONTROL_ZOOM_RATIO] ?: 1f,
            )
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // session lifecycle

    /** [recordToApp]: [record] is this app's (the stabilizer's), not an encoder's: its frames on CLOCK_BOOTTIME. */
    suspend fun configure(newSpec: SessionSpec, preview: Surface, record: Surface?, newControls: Controls, recordToApp: Boolean = false) =
        // on the camera thread: closing a device and building requests block while the HAL tears down
        withContext(cam) { mutex.withLock {
            _status.value = Status.Opening
            controls = newControls
            try {
                closeSessionLocked()
                val current = device
                val dev = if (current != null && current.id == newSpec.cameraId) {
                    current
                } else {
                    current?.close()
                    device = null
                    openDevice(newSpec.cameraId).also { device = it }
                }
                jpegReader = newSpec.stillSize?.let { ImageReader.newInstance(it.width, it.height, ImageFormat.JPEG, 2) }
                rawReader = newSpec.rawSize?.let { ImageReader.newInstance(it.width, it.height, ImageFormat.RAW_SENSOR, 2) }
                yuvReader = newSpec.burstSize?.let {
                    ImageReader.newInstance(it.width, it.height, ImageFormat.YUV_420_888, MAX_BURST + 2)
                }
                analysisReader = newSpec.analysisSize?.let { sz ->
                    ImageReader.newInstance(sz.width, sz.height, ImageFormat.YUV_420_888, 3).apply {
                        setOnImageAvailableListener({ r ->
                            val tap = frameTap
                            if (tap != null) {
                                while (true) (r.acquireNextImage() ?: break).use(tap)
                            } else {
                                r.acquireLatestImage()?.use { analyse(it) }
                            }
                        }, handler)
                    }
                }

                val outputs = buildList {
                    add(OutputConfiguration(preview))
                    // The encoder's frames on CLOCK_MONOTONIC (the default for an encoder, made explicit): MediaCodec's
                    // timed suspend/resume (VideoRecorder) only accepts times up to systemTime(), which is MONOTONIC.
                    // Results, analysis frames and the gyroscope stay on BOOTTIME (ahead once the phone has slept); so
                    // does the stabilizer's stream (it hands the encoder monotonic times itself).
                    record?.let {
                        add(OutputConfiguration(it).apply {
                            timestampBase = if (recordToApp) {
                                OutputConfiguration.TIMESTAMP_BASE_REALTIME
                            } else {
                                OutputConfiguration.TIMESTAMP_BASE_MONOTONIC
                            }
                        })
                    }
                    jpegReader?.let { add(OutputConfiguration(it.surface)) }
                    yuvReader?.let { add(OutputConfiguration(it.surface)) }
                    analysisReader?.let { add(OutputConfiguration(it.surface)) }
                    rawReader?.let { add(OutputConfiguration(it.surface)) }
                }
                val params = dev.createCaptureRequest(templateFor(newSpec)).apply {
                    applySessionKeys(this, newSpec)
                }.build()
                val s = createSession(dev, newSpec, outputs, params)
                session = s
                spec = newSpec
                previewSurface = preview
                recordSurface = record
                recording = false
                priorityUsed = false
                awaitingGen = ++sessionGen
                startRepeatingLocked()
                _status.value = Status.Ready(newSpec)
                Log.i(TAG, "configured $newSpec")
            } catch (e: Exception) {
                Log.e(TAG, "configure $newSpec failed", e)
                closeSessionLocked()
                _status.value = Status.Error(e.message ?: e.javaClass.simpleName)
            }
        } }

    /**
     * Starts switching to camera [id] right away: stops the session and opens the device in the background, so the
     * open (~400 ms) overlaps the caller's surface resize and encoder setup. [configure] then finds it open.
     */
    fun prepareDevice(id: String) {
        if (device?.id == id || preopenId == id) return
        preopen?.cancel()
        preopenId = id
        preopen = scope.launch {
            try {
                mutex.withLock {
                    if (device?.id != id) {
                        _status.value = Status.Opening
                        // cheap, and done right now: the caller may release the old encoder next
                        closeSessionLocked()
                        withContext(cam) {
                            device?.close() // blocks until the HAL closes it
                            device = null
                            device = openDevice(id)
                        }
                    }
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Log.w(TAG, "pre-opening camera $id failed, configure retries", e)
            } finally {
                if (preopenId == id) preopenId = null
            }
        }
    }

    val hasSession: Boolean get() = session != null

    /** Stops and closes the session but keeps the device open (before its output surfaces go away). */
    suspend fun closeSession() = withContext(cam) { mutex.withLock {
        closeSessionLocked()
        _status.value = if (device != null) Status.Opening else Status.Closed
    } }

    suspend fun close() {
        preopen?.cancel()
        preopenId = null
        closeLocked()
    }

    private suspend fun closeLocked() = withContext(cam) { mutex.withLock {
        closeSessionLocked()
        device?.close()
        device = null
        _status.value = Status.Closed
    } }

    fun release() {
        scope.cancel()
        session?.close()
        device?.close()
        thread.quitSafely()
    }

    /**
     * Luma of the newest zero-shutter-lag frame, downscaled by [step] (code scanning). Null when the ring is not
     * running.
     */
    fun latestLuma(step: Int): Triple<ByteArray, Int, Int>? = synchronized(zslRing) {
        val img = zslRing.lastOrNull() ?: return null
        val p = img.planes[0]
        val buf = p.buffer
        val w = img.width / step
        val h = img.height / step
        val out = ByteArray(w * h)
        for (y in 0 until h) {
            val row = y * step * p.rowStride
            for (x in 0 until w) out[y * w + x] = buf.get(row + x * step * p.pixelStride)
        }
        Triple(out, w, h)
    }

    private fun startZslLocked(reader: ImageReader) {
        zslActive = true
        reader.setOnImageAvailableListener({ r ->
            val img = try {
                r.acquireNextImage()
            } catch (_: IllegalStateException) {
                null
            } ?: return@setOnImageAvailableListener
            if (burstRouter?.invoke(img) == true) return@setOnImageAvailableListener
            synchronized(zslRing) {
                zslRing.addLast(img)
                while (zslRing.size > ZSL_FRAMES) zslRing.removeFirst().close()
            }
        }, handler)
    }

    private fun stopZslLocked() {
        if (!zslActive) return
        zslActive = false
        yuvReader?.setOnImageAvailableListener(null, null)
        synchronized(zslRing) {
            zslRing.forEach { it.close() }
            zslRing.clear()
        }
        zslResults.clear()
    }

    private fun closeSessionLocked() {
        try {
            session?.stopRepeating()
        } catch (_: Exception) {
        }
        stopZslLocked()
        session?.close()
        session = null
        spec = null
        recording = false
        jpegReader?.close(); jpegReader = null
        rawReader?.close(); rawReader = null
        yuvReader?.close(); yuvReader = null
        analysisReader?.close(); analysisReader = null
        _histogram.value = null
        _aids.value = null
    }

    @SuppressLint("MissingPermission")
    private suspend fun openDevice(id: String): CameraDevice = suspendCancellableCoroutine { cont ->
        manager.openCamera(id, executor, object : CameraDevice.StateCallback() {
            override fun onOpened(camera: CameraDevice) {
                if (cont.isActive) cont.resume(camera) else camera.close()
            }

            override fun onDisconnected(camera: CameraDevice) {
                camera.close()
                if (cont.isActive) {
                    cont.resumeWithException(CameraAccessException(CameraAccessException.CAMERA_DISCONNECTED))
                } else {
                    onDeviceLost(camera, "camera ${camera.id} disconnected")
                }
            }

            override fun onError(camera: CameraDevice, error: Int) {
                camera.close()
                if (cont.isActive) {
                    cont.resumeWithException(CameraAccessException(CameraAccessException.CAMERA_ERROR, "error $error"))
                } else {
                    onDeviceLost(camera, "camera ${camera.id} error $error")
                }
            }
        })
    }

    private fun onDeviceLost(camera: CameraDevice, why: String) {
        Log.e(TAG, why)
        if (device === camera) {
            device = null
            session = null
            _status.value = Status.Error(why)
        }
    }

    private suspend fun createSession(
        dev: CameraDevice,
        spec: SessionSpec,
        outputs: List<OutputConfiguration>,
        params: CaptureRequest,
    ): CameraCaptureSession = suspendCancellableCoroutine { cont ->
        val type = if (spec.kind == SessionSpec.Kind.HIGH_SPEED) {
            SessionConfiguration.SESSION_HIGH_SPEED
        } else {
            SessionConfiguration.SESSION_REGULAR
        }
        val config = SessionConfiguration(type, outputs, executor, object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(s: CameraCaptureSession) {
                if (cont.isActive) cont.resume(s) else s.close()
            }

            override fun onConfigureFailed(s: CameraCaptureSession) {
                if (cont.isActive) cont.resumeWithException(IllegalStateException("session configuration failed for $spec"))
            }
        })
        config.sessionParameters = params
        dev.createCaptureSession(config)
    }

    // ---------------------------------------------------------------------------------------------------------
    // repeating request and controls

    fun setControls(newControls: Controls) {
        controls = newControls
        handler.post { synchronizedRepeating() }
    }

    fun currentControls(): Controls = controls

    /** Adds or removes the recorder surface from the repeating request. */
    suspend fun setRecording(on: Boolean) = mutex.withLock {
        recording = on
        startRepeatingLocked()
    }

    private fun synchronizedRepeating() {
        if (mutex.tryLock()) {
            try {
                startRepeatingLocked()
            } finally {
                mutex.unlock()
            }
        } else {
            // a configure/capture is running; it re-issues the repeating request with the latest controls
            handler.postDelayed({ synchronizedRepeating() }, 30)
        }
    }

    /** Autofocus mode/state, lens position (diopters: 0 = infinity) and whether it moves, for the logs. */
    fun focusInfo(r: CaptureResult): String {
        val afStates = arrayOf("inactive", "scan", "focused", "active-scan", "locked", "not-focused-locked", "unfocused")
        val afModes = arrayOf("off", "auto", "macro", "video", "picture", "edof")
        val st = r[CaptureResult.CONTROL_AF_STATE]
        val mode = r[CaptureResult.CONTROL_AF_MODE]
        return "af ${mode?.let { afModes.getOrNull(it) } ?: mode}/${st?.let { afStates.getOrNull(it) } ?: st}, " +
            "focus %.2f D, lens %s".format(
                r[CaptureResult.LENS_FOCUS_DISTANCE] ?: -1f,
                if (r[CaptureResult.LENS_STATE] == CaptureResult.LENS_STATE_MOVING) "moving" else "still",
            )
    }

    private fun startRepeatingLocked() {
        val s = session ?: return
        val sp = spec ?: return
        val dev = device ?: return
        val preview = previewSurface ?: return
        try {
            val builder = dev.createCaptureRequest(templateFor(sp))
            builder.setTag(sessionGen)
            builder.addTarget(preview)
            // CamX high-speed (batched) sessions stall on requests without the video stream: always feed it there
            if (recording || feedRecord || sp.kind == SessionSpec.Kind.HIGH_SPEED) recordSurface?.let { builder.addTarget(it) }
            applyControls(builder, sp, controls, still = false)
            analysisReader?.let { builder.addTarget(it.surface) }
            val zslReader = yuvReader?.takeIf { controls.zsl && !recording }
            if (zslReader != null) {
                builder.addTarget(zslReader.surface)
                // the ring frames are the photo: still-quality processing at preview rate
                builder.set(CaptureRequest.NOISE_REDUCTION_MODE, CameraMetadata.NOISE_REDUCTION_MODE_HIGH_QUALITY)
                builder.set(CaptureRequest.EDGE_MODE, CameraMetadata.EDGE_MODE_HIGH_QUALITY)
                if (!zslActive) startZslLocked(zslReader)
            } else if (zslActive) {
                stopZslLocked()
            }
            if (s is CameraConstrainedHighSpeedCaptureSession) {
                s.setRepeatingBurst(s.createHighSpeedRequestList(builder.build()), resultCallback, handler)
            } else if (zslReader != null && zslHalfRate) {
                // bright scenes run at 30 fps: the ring takes every other frame (the full-size stream costs ISP
                // power; a 12-frame burst still spans well under a second)
                val withRing = builder.build()
                builder.removeTarget(zslReader.surface)
                s.setRepeatingBurst(listOf(withRing, builder.build()), resultCallback, handler)
            } else {
                s.setRepeatingRequest(builder.build(), resultCallback, handler)
            }
        } catch (e: Exception) {
            Log.e(TAG, "repeating request failed", e)
        }
    }

    private fun templateFor(sp: SessionSpec): Int = when (sp.kind) {
        SessionSpec.Kind.PHOTO -> CameraDevice.TEMPLATE_PREVIEW
        SessionSpec.Kind.VIDEO, SessionSpec.Kind.HIGH_SPEED -> CameraDevice.TEMPLATE_RECORD
    }

    private fun applySessionKeys(b: CaptureRequest.Builder, sp: SessionSpec) {
        b.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, flashFps ?: sp.fps)
        b.set(
            CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
            if (controls.stabilization && sp.kind == SessionSpec.Kind.VIDEO) {
                CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_ON
            } else {
                CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_OFF
            },
        )
        b.setVendor(VendorKeys.IS_MOT_CAMERA, 1.toByte())
        if (sp.qcfa) b.setVendor(VendorKeys.SESSION_MODE, VendorKeys.SESSION_MODE_QCFA)
    }

    private fun applyControls(b: CaptureRequest.Builder, sp: SessionSpec, c: Controls, still: Boolean) {
        val info = catalog.byId(sp.cameraId)
        val video = sp.kind != SessionSpec.Kind.PHOTO
        applySessionKeys(b, sp)
        b.set(CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO)
        // Qualcomm's ISO/exposure priority is sticky: once Night used it in this session, every request must
        // put it back to auto, or the preview stays at the night exposure (4 fps)
        if (priorityUsed) {
            b.setVendor(VendorKeys.ISO_EXP_SELECT, VendorKeys.PRIORITY_ISO)
            b.setVendor(VendorKeys.ISO_EXP_VALUE, 0L)
        }
        if (sp.macro) b.setVendor(VendorKeys.IS_MACRO_MODE, 1.toByte())
        if (info != null) b.set(CaptureRequest.CONTROL_ZOOM_RATIO, c.zoom.coerceIn(info.zoomRange.lower, info.zoomRange.upper))
        if (c.faceDetect && info?.faceDetect == true) {
            b.set(CaptureRequest.STATISTICS_FACE_DETECT_MODE, CameraMetadata.STATISTICS_FACE_DETECT_MODE_SIMPLE)
        }

        val pro = c.pro
        // focus
        when {
            info == null || !info.hasAutoFocus -> b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_OFF)
            pro?.focusDiopters != null -> {
                b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_OFF)
                b.set(CaptureRequest.LENS_FOCUS_DISTANCE, pro.focusDiopters)
            }
            c.meteringRegion != null -> b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_AUTO)
            video -> b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
            else -> b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE)
        }
        c.meteringRegion?.let {
            b.set(CaptureRequest.CONTROL_AF_REGIONS, arrayOf(it))
            b.set(CaptureRequest.CONTROL_AE_REGIONS, arrayOf(it))
        }

        // exposure and flash
        val manualExposure = pro != null && (pro.iso != null || pro.exposureNs != null)
        if (manualExposure) {
            val last = lastResult
            val iso = pro.iso ?: last?.get(CaptureResult.SENSOR_SENSITIVITY) ?: 100
            val exp = pro.exposureNs ?: last?.get(CaptureResult.SENSOR_EXPOSURE_TIME) ?: 10_000_000L
            b.set(CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_OFF)
            b.set(CaptureRequest.SENSOR_SENSITIVITY, iso)
            b.set(CaptureRequest.SENSOR_EXPOSURE_TIME, exp)
            b.set(CaptureRequest.SENSOR_FRAME_DURATION, max(exp, 1_000_000_000L / sp.fps.upper))
        } else {
            b.set(
                CaptureRequest.CONTROL_AE_MODE,
                when (c.flash) {
                    FlashMode.AUTO -> CameraMetadata.CONTROL_AE_MODE_ON_AUTO_FLASH
                    FlashMode.ON -> CameraMetadata.CONTROL_AE_MODE_ON_ALWAYS_FLASH
                    else -> CameraMetadata.CONTROL_AE_MODE_ON
                },
            )
            b.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, (pro?.evSteps ?: c.evSteps))
        }
        b.set(
            CaptureRequest.FLASH_MODE,
            if (c.flash == FlashMode.TORCH) CameraMetadata.FLASH_MODE_TORCH else CameraMetadata.FLASH_MODE_OFF,
        )

        // white balance
        when (pro?.whiteBalance ?: WhiteBalance.AUTO) {
            WhiteBalance.AUTO -> b.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_AUTO)
            WhiteBalance.DAYLIGHT -> b.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_DAYLIGHT)
            WhiteBalance.CLOUDY -> b.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_CLOUDY_DAYLIGHT)
            WhiteBalance.FLUORESCENT -> b.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_FLUORESCENT)
            WhiteBalance.INCANDESCENT -> b.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_INCANDESCENT)
            WhiteBalance.MANUAL -> {
                b.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_OFF)
                b.setVendor(VendorKeys.MANUAL_WB_MODE, 1)
                b.setVendor(VendorKeys.MANUAL_WB_CCT, pro!!.kelvin)
            }
        }

        if (still) {
            b.set(CaptureRequest.NOISE_REDUCTION_MODE, CameraMetadata.NOISE_REDUCTION_MODE_HIGH_QUALITY)
            b.set(CaptureRequest.EDGE_MODE, CameraMetadata.EDGE_MODE_HIGH_QUALITY)
            // 108 MP at 95 makes ~65 MB files; 90 keeps detail at about half the size
            b.set(CaptureRequest.JPEG_QUALITY, (if (sp.qcfa) 90 else 95).toByte())
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // focus

    /** Tap to focus/meter at [region]; stays locked on it until [clearFocusRegion]. */
    suspend fun focusOn(region: MeteringRectangle) = mutex.withLock {
        controls = controls.copy(meteringRegion = region)
        val s = session ?: return@withLock
        val sp = spec ?: return@withLock
        val dev = device ?: return@withLock
        val preview = previewSurface ?: return@withLock
        if (s is CameraConstrainedHighSpeedCaptureSession) return@withLock
        try {
            startRepeatingLocked()
            val trigger = dev.createCaptureRequest(templateFor(sp)).apply {
                addTarget(preview)
                applyControls(this, sp, controls, still = false)
                set(CaptureRequest.CONTROL_AF_TRIGGER, CameraMetadata.CONTROL_AF_TRIGGER_START)
            }
            s.capture(trigger.build(), resultCallback, handler)
        } catch (e: Exception) {
            Log.w(TAG, "focus trigger failed", e)
        }
    }

    suspend fun clearFocusRegion() = mutex.withLock {
        controls = controls.copy(meteringRegion = null)
        val s = session ?: return@withLock
        val sp = spec ?: return@withLock
        val dev = device ?: return@withLock
        val preview = previewSurface ?: return@withLock
        try {
            if (s !is CameraConstrainedHighSpeedCaptureSession) {
                val cancel = dev.createCaptureRequest(templateFor(sp)).apply {
                    addTarget(preview)
                    applyControls(this, sp, controls, still = false)
                    set(CaptureRequest.CONTROL_AF_TRIGGER, CameraMetadata.CONTROL_AF_TRIGGER_CANCEL)
                }
                s.capture(cancel.build(), resultCallback, handler)
            }
            startRepeatingLocked()
        } catch (e: Exception) {
            Log.w(TAG, "focus cancel failed", e)
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // still capture

    /**
     * The screen has just lit up as the front camera's flash: waits until the exposure and the white balance have
     * settled on its light, and drops the zero-shutter-lag frames from before that. In the dark the preview runs at
     * 10 fps and the AE takes 2 s, so it settles at a higher rate, which stays for the picture (shorter exposures,
     * too) until [endScreenFlash].
     */
    suspend fun settleOnScreenFlash() {
        val info = catalog.byId((spec ?: return).cameraId) ?: return
        fun now() = if (info.timestampBoottime) android.os.SystemClock.elapsedRealtimeNanos() else System.nanoTime()
        val start = now()
        flashFps = info.fpsRanges.filter { it.upper == 30 && it.lower in 20..29 }.minByOrNull { it.lower }
        handler.post { synchronizedRepeating() }
        // the white frame has to be drawn, the backlight to come up and the new rate to get through the pipeline
        val longest = flashFps?.let { 1_050_000_000L / it.lower } ?: Long.MAX_VALUE
        var seen = 0L
        var steadyFrom = 0L
        var steady = 0
        var last = 0.0
        val trace = StringBuilder()
        val ok = withTimeoutOrNull(SCREEN_FLASH_TIMEOUT_MS) {
            while (steady < SCREEN_FLASH_STEADY) {
                kotlinx.coroutines.delay(8)
                val r = lastResult ?: continue
                val ts = r[CaptureResult.SENSOR_TIMESTAMP] ?: continue
                if (ts <= seen) continue
                seen = ts
                val exposure = r[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0L
                val gain = (r[CaptureResult.SENSOR_SENSITIVITY] ?: 0) * (exposure / 1e9)
                val settled = r[CaptureResult.CONTROL_AE_STATE] != CaptureResult.CONTROL_AE_STATE_SEARCHING &&
                    r[CaptureResult.CONTROL_AWB_STATE] != CaptureResult.CONTROL_AWB_STATE_SEARCHING
                trace.append(" ${gain.toInt()}${if (settled) "" else "s"}")
                if (ts - start >= SCREEN_FLASH_RISE_NS && (exposure <= longest || controls.pro != null) && settled &&
                    gain > 0 && kotlin.math.abs(gain / last - 1) < 0.03
                ) {
                    if (steady++ == 0) steadyFrom = ts
                } else {
                    steady = 0
                }
                last = gain
            }
        } != null
        val keepFrom = if (ok) steadyFrom else seen
        synchronized(zslRing) {
            while (zslRing.isNotEmpty() && zslRing.first().timestamp < keepFrom) zslRing.removeFirst().close()
        }
        Log.i(TAG, "screen flash: ${if (ok) "settled" else "TIMED OUT"} after ${(now() - start) / 1_000_000} ms (iso*s):$trace")
    }

    fun endScreenFlash() {
        if (flashFps == null) return
        flashFps = null
        handler.post { synchronizedRepeating() }
    }

    /**
     * Captures [frames] full-size YUV frames with exposure and white balance locked and hands each to [sink] on the
     * camera thread (the image is closed right after). Returns the first frame's result, or null when a burst does
     * not apply here (no burst stream, or the flash fires: forced on, or auto when the AE asks): then use
     * [takePicture].
     */
    suspend fun captureBurst(
        frames: Int,
        nrMode: Int? = null,
        edgeMode: Int? = null,
        /** Development: another EDGE_MODE for the odd frames (an A/B test within one burst: same focus and scene). */
        edgeModeOdd: Int? = null,
        /** The lens position (diopters) for frame k, autofocus off; null leaves focus to the autofocus. */
        lensDiopters: ((Int) -> Float)? = null,
        burstTemplate: Int? = null,
        manual: ManualExposure? = null,
        exposurePriorityNs: Long? = null,
        sink: (Image) -> Unit,
    ): TotalCaptureResult? = mutex.withLock {
        val s = session ?: return@withLock null
        val sp = spec ?: return@withLock null
        val dev = device ?: return@withLock null
        val reader = yuvReader ?: return@withLock null
        val c = controls
        // the flash path takes over when the flash is forced on, or on auto when the AE asks for it
        if (c.pro == null && when (c.flash) {
                FlashMode.ON -> true
                FlashMode.AUTO -> lastResult?.get(CaptureResult.CONTROL_AE_STATE) ==
                    CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED
                else -> false
            }
        ) {
            return@withLock null
        }

        if (zslActive && manual == null && exposurePriorityNs == null) {
            // zero shutter lag: the newest frames, taken up to the moment of the press (right after the camera
            // opened, wait for the ring to fill), newest first like a burst after the press: the frames nearest
            // the press come first (the merge's reference candidates)
            val deadline = android.os.SystemClock.elapsedRealtime() + 3_000L
            while (synchronized(zslRing) { zslRing.size } < frames && android.os.SystemClock.elapsedRealtime() < deadline) {
                kotlinx.coroutines.delay(15)
            }
            val taken = synchronized(zslRing) {
                val n = minOf(frames, zslRing.size)
                List(n) { zslRing.removeLast() }
            }
            if (taken.isEmpty()) return@withLock null
            val newest = taken.first().timestamp
            Log.i(TAG, "zsl: ${taken.size} frames, newest ${(android.os.SystemClock.elapsedRealtimeNanos() - newest) / 1_000_000} ms old")
            taken.forEach { img -> img.use { sink(it) } }
            return@withLock zslResults[newest] ?: lastResult
        }

        // with the zero-shutter-lag ring running, the preview keeps streaming into the same reader: the burst's own
        // frames are picked out by sensor timestamp (onCaptureStarted comes before the image) and the rest stay in
        // the ring
        val viaRing = zslActive
        if (!viaRing) drain(reader)
        val deliveredTs = java.util.Collections.synchronizedList(mutableListOf<Long>())
        val timing = java.util.concurrent.ConcurrentHashMap<Long, LongArray>()
        burstTs = deliveredTs
        burstTiming = timing
        // a camera on CLOCK_MONOTONIC: move its timestamps to the gyroscope's CLOCK_BOOTTIME
        burstClockOffset = if (catalog.byId(sp.cameraId)?.timestampBoottime == false) {
            android.os.SystemClock.elapsedRealtimeNanos() - System.nanoTime()
        } else {
            0L
        }
        val delivered = java.util.concurrent.atomic.AtomicInteger(0)
        val failed = java.util.concurrent.atomic.AtomicInteger(0)
        val done = CompletableDeferred<Unit>()
        fun checkDone() {
            if (delivered.get() + failed.get() >= frames) done.complete(Unit)
        }
        val t0 = android.os.SystemClock.elapsedRealtimeNanos()
        val stamps = StringBuilder()
        val isoByTs = java.util.concurrent.ConcurrentHashMap<Long, String>()
        val wanted = java.util.concurrent.ConcurrentHashMap<Long, Boolean>()
        fun take(img: Image) {
            img.use {
                if (delivered.get() < frames) {
                    stamps.append(" ${(it.timestamp - t0) / 1_000_000}/${(android.os.SystemClock.elapsedRealtimeNanos() - t0) / 1_000_000}")
                    isoByTs[it.timestamp]?.let { iso -> stamps.append("@$iso") }
                    deliveredTs.add(it.timestamp)
                    sink(it)
                    delivered.incrementAndGet()
                }
            }
            checkDone()
        }
        if (viaRing) {
            burstRouter = { img -> if (wanted.remove(img.timestamp) != null) true.also { take(img) } else false }
        } else {
            reader.setOnImageAvailableListener({ r -> r.acquireNextImage()?.let { take(it) } }, handler)
        }
        val first = CompletableDeferred<TotalCaptureResult>()
        val requests = List(frames) { k ->
            dev.createCaptureRequest(burstTemplate ?: CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
                addTarget(reader.surface)
                previewSurface?.let { addTarget(it) }
                applyControls(this, sp, c, still = true)
                // no flash planning in burst frames: with an auto-flash AE mode the HAL exposes still frames
                // for a flash snapshot (much darker) and may blink the LED
                if (c.pro == null) set(CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_ON)
                set(CaptureRequest.FLASH_MODE, CameraMetadata.FLASH_MODE_OFF)
                set(CaptureRequest.CONTROL_AE_LOCK, true)
                set(CaptureRequest.CONTROL_AWB_LOCK, true)
                if (exposurePriorityNs != null) {
                    setVendor(VendorKeys.ISO_EXP_SELECT, VendorKeys.PRIORITY_EXPOSURE)
                    setVendor(VendorKeys.ISO_EXP_VALUE, exposurePriorityNs)
                    if (get(CaptureRequest.CONTROL_AF_MODE) != CameraMetadata.CONTROL_AF_MODE_OFF) {
                        set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_AUTO)
                    }
                }
                if (manual != null) {
                    set(CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_OFF)
                    set(CaptureRequest.SENSOR_SENSITIVITY, manual.iso)
                    set(CaptureRequest.SENSOR_EXPOSURE_TIME, manual.exposureNs)
                    set(CaptureRequest.SENSOR_FRAME_DURATION, manual.exposureNs)
                    // hold the lens where it is: no focus hunting in the dark during the burst
                    if (get(CaptureRequest.CONTROL_AF_MODE) != CameraMetadata.CONTROL_AF_MODE_OFF) {
                        set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_AUTO)
                    }
                }
                nrMode?.let { set(CaptureRequest.NOISE_REDUCTION_MODE, it) }
                (if (k % 2 == 1 && edgeModeOdd != null) edgeModeOdd else edgeMode)?.let { set(CaptureRequest.EDGE_MODE, it) }
                lensDiopters?.let {
                    set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_OFF)
                    set(CaptureRequest.LENS_FOCUS_DISTANCE, it(k))
                }
            }.build()
        }
        s.captureBurst(requests, object : CameraCaptureSession.CaptureCallback() {
            override fun onCaptureStarted(cs: CameraCaptureSession, r: CaptureRequest, timestamp: Long, frameNumber: Long) {
                wanted[timestamp] = true
            }

            private var completed = 0

            override fun onCaptureCompleted(cs: CameraCaptureSession, r: CaptureRequest, tr: TotalCaptureResult) {
                first.complete(tr)
                if (++completed == 1 || completed == frames) Log.i(TAG, "burst frame $completed: ${focusInfo(tr)}")
                tr[CaptureResult.SENSOR_TIMESTAMP]?.let {
                    timing[it] = longArrayOf(
                        tr[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0L, tr[CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW] ?: 0L,
                        java.lang.Float.floatToIntBits(tr[CaptureResult.LENS_FOCUS_DISTANCE] ?: -1f).toLong(),
                        if (tr[CaptureResult.LENS_STATE] == CaptureResult.LENS_STATE_MOVING) 1L else 0L,
                    )
                    isoByTs[it] = "iso${tr[CaptureResult.SENSOR_SENSITIVITY]}/${(tr[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0) / 1_000_000}ms" +
                        (if (edgeModeOdd != null) "/e${tr[CaptureResult.EDGE_MODE]}" else "")
                }
            }

            override fun onCaptureFailed(cs: CameraCaptureSession, r: CaptureRequest, f: CaptureFailure) {
                Log.w(TAG, "burst frame failed, reason ${f.reason}")
                failed.incrementAndGet()
                checkDone()
            }
        }, handler)
        try {
            val frameMs = (manual?.exposureNs ?: exposurePriorityNs ?: 0L) / 1_000_000L
            withTimeout(4_000L + frames * (400L + frameMs)) { done.await() }
            Log.i(TAG, "burst frames (sensor ms / arrival ms):$stamps")
            if (delivered.get() == 0) error("burst delivered no frames")
            withTimeout(2_000L) { first.await() }
        } finally {
            if (viaRing) burstRouter = null else reader.setOnImageAvailableListener(null, null)
            // the night preview (exposure priority) ends with the burst
            if (exposurePriorityNs != null) startRepeatingLocked()
        }
    }

    /**
     * Night: switches the preview to exposure-time priority at [exposureNs] and waits until the AE has settled on a
     * gain for it (the viewfinder brightens). Returns the settled ISO, or null when the HAL does not honour it.
     *
     * With [focusScan], when the continuous autofocus has not found focus (in the dark it gives up and parks the lens
     * near 0.4 D) and no point was tapped, a focus scan runs at the same time, and the lens stays where it ends for
     * the burst (AF_MODE_AUTO without a new trigger).
     */
    suspend fun settleExposurePriority(
        exposureNs: Long,
        focusScan: Boolean = false,
        /** Hold the lens here (diopters, autofocus off), e.g. where [focusScan]'s replacement found focus. */
        lensDiopters: Float? = null,
        timeoutMs: Long = 3_000L,
        focusTimeoutMs: Long = 4_000L,
    ): Int? = mutex.withLock {
        val s = session ?: return@withLock null
        val sp = spec ?: return@withLock null
        val dev = device ?: return@withLock null
        val preview = previewSurface ?: return@withLock null
        if (s is CameraConstrainedHighSpeedCaptureSession) return@withLock null
        priorityUsed = true
        val c = controls
        val before = lastResult
        val scan = focusScan && lensDiopters == null && c.meteringRegion == null && c.pro?.focusDiopters == null &&
            before?.get(CaptureResult.CONTROL_AF_MODE) == CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE &&
            before.get(CaptureResult.CONTROL_AF_STATE) != CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED
        val done = CompletableDeferred<Int>()
        val focused = CompletableDeferred<Int>()
        var matching = 0
        var lastIso = 0
        var lastAf = -1
        val t0 = android.os.SystemClock.elapsedRealtime()
        val afLog = StringBuilder()
        val watcher = object : CameraCaptureSession.CaptureCallback() {
            override fun onCaptureCompleted(cs: CameraCaptureSession, r: CaptureRequest, tr: TotalCaptureResult) {
                resultCallback.onCaptureCompleted(cs, r, tr)
                val exp = tr[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0L
                val iso = tr[CaptureResult.SENSOR_SENSITIVITY] ?: 0
                // settled: the exposure is the requested one and the gain stopped moving for 2 frames
                if (abs(exp - exposureNs) <= exposureNs / 20 && iso > 0 && abs(iso - lastIso) <= lastIso / 20) {
                    if (++matching >= 2) done.complete(iso)
                } else {
                    matching = 0
                }
                lastIso = iso
                if (scan) {
                    val af = tr[CaptureResult.CONTROL_AF_STATE] ?: -1
                    if (af != lastAf) {
                        afLog.append(" +${android.os.SystemClock.elapsedRealtime() - t0}ms ${focusInfo(tr)}/${exp / 1_000_000}ms;")
                        lastAf = af
                    }
                    if (tr.request.get(CaptureRequest.CONTROL_AF_MODE) == CameraMetadata.CONTROL_AF_MODE_AUTO &&
                        (af == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED || af == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED)
                    ) {
                        focused.complete(af)
                    }
                }
            }
        }
        try {
            val builder = dev.createCaptureRequest(templateFor(sp)).apply {
                addTarget(preview)
                applyControls(this, sp, c, still = false)
                setVendor(VendorKeys.ISO_EXP_SELECT, VendorKeys.PRIORITY_EXPOSURE)
                setVendor(VendorKeys.ISO_EXP_VALUE, exposureNs)
                if (scan) set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_AUTO)
                if (lensDiopters != null) {
                    set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_OFF)
                    set(CaptureRequest.LENS_FOCUS_DISTANCE, lensDiopters)
                }
            }
            s.setRepeatingRequest(builder.build(), watcher, handler)
            if (scan) {
                builder.set(CaptureRequest.CONTROL_AF_TRIGGER, CameraMetadata.CONTROL_AF_TRIGGER_START)
                s.capture(builder.build(), watcher, handler)
            }
            withTimeoutOrNull(timeoutMs) { done.await() }.also {
                Log.i(TAG, "exposure priority ${exposureNs / 1_000_000} ms: ${it?.let { iso -> "settled at iso $iso" } ?: "not honoured"}" +
                    " after ${android.os.SystemClock.elapsedRealtime() - t0} ms")
                if (it == null) startRepeatingLocked()
            }?.also {
                if (scan) {
                    val af = withTimeoutOrNull((focusTimeoutMs - (android.os.SystemClock.elapsedRealtime() - t0)).coerceAtLeast(1L)) { focused.await() }
                    Log.i(TAG, "night focus scan (was ${before?.let { focusInfo(it) }}): " +
                        "${if (af == null) "timed out" else "done"} after ${android.os.SystemClock.elapsedRealtime() - t0} ms:$afLog")
                }
            }
        } catch (e: Exception) {
            Log.w(TAG, "exposure priority failed", e)
            startRepeatingLocked()
            null
        }
    }

    suspend fun takePicture(
        jpegOrientation: Int,
        captureRaw: Boolean,
        location: android.location.Location? = null,
    ): StillResult = mutex.withLock {
        val s = session ?: error("no session")
        val sp = spec ?: error("no session")
        val dev = device ?: error("no device")
        val jpeg = jpegReader ?: error("no still stream in this mode")
        val raw = if (captureRaw) rawReader else null
        stillLocation = location
        val c = controls

        val flashNeeded = c.pro?.let { false } ?: when (c.flash) {
            FlashMode.ON -> true
            FlashMode.AUTO -> lastResult?.get(CaptureResult.CONTROL_AE_STATE) ==
                CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED
            else -> false
        }
        if (flashNeeded) runPrecaptureLocked(s, sp, dev)

        drain(jpeg)
        raw?.let { drain(it) }
        val jpegImage = CompletableDeferred<Image>()
        val rawImage = CompletableDeferred<Image>()
        jpeg.setOnImageAvailableListener({ r -> r.acquireNextImage()?.let { if (!jpegImage.complete(it)) it.close() } }, handler)
        raw?.setOnImageAvailableListener({ r -> r.acquireNextImage()?.let { if (!rawImage.complete(it)) it.close() } }, handler)
        val result = CompletableDeferred<TotalCaptureResult>()

        val request = dev.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
            addTarget(jpeg.surface)
            raw?.let { addTarget(it.surface) }
            // a full-resolution remosaic stalls the pipeline; the preview is not fed during it
            if (!sp.qcfa) previewSurface?.let { addTarget(it) }
            applyControls(this, sp, c, still = true)
            set(CaptureRequest.JPEG_ORIENTATION, jpegOrientation)
            location?.let { set(CaptureRequest.JPEG_GPS_LOCATION, it) }
            if (sp.qcfa) setVendor(VendorKeys.DO_REMOSAIC, 1.toByte())
        }
        s.capture(request.build(), object : CameraCaptureSession.CaptureCallback() {
            override fun onCaptureCompleted(cs: CameraCaptureSession, r: CaptureRequest, tr: TotalCaptureResult) {
                result.complete(tr)
            }

            override fun onCaptureFailed(cs: CameraCaptureSession, r: CaptureRequest, f: CaptureFailure) {
                result.completeExceptionally(IllegalStateException("capture failed, reason ${f.reason}"))
            }
        }, handler)

        try {
            val timeoutMs = if (sp.qcfa) 20_000L else 6_000L
            val total = withTimeout(timeoutMs) { result.await() }
            Log.i(TAG, "still: flash=${total[CaptureResult.FLASH_STATE]} ae=${total[CaptureResult.CONTROL_AE_STATE]} " +
                "iso=${total[CaptureResult.SENSOR_SENSITIVITY]} exp=${total[CaptureResult.SENSOR_EXPOSURE_TIME]}")
            val image = withTimeout(timeoutMs) { jpegImage.await() }
            val bytes = image.use { img ->
                val buf = img.planes[0].buffer
                ByteArray(buf.remaining()).also { buf.get(it) }
            }
            val dng = raw?.let {
                val rawImg = withTimeoutOrNull(timeoutMs) { rawImage.await() }
                rawImg?.use { ri -> writeDng(sp, total, ri, jpegOrientation) }
            }
            StillResult(bytes, dng, sp.stillSize ?: Size(0, 0), total)
        } finally {
            jpeg.setOnImageAvailableListener(null, null)
            raw?.setOnImageAvailableListener(null, null)
            if (flashNeeded) cancelPrecaptureLocked(s, sp, dev)
            if (sp.qcfa) startRepeatingLocked()
        }
    }

    private fun writeDng(sp: SessionSpec, result: TotalCaptureResult, image: Image, orientation: Int): ByteArray? =
        try {
            val chars = catalog.byId(sp.cameraId)?.chars ?: return null
            ByteArrayOutputStream(image.width * image.height * 2 + 65536).use { out ->
                DngCreator(chars, result).use { dng ->
                    stillLocation?.let { dng.setLocation(it) }
                    dng.setOrientation(exifOrientation(orientation))
                    dng.writeImage(out, image)
                }
                out.toByteArray()
            }
        } catch (e: Exception) {
            Log.e(TAG, "DNG failed", e)
            null
        }

    private fun exifOrientation(degrees: Int): Int = when (degrees) {
        90 -> androidx.exifinterface.media.ExifInterface.ORIENTATION_ROTATE_90
        180 -> androidx.exifinterface.media.ExifInterface.ORIENTATION_ROTATE_180
        270 -> androidx.exifinterface.media.ExifInterface.ORIENTATION_ROTATE_270
        else -> androidx.exifinterface.media.ExifInterface.ORIENTATION_NORMAL
    }

    private suspend fun runPrecaptureLocked(s: CameraCaptureSession, sp: SessionSpec, dev: CameraDevice) {
        val preview = previewSurface ?: return
        val done = CompletableDeferred<Unit>()
        var sawPrecapture = false
        var settled = 0
        val trace = StringBuilder()
        val watcher = object : CameraCaptureSession.CaptureCallback() {
            override fun onCaptureCompleted(cs: CameraCaptureSession, r: CaptureRequest, tr: TotalCaptureResult) {
                resultCallback.onCaptureCompleted(cs, r, tr)
                trace.append(" ae${tr[CaptureResult.CONTROL_AE_STATE]}/fl${tr[CaptureResult.FLASH_STATE]}/iso${tr[CaptureResult.SENSOR_SENSITIVITY]}")
                // done once the AE went through the pre-flash and then reports a settled state twice in a row
                // (CamX can flick out of PRECAPTURE for a frame while it is still metering)
                when (tr[CaptureResult.CONTROL_AE_STATE]) {
                    CaptureResult.CONTROL_AE_STATE_PRECAPTURE -> {
                        sawPrecapture = true
                        settled = 0
                    }
                    CaptureResult.CONTROL_AE_STATE_CONVERGED, CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED,
                    CaptureResult.CONTROL_AE_STATE_LOCKED,
                    -> if (sawPrecapture && ++settled >= 2) done.complete(Unit)
                }
            }
        }
        val builder = dev.createCaptureRequest(templateFor(sp)).apply {
            addTarget(preview)
            // keep the preview's frame-rate range: changing it here restarts the AE and skips the pre-flash
            applyControls(this, sp, controls, still = false)
        }
        s.setRepeatingRequest(builder.build(), watcher, handler)
        builder.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER, CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_START)
        s.capture(builder.build(), watcher, handler)
        val ok = withTimeoutOrNull(3000) { done.await() } != null
        Log.i(TAG, "precapture ${if (ok) "done" else "TIMED OUT"}:$trace")
    }

    private fun cancelPrecaptureLocked(s: CameraCaptureSession, sp: SessionSpec, dev: CameraDevice) {
        val preview = previewSurface ?: return
        try {
            val builder = dev.createCaptureRequest(templateFor(sp)).apply {
                addTarget(preview)
                applyControls(this, sp, controls, still = false)
                set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER, CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL)
            }
            s.capture(builder.build(), resultCallback, handler)
            startRepeatingLocked()
        } catch (e: Exception) {
            Log.w(TAG, "precapture cancel failed", e)
        }
    }

    private fun drain(reader: ImageReader) {
        while (true) {
            val img = try {
                reader.acquireNextImage()
            } catch (e: IllegalStateException) {
                null
            } ?: break
            img.close()
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // coordinates

    /**
     * Maps a tap in the (portrait, possibly mirrored) viewfinder to a metering rectangle in sensor
     * active-array coordinates. With CONTROL_ZOOM_RATIO the 3A regions already refer to the zoomed field of view,
     * so only the stream's aspect crop and the sensor rotation are applied here.
     */
    fun meteringRegionFor(
        cameraId: String,
        xNorm: Float,
        yNorm: Float,
        streamAspect: Float,
        front: Boolean,
        sizeFraction: Float = 0.15f,
    ): MeteringRectangle? {
        val info = catalog.byId(cameraId) ?: return null
        val active = info.activeArray
        val (sx, sy) = viewToSensor(info, xNorm, yNorm, front)
        val crop = streamCrop(active, streamAspect)
        val cx = crop.left + sx * crop.width()
        val cy = crop.top + sy * crop.height()
        val half = (sizeFraction * crop.width() / 2).roundToInt()
        val left = (cx - half).roundToInt().coerceIn(active.left, active.right - 2 * half)
        val top = (cy - half).roundToInt().coerceIn(active.top, active.bottom - 2 * half)
        return MeteringRectangle(left, top, 2 * half, 2 * half, MeteringRectangle.METERING_WEIGHT_MAX - 1)
    }

    /** A tap in the viewfinder in normalized stream coordinates (the sensor's orientation; the stream's aspect crop). */
    fun viewToStream(cameraId: String, xNorm: Float, yNorm: Float, front: Boolean): PointF? {
        val info = catalog.byId(cameraId) ?: return null
        val (sx, sy) = viewToSensor(info, xNorm, yNorm, front)
        return PointF(sx, sy)
    }

    /**
     * The faces of a capture result in normalized stream coordinates. With CONTROL_ZOOM_RATIO they are in the same
     * zoomed active-array system as the 3A regions.
     */
    fun facesInStream(cameraId: String, result: CaptureResult, streamAspect: Float): List<RectF> {
        val info = catalog.byId(cameraId) ?: return emptyList()
        val faces = result[CaptureResult.STATISTICS_FACES] ?: return emptyList()
        val crop = streamCrop(info.activeArray, streamAspect)
        val w = crop.width().toFloat()
        val h = crop.height().toFloat()
        return faces.filter { it.score >= Face.SCORE_MIN }.map {
            RectF((it.bounds.left - crop.left) / w, (it.bounds.top - crop.top) / h, (it.bounds.right - crop.left) / w, (it.bounds.bottom - crop.top) / h)
        }
    }

    // portrait view -> sensor (landscape) normalized coordinates
    private fun viewToSensor(info: CameraDeviceInfo, xNorm: Float, yNorm: Float, front: Boolean): Pair<Float, Float> = when {
        front -> (1f - yNorm) to (1f - xNorm)
        info.sensorOrientation == 270 -> (1f - yNorm) to xNorm
        else -> yNorm to (1f - xNorm)
    }

    // centered crop of the stream aspect inside the active array
    private fun streamCrop(active: Rect, streamAspect: Float): Rect {
        val activeAspect = active.width().toFloat() / active.height()
        return if (streamAspect > activeAspect) {
            val h = (active.width() / streamAspect).roundToInt()
            Rect(active.left, active.top + (active.height() - h) / 2, active.right, active.top + (active.height() + h) / 2)
        } else {
            val w = (active.height() * streamAspect).roundToInt()
            Rect(active.left + (active.width() - w) / 2, active.top, active.left + (active.width() + w) / 2, active.bottom)
        }
    }

    companion object {
        private const val TAG = "CameraEngine"

        /** Most frames a burst may hold (the YUV stream keeps this many buffers plus two). */
        const val MAX_BURST = 15

        /** Frames kept for zero shutter lag (Photo mode merges up to 12); leaves buffers for the camera. */
        const val ZSL_FRAMES = 12

        /** The front camera's flash (the screen): time for it to light up, equal frames that count as settled, and the limit. */
        const val SCREEN_FLASH_RISE_NS = 300_000_000L
        const val SCREEN_FLASH_STEADY = 3
        const val SCREEN_FLASH_TIMEOUT_MS = 2_500L
    }
}
