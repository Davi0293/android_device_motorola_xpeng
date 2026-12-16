package org.xpeng.camera.camera

import android.content.Context
import android.location.Location
import android.media.Image
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaExtractor
import android.media.MediaFormat
import android.media.MediaMuxer
import android.net.Uri
import android.os.SharedMemory
import android.os.SystemClock
import android.util.Log
import org.xpeng.camera.model.SlowMotionProfile
import org.xpeng.camera.model.VideoCodec
import org.xpeng.camera.nativelib.NativeLib
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread
import kotlin.math.roundToLong

/**
 * Slow-motion processor: turns a high-speed recording (120 / 240 / 360 fps captured at 1x real-time with audio)
 * into a 30 fps gallery video where the user-selected range [startFraction..endFraction] plays in slow motion
 * (4x / 8x / 12x native HFR, or 32x = 960 fps using Hexagon V68 NPU RIFE optical flow overlapped concurrently with
 * fused multi-threaded warping and hardware encoding) and the rest plays at normal 1x speed with faded audio.
 */
object SuperSlowMotion {
    private const val TAG = "SuperSlowMotion"
    private const val TIMEOUT_US = 10_000L
    private const val PLAYBACK_FPS = 30
    private const val FRAME_US = 1_000_000L / PLAYBACK_FPS
    private const val AUDIO_SAMPLE_RATE = 48_000
    private const val AUDIO_CHANNELS = 2
    private const val AUDIO_FADE_MS = 80L

    enum class ExportStage { VIDEO, AUDIO, FINALIZING }

    data class Progress(
        val fraction: Float,
        val framesDone: Int,
        val totalFrames: Int,
        val stage: ExportStage,
    )

    /** Probes a scratch MP4 for its duration (ms), rotation (deg), and whether it contains an audio track. */
    data class ClipInfo(val durationMs: Long, val rotation: Int, val hasAudio: Boolean)

    private sealed class WorkItem {
        class Single(val slot: Int, val releaseSlot: Boolean) : WorkItem()
        class Pair(val slot0: Int, val slot1: Int, val flowIdx: Int) : WorkItem()
        class Release(val slot: Int) : WorkItem()
        object End : WorkItem()
    }

    /**
     * Configures codec for maximum throughput: realtime priority (0) + 240 fps operating rate so SM8350 Venus video
     * hardware clocks to max OPP instead of throttling at background priority (1).
     */
    private fun configureFast(codec: MediaCodec, format: MediaFormat, flags: Int) {
        val attempts = listOf(0 to 240, 0 to 120, 0 to 0)
        for ((prio, rate) in attempts) {
            try {
                val fast = MediaFormat(format).apply {
                    setInteger(MediaFormat.KEY_PRIORITY, prio)
                    if (rate > 0) setInteger(MediaFormat.KEY_OPERATING_RATE, rate)
                }
                codec.configure(fast, null, null, flags)
                return
            } catch (_: Exception) {
                codec.reset()
            }
        }
        codec.configure(format, null, null, flags)
    }

    fun probe(input: File): ClipInfo {
        val ex = MediaExtractor()
        return try {
            ex.setDataSource(input.absolutePath)
            var vTrack = -1
            var hasAudio = false
            var rotation = 0
            var fmtDurUs = 0L
            for (i in 0 until ex.trackCount) {
                val f = ex.getTrackFormat(i)
                val mime = f.getString(MediaFormat.KEY_MIME) ?: continue
                if (mime.startsWith("video/") && vTrack < 0) {
                    vTrack = i
                    if (f.containsKey(MediaFormat.KEY_ROTATION)) rotation = f.getInteger(MediaFormat.KEY_ROTATION)
                    if (f.containsKey(MediaFormat.KEY_DURATION)) fmtDurUs = f.getLong(MediaFormat.KEY_DURATION)
                } else if (mime.startsWith("audio/")) {
                    hasAudio = true
                }
            }
            var durUs = fmtDurUs
            if (vTrack >= 0) {
                ex.selectTrack(vTrack)
                var first = -1L
                var last = -1L
                while (true) {
                    val t = ex.sampleTime
                    if (t < 0) break
                    if (first < 0) first = t
                    if (t > last) last = t
                    if (!ex.advance()) break
                }
                if (first >= 0 && last > first) durUs = last - first
            }
            ClipInfo((durUs / 1000L).coerceAtLeast(100L), rotation, hasAudio)
        } finally {
            ex.release()
        }
    }

    fun process(
        context: Context,
        input: File,
        profile: SlowMotionProfile,
        codec: VideoCodec,
        startFraction: Float = 0f,
        endFraction: Float = 1f,
        location: Location? = null,
        cancelled: AtomicBoolean = AtomicBoolean(false),
        onProgress: ((Progress) -> Unit)? = null,
    ): Uri? {
        val sFrac = startFraction.coerceIn(0f, 0.99f)
        val eFrac = endFraction.coerceIn((sFrac + 0.01f).coerceAtMost(1f), 1f)
        val fullSlow = sFrac <= 0.005f && eFrac >= 0.995f
        val factor = profile.factor.coerceAtLeast(1)

        // Fast-path: full-video native high-speed (120/240/360 fps) needs zero re-encoding — remux with stretched PTS.
        if (factor == 1 && fullSlow) {
            return remuxFullSlow(context, input, profile.captureFps, location, cancelled, onProgress)
        }

        val t0 = SystemClock.elapsedRealtime()
        val scan = scanTracks(input, sFrac, eFrac, factor)
        val durationUs = (scan.lastPtsUs - scan.firstPtsUs).coerceAtLeast(FRAME_US)
        val slowStartUs = (durationUs * sFrac.toDouble()).roundToLong()
        val slowEndUs = (durationUs * eFrac.toDouble()).roundToLong().coerceAtLeast(slowStartUs + FRAME_US)
        val includeAudio = scan.audioTrack >= 0
        val expectedOutFrames = scan.expectedOutFrames.coerceAtLeast(1)

        onProgress?.invoke(Progress(0f, 0, expectedOutFrames, ExportStage.VIDEO))

        val extractor = MediaExtractor().apply { setDataSource(input.absolutePath) }
        extractor.selectTrack(scan.videoTrack)
        val inFormat = extractor.getTrackFormat(scan.videoTrack)
        val width = inFormat.getInteger(MediaFormat.KEY_WIDTH)
        val height = inFormat.getInteger(MediaFormat.KEY_HEIGHT)
        val rotation = scan.rotation

        val decoder = MediaCodec.createDecoderByType(inFormat.getString(MediaFormat.KEY_MIME)!!)
        inFormat.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
        configureFast(decoder, inFormat, 0)

        val outMime = if (codec == VideoCodec.HEVC) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
        val outBitrate = if (height >= 1080) 32_000_000 else 18_000_000
        val encoder = MediaCodec.createEncoderByType(outMime)
        configureFast(
            encoder,
            MediaFormat.createVideoFormat(outMime, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
                setInteger(MediaFormat.KEY_BIT_RATE, outBitrate)
                setInteger(MediaFormat.KEY_FRAME_RATE, PLAYBACK_FPS)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
            },
            MediaCodec.CONFIGURE_FLAG_ENCODE,
        )

        val pending = MediaSaver.createVideo(context, System.currentTimeMillis()) ?: error("cannot create the video")
        val muxer = MediaMuxer(pending.pfd.fileDescriptor, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        muxer.setOrientationHint(rotation)
        location?.let { muxer.setLocation(it.latitude.toFloat(), it.longitude.toFloat()) }

        // Setup Hexagon V68 NPU pipelined path when factor > 1 and VFI model is available.
        val debugProps = DebugProps.read()
        var npuActive = false
        var npuHeld = false
        var vfiW = 0
        var vfiH = 0
        val poolSlots = 4
        val flowSlots = 2
        var yuvPool = 0L
        var fallbackInterp = 0L
        val rgbaShms = arrayOfNulls<SharedMemory>(poolSlots)
        val rgbaMaps = arrayOfNulls<ByteBuffer>(poolSlots)
        val flowShms = arrayOfNulls<SharedMemory>(flowSlots)
        val flowMaps = arrayOfNulls<ByteBuffer>(flowSlots)

        if (factor > 1) {
            if (debugProps["vfi_npu"] != "0" && NnService.available(context) && NnService.acquire(context, NnService.VFI)) {
                npuHeld = true
                val sz = runCatching { NnService.vfiSizes() }.getOrNull()
                if (sz != null) {
                    runCatching {
                        vfiW = sz.inW
                        vfiH = sz.inH
                        yuvPool = NativeLib.yuvPoolCreate(width, height, poolSlots)
                        check(yuvPool != 0L) { "yuvPoolCreate failed" }
                        for (k in 0 until poolSlots) {
                            rgbaShms[k] = SharedMemory.create("xpcam-vfi-in-$k", vfiW * vfiH * 4)
                            rgbaMaps[k] = rgbaShms[k]!!.mapReadWrite()
                        }
                        for (k in 0 until flowSlots) {
                            flowShms[k] = SharedMemory.create("xpcam-vfi-out-$k", 5 * sz.outW * sz.outH * 4)
                            flowMaps[k] = flowShms[k]!!.mapReadOnly().order(ByteOrder.nativeOrder())
                        }
                        npuActive = true
                        Log.i(TAG, "VFI NPU pipelined enabled (${vfiW}x$vfiH -> ${sz.outW}x${sz.outH})")
                    }.onFailure {
                        Log.w(TAG, "VFI NPU setup failed, falling back to OpenCL/CPU", it)
                    }
                }
            }
            if (!npuActive) {
                fallbackInterp = NativeLib.interpCreate(width, height, debugProps["interpgpu"] != "0")
            }
        }

        var muxVideoTrack = -1
        var muxAudioTrack = -1
        var muxerStarted = false
        var written = 0L
        var npuCalls = 0
        var npuRunMs = 0.0
        var warpNs = 0L
        var waitEncNs = 0L
        var pushNs = 0L
        var decWaitNs = 0L
        var audioMs = 0L
        var ok = false
        val info = MediaCodec.BufferInfo()
        val queueExec = Executors.newSingleThreadExecutor { Thread(it, "ssm-queue") }
        val failure = AtomicReference<Throwable?>(null)
        val abort = AtomicBoolean(false)
        var drainer: Thread? = null
        var consumer: Thread? = null
        val outInfo = MediaCodec.BufferInfo()
        val videoWeight = if (includeAudio) 0.92f else 0.97f
        var lastProgressMs = 0L

        fun reportVideoProgress(frames: Int, force: Boolean = false) {
            val cb = onProgress ?: return
            val now = SystemClock.elapsedRealtime()
            if (!force && now - lastProgressMs < 60L) return
            lastProgressMs = now
            val frac = (frames.toFloat() / expectedOutFrames).coerceIn(0f, 1f) * videoWeight
            cb(Progress(frac, frames.coerceAtMost(expectedOutFrames), expectedOutFrames, ExportStage.VIDEO))
        }

        fun drainEncoder() {
            while (!abort.get() && !cancelled.get()) {
                val i = encoder.dequeueOutputBuffer(outInfo, TIMEOUT_US)
                when {
                    i == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                        muxVideoTrack = muxer.addTrack(encoder.outputFormat)
                        if (includeAudio) muxAudioTrack = muxer.addTrack(aacOutputFormat())
                        muxer.start()
                        muxerStarted = true
                    }
                    i >= 0 -> {
                        val buf = encoder.getOutputBuffer(i)!!
                        if (outInfo.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0 && outInfo.size > 0 && muxVideoTrack >= 0) {
                            muxer.writeSampleData(muxVideoTrack, buf, outInfo)
                        }
                        encoder.releaseOutputBuffer(i, false)
                        if (outInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) return
                    }
                }
            }
        }
        fun checkFailure() {
            failure.get()?.let { throw it }
        }

        var encBufSize = -1
        fun dequeueAndEncode(fill: (Image.Plane, Image.Plane, Image.Plane) -> Unit) {
            while (!cancelled.get()) {
                val w0 = System.nanoTime()
                val i = encoder.dequeueInputBuffer(TIMEOUT_US)
                waitEncNs += System.nanoTime() - w0
                if (i < 0) {
                    checkFailure()
                    continue
                }
                if (encBufSize <= 0) {
                    encBufSize = encoder.getInputBuffer(i)?.capacity() ?: (width * height * 3 / 2)
                    Log.i(TAG, "encoder input buffer capacity=$encBufSize (raw=${width * height * 3 / 2})")
                }
                val img = encoder.getInputImage(i) ?: error("no encoder input image")
                val p = img.planes
                val i0 = System.nanoTime()
                fill(p[0], p[1], p[2])
                warpNs += System.nanoTime() - i0
                val pts = written * 1_000_000L / PLAYBACK_FPS
                val size = encBufSize
                queueExec.execute {
                    try {
                        encoder.queueInputBuffer(i, 0, size, pts, 0)
                    } catch (err: Throwable) {
                        failure.compareAndSet(null, err)
                    }
                }
                written++
                reportVideoProgress(written.toInt())
                return
            }
        }

        // Exact input->output boundaries of the slowed segment for sample-accurate audio sync.
        var inSlowFirstUs = -1L
        var inSlowLastUs = -1L
        var outSlowStartUs = -1L
        var outSlowEndUs = -1L

        try {
            decoder.start()
            encoder.start()
            drainer = thread(name = "ssm-drain") {
                try {
                    drainEncoder()
                } catch (err: Throwable) {
                    failure.compareAndSet(null, err)
                }
            }

            if (npuActive) {
                val freeFrames = ArrayBlockingQueue<Int>(poolSlots).apply {
                    for (k in 0 until poolSlots) add(k)
                }
                val freeFlows = ArrayBlockingQueue<Int>(flowSlots).apply {
                    for (k in 0 until flowSlots) add(k)
                }
                val workQueue = ArrayBlockingQueue<WorkItem>(poolSlots + 2)

                consumer = thread(name = "ssm-warp") {
                    try {
                        while (!abort.get() && !cancelled.get()) {
                            val item = workQueue.poll(20, TimeUnit.MILLISECONDS) ?: continue
                            when (item) {
                                is WorkItem.Single -> {
                                    dequeueAndEncode { yP, uP, vP ->
                                        NativeLib.yuvPoolWrite(
                                            yuvPool, item.slot, yP.buffer, yP.rowStride,
                                            uP.buffer, vP.buffer, uP.rowStride, uP.pixelStride,
                                        )
                                    }
                                    if (item.releaseSlot) freeFrames.put(item.slot)
                                }
                                is WorkItem.Pair -> {
                                    val fm = flowMaps[item.flowIdx]!!
                                    NativeLib.yuvPoolPrepareFlow(yuvPool, fm, vfiW, vfiH)
                                    freeFlows.put(item.flowIdx)
                                    for (k in 1 until factor) {
                                        if (cancelled.get()) break
                                        val t = k.toFloat() / factor
                                        dequeueAndEncode { yP, uP, vP ->
                                            NativeLib.yuvPoolWarpNeural(
                                                yuvPool, item.slot0, item.slot1, t,
                                                yP.buffer, yP.rowStride, uP.buffer, vP.buffer, uP.rowStride, uP.pixelStride,
                                            )
                                        }
                                    }
                                    if (!cancelled.get()) {
                                        dequeueAndEncode { yP, uP, vP ->
                                            NativeLib.yuvPoolWrite(
                                                yuvPool, item.slot1, yP.buffer, yP.rowStride,
                                                uP.buffer, vP.buffer, uP.rowStride, uP.pixelStride,
                                            )
                                        }
                                    }
                                    freeFrames.put(item.slot0)
                                }
                                is WorkItem.Release -> freeFrames.put(item.slot)
                                WorkItem.End -> break
                            }
                        }
                    } catch (err: Throwable) {
                        failure.compareAndSet(null, err)
                    }
                }

                var inputDone = false
                var decoded = 0
                var nextNormalUs = 0L
                var prevSlowSlot = -1
                var logicalWritten = 0L

                fun takeFreeFrame(): Int? {
                    while (!abort.get() && !cancelled.get()) {
                        checkFailure()
                        val s = freeFrames.poll(20, TimeUnit.MILLISECONDS)
                        if (s != null) return s
                    }
                    return null
                }
                fun takeFreeFlow(): Int? {
                    while (!abort.get() && !cancelled.get()) {
                        checkFailure()
                        val s = freeFlows.poll(20, TimeUnit.MILLISECONDS)
                        if (s != null) return s
                    }
                    return null
                }

                while (!cancelled.get()) {
                    if (!inputDone) {
                        val i = decoder.dequeueInputBuffer(TIMEOUT_US)
                        if (i >= 0) {
                            val n = extractor.readSampleData(decoder.getInputBuffer(i)!!, 0)
                            if (n < 0) {
                                decoder.queueInputBuffer(i, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                                inputDone = true
                            } else {
                                decoder.queueInputBuffer(i, 0, n, extractor.sampleTime, 0)
                                extractor.advance()
                            }
                        }
                    }
                    val d0 = System.nanoTime()
                    val o = decoder.dequeueOutputBuffer(info, TIMEOUT_US)
                    decWaitNs += System.nanoTime() - d0
                    if (o >= 0) {
                        val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                        if (info.size > 0) {
                            val relPts = (info.presentationTimeUs - scan.firstPtsUs).coerceAtLeast(0L)
                            val inSlow = relPts in slowStartUs..slowEndUs
                            val keepFrame = inSlow || relPts >= nextNormalUs
                            if (keepFrame) {
                                val slot = takeFreeFrame()
                                if (slot == null) {
                                    decoder.releaseOutputBuffer(o, false)
                                    break
                                }
                                val img: Image = decoder.getOutputImage(o) ?: error("no decoder output image")
                                val p = img.planes
                                val p0 = System.nanoTime()
                                NativeLib.yuvPoolPush(
                                    yuvPool, slot, p[0].buffer, p[0].rowStride,
                                    p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride,
                                )
                                if (inSlow) {
                                    val rb = rgbaMaps[slot]!!
                                    rb.clear()
                                    NativeLib.yuvPoolPackRgba(yuvPool, slot, rb, vfiW, vfiH)
                                }
                                pushNs += System.nanoTime() - p0
                                img.close()
                                decoded++

                                if (inSlow) {
                                    if (inSlowFirstUs < 0) {
                                        inSlowFirstUs = relPts
                                        outSlowStartUs = logicalWritten * 1_000_000L / PLAYBACK_FPS
                                    }
                                    if (prevSlowSlot >= 0) {
                                        val flowIdx = takeFreeFlow()
                                        if (flowIdx == null) {
                                            decoder.releaseOutputBuffer(o, false)
                                            break
                                        }
                                        val res = NnService.vfi(
                                            rgbaShms[prevSlowSlot]!!, rgbaShms[slot]!!, vfiW, vfiH, flowShms[flowIdx]!!,
                                        )
                                        npuRunMs += res.runMs
                                        npuCalls++
                                        workQueue.put(WorkItem.Pair(prevSlowSlot, slot, flowIdx))
                                        logicalWritten += factor
                                    } else {
                                        workQueue.put(WorkItem.Single(slot, releaseSlot = false))
                                        logicalWritten++
                                    }
                                    prevSlowSlot = slot
                                    inSlowLastUs = relPts
                                    outSlowEndUs = logicalWritten * 1_000_000L / PLAYBACK_FPS
                                    nextNormalUs = relPts + FRAME_US
                                } else {
                                    if (prevSlowSlot >= 0) {
                                        workQueue.put(WorkItem.Release(prevSlowSlot))
                                        prevSlowSlot = -1
                                    }
                                    workQueue.put(WorkItem.Single(slot, releaseSlot = true))
                                    logicalWritten++
                                    while (nextNormalUs <= relPts) nextNormalUs += FRAME_US
                                }
                            }
                        }
                        decoder.releaseOutputBuffer(o, false)
                        if (eos) break
                    }
                    checkFailure()
                }

                if (!cancelled.get()) {
                    if (prevSlowSlot >= 0) {
                        workQueue.put(WorkItem.Release(prevSlowSlot))
                        prevSlowSlot = -1
                    }
                    workQueue.put(WorkItem.End)
                }
                consumer.join(30_000)
                checkFailure()
            } else {
                // Direct zero-copy path for native HFR (factor == 1) or fallback OpenCL/CPU path for 960 fps.
                var inputDone = false
                var decoded = 0
                var nextNormalUs = 0L
                var prevWasSlow = false

                while (!cancelled.get()) {
                    if (!inputDone) {
                        val i = decoder.dequeueInputBuffer(TIMEOUT_US)
                        if (i >= 0) {
                            val n = extractor.readSampleData(decoder.getInputBuffer(i)!!, 0)
                            if (n < 0) {
                                decoder.queueInputBuffer(i, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                                inputDone = true
                            } else {
                                decoder.queueInputBuffer(i, 0, n, extractor.sampleTime, 0)
                                extractor.advance()
                            }
                        }
                    }
                    val d0 = System.nanoTime()
                    val o = decoder.dequeueOutputBuffer(info, TIMEOUT_US)
                    decWaitNs += System.nanoTime() - d0
                    if (o >= 0) {
                        val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                        if (info.size > 0) {
                            val relPts = (info.presentationTimeUs - scan.firstPtsUs).coerceAtLeast(0L)
                            val inSlow = relPts in slowStartUs..slowEndUs
                            val keepFrame = inSlow || relPts >= nextNormalUs
                            if (keepFrame) {
                                val img: Image = decoder.getOutputImage(o) ?: error("no decoder output image")
                                val p = img.planes
                                decoded++
                                if (factor == 1) {
                                    if (inSlow && inSlowFirstUs < 0) {
                                        inSlowFirstUs = relPts
                                        outSlowStartUs = written * 1_000_000L / PLAYBACK_FPS
                                    }
                                    // Direct zero-copy transfer straight from decoder Image to encoder Image!
                                    dequeueAndEncode { dyP, duP, dvP ->
                                        NativeLib.copyYuvDirect(
                                            width, height,
                                            p[0].buffer, p[0].rowStride, p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride,
                                            dyP.buffer, dyP.rowStride, duP.buffer, dvP.buffer, duP.rowStride, duP.pixelStride,
                                        )
                                    }
                                    img.close()
                                    if (inSlow) {
                                        inSlowLastUs = relPts
                                        outSlowEndUs = written * 1_000_000L / PLAYBACK_FPS
                                        nextNormalUs = relPts + FRAME_US
                                    } else {
                                        while (nextNormalUs <= relPts) nextNormalUs += FRAME_US
                                    }
                                } else {
                                    // Fallback OpenCL/CPU interpolator for factor > 1 when NPU is unavailable.
                                    val p0 = System.nanoTime()
                                    val ready = NativeLib.interpPush(
                                        fallbackInterp, p[0].buffer, p[0].rowStride,
                                        p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride,
                                    )
                                    pushNs += System.nanoTime() - p0
                                    img.close()
                                    if (inSlow) {
                                        if (inSlowFirstUs < 0) {
                                            inSlowFirstUs = relPts
                                            outSlowStartUs = written * 1_000_000L / PLAYBACK_FPS
                                        }
                                        if (ready && prevWasSlow) {
                                            NativeLib.interpPrepare(fallbackInterp, factor)
                                            for (k in 1 until factor) {
                                                if (cancelled.get()) break
                                                val t = k.toFloat() / factor
                                                dequeueAndEncode { yP, uP, vP ->
                                                    NativeLib.interpWrite(
                                                        fallbackInterp, t, yP.buffer, yP.rowStride,
                                                        uP.buffer, vP.buffer, uP.rowStride, uP.pixelStride,
                                                    )
                                                }
                                            }
                                        }
                                        if (!cancelled.get()) {
                                            dequeueAndEncode { yP, uP, vP ->
                                                NativeLib.interpWrite(
                                                    fallbackInterp, 1f, yP.buffer, yP.rowStride,
                                                    uP.buffer, vP.buffer, uP.rowStride, uP.pixelStride,
                                                )
                                            }
                                        }
                                        inSlowLastUs = relPts
                                        outSlowEndUs = written * 1_000_000L / PLAYBACK_FPS
                                        prevWasSlow = true
                                        nextNormalUs = relPts + FRAME_US
                                    } else {
                                        dequeueAndEncode { yP, uP, vP ->
                                            NativeLib.interpWrite(
                                                fallbackInterp, 1f, yP.buffer, yP.rowStride,
                                                uP.buffer, vP.buffer, uP.rowStride, uP.pixelStride,
                                            )
                                        }
                                        prevWasSlow = false
                                        while (nextNormalUs <= relPts) nextNormalUs += FRAME_US
                                    }
                                }
                            }
                        }
                        decoder.releaseOutputBuffer(o, false)
                        if (eos) break
                    }
                    checkFailure()
                }
            }

            if (!cancelled.get()) {
                reportVideoProgress(expectedOutFrames, force = true)
                // Signal video EOS
                while (!cancelled.get()) {
                    val i = encoder.dequeueInputBuffer(TIMEOUT_US)
                    if (i >= 0) {
                        val pts = written * 1_000_000L / PLAYBACK_FPS
                        queueExec.execute {
                            try {
                                encoder.queueInputBuffer(i, 0, 0, pts, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            } catch (err: Throwable) {
                                failure.compareAndSet(null, err)
                            }
                        }
                        break
                    }
                    checkFailure()
                }
                queueExec.shutdown()
                queueExec.awaitTermination(15, TimeUnit.SECONDS)
                drainer.join(15_000)
                checkFailure()

                val outDurationUs = written * 1_000_000L / PLAYBACK_FPS
                if (includeAudio && muxAudioTrack >= 0 && muxerStarted && written > 0 && !cancelled.get()) {
                    onProgress?.invoke(Progress(videoWeight, expectedOutFrames, expectedOutFrames, ExportStage.AUDIO))
                    val a0 = SystemClock.elapsedRealtime()
                    val sIn = if (inSlowFirstUs >= 0) inSlowFirstUs else slowStartUs
                    val eIn = if (inSlowLastUs >= 0) inSlowLastUs else slowEndUs
                    val sOut = if (outSlowStartUs >= 0) outSlowStartUs else sIn
                    val eOut = if (outSlowEndUs >= 0) outSlowEndUs else outDurationUs
                    runCatching {
                        writeAudioTrack(
                            input, scan.audioTrack, muxer, muxAudioTrack,
                            scan.firstPtsUs, sIn, eIn, sOut, eOut, outDurationUs, cancelled,
                        )
                    }.onFailure {
                        Log.w(TAG, "audio mux failed (video still valid)", it)
                    }
                    audioMs = SystemClock.elapsedRealtime() - a0
                }
                onProgress?.invoke(Progress(0.98f, expectedOutFrames, expectedOutFrames, ExportStage.FINALIZING))
                ok = !cancelled.get() && !drainer.isAlive && written > 0 && muxerStarted
            }

            val summary = (
                "${width}x$height ${profile.fps}fps [%.0f%%..%.0f%%]: $written out at ${PLAYBACK_FPS}fps " +
                    "in ${SystemClock.elapsedRealtime() - t0} ms (NPU $npuCalls calls, %.0f ms; push ${pushNs / 1_000_000} ms, " +
                    "warp+copy ${warpNs / 1_000_000} ms, dec ${decWaitNs / 1_000_000} ms, encWait ${waitEncNs / 1_000_000} ms, " +
                    "audio ${audioMs} ms, ok=$ok, cancelled=${cancelled.get()})"
                ).format(sFrac * 100f, eFrac * 100f, npuRunMs)
            Log.i(TAG, summary)
        } finally {
            abort.set(true)
            consumer?.join(2_000)
            queueExec.shutdownNow()
            queueExec.awaitTermination(2, TimeUnit.SECONDS)
            drainer?.join(2_000)
            for (m in rgbaMaps) m?.let { runCatching { SharedMemory.unmap(it) } }
            for (m in flowMaps) m?.let { runCatching { SharedMemory.unmap(it) } }
            for (s in rgbaShms) s?.close()
            for (s in flowShms) s?.close()
            if (npuHeld) NnService.release(NnService.VFI)
            if (yuvPool != 0L) NativeLib.yuvPoolDestroy(yuvPool)
            if (fallbackInterp != 0L) NativeLib.interpDestroy(fallbackInterp)
            runCatching { decoder.stop() }
            decoder.release()
            runCatching { encoder.stop() }
            encoder.release()
            extractor.release()
            if (muxerStarted) runCatching { muxer.stop() }
            muxer.release()
            pending.pfd.close()
            if (ok) {
                MediaSaver.publish(context, pending.uri)
                onProgress?.invoke(Progress(1f, expectedOutFrames, expectedOutFrames, ExportStage.FINALIZING))
            } else {
                MediaSaver.delete(context, pending.uri)
            }
        }
        return pending.uri.takeIf { ok }
    }

    private data class TrackScan(
        val videoTrack: Int,
        val audioTrack: Int,
        val rotation: Int,
        val firstPtsUs: Long,
        val lastPtsUs: Long,
        val expectedOutFrames: Int,
    )

    private fun scanTracks(input: File, sFrac: Float, eFrac: Float, factor: Int): TrackScan {
        val ex = MediaExtractor()
        return try {
            ex.setDataSource(input.absolutePath)
            var vTrack = -1
            var aTrack = -1
            var rotation = 0
            for (i in 0 until ex.trackCount) {
                val f = ex.getTrackFormat(i)
                val mime = f.getString(MediaFormat.KEY_MIME) ?: continue
                if (mime.startsWith("video/") && vTrack < 0) {
                    vTrack = i
                    if (f.containsKey(MediaFormat.KEY_ROTATION)) rotation = f.getInteger(MediaFormat.KEY_ROTATION)
                } else if (mime.startsWith("audio/") && aTrack < 0) {
                    aTrack = i
                }
            }
            require(vTrack >= 0) { "no video track" }
            ex.selectTrack(vTrack)
            val ptsList = ArrayList<Long>(512)
            while (true) {
                val t = ex.sampleTime
                if (t < 0) break
                ptsList.add(t)
                if (!ex.advance()) break
            }
            ptsList.sort()
            val first = ptsList.firstOrNull()?.coerceAtLeast(0L) ?: 0L
            val last = ptsList.lastOrNull()?.coerceAtLeast(first) ?: first
            val durUs = (last - first).coerceAtLeast(FRAME_US)
            val slowStartUs = (durUs * sFrac.toDouble()).roundToLong()
            val slowEndUs = (durUs * eFrac.toDouble()).roundToLong().coerceAtLeast(slowStartUs + FRAME_US)
            var nextNormalUs = 0L
            var prevSlow = false
            var outFrames = 0
            for (raw in ptsList) {
                val rel = (raw - first).coerceAtLeast(0L)
                val inSlow = rel in slowStartUs..slowEndUs
                if (inSlow) {
                    outFrames += if (prevSlow && factor > 1) factor else 1
                    prevSlow = true
                    nextNormalUs = rel + FRAME_US
                } else if (rel >= nextNormalUs) {
                    outFrames++
                    prevSlow = false
                    while (nextNormalUs <= rel) nextNormalUs += FRAME_US
                }
            }
            TrackScan(vTrack, aTrack, rotation, first, last, outFrames.coerceAtLeast(1))
        } finally {
            ex.release()
        }
    }

    /** Zero-copy remux for full-video native HFR (120/240/360 fps): stretches timestamps to 30 fps + slows audio. */
    private fun remuxFullSlow(
        context: Context,
        input: File,
        captureFps: Int,
        location: Location?,
        cancelled: AtomicBoolean,
        onProgress: ((Progress) -> Unit)?,
    ): Uri? {
        val t0 = SystemClock.elapsedRealtime()
        val scan = scanTracks(input, 0f, 1f, 1)
        val total = scan.expectedOutFrames.coerceAtLeast(1)
        val includeAudio = scan.audioTrack >= 0
        onProgress?.invoke(Progress(0f, 0, total, ExportStage.VIDEO))

        val ex = MediaExtractor().apply { setDataSource(input.absolutePath) }
        val fmt = ex.getTrackFormat(scan.videoTrack)
        ex.selectTrack(scan.videoTrack)

        val pending = MediaSaver.createVideo(context, System.currentTimeMillis()) ?: run {
            ex.release()
            error("cannot create the video")
        }
        val muxer = MediaMuxer(pending.pfd.fileDescriptor, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        muxer.setOrientationHint(scan.rotation)
        location?.let { muxer.setLocation(it.latitude.toFloat(), it.longitude.toFloat()) }
        var started = false
        var frames = 0
        var ok = false
        try {
            val outTrack = muxer.addTrack(fmt)
            val muxAudioTrack = if (includeAudio) muxer.addTrack(aacOutputFormat()) else -1
            muxer.start()
            started = true
            val maxSize = if (fmt.containsKey(MediaFormat.KEY_MAX_INPUT_SIZE)) {
                fmt.getInteger(MediaFormat.KEY_MAX_INPUT_SIZE).coerceAtLeast(2 * 1024 * 1024)
            } else {
                4 * 1024 * 1024
            }
            val buf = ByteBuffer.allocateDirect(maxSize)
            val info = MediaCodec.BufferInfo()
            val stretch = captureFps.toDouble() / PLAYBACK_FPS
            var firstPts = -1L
            var lastRawPts = 0L
            var lastOutPts = 0L
            while (!cancelled.get()) {
                buf.clear()
                val n = ex.readSampleData(buf, 0)
                if (n < 0) break
                val rawPts = ex.sampleTime
                if (firstPts < 0) firstPts = rawPts
                lastRawPts = rawPts
                info.offset = 0
                info.size = n
                lastOutPts = ((rawPts - firstPts) * stretch).roundToLong()
                info.presentationTimeUs = lastOutPts
                info.flags = if (ex.sampleFlags and MediaExtractor.SAMPLE_FLAG_SYNC != 0) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0
                muxer.writeSampleData(outTrack, buf, info)
                frames++
                if (frames % 16 == 0) {
                    val vWeight = if (includeAudio) 0.80f else 0.98f
                    onProgress?.invoke(Progress((frames.toFloat() / total).coerceIn(0f, 1f) * vWeight, frames.coerceAtMost(total), total, ExportStage.VIDEO))
                }
                if (!ex.advance()) break
            }
            if (includeAudio && muxAudioTrack >= 0 && frames > 0 && !cancelled.get()) {
                onProgress?.invoke(Progress(0.85f, total, total, ExportStage.AUDIO))
                val inDurUs = (lastRawPts - firstPts).coerceAtLeast(FRAME_US)
                val outDurUs = (lastOutPts + FRAME_US).coerceAtLeast(FRAME_US)
                runCatching {
                    writeAudioTrack(
                        input, scan.audioTrack, muxer, muxAudioTrack,
                        firstPts.coerceAtLeast(0L), 0L, inDurUs, 0L, outDurUs, outDurUs, cancelled,
                    )
                }.onFailure {
                    Log.w(TAG, "full-slow audio mux failed (video still valid)", it)
                }
            }
            ok = !cancelled.get() && frames > 0
            Log.i(TAG, "remux full slow (${captureFps}fps -> ${PLAYBACK_FPS}fps, audio=$includeAudio): $frames frames in ${SystemClock.elapsedRealtime() - t0} ms")
        } finally {
            ex.release()
            if (started) runCatching { muxer.stop() }
            muxer.release()
            pending.pfd.close()
            if (ok) {
                MediaSaver.publish(context, pending.uri)
                onProgress?.invoke(Progress(1f, total, total, ExportStage.FINALIZING))
            } else {
                MediaSaver.delete(context, pending.uri)
            }
        }
        return pending.uri.takeIf { ok }
    }

    /** Standard AAC-LC 48 kHz stereo MediaFormat with ISO 14496-3 AudioSpecificConfig (0x11 0x90). */
    private fun aacOutputFormat(): MediaFormat =
        MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, 256_000)
            setByteBuffer("csd-0", ByteBuffer.wrap(byteArrayOf(0x11, 0x90.toByte())))
        }

    /**
     * Decodes source AAC audio to PCM, plays normal 1x audio outside the slowed segment and linearly time-stretched
     * (pitched-down) slow-motion audio inside [outSlowStartUs..outSlowEndUs] (matching [inSlowStartUs..inSlowEndUs]),
     * streaming chunks directly into the AAC encoder with non-blocking drain (no per-frame timeout stalls and constant
     * memory even for multi-minute 960 fps videos).
     */
    private fun writeAudioTrack(
        input: File,
        audioTrack: Int,
        muxer: MediaMuxer,
        muxAudioTrack: Int,
        videoFirstPtsUs: Long,
        inSlowStartUs: Long,
        inSlowEndUs: Long,
        outSlowStartUs: Long,
        outSlowEndUs: Long,
        outDurationUs: Long,
        cancelled: AtomicBoolean,
    ) {
        val ex = MediaExtractor().apply { setDataSource(input.absolutePath) }
        ex.selectTrack(audioTrack)
        val inFmt = ex.getTrackFormat(audioTrack)
        val mime = inFmt.getString(MediaFormat.KEY_MIME) ?: run { ex.release(); return }
        val inRate = if (inFmt.containsKey(MediaFormat.KEY_SAMPLE_RATE)) inFmt.getInteger(MediaFormat.KEY_SAMPLE_RATE) else AUDIO_SAMPLE_RATE
        val inCh = if (inFmt.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) inFmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT) else AUDIO_CHANNELS
        if (inRate != AUDIO_SAMPLE_RATE || inCh != AUDIO_CHANNELS) {
            ex.release()
            return
        }

        val dec = MediaCodec.createDecoderByType(mime)
        dec.configure(inFmt, null, null, 0)
        val pcmOut = ByteArrayOutputStream()
        var firstAudioPtsUs = -1L
        try {
            dec.start()
            val info = MediaCodec.BufferInfo()
            var inDone = false
            var outDone = false
            while (!cancelled.get() && !outDone) {
                var progress = false
                if (!inDone) {
                    val idx = dec.dequeueInputBuffer(0L)
                    if (idx >= 0) {
                        progress = true
                        val n = ex.readSampleData(dec.getInputBuffer(idx)!!, 0)
                        if (n < 0) {
                            dec.queueInputBuffer(idx, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inDone = true
                        } else {
                            val pts = ex.sampleTime
                            if (firstAudioPtsUs < 0) firstAudioPtsUs = pts
                            dec.queueInputBuffer(idx, 0, n, pts, 0)
                            ex.advance()
                        }
                    }
                }
                while (true) {
                    val outIdx = dec.dequeueOutputBuffer(info, 0L)
                    if (outIdx < 0) break
                    progress = true
                    if (info.size > 0) {
                        val b = dec.getOutputBuffer(outIdx)!!
                        b.position(info.offset)
                        val chunk = ByteArray(info.size)
                        b.get(chunk)
                        pcmOut.write(chunk)
                    }
                    val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                    dec.releaseOutputBuffer(outIdx, false)
                    if (eos) {
                        outDone = true
                        break
                    }
                }
                if (!progress && !outDone) Thread.sleep(1)
            }
        } finally {
            runCatching { dec.stop() }
            dec.release()
            ex.release()
        }
        if (cancelled.get()) return

        val srcBytes = pcmOut.toByteArray()
        if (srcBytes.isEmpty()) return
        val bytesPerFrame = AUDIO_CHANNELS * 2 // 16-bit stereo = 4 bytes/frame
        val srcFrames = srcBytes.size / bytesPerFrame
        if (srcFrames < 2) return
        val srcShorts = ShortArray(srcFrames * AUDIO_CHANNELS)
        ByteBuffer.wrap(srcBytes).order(ByteOrder.LITTLE_ENDIAN).asShortBuffer().get(srcShorts)

        val audioOffsetUs = if (firstAudioPtsUs >= 0) firstAudioPtsUs - videoFirstPtsUs else 0L
        fun usToSrcFrame(relUs: Long): Double = ((relUs - audioOffsetUs) * AUDIO_SAMPLE_RATE.toDouble()) / 1_000_000.0
        fun usToOutFrame(us: Long): Long = ((us * AUDIO_SAMPLE_RATE) / 1_000_000L).coerceAtLeast(0L)

        val totalOutFrames = usToOutFrame(outDurationUs)
        if (totalOutFrames <= 0L) return
        val slowStartOutF = usToOutFrame(outSlowStartUs).coerceAtMost(totalOutFrames)
        val slowEndOutF = usToOutFrame(outSlowEndUs).coerceIn(slowStartOutF, totalOutFrames)
        val slowOutLen = (slowEndOutF - slowStartOutF).coerceAtLeast(1L)

        val preSrcBase = usToSrcFrame(0L)
        val slowSrcStart = usToSrcFrame(inSlowStartUs)
        val slowSrcEnd = usToSrcFrame(inSlowEndUs)
        val slowStep = (slowSrcEnd - slowSrcStart) / slowOutLen.toDouble()
        val postSrcBase = slowSrcEnd
        val slowGain = if (slowStep < 0.08) 0.72f else 0.88f
        val xfadeFrames = (AUDIO_SAMPLE_RATE * 30L / 1000L) // 30 ms smooth gain transition at speed changes

        fun sampleStereo(pos: Double, ch: Int): Float {
            if (pos < 0.0 || pos >= srcFrames - 1) return 0f
            val i0 = pos.toInt()
            val frac = (pos - i0).toFloat()
            val s0 = srcShorts[i0 * 2 + ch].toFloat()
            val s1 = srcShorts[(i0 + 1) * 2 + ch].toFloat()
            return s0 + (s1 - s0) * frac
        }

        val encFmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, 256_000)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
        }
        val enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        enc.configure(encFmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        val chunkFramesMax = 2048
        val chunkBytes = ByteArray(chunkFramesMax * bytesPerFrame)
        val chunkShorts = ShortArray(chunkFramesMax * AUDIO_CHANNELS)
        val chunkShortBuf = ByteBuffer.wrap(chunkBytes).order(ByteOrder.LITTLE_ENDIAN).asShortBuffer()

        try {
            enc.start()
            val info = MediaCodec.BufferInfo()
            var outF = 0L
            var inDone = false
            var outDone = false
            while (!cancelled.get() && !outDone) {
                var progress = false
                if (!inDone) {
                    val idx = enc.dequeueInputBuffer(0L)
                    if (idx >= 0) {
                        progress = true
                        val ib = enc.getInputBuffer(idx)!!
                        ib.clear()
                        if (outF >= totalOutFrames) {
                            enc.queueInputBuffer(idx, 0, 0, outF * 1_000_000L / AUDIO_SAMPLE_RATE, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inDone = true
                        } else {
                            val maxByBuf = ib.capacity() / bytesPerFrame
                            val nFrames = minOf(chunkFramesMax.toLong(), maxByBuf.toLong(), totalOutFrames - outF).toInt()
                            for (k in 0 until nFrames) {
                                val f = outF + k
                                val srcPos: Double
                                val gain: Float
                                when {
                                    f < slowStartOutF -> {
                                        srcPos = preSrcBase + f
                                        val dist = slowStartOutF - f
                                        gain = if (dist < xfadeFrames) {
                                            slowGain + (1f - slowGain) * (dist.toFloat() / xfadeFrames)
                                        } else {
                                            1f
                                        }
                                    }
                                    f < slowEndOutF -> {
                                        srcPos = slowSrcStart + (f - slowStartOutF) * slowStep
                                        gain = slowGain
                                    }
                                    else -> {
                                        val idxPost = f - slowEndOutF
                                        srcPos = postSrcBase + idxPost
                                        gain = if (idxPost < xfadeFrames) {
                                            slowGain + (1f - slowGain) * (idxPost.toFloat() / xfadeFrames)
                                        } else {
                                            1f
                                        }
                                    }
                                }
                                val l = (sampleStereo(srcPos, 0) * gain).toInt().coerceIn(-32768, 32767)
                                val r = (sampleStereo(srcPos, 1) * gain).toInt().coerceIn(-32768, 32767)
                                chunkShorts[k * 2] = l.toShort()
                                chunkShorts[k * 2 + 1] = r.toShort()
                            }
                            chunkShortBuf.clear()
                            chunkShortBuf.put(chunkShorts, 0, nFrames * AUDIO_CHANNELS)
                            val nBytes = nFrames * bytesPerFrame
                            ib.put(chunkBytes, 0, nBytes)
                            val ptsUs = outF * 1_000_000L / AUDIO_SAMPLE_RATE
                            enc.queueInputBuffer(idx, 0, nBytes, ptsUs, 0)
                            outF += nFrames
                        }
                    }
                }
                while (true) {
                    val outIdx = enc.dequeueOutputBuffer(info, 0L)
                    if (outIdx < 0) break
                    progress = true
                    val ob = enc.getOutputBuffer(outIdx)
                    if (ob != null && info.size > 0 && info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) {
                        muxer.writeSampleData(muxAudioTrack, ob, info)
                    }
                    val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                    enc.releaseOutputBuffer(outIdx, false)
                    if (eos) {
                        outDone = true
                        break
                    }
                }
                if (!progress && !outDone) Thread.sleep(1)
            }
        } finally {
            runCatching { enc.stop() }
            enc.release()
        }
    }
}
