package org.xpeng.camera.ui

import android.Manifest
import android.app.Application
import android.content.ContentUris
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.ImageFormat
import android.graphics.PointF
import android.graphics.RectF
import org.xpeng.camera.camera.ManualExposure
import android.hardware.SensorManager
import android.hardware.SensorEventListener
import android.hardware.SensorEvent
import android.hardware.Sensor
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.CaptureResult
import android.media.MediaActionSound
import android.net.Uri
import android.os.SystemClock
import android.provider.MediaStore
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.OrientationEventListener
import android.view.Surface
import androidx.core.content.ContextCompat
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.xpeng.camera.R
import org.xpeng.camera.camera.CameraDeviceInfo
import org.xpeng.camera.camera.CameraEngine
import org.xpeng.camera.camera.Controls
import org.xpeng.camera.camera.LiveInfo
import org.xpeng.camera.camera.DebugProps
import org.xpeng.camera.camera.JpegTools
import org.xpeng.camera.camera.BurstMerger
import org.xpeng.camera.camera.Denoise
import org.xpeng.camera.camera.NnService
import org.xpeng.camera.camera.VideoStabilizer
import org.xpeng.camera.camera.Portrait
import org.xpeng.camera.camera.MediaSaver
import org.xpeng.camera.camera.SuperSlowMotion
import org.xpeng.camera.camera.TimeLapse
import org.xpeng.camera.camera.ProcessingQueue
import org.xpeng.camera.camera.SessionSpec
import org.xpeng.camera.camera.VideoRecorder
import org.xpeng.camera.data.AppSettings
import org.xpeng.camera.data.SettingsRepository
import org.xpeng.camera.data.TorchStrength
import org.xpeng.camera.model.HdrMode
import org.xpeng.camera.model.AspectRatio
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.model.Facing
import org.xpeng.camera.model.FlashMode
import org.xpeng.camera.model.Lens
import org.xpeng.camera.model.PhotoResolution
import org.xpeng.camera.model.ProSettings
import org.xpeng.camera.model.SlowMotionProfile
import org.xpeng.camera.model.TIMELAPSE_SPEEDS
import org.xpeng.camera.model.TimerMode
import org.xpeng.camera.model.VideoCodec
import org.xpeng.camera.model.VideoProfile
import org.xpeng.camera.model.VolumeKeyAction
import kotlin.math.abs
import kotlin.math.min

/** Limits of the camera used by Pro mode. */
data class ProCaps(
    val isoRange: Range<Int>,
    val exposureRange: Range<Long>,
    val minFocusDiopters: Float,
    val evRange: Range<Int>,
    val evStep: Float,
)

/** Recorded high-speed clip awaiting the user's slow-motion segment selection. */
data class PendingSlowMo(
    val file: java.io.File,
    val profile: SlowMotionProfile,
    val codec: VideoCodec,
    val durationMs: Long,
    val rotation: Int,
    val hasAudio: Boolean,
    val location: android.location.Location?,
    val npuAvailable: Boolean,
)

/** Live state of the blocking slow-motion processing dialog. */
data class SlowMoExportState(
    val profile: SlowMotionProfile,
    val npuAvailable: Boolean,
    val startedAtMs: Long,
    val progress: Float = 0f,
    val framesDone: Int = 0,
    val totalFrames: Int = 0,
    val stage: SuperSlowMotion.ExportStage = SuperSlowMotion.ExportStage.VIDEO,
    val cancelling: Boolean = false,
)

/** Recorded clip awaiting the user's time-lapse segment and speed selection. */
data class PendingTimeLapse(
    val file: java.io.File,
    val codec: VideoCodec,
    val durationMs: Long,
    val rotation: Int,
    val hasAudio: Boolean,
    val location: android.location.Location?,
    /** The speed the dialog starts with (the quick panel's). */
    val speed: Int,
    /** The video's height (its short side): the "1080p" of the popup's badge; 0 = unknown. */
    val videoHeight: Int = 0,
)

/** Live state of the blocking time-lapse processing dialog. */
data class TimeLapseExportState(
    val speed: Int,
    val startedAtMs: Long,
    val progress: Float = 0f,
    val framesDone: Int = 0,
    val totalFrames: Int = 0,
    val stage: SuperSlowMotion.ExportStage = SuperSlowMotion.ExportStage.VIDEO,
    val cancelling: Boolean = false,
)

data class UiState(
    val settingsLoaded: Boolean = false,
    /** The viewfinder enlarged to the video's field of view (gyro stabilization crops the stream: 1 / visible). */
    val viewfinderScale: Float = 1f,
    val settings: AppSettings = AppSettings(),
    val facing: Facing = Facing.BACK,
    val lens: Lens = Lens.MAIN,
    val zoom: Float = 1f,
    val zoomRange: ClosedFloatingPointRange<Float> = 1f..10f,
    val lenses: List<Lens> = emptyList(),
    val pro: ProSettings = ProSettings(),
    val proCaps: ProCaps? = null,
    /** Sensor-oriented (landscape) preview buffer size the viewfinder must use. */
    val previewSize: Size? = null,
    val cameraReady: Boolean = false,
    val busy: Boolean = false,
    val recording: Boolean = false,
    val recordingStartedAt: Long = 0L,
    val countdown: Int = 0,
    val thumbnail: Bitmap? = null,
    val lastUri: Uri? = null,
    val lastMime: String? = null,
    val message: String? = null,
    /** Normalized viewfinder position of the tap-to-focus point. */
    val focusPoint: Pair<Float, Float>? = null,
    val deviceOrientation: Int = 0,
    val showSettings: Boolean = false,
    val live: LiveInfo = LiveInfo(),
    val activeCameraId: String? = null,
    val ultraResActive: Boolean = false,
    /** Increments when a new session delivers its first frame. */
    val streamEpoch: Int = 0,
    /** Night capture in progress: share of the burst captured (0..1). */
    val nightProgress: Float? = null,
    /** The phone is not moving (gyroscope): Night mode may use longer exposures. */
    val steady: Boolean = false,
    /** Bursts captured and still being processed in the background. */
    val processing: Int = 0,
    /** Text of a QR code currently in view (Photo mode). */
    val code: String? = null,
    /** Camera torch strength levels org.xpeng.parts offers; null when that app is not there. */
    val torchLevels: List<Int>? = null,
    /** Recorded slow-motion clip awaiting range selection in the post-recording popup. */
    val pendingSlowMo: PendingSlowMo? = null,
    /** Active slow-motion export shown in a blocking modal progress dialog. */
    val slowMoExport: SlowMoExportState? = null,
    /** Recorded time-lapse clip awaiting range and speed selection in the post-recording popup. */
    val pendingTimeLapse: PendingTimeLapse? = null,
    /** Active time-lapse export shown in a blocking modal progress dialog. */
    val timeLapseExport: TimeLapseExportState? = null,
    /** The front camera's flash is on: the screen is white all over, as bright as it goes. */
    val screenFlash: Boolean = false,
) {
    val mode: CameraMode get() = settings.mode

    /** The flash choice of the camera in use; the front camera's own, its flash is the screen. */
    val flash: FlashMode get() = if (facing == Facing.FRONT) settings.frontFlash else settings.flash

    /** The front camera's torch: white controls around the picture, on a screen as bright as it goes. */
    val screenLight: Boolean
        get() = facing == Facing.FRONT && flash == FlashMode.TORCH && mode != CameraMode.NIGHT && !showSettings && !postRecordingDialog

    /** A post-recording popup (slow motion or time-lapse: selection or processing) covers the camera. */
    val postRecordingDialog: Boolean
        get() = pendingSlowMo != null || slowMoExport != null || pendingTimeLapse != null || timeLapseExport != null

    /** Zoom ratio shown in the lens bar (1x-equivalent FOV; physical ultrawide runs at 1x hardware zoom = 0.5x). */
    val displayZoom: Float
        get() = if (lens == Lens.ULTRAWIDE && zoomRange.start >= 1f) zoom * Lens.ULTRAWIDE.zoom else zoom
}

class CameraViewModel(app: Application) : AndroidViewModel(app) {
    private val ctx = app
    val engine = CameraEngine(app)
    private val torchTarget = MutableStateFlow<Int?>(null)
    private val recorder = VideoRecorder()
    private val repo = SettingsRepository(app)
    private val sound = MediaActionSound().apply {
        load(MediaActionSound.SHUTTER_CLICK)
        load(MediaActionSound.START_VIDEO_RECORDING)
        load(MediaActionSound.STOP_VIDEO_RECORDING)
    }

    private val _ui = MutableStateFlow(UiState())
    val ui: StateFlow<UiState> = _ui

    /** Set by CaptureActivity: another app asked for one photo or video (ACTION_IMAGE_CAPTURE / VIDEO_CAPTURE). */
    private var intentMode: CameraMode? = null
    private var startMode: CameraMode? = null
    /** The shutter was pressed in intent capture: the next saved photo or video is the result. */
    private var intentArmed = false
    private val _intentResult = MutableSharedFlow<Pair<Uri, String>>(extraBufferCapacity = 1)
    /** The photo (MIME_JPEG) or video (MIME_MP4) captured for the calling app. */
    val intentResult: SharedFlow<Pair<Uri, String>> = _intentResult

    /** Locks the camera to [mode] for an intent capture; the user's saved mode is left alone. */
    fun startIntentCapture(mode: CameraMode) {
        intentMode = mode
        if (_ui.value.settingsLoaded && _ui.value.mode != mode) {
            _ui.update { it.copy(settings = it.settings.copy(mode = mode)) }
            refreshLenses()
            requestConfigure()
        }
    }

    /** Starts in [mode] instead of the saved one; the user can change it as usual. */
    fun startIn(mode: CameraMode) {
        startMode = mode
    }

    private fun reportIntentResult(uri: Uri, mime: String) {
        if (intentMode != null && intentArmed) {
            intentArmed = false
            _intentResult.tryEmit(uri to mime)
        }
    }

    /** Modes allowed while an intent capture is active: the photo modes for a photo, plain video for a video. */
    private fun intentAllows(mode: CameraMode): Boolean {
        val want = intentMode ?: return true
        return if (want.isVideo) mode == CameraMode.VIDEO else !mode.isVideo
    }

    private var surface: Surface? = null
    private var surfaceSize: Size? = null
    private var resumed = false
    private var appliedSpec: SessionSpec? = null
    private var appliedRecordSurface: Surface? = null
    private val configureTrigger = MutableStateFlow(0L)
    private var focusResetJob: Job? = null
    private var countdownJob: Job? = null
    private var pendingVideo: MediaSaver.PendingVideo? = null
    private val location = org.xpeng.camera.camera.LocationTracker(app)

    private fun geotag() = if (_ui.value.settings.saveLocation) location.current() else null
    /** Slow motion: the high-speed scratch recording being written (saved after range selection). */
    private var slowMoScratchFile: java.io.File? = null
    private var slowMoScratchProfile: SlowMotionProfile? = null
    private var slowMoScratchLocation: android.location.Location? = null
    private var slowMoCancelFlag: java.util.concurrent.atomic.AtomicBoolean? = null
    /** The scratch recording is a time-lapse (else, with a scratch file, slow motion). */
    private var timeLapseScratch = false
    /** Watches the free space while recording (see [watchStorage]). */
    private var storageWatch: kotlinx.coroutines.Job? = null

    /**
     * Where slow-motion and time-lapse recordings wait for the popup. Not the cache: the system empties app caches
     * when storage runs low, also under a recording or an open popup, and the clip was gone.
     */
    private val scratchDir: java.io.File get() = java.io.File(ctx.noBackupFilesDir, "scratch").apply { mkdirs() }

    /** Free space for this app's recordings (app storage and the shared Movies folder are both on /data). */
    private fun freeBytes(): Long = runCatching { android.os.StatFs(ctx.filesDir.path).availableBytes }.getOrDefault(Long.MAX_VALUE)

    /**
     * Space a recording leaves free: room for the file's index and for the rest of the system, which misbehaves on a
     * full /data. 20 s of the recording's own rate, at least 200 MB.
     */
    private fun storageReserve(): Long = maxOf(200L shl 20, recorder.bytesPerSecond * 20)
    private var timeLapseCancelFlag: java.util.concurrent.atomic.AtomicBoolean? = null

    // gyroscope: "steady" after 1.5 s without rotation above 0.03 rad/s (a tripod, a table, a wall), on the rate
    // smoothed over ~40 ms (at 200 Hz single samples spike past it even on a table); the last 20 s of samples for
    // Night's hand-shake metering
    private val sensors = app.getSystemService(SensorManager::class.java)
    private var lastMotionAt = 0L
    private val gyroRing = org.xpeng.camera.camera.GyroRing()
    private val gyroSmooth = FloatArray(3)
    private var gyroLastTs = 0L
    private val gyroListener = object : SensorEventListener {
        override fun onSensorChanged(e: SensorEvent) {
            gyroRing.add(e.timestamp, e.values[0], e.values[1], e.values[2])
            val dt = if (gyroLastTs == 0L) 0.04 else ((e.timestamp - gyroLastTs) * 1e-9).coerceIn(0.0, 0.2)
            gyroLastTs = e.timestamp
            val a = (1.0 - kotlin.math.exp(-dt / 0.04)).toFloat()
            for (i in 0..2) gyroSmooth[i] += a * (e.values[i] - gyroSmooth[i])
            val w = kotlin.math.sqrt(gyroSmooth[0] * gyroSmooth[0] + gyroSmooth[1] * gyroSmooth[1] + gyroSmooth[2] * gyroSmooth[2])
            val now = SystemClock.elapsedRealtime()
            if (w > 0.03f) lastMotionAt = now
            val steady = now - lastMotionAt > 1500
            if (steady != _ui.value.steady) _ui.update { it.copy(steady = steady) }
        }

        override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
    }

    // level: the tilt of the screen against the horizon (degrees), null when the phone lies flat; its own flow so
    // only the overlay redraws at sensor rate
    private val _tilt = MutableStateFlow<Float?>(null)
    val tilt: StateFlow<Float?> = _tilt
    private val gravityListener = object : SensorEventListener {
        override fun onSensorChanged(e: SensorEvent) {
            val (gx, gy, gz) = Triple(e.values[0], e.values[1], e.values[2])
            val g = kotlin.math.sqrt(gx * gx + gy * gy + gz * gz)
            _tilt.value = if (g < 1f || abs(gz) > 0.85f * g) null else Math.toDegrees(kotlin.math.atan2(gx, gy).toDouble()).toFloat()
        }

        override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
    }

    // QR codes: every 0.4 s the newest zero-shutter-lag frame (luma, 1/4 size) goes through ZXing; the result stays
    // on screen while the code is in view (2.5 s after it was last seen)
    private var codeJob: Job? = null

    private fun startCodeScan() {
        codeJob?.cancel()
        codeJob = viewModelScope.launch(Dispatchers.Default) {
            val reader = com.google.zxing.qrcode.QRCodeReader()
            val hints = mapOf(com.google.zxing.DecodeHintType.TRY_HARDER to true)
            var lastSeen = 0L
            while (true) {
                delay(400)
                val st = _ui.value
                if (st.mode != CameraMode.PHOTO || !st.settings.scanCodes || st.busy || st.showSettings) {
                    if (st.code != null) _ui.update { it.copy(code = null) }
                    continue
                }
                val luma = engine.latestLuma(4) ?: continue
                val text = try {
                    val src = com.google.zxing.PlanarYUVLuminanceSource(luma.first, luma.second, luma.third, 0, 0, luma.second, luma.third, false)
                    reader.decode(com.google.zxing.BinaryBitmap(com.google.zxing.common.HybridBinarizer(src)), hints).text
                } catch (_: com.google.zxing.ReaderException) {
                    null
                } finally {
                    reader.reset()
                }
                val now = SystemClock.elapsedRealtime()
                if (text != null) {
                    lastSeen = now
                    if (text != st.code) _ui.update { it.copy(code = text) }
                } else if (st.code != null && now - lastSeen > 2_500) {
                    _ui.update { it.copy(code = null) }
                }
            }
        }
    }

    /** Opens a scanned link, or copies other text. Returns true when it opened something. */
    fun useCode(context: android.content.Context, text: String): Boolean {
        val uri = Uri.parse(text.trim())
        if (uri.scheme == "http" || uri.scheme == "https") {
            return try {
                context.startActivity(android.content.Intent(android.content.Intent.ACTION_VIEW, uri))
                true
            } catch (_: android.content.ActivityNotFoundException) {
                false
            }
        }
        context.getSystemService(android.content.ClipboardManager::class.java)
            ?.setPrimaryClip(android.content.ClipData.newPlainText("QR", text))
        _ui.update { it.copy(message = ctx.getString(R.string.code_copied)) }
        return false
    }

    private fun updateLevelSensor() {
        sensors?.unregisterListener(gravityListener)
        _tilt.value = null
        if (resumed && _ui.value.settings.level) {
            (sensors?.getDefaultSensor(Sensor.TYPE_GRAVITY) ?: sensors?.getDefaultSensor(Sensor.TYPE_ACCELEROMETER))?.let {
                sensors.registerListener(gravityListener, it, SensorManager.SENSOR_DELAY_UI)
            }
        }
    }

    private val orientationListener = object : OrientationEventListener(app) {
        override fun onOrientationChanged(o: Int) {
            if (o == ORIENTATION_UNKNOWN) return
            val current = _ui.value.deviceOrientation
            val d = abs(o - current)
            if (min(d, 360 - d) > 55) {
                val snapped = ((o + 45) / 90 * 90) % 360
                _ui.update { it.copy(deviceOrientation = snapped) }
            }
        }
    }

    init {
        ProcessingQueue.attach(app)
        // Clean up any orphaned slow-motion scratch files left behind if the app was killed mid-popup.
        viewModelScope.launch(Dispatchers.IO) {
            if (ProcessingQueue.processing.value == 0) {
                // (the cache: where they were before the scratch folder)
                for (dir in listOf(ctx.cacheDir, scratchDir)) {
                    dir.listFiles { _, name ->
                        (name.startsWith("slowmo-") || name.startsWith("superslow-") || name.startsWith("timelapse-")) &&
                            name.endsWith(".mp4")
                    }?.forEach { it.delete() }
                }
            }
        }
        // the encoder taken away by the system (8K: MediaProvider's thumbnail decoder needs the video hardware): end
        // the clip and make a new encoder (retried while the decoder holds the hardware)
        recorder.onEncoderLost = {
            viewModelScope.launch {
                if (_ui.value.recording) {
                    // what reached the file is kept; the user is told why the recording ended
                    stopRecordingInternal()
                    _ui.update { it.copy(message = ctx.getString(R.string.error_encoder_lost)) }
                }
                requestConfigure()
            }
        }
        // the file stopped taking samples (storage full): end the recording before more is lost
        recorder.onWriteFailed = {
            viewModelScope.launch {
                if (_ui.value.recording) {
                    stopRecordingInternal()
                    _ui.update { it.copy(message = ctx.getString(R.string.error_storage_stopped)) }
                }
            }
        }
        // capture results (camera thread): the calibration dump and the stabilizer, when there is one
        engine.resultTap = { r ->
            stabDump?.onResult(r)
            stabilizer?.onResult(r)
        }
        refreshTorchStrength()
        viewModelScope.launch {
            // read once: from then on the in-memory settings are the truth and the store only persists them
            // (waiting for the store's echo made every change lag ~1 s behind the tap)
            val s = repo.settings.first().let { s -> (intentMode ?: startMode)?.let { s.copy(mode = it) } ?: s }
            _ui.update { it.copy(settings = s, settingsLoaded = true) }
            torchTarget.value = s.cameraTorch
            refreshLenses()
            requestConfigure()
        }
        viewModelScope.launch {
            configureTrigger.collect { applyConfiguration() }
        }
        // the camera torch strength of the current mode, to org.xpeng.parts (latest value only)
        viewModelScope.launch(Dispatchers.IO) {
            torchTarget.filterNotNull().collect { TorchStrength.set(ctx.contentResolver, it) }
        }
        viewModelScope.launch {
            engine.status.collect { st ->
                _ui.update {
                    it.copy(
                        cameraReady = st is CameraEngine.Status.Ready,
                        message = if (st is CameraEngine.Status.Error) st.message else it.message,
                    )
                }
            }
        }
        viewModelScope.launch {
            engine.live.collect { live -> _ui.update { it.copy(live = live) } }
        }
        viewModelScope.launch {
            engine.streamEpoch.collect { e -> _ui.update { it.copy(streamEpoch = e) } }
        }
        viewModelScope.launch {
            ProcessingQueue.processing.collect { n -> _ui.update { it.copy(processing = n) } }
        }
        viewModelScope.launch {
            ProcessingQueue.saved.collect { saved ->
                if (saved.uri != null) {
                    updateThumbnail(saved.uri, saved.mime)
                    reportIntentResult(saved.uri, saved.mime)
                }
                else _ui.update { it.copy(message = ctx.getString(R.string.error_capture, saved.error ?: "")) }
            }
        }
        viewModelScope.launch(Dispatchers.IO) { loadLastCapture() }
    }

    // ---------------------------------------------------------------------------------------------------------
    // lifecycle and surface

    /** Development probe running (debug.xpcam.probe): the camera stays closed for it. */
    @Volatile private var probing = false

    /** Development: `debug.xpcam.stab_dump=1` logs frames, results and gyro while recording video ([StabDump]). */
    private var stabDumpWanted = false
    @Volatile private var stabDump: org.xpeng.camera.camera.StabDump? = null
    /** The session's gyro stabilizer (60 fps, 8K), between the camera's record stream and the encoder. */
    @Volatile private var stabilizer: VideoStabilizer? = null
    private var prepareRetries = 0
    private var stabWarmup: Job? = null
    /** The encoder surface the camera was last configured to feed directly (see applyConfiguration). */
    private var cameraFedEncoder: android.view.Surface? = null
    /** A new 8K clip whose thumbnail waits until no 8K encoder is alive (see loadDeferredThumbnail). */
    private var deferredThumbnail: Uri? = null
    private var recordingOrientation = 0
    /** debug.xpcam.stab* (read on resume) */
    private var stabProps: Map<String, String> = emptyMap()

    fun onResume() {
        resumed = true
        // the camera torch strength is phone-wide (another camera app may have used org.xpeng.parts meanwhile)
        if (_ui.value.settingsLoaded) {
            val torch = _ui.value.settings.cameraTorch
            viewModelScope.launch(Dispatchers.IO) { TorchStrength.set(ctx.contentResolver, torch) }
        }
        val props = DebugProps.read()
        val sp = props.filterKeys { it.startsWith("stab") }
        if (sp != stabProps) {
            stabProps = sp
            requestConfigure()
        }
        if ((props["stab_dump"] == "1") != stabDumpWanted) {
            stabDumpWanted = props["stab_dump"] == "1"
            requestConfigure()
        }
        val probe = props["probe"].orEmpty()
        if (probe.startsWith("depth") && !probing) {
            probing = true
            requestConfigure() // closes the camera
            viewModelScope.launch {
                kotlinx.coroutines.delay(1500)
                org.xpeng.camera.camera.DepthProbe.run(ctx, probe.substringAfter(':', "").toIntOrNull())
                probing = false
                requestConfigure()
            }
        }
        startCodeScan()
        if (_ui.value.settings.saveLocation) location.start()
        updateLevelSensor()
        orientationListener.enable()
        lastMotionAt = SystemClock.elapsedRealtime()
        sensors?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)?.let {
            sensors.registerListener(gyroListener, it, 5_000)
        }
        requestConfigure()
    }

    fun onPause() {
        resumed = false
        codeJob?.cancel()
        _ui.update { it.copy(code = null) }
        location.stop()
        orientationListener.disable()
        sensors?.unregisterListener(gyroListener)
        updateLevelSensor()
        cancelCountdown()
        requestConfigure()
    }

    fun onSurfaceAvailable(s: Surface, width: Int, height: Int) {
        surface = s
        surfaceSize = Size(width, height)
        requestConfigure()
    }

    fun onSurfaceDestroyed() {
        surface = null
        surfaceSize = null
        requestConfigure()
    }

    override fun onCleared() {
        syncDepthService(false)
        syncVfiService(false)
        _ui.value.pendingSlowMo?.file?.delete()
        _ui.value.pendingTimeLapse?.file?.delete()
        stopStabDump()
        orientationListener.disable()
        engine.release()
        closeStabilizer()
        recorder.releaseEncoder()
        sound.release()
    }

    private fun requestConfigure() {
        configureTrigger.value = configureTrigger.value + 1
    }

    /** Portrait mode holds the NPU depth service (warm, at this app's priority) while it is on screen. */
    private var holdsDepth = false
    private var depthMissingShown = false
    private var holdsVfi = false

    private fun syncVfiService(want: Boolean) {
        if (want == holdsVfi) return
        if (want) {
            holdsVfi = NnService.acquire(ctx, NnService.VFI)
        } else {
            NnService.release(NnService.VFI)
            holdsVfi = false
        }
    }

    private fun syncDepthService(want: Boolean) {
        if (!want) depthMissingShown = false
        if (want == holdsDepth) return
        if (want) {
            holdsDepth = NnService.acquire(ctx, NnService.DEPTH)
            if (!holdsDepth && !depthMissingShown) {
                depthMissingShown = true
                _ui.update { it.copy(message = ctx.getString(R.string.portrait_no_service)) }
            }
        } else {
            NnService.release(NnService.DEPTH)
            holdsDepth = false
        }
    }

    /** Runs serialized (StateFlow collector): the newest state wins, no configure is cancelled half-way. */
    private suspend fun applyConfiguration() {
        val st = _ui.value
        syncDepthService(resumed && st.settingsLoaded && st.mode == CameraMode.PORTRAIT)
        syncVfiService(
            resumed && st.settingsLoaded && st.mode == CameraMode.SLOW_MOTION &&
                (st.settings.slowMotion.factor > 1 || st.pendingSlowMo?.profile?.factor?.let { it > 1 } == true ||
                    st.slowMoExport?.profile?.factor?.let { it > 1 } == true),
        )
        val s = surface
        if (!resumed || s == null || !st.settingsLoaded || probing) {
            if (st.recording) stopRecordingInternal()
            if (appliedSpec != null || engine.status.value !is CameraEngine.Status.Closed) {
                engine.close()
                appliedSpec = null
            }
            closeStabilizer()
            recorder.releaseEncoder()
            cameraFedEncoder = null
            appliedRecordSurface = null
            loadDeferredThumbnail()
            return
        }
        val spec = desiredSpec(st) ?: run {
            _ui.update { it.copy(message = ctx.getString(R.string.error_no_camera)) }
            return
        }
        // switching cameras: start opening the new one now, in parallel with the surface resize and the encoder
        if (!st.recording) engine.prepareDevice(spec.cameraId)
        if (st.previewSize != spec.previewSize) {
            // the viewfinder resizes its buffers, then reports the surface again
            _ui.update { it.copy(previewSize = spec.previewSize) }
            return
        }
        if (surfaceSize != spec.previewSize) return
        val controls = buildControls(st, spec)
        if (st.recording && spec == appliedSpec) {
            engine.setControls(controls)
            return
        }
        var sameSession = spec == appliedSpec && engine.status.value is CameraEngine.Status.Ready
        // the session must stop using the old encoder surface before the recorder replaces it
        if (!sameSession && appliedRecordSurface != null && engine.hasSession) {
            engine.closeSession()
            appliedSpec = null
            appliedRecordSurface = null
        }
        // no session draws from the stabilizer now (a new one gets a new stabilizer: it holds the encoder's surface)
        if (!sameSession) closeStabilizer()
        val record = if (spec.recordSize != null) {
            val config = recorderConfig(spec, orientation = 0, audio = false)
            // The camera stays connected to a surface it streamed to until it builds its next session: the
            // stabilizer cannot draw into an encoder surface the camera fed directly (EGL_BAD_ALLOC; the clip was
            // then recorded unstabilized), so such an encoder is replaced.
            val fresh = spec.stabStream != null && cameraFedEncoder != null && stabilizer == null
            try {
                withContext(Dispatchers.Default) { recorder.prepare(config, fresh) }.also {
                    prepareRetries = 0
                    if (fresh) cameraFedEncoder = null
                }
            } catch (e: Exception) {
                // the video hardware may be busy for a while (another app's decoder): the viewfinder runs without
                // an encoder meanwhile, and preparing is retried
                Log.w(TAG, "recorder prepare failed (${e.message}), retry ${prepareRetries + 1}")
                if (prepareRetries < 60) {
                    prepareRetries++
                    viewModelScope.launch {
                        delay(1500)
                        requestConfigure()
                    }
                } else {
                    _ui.update { it.copy(message = ctx.getString(R.string.error_recorder, e.message ?: "")) }
                }
                // a session may still stream into the stabilizer or a lost encoder: rebuild it without them
                if (appliedRecordSurface != null && engine.hasSession) {
                    engine.closeSession()
                    appliedSpec = null
                    appliedRecordSurface = null
                    sameSession = false
                }
                closeStabilizer()
                null
            }
        } else {
            closeStabilizer()
            withContext(Dispatchers.Default) { recorder.releaseEncoder() }
            cameraFedEncoder = null
            null
        }
        loadDeferredThumbnail()
        // gyro stabilization: the camera feeds the stabilizer, which draws into the encoder (without it: the encoder)
        val stab = if (record != null && spec.stabStream != null) stabilizerFor(spec, record) else null
        val camRecord = stab?.inputSurface ?: record
        if (sameSession && camRecord == appliedRecordSurface) {
            engine.setControls(controls)
            return
        }
        if (st.recording) stopRecordingInternal()
        // debug.xpcam.stab_feed=1: the stabilizer runs without a recording (nothing is saved: the encoder is suspended)
        // Warm-up: the camera creates the stream's buffers as frames flow, and the GPU takes up to ~100 ms to import
        // each new 8K one: started cold, the first second or two of an 8K clip lost frames. So the stabilizer runs
        // for a moment first (nothing is saved: the encoder is suspended).
        stabWarmup?.cancel()
        engine.feedRecord = stab != null
        engine.configure(spec, s, camRecord, controls, recordToApp = stab != null)
        if (stab != null && stabProps["stab_feed"] != "1") {
            stabWarmup = viewModelScope.launch {
                delay(2500)
                engine.setFeedRecord(false)
            }
        }
        appliedSpec = spec.takeIf { engine.status.value is CameraEngine.Status.Ready }
        appliedRecordSurface = camRecord
        if (stab == null && record != null) cameraFedEncoder = record
        val vfScale = stab?.let { (1.0 / it.visible).toFloat() } ?: 1f
        if (_ui.value.viewfinderScale != vfScale) _ui.update { it.copy(viewfinderScale = vfScale) }
        val info = engine.catalog.byId(spec.cameraId)
        val range = info?.let { i -> i.zoomRange.lower..i.zoomRange.upper } ?: 1f..1f
        val before = _ui.value
        // a different camera: the zoom follows the lens (0.5x on the logical camera is 1x on the ultrawide itself)
        val zoom = if (spec.cameraId != before.activeCameraId) {
            val logical = spec.cameraId == engine.catalog.logicalBack?.id
            when (before.lens) {
                Lens.MACRO -> 1f
                Lens.ULTRAWIDE -> if (logical) Lens.ULTRAWIDE.zoom else 1f
                else -> before.lens.zoom
            }.coerceIn(range)
        } else {
            before.zoom.coerceIn(range)
        }
        _ui.update {
            it.copy(
                activeCameraId = spec.cameraId,
                zoomRange = range,
                zoom = zoom,
                proCaps = info?.toProCaps(),
                ultraResActive = spec.qcfa,
            )
        }
        if (zoom != before.zoom) pushControls()
    }

    private fun CameraDeviceInfo.toProCaps(): ProCaps? {
        val iso = isoRange ?: return null
        val exp = exposureRange ?: return null
        return ProCaps(iso, exp, minFocusDiopters, evRange, evStep)
    }

    // ---------------------------------------------------------------------------------------------------------
    // what to open

    private fun previewSize(aspect: Float, device: CameraDeviceInfo): Size {
        val candidates = device.previewSizes().filter { abs(it.width.toFloat() / it.height - aspect) < 0.01f && it.width <= 1920 }
        return candidates.maxByOrNull { it.width } ?: if (aspect > 1.5f) Size(1920, 1080) else Size(1440, 1080)
    }

    private fun desiredSpec(st: UiState): SessionSpec? {
        val cat = engine.catalog
        val set = st.settings
        val photoFps = Range(10, 30)
        return when (set.mode) {
            CameraMode.PHOTO, CameraMode.PORTRAIT, CameraMode.NIGHT, CameraMode.PRO -> {
                // stream shape (1:1 is the centre of 4:3)
                val aspect = set.aspect.streamValue
                val device: CameraDeviceInfo
                var qcfaSize: Size? = null
                var macro = false
                when {
                    st.facing == Facing.FRONT -> {
                        device = cat.front ?: return null
                        // 16 MP: the front sensor's Quad-CFA remosaic, like 108 MP on the main camera
                        // (4:3 only: in other ratios the picture would not match the viewfinder, so it stays 4 MP)
                        if (set.ultraRes) {
                            qcfaSize = device.qcfaSizes.firstOrNull { abs(it.width.toFloat() / it.height - aspect) < 0.01f }
                        }
                    }
                    set.ultraRes && cat.main?.qcfaSize != null -> {
                        device = cat.main
                        qcfaSize = device.qcfaSizes.firstOrNull { abs(it.width.toFloat() / it.height - aspect) < 0.01f }
                            ?: device.qcfaSize
                    }
                    st.lens == Lens.MACRO && cat.macro != null -> {
                        device = cat.macro
                        macro = true
                    }
                    set.mode == CameraMode.PRO -> device =
                        (if (st.lens == Lens.ULTRAWIDE) cat.ultrawide else cat.main) ?: cat.main ?: return null
                    else -> device = cat.logicalBack ?: cat.main ?: return null
                }
                val still = qcfaSize ?: device.largestJpeg(aspect) ?: device.outputSizes(ImageFormat.JPEG).firstOrNull()
                val raw = if (set.mode == CameraMode.PRO && set.saveRaw && device.supportsRaw) {
                    device.outputSizes(ImageFormat.RAW_SENSOR).firstOrNull()
                } else {
                    null
                }
                SessionSpec(
                    cameraId = device.id,
                    kind = SessionSpec.Kind.PHOTO,
                    previewSize = previewSize(aspect, device),
                    stillSize = still,
                    rawSize = raw,
                    fps = photoFps,
                    qcfa = qcfaSize != null,
                    macro = macro,
                    squareCrop = set.aspect == AspectRatio.RATIO_1_1,
                    // multi-frame merge: photo mode, 12 MP class stills, when the camera has a YUV stream of that size
                    // (Portrait always: its blur works on the merged picture)
                    burstSize = still.takeIf {
                        (set.mode == CameraMode.NIGHT || set.mode == CameraMode.PORTRAIT ||
                            set.mode == CameraMode.PHOTO && set.enhancedProcessing) &&
                            qcfaSize == null &&
                            it != null && it in device.outputSizes(ImageFormat.YUV_420_888)
                    },
                    // Pro: a small stream for the live histogram, in the picture's shape
                    analysisSize = if (set.mode == CameraMode.PRO) {
                        device.outputSizes(ImageFormat.YUV_420_888)
                            .filter { abs(it.width.toFloat() / it.height - aspect) < 0.02f && it.width in 320..1280 }
                            .minByOrNull { it.width }
                    } else {
                        null
                    },
                )
            }
            CameraMode.TIMELAPSE -> {
                // 1080p30 on the logical camera; the encoder keeps one frame in every speed/30 s
                val device = if (st.facing == Facing.FRONT) cat.front ?: return null else cat.logicalBack ?: cat.main ?: return null
                SessionSpec(
                    cameraId = device.id,
                    kind = SessionSpec.Kind.VIDEO,
                    previewSize = previewSize(16f / 9f, device),
                    recordSize = VideoProfile.FHD30.size,
                    fps = Range(30, 30),
                )
            }
            CameraMode.VIDEO -> {
                val p = set.videoProfile
                val device = when {
                    st.facing == Facing.FRONT -> cat.front ?: return null
                    p == VideoProfile.UHD8K24 -> cat.main ?: return null
                    st.lens == Lens.MACRO && cat.macro != null -> cat.macro
                    // 60 fps on the logical camera builds the multi-camera EIS pipeline, whose IFE downscaler gets a
                    // zero crop and the HAL aborts itself; open the lens' own camera instead
                    p.fps > 30 -> (if (st.lens == Lens.ULTRAWIDE) cat.ultrawide else cat.main) ?: cat.main ?: return null
                    else -> cat.logicalBack ?: cat.main ?: return null
                }
                val profile = if (st.facing == Facing.FRONT && p.height > 2160) VideoProfile.UHD30 else p
                // gyro stabilization where the HAL has none: 60 fps and 8K (the lenses' own cameras)
                val gyroStab = st.settings.stabilization && !stabDumpWanted && stabProps["stab"] != "0" &&
                    (profile.fps > 30 || profile.height == 4320) && VideoStabilizer.supports(device)
                SessionSpec(
                    cameraId = device.id,
                    kind = SessionSpec.Kind.VIDEO,
                    previewSize = previewSize(16f / 9f, device),
                    recordSize = profile.size,
                    fps = Range(profile.fps, profile.fps),
                    macro = st.lens == Lens.MACRO && st.facing == Facing.BACK,
                    stabStream = if (gyroStab) VideoStabilizer.streamSize(device, profile.size, profile.fps) else null,
                    // stabilization calibration (development): a small 16:9 luma stream alongside the video
                    analysisSize = if (stabDumpWanted && profile.fps <= 30 && profile.height <= 2160) {  // 60 fps: no third stream
                        device.outputSizes(ImageFormat.YUV_420_888)
                            .filter { abs(it.width.toFloat() / it.height - 16f / 9f) < 0.02f && it.width >= 640 }
                            .minByOrNull { it.width }
                    } else {
                        null
                    },
                )
            }
            CameraMode.SLOW_MOTION -> {
                val wanted = set.slowMotion
                val device = (if (st.facing == Facing.FRONT) cat.front else cat.main)?.takeIf { it.supportsHighSpeed }
                    ?: cat.main ?: return null
                val profile = SlowMotionProfile.ALL.firstOrNull { it == wanted && device.supportsProfile(it) }
                    ?: SlowMotionProfile.ALL.lastOrNull { device.supportsProfile(it) }
                    ?: return null
                SessionSpec(
                    cameraId = device.id,
                    kind = SessionSpec.Kind.HIGH_SPEED,
                    previewSize = profile.size,
                    recordSize = profile.size,
                    fps = Range(profile.captureFps, profile.captureFps),
                )
            }
        }
    }

    private fun CameraDeviceInfo.supportsProfile(p: SlowMotionProfile): Boolean =
        highSpeedFpsFor(p.size).any { it.lower == p.captureFps && it.upper == p.captureFps }

    private fun buildControls(st: UiState, spec: SessionSpec): Controls = Controls(
        zoom = st.zoom,
        flash = when {
            // no LED there: the screen (UiState.screenFlash, screenLight)
            st.facing == Facing.FRONT -> FlashMode.OFF
            // slow motion too (high-speed sessions take the torch like any other)
            st.mode.isVideo -> if (st.settings.flash == FlashMode.TORCH) FlashMode.TORCH else FlashMode.OFF
            spec.qcfa && st.settings.flash == FlashMode.TORCH -> FlashMode.OFF
            st.mode == CameraMode.NIGHT || st.mode == CameraMode.PORTRAIT -> FlashMode.OFF
            else -> st.settings.flash
        },
        pro = if (st.mode == CameraMode.PRO) st.pro else null,
        // the HAL's EIS where the gyro stabilizer does not run
        stabilization = st.settings.stabilization && spec.kind == SessionSpec.Kind.VIDEO && spec.recordSize?.height != 4320 &&
            spec.stabStream == null && !stabDumpWanted,
        meteringRegion = engine.currentControls().meteringRegion,
        zsl = (st.mode == CameraMode.PHOTO || st.mode == CameraMode.PORTRAIT) && spec.burstSize != null &&
            st.settings.zeroShutterLag,
        faceDetect = st.mode == CameraMode.PORTRAIT,
        // Pro aids while the matching setting is manual
        peaking = st.mode == CameraMode.PRO && st.pro.focusDiopters != null,
        zebra = st.mode == CameraMode.PRO && (st.pro.iso != null || st.pro.exposureNs != null),
    )

    private fun pushControls() {
        val spec = appliedSpec ?: return
        engine.setControls(buildControls(_ui.value, spec))
    }

    private fun refreshLenses() {
        val st = _ui.value
        val cat = engine.catalog
        val set = st.settings
        val lenses = when {
            st.facing == Facing.FRONT -> emptyList()
            set.mode == CameraMode.SLOW_MOTION -> emptyList()
            set.ultraRes -> emptyList()
            set.mode == CameraMode.VIDEO && set.videoProfile == VideoProfile.UHD8K24 -> listOf(Lens.MAIN, Lens.TELE)
            set.mode == CameraMode.VIDEO && set.videoProfile.fps > 30 ->
                listOfNotNull(cat.ultrawide?.let { Lens.ULTRAWIDE }, Lens.MAIN, Lens.TELE)
            set.mode == CameraMode.PRO -> listOfNotNull(cat.ultrawide?.let { Lens.ULTRAWIDE }, Lens.MAIN)
            // the depth model sees the subject best at 1x and 2x; the ultrawide's distortion and the macro do not suit
            set.mode == CameraMode.PORTRAIT -> listOf(Lens.MAIN, Lens.TELE)
            else -> listOfNotNull(
                cat.macro?.let { Lens.MACRO },
                (cat.logicalBack ?: cat.ultrawide)?.let { Lens.ULTRAWIDE },
                Lens.MAIN,
                Lens.TELE,
            )
        }
        _ui.update {
            val lens = if (it.lens in lenses) it.lens else Lens.MAIN
            it.copy(lenses = lenses, lens = lens, zoom = if (lens != it.lens) lens.zoom.coerceAtLeast(1f) else it.zoom)
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // user actions: modes and options

    fun setMode(mode: CameraMode) {
        if (_ui.value.recording || _ui.value.busy || mode == _ui.value.mode || !intentAllows(mode)) return
        cancelCountdown()
        changeSettings { it.copy(mode = mode) }
    }

    fun toggleFacing() {
        if (_ui.value.recording) return
        _ui.update {
            it.copy(
                facing = if (it.facing == Facing.BACK) Facing.FRONT else Facing.BACK,
                lens = Lens.MAIN,
                zoom = 1f,
                focusPoint = null,
            )
        }
        refreshLenses()
        requestConfigure()
    }

    fun selectLens(lens: Lens) {
        val st = _ui.value
        if (lens == st.lens && lens != Lens.TELE) return
        val onLogical = st.activeCameraId != null && st.activeCameraId == engine.catalog.logicalBack?.id
        val zoom = when {
            lens == Lens.MACRO -> 1f
            lens == Lens.ULTRAWIDE && !onLogical -> 1f
            else -> lens.zoom.coerceIn(st.zoomRange)
        }
        _ui.update { it.copy(lens = lens, zoom = zoom) }
        requestConfigure()
    }

    /** Pinch/volume zoom; on the logical camera the lens follows the ratio. */
    fun setZoom(ratio: Float) {
        val st = _ui.value
        val z = ratio.coerceIn(st.zoomRange)
        val onLogical = st.activeCameraId == engine.catalog.logicalBack?.id
        val lens = when {
            !onLogical -> st.lens
            z < 0.95f -> Lens.ULTRAWIDE
            z < 1.95f -> Lens.MAIN
            else -> Lens.TELE
        }
        _ui.update { it.copy(zoom = z, lens = lens) }
        pushControls()
    }

    fun cycleFlash() {
        val st = _ui.value
        val next = if (st.mode.isVideo) {
            if (st.flash == FlashMode.TORCH) FlashMode.OFF else FlashMode.TORCH
        } else {
            when (st.flash) {
                FlashMode.OFF -> FlashMode.AUTO
                FlashMode.AUTO -> FlashMode.ON
                FlashMode.ON -> FlashMode.TORCH
                FlashMode.TORCH -> FlashMode.OFF
            }
        }
        changeSettings { if (st.facing == Facing.FRONT) it.copy(frontFlash = next) else it.copy(flash = next) }
    }

    fun cycleTimer() {
        val next = when (_ui.value.settings.timer) {
            TimerMode.OFF -> TimerMode.THREE
            TimerMode.THREE -> TimerMode.TEN
            TimerMode.TEN -> TimerMode.OFF
        }
        changeSettings { it.copy(timer = next) }
    }

    fun setAspect(aspect: AspectRatio) = changeSettings { it.copy(aspect = aspect) }

    fun setPhotoResolution(res: PhotoResolution) = changeSettings { it.copy(photoResolution = res) }

    fun setVideoProfile(p: VideoProfile) {
        if (_ui.value.recording) return
        changeSettings { it.copy(videoProfile = p) }
    }

    /** Re-read the camera torch levels org.xpeng.parts offers (null: that app is not there). */
    fun refreshTorchStrength() {
        viewModelScope.launch {
            val info = withContext(Dispatchers.IO) { TorchStrength.get(ctx.contentResolver) }
            _ui.update { it.copy(torchLevels = info?.levels) }
        }
    }

    /** The current mode's camera torch strength; a lit torch changes at once (the camera module re-applies it). */
    fun setTorchStrength(percent: Int) = changeSettings {
        if (it.mode == CameraMode.SLOW_MOTION) it.copy(slowMotionTorchStrength = percent)
        else it.copy(torchStrength = percent)
    }

    fun setTimelapseSpeed(speed: Int) {
        if (_ui.value.recording) return
        changeSettings { it.copy(timelapseSpeed = speed) }
    }

    fun setSlowMotion(p: SlowMotionProfile) {
        if (_ui.value.recording) return
        changeSettings { it.copy(slowMotion = p) }
    }

    fun updatePro(transform: (ProSettings) -> ProSettings) {
        _ui.update { it.copy(pro = transform(it.pro)) }
        pushControls()
    }

    fun updateSettings(transform: (AppSettings) -> AppSettings) = changeSettings(transform)

    /** Applies a settings change at once and persists it in the background. */
    private fun changeSettings(transform: (AppSettings) -> AppSettings) {
        val before = _ui.value.settings
        _ui.update { it.copy(settings = transform(it.settings)) }
        val now = _ui.value.settings
        if (now.saveLocation != before.saveLocation) {
            if (now.saveLocation && resumed) location.start() else location.stop()
        }
        if (now.level != before.level) updateLevelSensor()
        if (now.cameraTorch != before.cameraTorch) torchTarget.value = now.cameraTorch
        if (_ui.value.settings != before) {
            refreshLenses()
            requestConfigure()
        }
        // an intent capture's locked mode is not saved as the user's mode
        val keepMode = intentMode != null
        viewModelScope.launch { repo.update { old -> transform(old).let { if (keepMode) it.copy(mode = old.mode) else it } } }
    }

    fun showSettings(show: Boolean) = _ui.update { it.copy(showSettings = show) }

    fun clearMessage() = _ui.update { it.copy(message = null) }

    // ---------------------------------------------------------------------------------------------------------
    // focus

    fun onTapFocus(xNorm: Float, yNorm: Float) {
        val spec = appliedSpec ?: return
        if (spec.kind == SessionSpec.Kind.HIGH_SPEED) return
        val region = engine.meteringRegionFor(
            spec.cameraId, xNorm, yNorm,
            streamAspect = spec.previewSize.width.toFloat() / spec.previewSize.height,
            front = _ui.value.facing == Facing.FRONT,
        ) ?: return
        _ui.update { it.copy(focusPoint = xNorm to yNorm) }
        viewModelScope.launch { engine.focusOn(region) }
        focusResetJob?.cancel()
        focusResetJob = viewModelScope.launch {
            // Night: a tap is for the next shot, which takes a while to line up in the dark
            delay(if (_ui.value.mode == CameraMode.NIGHT) 15_000L else 5_000L)
            engine.clearFocusRegion()
            _ui.update { it.copy(focusPoint = null) }
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // shutter

    fun onShutter() {
        val st = _ui.value
        if (st.postRecordingDialog) return
        if (intentMode != null && !st.recording && !st.busy && st.cameraReady && st.countdown == 0) intentArmed = true
        when {
            st.countdown > 0 -> cancelCountdown()
            st.mode.isVideo && st.recording -> viewModelScope.launch { stopRecordingInternal() }
            st.busy || !st.cameraReady -> Unit
            // the timer is a photo option (its button is hidden in the video modes): recordings start at once
            st.mode.isVideo -> viewModelScope.launch { startRecording() }
            else -> withTimer { capturePhoto() }
        }
    }

    private fun withTimer(action: suspend () -> Unit) {
        val seconds = _ui.value.settings.timer.seconds
        countdownJob = viewModelScope.launch {
            for (s in seconds downTo 1) {
                _ui.update { it.copy(countdown = s) }
                delay(1000)
            }
            _ui.update { it.copy(countdown = 0) }
            action()
        }
    }

    private fun cancelCountdown() {
        countdownJob?.cancel()
        countdownJob = null
        _ui.update { it.copy(countdown = 0) }
    }

    private fun jpegOrientation(): Int {
        val st = _ui.value
        val sensor = st.activeCameraId?.let { engine.catalog.byId(it)?.sensorOrientation } ?: 90
        val device = if (st.facing == Facing.FRONT) -st.deviceOrientation else st.deviceOrientation
        return (sensor + device + 360) % 360
    }

    /**
     * Selfies saved as the preview shows them: 0 none, 1 flip columns, 2 flip rows. The stored picture is in sensor
     * orientation, so the axis that is horizontal on screen depends on how the phone is held.
     */
    private fun selfieFlip(st: UiState, orientation: Int): Int = when {
        st.facing != Facing.FRONT || !st.settings.mirrorSelfies -> 0
        orientation % 180 == 90 -> 2
        else -> 1
    }

    /** Focal length of [cameraId]'s frames [width] pixels wide, in pixels: its calibration, else lens and sensor size. */
    private fun focalPx(cameraId: String, width: Int): Double? {
        val info = engine.catalog.byId(cameraId) ?: return null
        val active = info.activeArray
        if (active.width() <= 0) return null
        val intr = info.chars[android.hardware.camera2.CameraCharacteristics.LENS_INTRINSIC_CALIBRATION]
        val phys = info.chars[android.hardware.camera2.CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE]
        val fx = intr?.getOrNull(0)?.takeIf { it > 0f }?.toDouble()
            ?: if (phys != null && phys.width > 0f && info.focalLength > 0f) info.focalLength / phys.width * active.width().toDouble() else return null
        return fx * width / active.width()
    }

    /** A Night focus sweep: the best lens position (null: no clear peak), the frames measured, and a log line. */
    private class SweepResult(val best: Float?, val points: List<org.xpeng.camera.camera.FocusSweep.Point>, val log: String)

    /**
     * Night in the dark: steps the lens through 0-6 D (0.6 D steps), one frame each at the viewfinder's exposure
     * (locked), and measures the contrast around the tapped point (else the centre); the lens goes where it peaks.
     * Each frame reports the lens position requested for the frame before (measured: the actuator lags one frame),
     * so a lead-in frame moves the lens to the start (dropped: it reports where the lens was) and a closing frame
     * lets it reach the end; the fit uses the reported positions.
     */
    private suspend fun nightFocusSweep(spec: SessionSpec, st: UiState, keepCrops: Boolean): SweepResult? {
        val info = engine.catalog.byId(spec.cameraId) ?: return null
        if (!info.hasAutoFocus) return null
        val positions = generateSequence(0f) { it + 0.6f }.takeWhile { it <= minOf(6.01f, info.minFocusDiopters) }.toList()
        if (positions.size < 3) return null
        val requests = listOf(positions.first()) + positions + positions.last()
        val at = st.focusPoint?.let { (x, y) -> engine.viewToStream(spec.cameraId, x, y, st.facing == Facing.FRONT) }
        val cx = at?.x ?: 0.5f
        val cy = at?.y ?: 0.5f
        val measured = java.util.Collections.synchronizedList(mutableListOf<org.xpeng.camera.camera.FocusSweep.Point?>())
        val t0 = SystemClock.elapsedRealtime()
        engine.captureBurst(requests.size, lensDiopters = { requests[it] }) { img ->
            measured.add(runCatching { org.xpeng.camera.camera.FocusSweep.measure(img, cx, cy, keepCrops) }.getOrNull())
        } ?: return null
        val times = engine.burstFrameTimes()
        val f = focalPx(spec.cameraId, spec.burstSize?.width ?: 0) ?: 0.0
        val points = measured.mapIndexedNotNull { k, p ->
            val t = times.getOrNull(k)
            p?.takeIf { k > 0 }?.let {
                org.xpeng.camera.camera.FocusSweep.Point(t?.focusDiopters ?: -1f, it.contrast, it.mean, it.crop, it.cropW, it.cropH)
            }
        }
        val peak = org.xpeng.camera.camera.FocusSweep.peak(points.map { it.diopters to it.contrast })
        val detail = points.indices.joinToString(" ") { k ->
            val t = times.getOrNull(k + 1)
            val blur = t?.let { val a = it.timestamp + it.skewNs / 2; gyroRing.swept(a, a + it.exposureNs)[1] * f } ?: -1.0
            "%.2f%s=%.4f/%.1fpx".format(points[k].diopters, if (t?.lensMoving == true) "m" else "", points[k].contrast * 1000, blur)
        }
        val log = "focus sweep at (%.2f, %.2f), %d frames, %d ms: %s -> %s".format(
            cx, cy, points.size, SystemClock.elapsedRealtime() - t0, detail,
            peak?.let { "%.2f D (peak/median %.2f)".format(it.diopters, it.confidence) } ?: "no clear peak",
        )
        return SweepResult(peak?.diopters, points, log)
    }

    /**
     * Night's exposure per frame from the hand shake [rate] (rad/s across the view): a frame's blur path averages
     * ~0.86 x rate x time x focal length (measured on handheld bursts against the gyroscope, which also tracked the
     * frames' sharpness, r -0.76..-0.88). Aim for [targetPx] on average; the sharpest frame (the merge's reference)
     * gets about half of it. Null without a gyroscope or a focal length.
     */
    private fun meteredNightExposure(rate: Float?, fPx: Double?, zoom: Float, targetPx: Double): Long? {
        if (rate == null || fPx == null || fPx <= 0.0) return null
        val pxPerSecond = 0.86 * rate.coerceAtLeast(1e-4f) * fPx * zoom.coerceAtLeast(0.5f)
        return (targetPx / pxPerSecond * 1e9).toLong().coerceIn(33_000_000L, NIGHT_STEADY_EXPOSURE_NS)
    }

    /**
     * The last burst against the gyroscope, for the log: hand shake metered and during the burst, and each
     * frame's blur in pixels predicted from the rotation in its exposure (centre row): the path swept across the view,
     * the net shift, and the turn around the centre at the corners.
     */
    private fun nightGyroLog(cameraId: String, size: android.util.Size, shakeMetered: Float?): String = runCatching {
        val f = focalPx(cameraId, size.width) ?: 0.0
        val times = engine.burstFrameTimes()
        val halfDiag = 0.5 * kotlin.math.hypot(size.width.toDouble(), size.height.toDouble())
        val during = times.firstOrNull()?.let { gyroRing.rms(it.timestamp, times.last().timestamp + times.last().exposureNs) }
        val deg = 180.0 / Math.PI
        "gyro: shake metered %.2f deg/s, during the burst %.2f deg/s, f %.0f px; frame blur px (path/net/roll at corner):".format(
            (shakeMetered ?: -1f) * deg, (during ?: -1f) * deg, f,
        ) + times.joinToString("") { ft ->
            val a = ft.timestamp + ft.skewNs / 2
            val s = gyroRing.swept(a, a + ft.exposureNs)
            " %.1f/%.1f/%.1f".format(s[0] * f, s[1] * f, s[2] * halfDiag)
        }
    }.getOrElse { "gyro: $it" }

    /**
     * Frames per burst from the scene light (ISO x exposure seconds): the preview ISO alone stops at the sensor's
     * analog ceiling (1600), after which the AE lengthens the exposure instead.
     */
    private fun burstFrames(iso: Int, exposureNs: Long): Int {
        val light = iso * (exposureNs / 1e9)
        return when {
            light <= 2.0 -> 4   // daylight
            light <= 15.0 -> 6  // bright indoors
            light <= 60.0 -> 8  // indoors
            light <= 120.0 -> 10 // dim
            else -> 12          // dark (Night mode goes further)
        }
    }

    /**
     * Night: fixed long exposures (the gyroscope decides how long the phone can hold still), up to 15 frames,
     * merged with the sharpest frame as reference. ISO is set from the scene light; above the sensor's analog
     * ceiling the missing gain is applied after the merge, where 15 frames have the precision for it.
     */
    private suspend fun captureNight(spec: SessionSpec, st: UiState): Boolean {
        val size = spec.burstSize ?: return false
        val live = st.live
        if (live.iso <= 0 || live.exposureNs <= 0) return false
        val dbg = DebugProps.read()
        val steady = st.steady
        // hand shake: the rotation rate across the view over a second before the press (the tap itself left out)
        val pressNs = SystemClock.elapsedRealtimeNanos()
        val shakeBefore = gyroRing.rms(pressNs - 1_300_000_000L, pressNs - 300_000_000L)
        val fPx = focalPx(spec.cameraId, size.width)
        // at the AE's limit (the dark)
        val aeSaturated = live.iso >= 1500 && live.exposureNs >= 50_000_000L
        // in the dark: our own focus sweep first (the camera's autofocus fails there, tap or not); development:
        // debug.xpcam.nightsweep = 0 / 1 forces it off / on
        val sweepWanted = when (dbg["nightsweep"]) {
            "0" -> false
            "1" -> true
            else -> aeSaturated
        }
        _ui.update { it.copy(nightProgress = 0f) }
        val sweepFrom = SystemClock.elapsedRealtimeNanos()
        val sweep = if (sweepWanted) {
            try {
                nightFocusSweep(spec, st, keepCrops = dbg["dump"] == "1")
            } catch (e: kotlinx.coroutines.CancellationException) {
                _ui.update { it.copy(nightProgress = null) }
                throw e
            } catch (e: Exception) {
                Log.w(TAG, "night focus sweep failed", e)
                null
            }
        } else {
            null
        }
        val lens = sweep?.best
        sweep?.let { Log.i(TAG, "night ${it.log}") }
        // The shake to meter: during the sweep when there was one (the phone is held for the shot by then; before the
        // press it may still be on its way, e.g. 4.6 deg/s before, 1.4 during the burst), else before the press.
        val shake = if (sweep != null) gyroRing.rms(sweepFrom, SystemClock.elapsedRealtimeNanos()) ?: shakeBefore else shakeBefore
        // longest exposure per frame: metered from the shake (development: debug.xpcam.nightmeter=0 for the old
        // rule, debug.xpcam.nightblur = the target in pixels); without a gyroscope: longer on a support, shorter
        // when zoomed in (shake is magnified)
        val metered = if (dbg["nightmeter"] == "0") {
            null
        } else {
            meteredNightExposure(shake, fPx, st.zoom, dbg["nightblur"]?.toDoubleOrNull() ?: NIGHT_BLUR_TARGET_PX)
        }
        val maxNs = dbg["nightexp"]?.toLongOrNull()?.times(1_000_000L) ?: metered ?: if (steady) {
            NIGHT_STEADY_EXPOSURE_NS
        } else {
            (NIGHT_HANDHELD_EXPOSURE_NS / st.zoom.coerceAtLeast(0.5f)).toLong()
                .coerceIn(33_000_000L, NIGHT_STEADY_EXPOSURE_NS)
        }
        // scene light in ISO x ns; at the AE's limit the viewfinder is darker than the scene, aim one stop higher
        val light = live.iso.toDouble() * live.exposureNs * (if (aeSaturated) 2.0 else 1.0)
        // the longest exposure that still leaves ISO >= 100
        val exposureNs = minOf(maxNs, maxOf(live.exposureNs, (light / 100).toLong()))
        val iso = (light / exposureNs).toInt().coerceIn(100, NIGHT_MAX_ISO)
        val owedGain = (light / (iso.toDouble() * exposureNs)).toFloat().coerceIn(1f, 4f)
        val budgetNs = if (steady || maxNs > NIGHT_HANDHELD_EXPOSURE_NS) 4_000_000_000L else 2_000_000_000L
        val frames = (dbg["frames"]?.toIntOrNull() ?: (budgetNs / exposureNs).toInt()).coerceIn(6, CameraEngine.MAX_BURST)
        val orientation = jpegOrientation()
        Log.i(TAG, "night: preview iso ${live.iso} ${live.exposureNs / 1_000_000} ms, steady=$steady, " +
            "shake %.2f deg/s (before the press %.2f) -> metered %s ms -> ".format(
                (shake ?: -1f) * 57.2958f, (shakeBefore ?: -1f) * 57.2958f, metered?.let { it / 1_000_000 },
            ) +
            "$frames x iso $iso ${exposureNs / 1_000_000} ms, owed gain $owedGain")

        val merger = BurstMerger(size.width, size.height, frames)
        // AI denoise: the model loads while the frames come in (held until the picture is saved)
        val denoise = Denoise.wanted(iso, aeSaturated, night = true, dbg) && NnService.acquire(ctx, NnService.DENOISE)
        var submitted = false
        try {
            val t0 = SystemClock.elapsedRealtime()
            var got = 0
            // preferred: exposure-time priority, so the ISP adds its own (pre-tone-mapping) digital gain like the
            // auto preview does; manual ISO/exposure lacks that hidden gain and comes out ~3x darker
            // settling takes ~1.4 s at 1/4 s frames: the frames already in the pipeline drain first (instant AEC
            // and a faster AEC convergence speed did not shorten it)
            // development: debug.xpcam.nightaf=1 runs the camera's focus scan when its continuous autofocus gave up
            // (in the dark it parks the lens near 0.42 D). Tried as the default: it found focus once in 4 dark
            // shots and took 3.5 s each time.
            val settledIso = if (dbg["night"] != "manual") {
                engine.settleExposurePriority(exposureNs, focusScan = dbg["nightaf"] == "1", lensDiopters = lens)
            } else {
                null
            }
            val gainOwed = if (settledIso != null) 1f else owedGain
            // No sharpening by the camera in the frames: on these dark, heavily gained frames it leaves dark blobs next
            // to bright edges (which the lift then makes black dots: 69-371 per picture, none without it). The merge
            // sharpens instead, at a matching strength (see ownSharpening below).
            // development: debug.xpcam.edge = an EDGE_MODE, or "mix": off on the even frames, high quality on the odd
            // ones (an A/B test within one burst, at the same focus; the dump is split on the host)
            val edgeMix = dbg["edge"] == "mix"
            val edgeMode = if (edgeMix) CameraMetadata.EDGE_MODE_OFF else dbg["edge"]?.toIntOrNull() ?: CameraMetadata.EDGE_MODE_OFF
            val edgeModeOdd = if (edgeMix) CameraMetadata.EDGE_MODE_HIGH_QUALITY else null
            val ownSharpening = edgeMode == CameraMetadata.EDGE_MODE_OFF
            val result = try {
                engine.captureBurst(
                    frames,
                    // development: debug.xpcam.nr / edge (the camera's own noise reduction / sharpening per frame)
                    nrMode = dbg["nr"]?.toIntOrNull(),
                    edgeMode = edgeMode,
                    edgeModeOdd = edgeModeOdd,
                    lensDiopters = lens?.let { l -> { _: Int -> l } },
                    manual = if (settledIso == null) ManualExposure(iso, exposureNs) else null,
                    exposurePriorityNs = if (settledIso != null) exposureNs else null,
                ) {
                    merger.add(it)
                    got++
                    _ui.update { u -> u.copy(nightProgress = got.toFloat() / frames) }
                }
            } finally {
                _ui.update { it.copy(nightProgress = null) }
            } ?: return false
            val t1 = SystemClock.elapsedRealtime()
            val gyroLog = nightGyroLog(spec.cameraId, size, shake)
            Log.i(TAG, "night $gyroLog")
            if (dbg["dump"] == "1") {
                val dir = java.io.File(ctx.getExternalFilesDir(null), "night-${System.currentTimeMillis()}")
                Log.i(TAG, "night dump to $dir: ${merger.dump(dir)}")
                runCatching {
                    java.io.File(dir, "info.txt").writeText(
                        "edge mode ${result[CaptureResult.EDGE_MODE]} (asked $edgeMode, odd frames $edgeModeOdd), nr ${result[CaptureResult.NOISE_REDUCTION_MODE]}, " +
                            "${engine.focusInfo(result)}, iso ${result[CaptureResult.SENSOR_SENSITIVITY]}, " +
                            "exposure ${result[CaptureResult.SENSOR_EXPOSURE_TIME]}, steady $steady\n$gyroLog\n" +
                            (sweep?.log?.plus("\n") ?: ""),
                    )
                    sweep?.points?.forEachIndexed { k, p ->
                        val crop = p.crop ?: return@forEachIndexed
                        java.io.File(dir, "sweep$k.pgm").outputStream().use { o ->
                            o.write("P5\n${p.cropW} ${p.cropH}\n255\n".toByteArray())
                            o.write(crop)
                        }
                    }
                }
            }
            val side = minOf(size.width, size.height)
            val (cw, ch) = if (spec.squareCrop) side to side else size.width to size.height
            val how = if (settledIso != null) "exposure priority, iso $settledIso" else "manual"
            val where = geotag()
            ProcessingQueue.submit {
                try {
                    merger.use {
                        val (bitmap, log) = merger.process(
                            cw, ch,
                            strength = dbg["strength"]?.toFloatOrNull() ?: 12f,
                            // our own sharpening in place of the camera's: fine (3x3) and medium (Gaussian sigma 2.5)
                            // scales, matched to the camera's boost per detail size on the same frames (+31% under
                            // 1 px, +47% at 1-2 px, +22% at 2-4 px), still cored against the noise left
                            sharpen = dbg["sharpen"]?.toFloatOrNull() ?: if (ownSharpening) 1f else 0.25f,
                            brightenTarget = dbg["brighten"]?.toFloatOrNull() ?: 90f,
                            minGain = gainOwed,
                            maxGain = 6f,
                            refCandidates = frames,
                            flip = selfieFlip(st, orientation),
                            // a lamp in a night scene: its surroundings lifted a little (noise allows no more)
                            localTone = dbg["ltm"]?.toFloatOrNull() ?: if (st.settings.hdr == HdrMode.OFF) 0f else 2f,
                            // development: debug.xpcam.sharpmid / sharpsigma / sharpslack
                            sharpenMid = dbg["sharpmid"]?.toFloatOrNull() ?: if (ownSharpening) 2.5f else 0f,
                            sharpenSigma = dbg["sharpsigma"]?.toFloatOrNull() ?: 2.5f,
                            sharpenSlack = dbg["sharpslack"]?.toFloatOrNull() ?: if (ownSharpening) 0.3f else 0.1f,
                        ) ?: error("merge failed")
                        val dlog = if (denoise) denoised(bitmap, merger.residualNoise, dbg) else ""
                        saveProcessed(bitmap, orientation, result, where = where, log = "night merged ${merger.count}/$frames ($how): capture ${t1 - t0} ms, $log$dlog")
                    }
                } finally {
                    if (denoise) NnService.release(NnService.DENOISE)
                }
            }
            submitted = true
        } finally {
            if (!submitted) {
                merger.close()
                if (denoise) NnService.release(NnService.DENOISE)
            }
        }
        return true
    }

    /** AI denoise of a merged picture in place ([Denoise]); a log line, also when it fails (the picture is kept). */
    private fun denoised(bitmap: android.graphics.Bitmap, residual: Float, dbg: Map<String, String>): String = try {
        Denoise.apply(bitmap, Denoise.plan(residual, dbg))
    } catch (e: Exception) {
        Log.w(TAG, "denoise failed", e)
        "; denoise failed: ${e.message}"
    }

    /** Encodes and saves a processed picture (background queue); returns its uri. */
    private suspend fun saveProcessed(
        bitmap: android.graphics.Bitmap,
        orientation: Int,
        result: android.hardware.camera2.TotalCaptureResult,
        log: String,
        where: android.location.Location? = null,
    ): android.net.Uri? {
        val t0 = SystemClock.elapsedRealtime()
        val jpeg = try {
            JpegTools.encode(bitmap, 95, orientation, result, ctx.cacheDir, where)
        } finally {
            bitmap.recycle()
        }
        val uri = withContext(Dispatchers.IO) { MediaSaver.saveImage(ctx, jpeg, MediaSaver.MIME_JPEG, System.currentTimeMillis()) }
        Log.i(TAG, "$log, encode+save ${SystemClock.elapsedRealtime() - t0} ms -> $uri")
        return uri
    }

    /** Burst + native merge. Returns false when it does not apply right now (e.g. the flash must fire). */
    private suspend fun captureMerged(spec: SessionSpec, st: UiState): Boolean {
        val size = spec.burstSize ?: return false
        val dbg = DebugProps.read()
        val frames = dbg["frames"]?.toIntOrNull()?.coerceIn(1, CameraEngine.MAX_BURST) ?: burstFrames(st.live.iso, st.live.exposureNs)
        val strength = dbg["strength"]?.toFloatOrNull() ?: 8f
        val sharpen = dbg["sharpen"]?.toFloatOrNull() ?: 0.3f
        val orientation = jpegOrientation()
        val merger = BurstMerger(size.width, size.height, frames)
        // AI denoise for a dark scene: the model loads while the frames come in (held until the picture is saved)
        val darkLive = st.live.iso >= 1500 && st.live.exposureNs >= 50_000_000L
        val denoise = Denoise.wanted(st.live.iso, darkLive, night = false, dbg) && NnService.acquire(ctx, NnService.DENOISE)
        var submitted = false
        try {
            val t0 = SystemClock.elapsedRealtime()
            Log.i(TAG, "burst at preview iso ${st.live.iso} exp ${st.live.exposureNs / 1_000_000} ms")
            val result = engine.captureBurst(
                frames, dbg["nr"]?.toIntOrNull(), dbg["edge"]?.toIntOrNull(), dbg["template"]?.toIntOrNull(),
            ) {
                merger.add(it)
            } ?: return false
            // HDR: highlights clipped in the last frame added (AUTO) or always (ON) -> a few frames 2 EV darker,
            // fused in the merge
            val clip = merger.lastClip
            val iso = result[CaptureResult.SENSOR_SENSITIVITY] ?: 0
            val exposure = result[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0L
            // The reference (the picture's geometry and moment): the sharpest of the 3 frames nearest the press,
            // or of all of them once frames are long enough for hand shake to show (1/30 s and longer). A dark
            // room's handheld 1/10 s frames range from crisp to doubled; on 2026-12-10 the 3 candidates were all
            // shaken while 5 others were crisp, and the merge on a crisp one beat the camera's own JPEG.
            val refCandidates = dbg["refs"]?.toIntOrNull() ?: if (exposure >= 33_000_000L) frames else 3
            val hdr = when (dbg["hdr"]) {
                "0" -> HdrMode.OFF
                "1" -> HdrMode.ON
                else -> st.settings.hdr
            }
            val wantShort = hdr == HdrMode.ON || (hdr == HdrMode.AUTO && clip > HDR_CLIP_SHARE)
            var hdrFrames = 0
            if (wantShort && iso > 0 && exposure > 0) {
                engine.captureBurst(
                    HDR_SHORT_FRAMES,
                    manual = ManualExposure(iso.coerceAtMost(NIGHT_MAX_ISO), (exposure / 4).coerceAtLeast(100_000L)),
                ) { if (merger.addShort(it)) hdrFrames++ }
            }
            val t1 = SystemClock.elapsedRealtime()
            // the burst keeps the viewfinder's exposure; lift the picture only when the AE ran out of room
            // (gain at the sensor's ceiling and a long exposure), where the stock still adds a lot of digital gain
            val aeSaturated = (result[CaptureResult.SENSOR_SENSITIVITY] ?: 0) >= 1500 &&
                (result[CaptureResult.SENSOR_EXPOSURE_TIME] ?: 0L) >= 50_000_000L
            val brighten = dbg["brighten"]?.toFloatOrNull() ?: if (aeSaturated) 80f else 0f
            // local tone mapping: up to 2 EV on a clean picture, less where lifting shows noise
            val localTone = dbg["ltm"]?.toFloatOrNull() ?: when {
                hdr == HdrMode.OFF -> 0f
                aeSaturated || iso > 1600 -> 1.6f
                iso > 400 -> 2.5f
                else -> 4f
            }
            if (dbg["dump"] == "1") {
                val dir = java.io.File(ctx.getExternalFilesDir(null), "burst-${System.currentTimeMillis()}")
                Log.i(TAG, "burst dump to $dir: ${merger.dump(dir)}")
                // development: debug.xpcam.pair=1 also takes the camera's own JPEG right after the frames, at the
                // same focus, for comparing the two pipelines (written next to the dump, not to the gallery)
                val info = StringBuilder("frames: ${engine.focusInfo(result)}, iso ${result[CaptureResult.SENSOR_SENSITIVITY]}, " +
                    "exposure ${result[CaptureResult.SENSOR_EXPOSURE_TIME]}\n")
                if (dbg["pair"] == "1") {
                    runCatching { engine.takePicture(orientation, captureRaw = false) }.onSuccess { still ->
                        java.io.File(dir, "camera.jpg").writeBytes(still.jpeg)
                        still.result?.let {
                            info.append("camera jpeg: ${engine.focusInfo(it)}, iso ${it[CaptureResult.SENSOR_SENSITIVITY]}, " +
                                "exposure ${it[CaptureResult.SENSOR_EXPOSURE_TIME]}\n")
                        }
                    }.onFailure { info.append("camera jpeg failed: $it\n") }
                }
                runCatching { java.io.File(dir, "info.txt").writeText(info.toString()) }
            }
            val side = minOf(size.width, size.height)
            val (cw, ch) = if (spec.squareCrop) side to side else size.width to size.height
            val flip = selfieFlip(st, orientation)
            val where = geotag()
            // Portrait: holds the depth service until the picture is saved
            val portrait = if (st.mode == CameraMode.PORTRAIT) portraitJob(spec, st, result, size, cw, ch, flip, dbg) else null
            ProcessingQueue.submit {
                try {
                    merger.use {
                        val (bitmap, log) = merger.process(
                            cw, ch, strength, sharpen, brighten, refCandidates = refCandidates, flip = flip, localTone = localTone,
                        )
                            ?: error("merge failed")
                        val dlog = if (denoise) denoised(bitmap, merger.residualNoise, dbg) else ""
                        val plog = portrait?.let { applyPortrait(bitmap, orientation, it) }.orEmpty()
                        saveProcessed(bitmap, orientation, result, where = where, log = "merged ${merger.count}/$frames frames" +
                            (if (hdrFrames > 0) " + $hdrFrames short (clip ${"%.1f".format(clip * 100)}%)" else "") +
                            ": capture ${t1 - t0} ms, $log$dlog$plog")
                    }
                } finally {
                    if (portrait != null) NnService.release(NnService.DEPTH)
                    if (denoise) NnService.release(NnService.DENOISE)
                }
            }
            submitted = true
        } finally {
            if (!submitted) {
                merger.close()
                if (denoise) NnService.release(NnService.DENOISE)
            }
        }
        return true
    }

    /** What Portrait's blur needs, in the merged picture's coordinates (its crop and mirror). */
    private class PortraitJob(
        val blur: Float,
        val focus: PointF?,
        val faces: List<RectF>,
        val tune: FloatArray?,
        val dumpDir: java.io.File?,
    )

    /** Takes a depth service reference for the shot (given back once it is saved); null without the service. */
    private fun portraitJob(
        spec: SessionSpec,
        st: UiState,
        result: android.hardware.camera2.TotalCaptureResult,
        size: Size,
        cw: Int,
        ch: Int,
        flip: Int,
        dbg: Map<String, String>,
    ): PortraitJob? {
        if (!NnService.acquire(ctx, NnService.DEPTH)) {
            _ui.update { it.copy(message = ctx.getString(R.string.portrait_no_service)) }
            return null
        }
        // stream (normalized) -> the merged picture: its centred crop, then the selfie mirror
        fun toPicture(x: Float, y: Float): PointF {
            var px = (x * size.width - (size.width - cw) / 2f) / cw
            var py = (y * size.height - (size.height - ch) / 2f) / ch
            if (flip == 1) px = 1f - px
            if (flip == 2) py = 1f - py
            return PointF(px, py)
        }
        val front = st.facing == Facing.FRONT
        val focus = st.focusPoint?.let { (x, y) -> engine.viewToStream(spec.cameraId, x, y, front) }
            ?.let { toPicture(it.x, it.y) }
            ?.takeIf { it.x in 0f..1f && it.y in 0f..1f }
        val faces = engine.facesInStream(spec.cameraId, result, size.width.toFloat() / size.height).map { f ->
            val a = toPicture(f.left, f.top)
            val b = toPicture(f.right, f.bottom)
            RectF(minOf(a.x, b.x), minOf(a.y, b.y), maxOf(a.x, b.x), maxOf(a.y, b.y))
        }
        // development: debug.xpcam.pt_{behind,front,range,hl,sigma,span}, and pt_dump=1 for tools/portrait_host
        val tune = listOf("pt_behind", "pt_front", "pt_range", "pt_hl", "pt_sigma", "pt_span")
            .map { dbg[it]?.toFloatOrNull() ?: Float.NaN }
            .takeIf { l -> l.any { !it.isNaN() } }?.toFloatArray()
        val dump = if (dbg["pt_dump"] == "1") java.io.File(ctx.getExternalFilesDir(null), "portrait-${System.currentTimeMillis()}") else null
        Log.i(TAG, "portrait: focus $focus, faces $faces (detection ${result[android.hardware.camera2.CaptureResult.STATISTICS_FACE_DETECT_MODE]})")
        return PortraitJob(st.settings.portraitBlur / 100f, focus, faces, tune, dump)
    }

    /** Portrait's blur on the merged picture; on failure the picture is kept as it is (and the user told). */
    private fun applyPortrait(bitmap: android.graphics.Bitmap, orientation: Int, job: PortraitJob): String = try {
        ", " + Portrait.apply(bitmap, orientation, job.blur, job.focus, job.faces, job.tune, job.dumpDir)
    } catch (e: Exception) {
        Log.w(TAG, "portrait failed", e)
        _ui.update { it.copy(message = ctx.getString(R.string.portrait_failed, e.message ?: e.javaClass.simpleName)) }
        ", portrait failed: $e"
    }

    /** Whether the screen lights this picture: the front camera's flash on, or on auto in dim light. */
    private fun screenFlashWanted(st: UiState): Boolean = st.facing == Facing.FRONT && st.mode != CameraMode.NIGHT && when (st.flash) {
        FlashMode.ON -> true
        FlashMode.AUTO -> st.live.iso * (st.live.exposureNs / 1e9) >= SCREEN_FLASH_LIGHT
        else -> false
    }

    private suspend fun capturePhoto() {
        val flash = screenFlashWanted(_ui.value)
        _ui.update { it.copy(busy = true, screenFlash = flash) }
        try {
            if (flash) engine.settleOnScreenFlash()
            // from here on: the exposure with the flash
            val st = _ui.value
            if (st.settings.shutterSound) sound.play(MediaActionSound.SHUTTER_CLICK)
            val spec = appliedSpec
            if ((st.mode == CameraMode.NIGHT || st.mode == CameraMode.PHOTO || st.mode == CameraMode.PORTRAIT) &&
                spec?.burstSize != null
            ) {
                // a slot in the background queue (waits while two bursts are still being processed)
                ProcessingQueue.reserve()
                val captured = try {
                    if (st.mode == CameraMode.NIGHT) captureNight(spec, st) else captureMerged(spec, st)
                } catch (e: Exception) {
                    ProcessingQueue.cancel()
                    throw e
                }
                if (captured) return
                ProcessingQueue.cancel()
            }
            val square = appliedSpec?.squareCrop == true
            val result = engine.takePicture(
                jpegOrientation(), captureRaw = st.mode == CameraMode.PRO && st.settings.saveRaw, location = geotag(),
            )
            val time = System.currentTimeMillis()
            val uri = withContext(Dispatchers.IO) {
                result.dng?.let { MediaSaver.saveImage(ctx, it, MediaSaver.MIME_DNG, time) }
                // 1:1: the stream is 4:3, keep its centre square
                var jpeg = if (square) JpegTools.cropSquare(result.jpeg, ctx.cacheDir) else result.jpeg
                val flip = selfieFlip(st, jpegOrientation())
                if (flip != 0) jpeg = JpegTools.flip(jpeg, flip == 2, ctx.cacheDir)
                MediaSaver.saveImage(ctx, jpeg, MediaSaver.MIME_JPEG, time)
            }
            if (uri != null) {
                updateThumbnail(uri, MediaSaver.MIME_JPEG)
                reportIntentResult(uri, MediaSaver.MIME_JPEG)
                Log.i(TAG, "saved ${result.size} ${result.jpeg.size / 1024} KiB -> $uri")
            } else {
                _ui.update { it.copy(message = ctx.getString(R.string.error_save)) }
            }
        } catch (e: Exception) {
            Log.e(TAG, "capture failed", e)
            _ui.update { it.copy(message = ctx.getString(R.string.error_capture, e.message ?: "")) }
        } finally {
            if (flash) engine.endScreenFlash()
            _ui.update { it.copy(busy = false, screenFlash = false) }
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // video

    private fun recorderConfig(spec: SessionSpec, orientation: Int, audio: Boolean): VideoRecorder.Config {
        return VideoRecorder.Config(
            size = spec.recordSize!!,
            captureFps = spec.fps.upper,
            // Slow motion and time-lapse record at 1x real-time with audio into a scratch file; the post-recording
            // popup picks the slowed / sped-up segment and exports the final 30 fps clip.
            playbackFps = spec.fps.upper,
            codec = _ui.value.settings.videoCodec,
            audio = audio,
            orientationHint = orientation,
        )
    }

    private suspend fun startRecording() {
        val spec = appliedSpec ?: return
        if (spec.recordSize == null) return
        if (!recorder.isPrepared || appliedRecordSurface == null) {
            // no encoder yet: another app holds the video hardware (preparing is being retried)
            _ui.update { it.copy(message = ctx.getString(R.string.error_video_busy)) }
            return
        }
        // not even a few seconds past the reserve: the recording would stop right away
        if (withContext(Dispatchers.IO) { freeBytes() } < storageReserve() + recorder.bytesPerSecond * 10) {
            _ui.update { it.copy(message = ctx.getString(R.string.error_storage_low)) }
            return
        }
        val time = System.currentTimeMillis()
        val st0 = _ui.value
        val isSlowMo = st0.mode == CameraMode.SLOW_MOTION
        val isTimeLapse = st0.mode == CameraMode.TIMELAPSE
        val geo = geotag()
        val pending = withContext(Dispatchers.IO) {
            if (isSlowMo || isTimeLapse) {
                // Record the clip at 1x real-time to a scratch file; the popup lets the user pick which segment (or
                // the full video) to slow down / speed up.
                val file = java.io.File(scratchDir, "${if (isTimeLapse) "timelapse" else "slowmo"}-$time.mp4")
                slowMoScratchFile = file
                slowMoScratchProfile = if (isSlowMo) st0.settings.slowMotion else null
                slowMoScratchLocation = geo
                timeLapseScratch = isTimeLapse
                MediaSaver.PendingVideo(
                    Uri.EMPTY,
                    android.os.ParcelFileDescriptor.open(
                        file,
                        android.os.ParcelFileDescriptor.MODE_READ_WRITE or android.os.ParcelFileDescriptor.MODE_CREATE or
                            android.os.ParcelFileDescriptor.MODE_TRUNCATE,
                    ),
                )
            } else {
                slowMoScratchFile = null
                slowMoScratchProfile = null
                slowMoScratchLocation = null
                timeLapseScratch = false
                MediaSaver.createVideo(ctx, time)
            }
        } ?: run {
            _ui.update { it.copy(message = ctx.getString(R.string.error_save)) }
            return
        }
        val micGranted = ContextCompat.checkSelfPermission(ctx, Manifest.permission.RECORD_AUDIO) ==
            PackageManager.PERMISSION_GRANTED
        // debug.xpcam.stab_black=1: a test recording of black frames, without sound
        val config = recorderConfig(
            spec, jpegOrientation(), audio = _ui.value.settings.recordAudio && micGranted && stabProps["stab_black"] != "1",
        )
        try {
            recorder.start(config.orientationHint, config.audio, pending.pfd.fileDescriptor, geo)
            recordingOrientation = config.orientationHint
            stabilizer?.let {
                it.stats() // from here on: this recording's counters
                it.requestThumbnail()
            }
            engine.setRecording(true)
            if (stabDumpWanted && spec.analysisSize != null) startStabDump(spec, config.orientationHint)
            pendingVideo = pending
            if (_ui.value.settings.shutterSound) sound.play(MediaActionSound.START_VIDEO_RECORDING)
            _ui.update { it.copy(recording = true, recordingStartedAt = SystemClock.elapsedRealtime()) }
            watchStorage()
        } catch (e: Exception) {
            Log.e(TAG, "start recording failed", e)
            recorder.stop()
            pending.pfd.close()
            slowMoScratchFile?.delete() ?: MediaSaver.delete(ctx, pending.uri)
            slowMoScratchFile = null
            slowMoScratchProfile = null
            slowMoScratchLocation = null
            _ui.update { it.copy(message = ctx.getString(R.string.error_recorder, e.message ?: "")) }
        }
    }

    /**
     * Ends the recording while the file can still be finished: on a full /data the muxer cannot write the index and
     * the whole clip is lost (and the system starts failing). Checked every 2 s, well inside the reserve's 20 s.
     */
    private fun watchStorage() {
        storageWatch?.cancel()
        storageWatch = viewModelScope.launch {
            while (_ui.value.recording) {
                delay(2_000)
                if (!_ui.value.recording) break
                val free = withContext(Dispatchers.IO) { freeBytes() }
                if (free < storageReserve()) {
                    Log.w(TAG, "storage almost full (${free shr 20} MB free): stopping the recording")
                    // not cancelled by the stop below (it is this coroutine)
                    storageWatch = null
                    stopRecordingInternal()
                    _ui.update { it.copy(message = ctx.getString(R.string.error_storage_stopped)) }
                    break
                }
            }
        }
    }

    private fun startStabDump(spec: SessionSpec, orientation: Int) {
        val cm = ctx.getSystemService(android.hardware.camera2.CameraManager::class.java)
        val info = buildString {
            append("camera ${spec.cameraId} record ${spec.recordSize} analysis ${spec.analysisSize} fps ${spec.fps}\n")
            append("orientationHint $orientation\n")
            val ids = listOf(spec.cameraId) + runCatching { cm.getCameraCharacteristics(spec.cameraId).physicalCameraIds }
                .getOrDefault(emptySet())
            for (id in ids) {
                val c = runCatching { cm.getCameraCharacteristics(id) }.getOrNull() ?: continue
                append("id $id: orientation ${c[android.hardware.camera2.CameraCharacteristics.SENSOR_ORIENTATION]}")
                append(" active ${c[android.hardware.camera2.CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE]}")
                append(" intrinsics ${c[android.hardware.camera2.CameraCharacteristics.LENS_INTRINSIC_CALIBRATION]?.joinToString(",")}")
                append(" focal ${c[android.hardware.camera2.CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS]?.joinToString(",")}")
                append(" physical ${c[android.hardware.camera2.CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE]}")
                append(" pose ${c[android.hardware.camera2.CameraCharacteristics.LENS_POSE_ROTATION]?.joinToString(",")}")
                append(" tsSource ${c[android.hardware.camera2.CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE]}\n")
            }
        }
        val dump = org.xpeng.camera.camera.StabDump(ctx, sensors, info)
        stabDump = dump
        engine.frameTap = dump::onFrame
        Log.i(TAG, "stabilization dump: ${dump.dir}")
    }

    private fun stopStabDump() {
        engine.frameTap = null
        stabDump?.stop()
        stabDump = null
    }

    /** The stabilizer for this session's encoder surface: the current one if it fits, else a new one (or none). */
    private suspend fun stabilizerFor(spec: SessionSpec, encoder: android.view.Surface): VideoStabilizer? {
        val info = engine.catalog.byId(spec.cameraId) ?: return null
        val stream = spec.stabStream ?: return null
        val out = spec.recordSize ?: return null
        val fps = spec.fps.upper
        stabilizer?.let { s ->
            val k = s.key
            if (k.cameraId == spec.cameraId && k.stream == stream && k.out == out && k.fps == fps && k.encoder === encoder &&
                k.tuning == stabProps
            ) {
                return s
            }
            // other tuning on the same session: the camera must stop streaming to it first
            if (appliedRecordSurface === s.inputSurface && engine.hasSession) {
                engine.closeSession()
                appliedSpec = null
                appliedRecordSurface = null
            }
        }
        closeStabilizer()
        return VideoStabilizer.create(info, stream, out, fps, encoder, stabProps, ctx.getExternalFilesDir(null))
            ?.also { stabilizer = it }
    }

    /** Only when no session streams to it (and before the encoder it draws into is released). */
    private fun closeStabilizer() {
        val s = stabilizer ?: return
        stabilizer = null
        s.close()
    }

    private suspend fun stopRecordingInternal() {
        val pending = pendingVideo ?: run {
            _ui.update { it.copy(recording = false) }
            return
        }
        pendingVideo = null
        storageWatch?.cancel()
        storageWatch = null
        engine.setRecording(false)
        stopStabDump()
        val ok = recorder.stop()
        // the stabilizer's copy of the first frame: the new file need not be decoded (see VideoStabilizer.thumbnail)
        val stabThumb = stabilizer?.let { s ->
            Log.i(TAG, s.stats())
            s.thumbnail(recordingOrientation)
        }
        val scratch = slowMoScratchFile
        val scratchProfile = slowMoScratchProfile
        val scratchLoc = slowMoScratchLocation
        val scratchTimeLapse = timeLapseScratch
        slowMoScratchFile = null
        slowMoScratchProfile = null
        slowMoScratchLocation = null
        timeLapseScratch = false
        withContext(Dispatchers.IO) {
            pending.pfd.close()
            if (scratch == null) {
                if (ok) MediaSaver.publish(ctx, pending.uri) else MediaSaver.delete(ctx, pending.uri)
            }
        }
        if (_ui.value.settings.shutterSound) sound.play(MediaActionSound.STOP_VIDEO_RECORDING)
        _ui.update { it.copy(recording = false) }
        if (scratch != null && scratchTimeLapse) {
            val clip = if (ok) withContext(Dispatchers.IO) { runCatching { SuperSlowMotion.probe(scratch) }.getOrNull() } else null
            if (clip == null) {
                scratch.delete()
                if (ok) _ui.update { it.copy(message = ctx.getString(R.string.error_save)) }
                return
            }
            _ui.update {
                it.copy(
                    pendingTimeLapse = PendingTimeLapse(
                        file = scratch,
                        codec = it.settings.videoCodec,
                        durationMs = clip.durationMs,
                        rotation = clip.rotation,
                        hasAudio = clip.hasAudio,
                        location = scratchLoc,
                        speed = it.settings.timelapseSpeed,
                        videoHeight = appliedSpec?.recordSize?.let { sz -> minOf(sz.width, sz.height) } ?: 0,
                    ),
                )
            }
            return
        }
        if (scratch != null) {
            if (!ok || scratchProfile == null) {
                scratch.delete()
                return
            }
            val clip = withContext(Dispatchers.IO) {
                runCatching { SuperSlowMotion.probe(scratch) }.getOrNull()
            }
            if (clip == null) {
                scratch.delete()
                _ui.update { it.copy(message = ctx.getString(R.string.error_save)) }
                return
            }
            val codec = _ui.value.settings.videoCodec
            val npuOk = scratchProfile.factor > 1 && NnService.available(ctx)
            _ui.update {
                it.copy(
                    pendingSlowMo = PendingSlowMo(
                        file = scratch,
                        profile = scratchProfile,
                        codec = codec,
                        durationMs = clip.durationMs,
                        rotation = clip.rotation,
                        hasAudio = clip.hasAudio,
                        location = scratchLoc,
                        npuAvailable = npuOk,
                    ),
                )
            }
            return
        }
        if (ok) {
            reportIntentResult(pending.uri, MediaSaver.MIME_MP4)
            if (stabThumb != null) {
                _ui.update { it.copy(thumbnail = stabThumb, lastUri = pending.uri, lastMime = MediaSaver.MIME_MP4) }
            } else if ((recorder.encoderSize?.height ?: 0) >= 4320) {
                // MediaProvider would decode the new 8K file for it, and the resource manager takes the session's
                // 8K encoder away for that decoder: the button opens the clip now, its picture comes later
                deferredThumbnail = pending.uri
                _ui.update { it.copy(lastUri = pending.uri, lastMime = MediaSaver.MIME_MP4) }
            } else {
                updateThumbnail(pending.uri, MediaSaver.MIME_MP4)
            }
        }
    }

    /** The deferred 8K thumbnail, once no 8K encoder is alive. */
    private fun loadDeferredThumbnail() {
        val uri = deferredThumbnail ?: return
        if ((recorder.encoderSize?.height ?: 0) >= 4320) return
        deferredThumbnail = null
        viewModelScope.launch { if (_ui.value.lastUri == uri) updateThumbnail(uri, MediaSaver.MIME_MP4) }
    }

    // ---------------------------------------------------------------------------------------------------------
    // gallery

    private suspend fun updateThumbnail(uri: Uri, mime: String) {
        val bmp = withContext(Dispatchers.IO) { MediaSaver.thumbnail(ctx, uri) }
        _ui.update { it.copy(thumbnail = bmp ?: it.thumbnail, lastUri = uri, lastMime = mime) }
    }

    private suspend fun loadLastCapture() {
        val proj = arrayOf(MediaStore.Files.FileColumns._ID, MediaStore.Files.FileColumns.MEDIA_TYPE)
        val sel = "${MediaStore.MediaColumns.RELATIVE_PATH} = ? AND ${MediaStore.MediaColumns.IS_PENDING} = 0"
        try {
            ctx.contentResolver.query(
                MediaStore.Files.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY),
                proj, sel, arrayOf("DCIM/Camera/"), "${MediaStore.MediaColumns.DATE_ADDED} DESC",
            )?.use { c ->
                if (c.moveToFirst()) {
                    val id = c.getLong(0)
                    val video = c.getInt(1) == MediaStore.Files.FileColumns.MEDIA_TYPE_VIDEO
                    val base = if (video) MediaStore.Video.Media.EXTERNAL_CONTENT_URI else MediaStore.Images.Media.EXTERNAL_CONTENT_URI
                    updateThumbnail(ContentUris.withAppendedId(base, id), if (video) MediaSaver.MIME_MP4 else MediaSaver.MIME_JPEG)
                }
            }
        } catch (e: Exception) {
            Log.w(TAG, "last capture lookup failed", e)
        }
    }

    fun galleryIntent(): Intent? {
        val st = _ui.value
        val uri = st.lastUri ?: return null
        return Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, st.lastMime ?: MediaSaver.MIME_JPEG)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // hardware keys

    /** Saves the pending slow-motion recording with a blocking live-progress processing popup. */
    fun savePendingSlowMo(startFraction: Float, endFraction: Float) {
        val pending = _ui.value.pendingSlowMo ?: return
        // the slowed part keeps every frame (more with interpolation), the rest one in captureFps / 30
        val span = (endFraction - startFraction).coerceIn(0f, 1f)
        if (!roomToExport(pending.file, span * pending.profile.factor.coerceAtLeast(1) + (1f - span))) return
        val cancelFlag = java.util.concurrent.atomic.AtomicBoolean(false)
        slowMoCancelFlag = cancelFlag
        _ui.update {
            it.copy(
                pendingSlowMo = null,
                slowMoExport = SlowMoExportState(
                    profile = pending.profile,
                    npuAvailable = pending.npuAvailable,
                    startedAtMs = SystemClock.elapsedRealtime(),
                ),
            )
        }
        viewModelScope.launch {
            ProcessingQueue.reserve()
            ProcessingQueue.submit(MediaSaver.MIME_MP4) {
                var savedUri: Uri? = null
                val onProgress: (SuperSlowMotion.Progress) -> Unit = { p ->
                    _ui.update { st ->
                        st.copy(
                            slowMoExport = st.slowMoExport?.copy(
                                progress = p.fraction,
                                framesDone = p.framesDone,
                                totalFrames = p.totalFrames,
                                stage = p.stage,
                            ),
                        )
                    }
                }
                try {
                    savedUri = try {
                        SuperSlowMotion.process(
                            ctx, pending.file, pending.profile, pending.codec,
                            startFraction, endFraction, pending.location, cancelFlag, onProgress,
                        )
                    } catch (e: Exception) {
                        if (cancelFlag.get()) {
                            null
                        } else {
                            Log.w(TAG, "slow motion export failed, retrying once", e)
                            SuperSlowMotion.process(
                                ctx, pending.file, pending.profile, pending.codec,
                                startFraction, endFraction, pending.location, cancelFlag, onProgress,
                            )
                        }
                    }
                    savedUri
                } finally {
                    pending.file.delete()
                    if (slowMoCancelFlag === cancelFlag) slowMoCancelFlag = null
                    _ui.update { st ->
                        st.copy(
                            slowMoExport = null,
                            message = if (savedUri != null) ctx.getString(R.string.slow_mo_saved) else st.message,
                        )
                    }
                }
            }
        }
    }

    /** Cancels an active slow-motion export cleanly. */
    fun cancelSlowMoExport() {
        slowMoCancelFlag?.set(true)
        _ui.update { it.copy(slowMoExport = it.slowMoExport?.copy(cancelling = true)) }
    }

    /** Discards the pending slow-motion scratch recording without saving. */
    fun discardPendingSlowMo() {
        val pending = _ui.value.pendingSlowMo ?: return
        _ui.update { it.copy(pendingSlowMo = null) }
        viewModelScope.launch(Dispatchers.IO) { pending.file.delete() }
    }

    /** Saves the pending time-lapse recording with a blocking live-progress processing popup. */
    fun savePendingTimeLapse(startFraction: Float, endFraction: Float, speed: Int) {
        val pending = _ui.value.pendingTimeLapse ?: return
        // one frame in [speed] in the range; up to twice the bytes per frame (every frame a key frame)
        val span = (endFraction - startFraction).coerceIn(0f, 1f)
        if (!roomToExport(pending.file, 2f * ((1f - span) + span / speed.coerceAtLeast(1)))) return
        val cancelFlag = java.util.concurrent.atomic.AtomicBoolean(false)
        timeLapseCancelFlag = cancelFlag
        // the speed chosen last is the next popup's (and the quick panel's) default
        if (speed != _ui.value.settings.timelapseSpeed && speed in TIMELAPSE_SPEEDS) setTimelapseSpeed(speed)
        _ui.update {
            it.copy(
                pendingTimeLapse = null,
                timeLapseExport = TimeLapseExportState(speed = speed, startedAtMs = SystemClock.elapsedRealtime()),
            )
        }
        viewModelScope.launch {
            ProcessingQueue.reserve()
            ProcessingQueue.submit(MediaSaver.MIME_MP4) {
                var savedUri: Uri? = null
                try {
                    // a failure propagates: the queue reports it
                    savedUri = TimeLapse.process(
                        ctx, pending.file, pending.codec, startFraction, endFraction, speed, pending.location, cancelFlag,
                    ) { p ->
                        _ui.update { st ->
                            st.copy(
                                timeLapseExport = st.timeLapseExport?.copy(
                                    progress = p.fraction,
                                    framesDone = p.framesDone,
                                    totalFrames = p.totalFrames,
                                    stage = p.stage,
                                ),
                            )
                        }
                    }
                    savedUri
                } finally {
                    pending.file.delete()
                    if (timeLapseCancelFlag === cancelFlag) timeLapseCancelFlag = null
                    _ui.update { st ->
                        st.copy(
                            timeLapseExport = null,
                            message = if (savedUri != null) ctx.getString(R.string.timelapse_saved) else st.message,
                        )
                    }
                }
            }
        }
    }

    /**
     * Whether the export of [scratch] fits: about [outFraction] of its size, plus the reserve. If not, the popup stays
     * open (an export that fills the storage fails, and the recording is gone with it) and the user is told.
     */
    private fun roomToExport(scratch: java.io.File, outFraction: Float): Boolean {
        val need = (scratch.length() * outFraction.toDouble()).toLong() + (200L shl 20)
        val free = freeBytes()
        if (free >= need) return true
        Log.w(TAG, "export needs ~${need shr 20} MB, ${free shr 20} MB free")
        _ui.update { it.copy(message = ctx.getString(R.string.error_storage_save)) }
        return false
    }

    /** Cancels an active time-lapse export cleanly. */
    fun cancelTimeLapseExport() {
        timeLapseCancelFlag?.set(true)
        _ui.update { it.copy(timeLapseExport = it.timeLapseExport?.copy(cancelling = true)) }
    }

    /** Discards the pending time-lapse scratch recording without saving. */
    fun discardPendingTimeLapse() {
        val pending = _ui.value.pendingTimeLapse ?: return
        _ui.update { it.copy(pendingTimeLapse = null) }
        viewModelScope.launch(Dispatchers.IO) { pending.file.delete() }
    }

    /** Returns true when the key was used. */
    fun onVolumeKey(up: Boolean): Boolean {
        if (_ui.value.postRecordingDialog) return true
        return when (_ui.value.settings.volumeKeys) {
            VolumeKeyAction.SHUTTER -> {
                onShutter(); true
            }
            VolumeKeyAction.ZOOM -> {
                setZoom(_ui.value.zoom * if (up) 1.25f else 0.8f); true
            }
            VolumeKeyAction.VOLUME -> false
        }
    }

    private companion object {
        const val TAG = "CameraViewModel"

        /** ISO x exposure time (s) from which the front camera's flash fires on auto. */
        const val SCREEN_FLASH_LIGHT = 40.0

        /** Night: longest frame handheld at 1x (shorter when zoomed), and on a support. */
        const val NIGHT_HANDHELD_EXPOSURE_NS = 125_000_000L
        const val NIGHT_STEADY_EXPOSURE_NS = 250_000_000L
        /** Night: the average blur per frame the exposure is metered for (see meteredNightExposure). */
        const val NIGHT_BLUR_TARGET_PX = 6.0

        /** Highest manual ISO (the sensor's analog ceiling); the rest of the gain is applied after the merge. */
        const val NIGHT_MAX_ISO = 1600

        /** Auto HDR: when more than this share of the newest frame is clipped, add this many frames 2 EV darker. */
        const val HDR_CLIP_SHARE = 0.01f
        const val HDR_SHORT_FRAMES = 3
    }
}
