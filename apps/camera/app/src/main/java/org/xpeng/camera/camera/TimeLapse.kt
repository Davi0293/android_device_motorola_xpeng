package org.xpeng.camera.camera

import android.content.Context
import android.location.Location
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaExtractor
import android.media.MediaFormat
import android.media.MediaMuxer
import android.net.Uri
import android.os.SystemClock
import android.util.Log
import org.xpeng.camera.model.VideoCodec
import org.xpeng.camera.nativelib.NativeLib
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread
import kotlin.math.PI
import kotlin.math.roundToLong
import kotlin.math.sin

/**
 * Time-lapse processor: turns a 1x recording (30 fps with audio, from the Time-lapse mode) into a 30 fps gallery video
 * where the user-selected range [startFraction..endFraction] plays [speed] times faster (one frame kept in every
 * [speed]) and the rest at normal speed. The sped-up part's audio is fast-forwarded too (grains taken from the moments
 * its frames show, at their own pitch); the rest plays as recorded. Frames are copied decoder -> encoder (NativeLib.copyYuvDirect) as in [SuperSlowMotion]; the audio
 * is streamed (constant memory: time-lapse recordings can be long).
 */
object TimeLapse {
    private const val TAG = "TimeLapse"
    private const val TIMEOUT_US = 10_000L
    private const val PLAYBACK_FPS = 30
    private const val FRAME_US = 1_000_000L / PLAYBACK_FPS
    private const val FADE_MS = 30L
    /** Fast-forward grains: long enough to sound like the scene, short enough to follow the picture. */
    private const val GRAIN_MS = 80L
    private const val FAST_GAIN = 0.9f

    /**
     * Which frames make it into the output, decided by their time since the first frame: one per output slot (a
     * frame's length outside the range, [speed] frames' inside it). Half a frame of tolerance absorbs the camera's
     * timestamp jitter, so at 1x every frame is kept. The scan and the export use the same instance logic.
     */
    private class Selector(private val segStartUs: Long, private val segEndUs: Long, private val speed: Int) {
        private var nextUs = 0L

        fun inSegment(relUs: Long): Boolean = relUs in segStartUs..segEndUs

        fun keep(relUs: Long): Boolean {
            if (relUs + FRAME_US / 2 < nextUs) return false
            val step = if (inSegment(relUs)) FRAME_US * speed else FRAME_US
            nextUs += step
            // behind (a gap in the recording): the next slot counts from this frame
            if (nextUs + FRAME_US / 2 <= relUs) nextUs = relUs + step
            return true
        }
    }

    private data class Scan(
        val videoTrack: Int,
        val audioTrack: Int,
        val rotation: Int,
        val firstUs: Long,
        val durationUs: Long,
        val outFrames: Int,
    )

    private fun scan(input: File, sFrac: Float, eFrac: Float, speed: Int): Scan {
        val ex = MediaExtractor()
        try {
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
            val pts = SuperSlowMotion.sampleTimes(ex)
            val first = pts.firstOrNull()?.coerceAtLeast(0L) ?: 0L
            val dur = ((pts.lastOrNull() ?: first) - first).coerceAtLeast(FRAME_US)
            val sel = Selector(segStart(dur, sFrac), segEnd(dur, sFrac, eFrac), speed)
            val out = pts.count { sel.keep((it - first).coerceAtLeast(0L)) }
            return Scan(vTrack, aTrack, rotation, first, dur, out.coerceAtLeast(1))
        } finally {
            ex.release()
        }
    }

    private fun segStart(durUs: Long, sFrac: Float) = (durUs * sFrac.toDouble()).roundToLong()
    private fun segEnd(durUs: Long, sFrac: Float, eFrac: Float) =
        (durUs * eFrac.toDouble()).roundToLong().coerceAtLeast(segStart(durUs, sFrac) + FRAME_US)

    fun process(
        context: Context,
        input: File,
        codec: VideoCodec,
        startFraction: Float,
        endFraction: Float,
        speed: Int,
        location: Location? = null,
        cancelled: AtomicBoolean = AtomicBoolean(false),
        onProgress: ((SuperSlowMotion.Progress) -> Unit)? = null,
    ): Uri? {
        val t0 = SystemClock.elapsedRealtime()
        val sFrac = startFraction.coerceIn(0f, 0.99f)
        val eFrac = endFraction.coerceIn((sFrac + 0.01f).coerceAtMost(1f), 1f)
        val k = speed.coerceAtLeast(2)
        val sc = scan(input, sFrac, eFrac, k)
        val segStartUs = segStart(sc.durationUs, sFrac)
        val segEndUs = segEnd(sc.durationUs, sFrac, eFrac)
        val total = sc.outFrames
        onProgress?.invoke(SuperSlowMotion.Progress(0f, 0, total, SuperSlowMotion.ExportStage.VIDEO))

        val extractor = MediaExtractor().apply { setDataSource(input.absolutePath) }
        extractor.selectTrack(sc.videoTrack)
        val inFormat = extractor.getTrackFormat(sc.videoTrack)
        val width = inFormat.getInteger(MediaFormat.KEY_WIDTH)
        val height = inFormat.getInteger(MediaFormat.KEY_HEIGHT)
        val decoder = MediaCodec.createDecoderByType(inFormat.getString(MediaFormat.KEY_MIME)!!)
        inFormat.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
        SuperSlowMotion.configureFast(decoder, inFormat, 0)

        val outMime = if (codec == VideoCodec.HEVC) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
        // 1080p: 16 Mbit/s HEVC, 24 AVC (the sped-up part moves a lot); scaled by the picture size
        val bpp = if (codec == VideoCodec.HEVC) 0.26 else 0.39
        val outBitrate = (width.toLong() * height * PLAYBACK_FPS * bpp).toLong().coerceIn(8_000_000L, 80_000_000L).toInt()
        val encoder = MediaCodec.createEncoderByType(outMime)
        SuperSlowMotion.configureFast(
            encoder,
            MediaFormat.createVideoFormat(outMime, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
                setInteger(MediaFormat.KEY_BIT_RATE, outBitrate)
                setInteger(MediaFormat.KEY_FRAME_RATE, PLAYBACK_FPS)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
            },
            MediaCodec.CONFIGURE_FLAG_ENCODE,
        )

        val audioFormat = if (sc.audioTrack >= 0) {
            runCatching { audioOutputFormat(extractor.getTrackFormat(sc.audioTrack)) }.getOrNull()
        } else {
            null
        }
        val pending = MediaSaver.createVideo(context, System.currentTimeMillis()) ?: run {
            decoder.release()
            encoder.release()
            extractor.release()
            error("cannot create the video")
        }
        val muxer = MediaMuxer(pending.pfd.fileDescriptor, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        muxer.setOrientationHint(sc.rotation)
        location?.let { muxer.setLocation(it.latitude.toFloat(), it.longitude.toFloat()) }

        val videoWeight = if (audioFormat != null) 0.92f else 0.97f
        val failure = AtomicReference<Throwable?>(null)
        val abort = AtomicBoolean(false)
        var muxVideo = -1
        var muxAudio = -1
        var muxerStarted = false
        var written = 0L
        var ok = false
        var drainer: Thread? = null
        // the range's edges on both timelines: the audio follows them
        var inSegFirstUs = -1L
        var outSegStartUs = -1L
        var outSegEndUs = -1L
        var inPostFirstUs = -1L
        var lastProgressMs = 0L

        fun report(force: Boolean = false) {
            val cb = onProgress ?: return
            val now = SystemClock.elapsedRealtime()
            if (!force && now - lastProgressMs < 60L) return
            lastProgressMs = now
            val n = written.toInt().coerceAtMost(total)
            cb(SuperSlowMotion.Progress(n.toFloat() / total * videoWeight, n, total, SuperSlowMotion.ExportStage.VIDEO))
        }

        try {
            decoder.start()
            encoder.start()
            drainer = thread(name = "tl-drain") {
                try {
                    val oi = MediaCodec.BufferInfo()
                    while (!abort.get() && !cancelled.get()) {
                        val i = encoder.dequeueOutputBuffer(oi, TIMEOUT_US)
                        if (i == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                            muxVideo = muxer.addTrack(encoder.outputFormat)
                            if (audioFormat != null) muxAudio = muxer.addTrack(audioFormat)
                            muxer.start()
                            muxerStarted = true
                        } else if (i >= 0) {
                            val buf = encoder.getOutputBuffer(i)!!
                            if (oi.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0 && oi.size > 0 && muxVideo >= 0) {
                                muxer.writeSampleData(muxVideo, buf, oi)
                            }
                            encoder.releaseOutputBuffer(i, false)
                            if (oi.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) break
                        }
                    }
                } catch (e: Throwable) {
                    failure.compareAndSet(null, e)
                }
            }

            fun checkFailure() = failure.get()?.let { throw it }

            /** An encoder input buffer (waits while the encoder is busy); null when cancelled. */
            fun encoderInput(): Int? {
                while (!cancelled.get()) {
                    val i = encoder.dequeueInputBuffer(TIMEOUT_US)
                    if (i >= 0) return i
                    checkFailure()
                }
                return null
            }

            val sel = Selector(segStartUs, segEndUs, k)
            val info = MediaCodec.BufferInfo()
            var inputDone = false
            var encBufSize = -1
            decode@ while (!cancelled.get()) {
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
                val o = decoder.dequeueOutputBuffer(info, TIMEOUT_US)
                if (o < 0) {
                    checkFailure()
                    continue
                }
                val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                if (info.size > 0) {
                    val rel = (info.presentationTimeUs - sc.firstUs).coerceAtLeast(0L)
                    if (sel.keep(rel)) {
                        val outUs = written * FRAME_US
                        if (sel.inSegment(rel)) {
                            if (inSegFirstUs < 0) {
                                inSegFirstUs = rel
                                outSegStartUs = outUs
                            }
                        } else if (inSegFirstUs >= 0 && inPostFirstUs < 0) {
                            inPostFirstUs = rel
                            outSegEndUs = outUs
                        }
                        val img = decoder.getOutputImage(o) ?: error("no decoder output image")
                        val e = encoderInput()
                        if (e == null) {
                            img.close()
                            decoder.releaseOutputBuffer(o, false)
                            break@decode
                        }
                        if (encBufSize <= 0) encBufSize = encoder.getInputBuffer(e)?.capacity() ?: (width * height * 3 / 2)
                        val dst = encoder.getInputImage(e) ?: error("no encoder input image")
                        val s = img.planes
                        val d = dst.planes
                        NativeLib.copyYuvDirect(
                            width, height,
                            s[0].buffer, s[0].rowStride, s[1].buffer, s[2].buffer, s[1].rowStride, s[1].pixelStride,
                            d[0].buffer, d[0].rowStride, d[1].buffer, d[2].buffer, d[1].rowStride, d[1].pixelStride,
                        )
                        img.close()
                        encoder.queueInputBuffer(e, 0, encBufSize, outUs, 0)
                        written++
                        report()
                    }
                }
                decoder.releaseOutputBuffer(o, false)
                if (eos) break
                checkFailure()
            }

            if (!cancelled.get()) {
                encoderInput()?.let { encoder.queueInputBuffer(it, 0, 0, written * FRAME_US, MediaCodec.BUFFER_FLAG_END_OF_STREAM) }
                drainer.join(15_000)
                checkFailure()
                report(force = true)
                val outDurUs = written * FRAME_US
                if (audioFormat != null && muxAudio >= 0 && muxerStarted && written > 0 && !cancelled.get()) {
                    onProgress?.invoke(SuperSlowMotion.Progress(videoWeight, total, total, SuperSlowMotion.ExportStage.AUDIO))
                    // no frame of the range made it (a range shorter than one output slot): all 1x
                    val outSegStart = if (outSegStartUs >= 0) outSegStartUs else outDurUs
                    val outSegEnd = if (outSegEndUs >= 0) outSegEndUs else outDurUs
                    // after the range the audio is anchored at the first frame past it
                    val postShiftUs = if (inPostFirstUs >= 0) inPostFirstUs - outSegEnd else 0L
                    runCatching {
                        writeAudio(
                            input, sc.audioTrack, sc.firstUs, muxer, muxAudio,
                            outSegStart, outSegEnd, inSegFirstUs.coerceAtLeast(0L), k, postShiftUs, outDurUs, cancelled,
                        )
                    }.onFailure { Log.w(TAG, "audio failed (the video is still valid)", it) }
                }
                onProgress?.invoke(SuperSlowMotion.Progress(0.98f, total, total, SuperSlowMotion.ExportStage.FINALIZING))
                ok = !cancelled.get() && !drainer.isAlive && written > 0 && muxerStarted
            }
            Log.i(
                TAG,
                "${width}x$height [%.0f%%..%.0f%%] x$k: $written frames out of ${sc.durationUs / 1000} ms in %d ms, ok=$ok, cancelled=%b"
                    .format(sFrac * 100f, eFrac * 100f, SystemClock.elapsedRealtime() - t0, cancelled.get()),
            )
        } finally {
            abort.set(true)
            drainer?.join(2_000)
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
                onProgress?.invoke(SuperSlowMotion.Progress(1f, total, total, SuperSlowMotion.ExportStage.FINALIZING))
            } else {
                MediaSaver.delete(context, pending.uri)
            }
        }
        return pending.uri.takeIf { ok }
    }

    /** AAC-LC at the recording's rate and channels, with its AudioSpecificConfig (the muxer needs it up front). */
    private fun audioOutputFormat(inFmt: MediaFormat): MediaFormat? {
        val rate = inFmt.getInteger(MediaFormat.KEY_SAMPLE_RATE)
        val ch = inFmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
        val idx = intArrayOf(96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000).indexOf(rate)
        if (idx < 0 || ch !in 1..2) return null
        return MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, rate, ch).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, 128_000 * ch)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
            val asc = byteArrayOf(((2 shl 3) or (idx shr 1)).toByte(), (((idx and 1) shl 7) or (ch shl 3)).toByte())
            setByteBuffer("csd-0", ByteBuffer.wrap(asc))
        }
    }

    /**
     * The recording's audio, decoded and encoded again in one pass: as recorded up to [outSegStartUs] and after
     * [outSegEndUs] (from [postShiftUs] later in the source), fast-forwarded in between. The fast part is overlap-added
     * grains ([GRAIN_MS], Hann windows at half overlap) each read at 1x from the moment its video frame shows
     * ([inSegFirstUs] + [speed] x the time into the range), so it keeps its pitch and stays in step with the picture.
     * [FADE_MS] crossfades join the parts. Times are on the video's timeline (0 = its first frame).
     */
    private fun writeAudio(
        input: File,
        track: Int,
        videoFirstUs: Long,
        muxer: MediaMuxer,
        muxTrack: Int,
        outSegStartUs: Long,
        outSegEndUs: Long,
        inSegFirstUs: Long,
        speed: Int,
        postShiftUs: Long,
        outDurUs: Long,
        cancelled: AtomicBoolean,
    ) {
        val stream = PcmStream(input, track)
        val rate = stream.rate
        val outFmt = audioOutputFormat(stream.format)
        if (outFmt == null || !stream.start()) {
            stream.close()
            return
        }
        val ch = stream.channels
        val enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        fun usToFrames(us: Long) = us * rate / 1_000_000L
        // source frame 0 (the first audio packet) on the video's timeline, in frames
        val srcOffset = usToFrames(stream.firstPtsUs - videoFirstUs)

        try {
            enc.configure(outFmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            enc.start()
            val totalOut = usToFrames(outDurUs)
            val segA = usToFrames(outSegStartUs).coerceIn(0L, totalOut)
            val segB = usToFrames(outSegEndUs).coerceIn(segA, totalOut)
            val shift = usToFrames(postShiftUs)
            val fade = (rate * FADE_MS / 1000L).coerceAtLeast(1L)
            // 1x parts: source frame of output frame [of] (video timeline -> decoded stream)
            fun src(of: Long) = (if (of < segA) of else of + shift) - srcOffset
            // fast part: grain g covers output [segA + g*hop, + grain) and reads the source from grainSrc(g) on
            val grain = (rate * GRAIN_MS / 1000L).coerceAtLeast(4L) and 1L.inv()
            val hop = grain / 2
            val segSrc0 = usToFrames(inSegFirstUs) - srcOffset
            fun grainSrc(g: Long) = segSrc0 + g * hop * speed
            val window = FloatArray(grain.toInt()) { t -> sin(PI * t / grain).toFloat().let { it * it } }
            /** Channel [c] of the fast-forwarded audio at output frame [of] (also defined just outside the range). */
            fun fast(of: Long, c: Int): Float {
                val p = of - segA
                val g0 = Math.floorDiv(p, hop)
                var v = 0f
                for (g in g0 - 1..g0) {
                    val t = p - g * hop
                    if (t in 0 until grain) v += window[t.toInt()] * stream.at(grainSrc(g) + t, c)
                }
                return v
            }
            val hasSeg = segB > segA
            val chunk = 1024
            val out = ShortArray(chunk * ch)
            val outBytes = ByteBuffer.allocate(chunk * ch * 2).order(ByteOrder.LITTLE_ENDIAN)
            val eInfo = MediaCodec.BufferInfo()
            var f = 0L
            var inDone = false
            var outDone = false
            while (!outDone && !cancelled.get()) {
                if (!inDone) {
                    val i = enc.dequeueInputBuffer(TIMEOUT_US)
                    if (i >= 0) {
                        if (f >= totalOut) {
                            enc.queueInputBuffer(i, 0, 0, f * 1_000_000L / rate, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inDone = true
                        } else {
                            val n = minOf(chunk.toLong(), totalOut - f, (enc.getInputBuffer(i)!!.capacity() / 2 / ch).toLong()).toInt()
                            // the source frames this chunk reads (1x parts and grains), then the samples
                            var lo = Long.MAX_VALUE
                            var hi = Long.MIN_VALUE
                            fun need(sp: Long) {
                                if (sp < lo) lo = sp
                                if (sp > hi) hi = sp
                            }
                            for (j in 0 until n) {
                                val of = f + j
                                if (!hasSeg || of < segA || of >= segB) need(src(of))
                                if (hasSeg && of >= segA - fade && of < segB + fade) {
                                    val g0 = Math.floorDiv(of - segA, hop)
                                    need(grainSrc(g0 - 1) + (of - segA) - (g0 - 1) * hop)
                                    need(grainSrc(g0) + (of - segA) - g0 * hop)
                                }
                            }
                            if (lo <= hi) stream.fill(lo - PcmStream.MARGIN_FRAMES, hi + 1, cancelled)
                            for (j in 0 until n) {
                                val of = f + j
                                // weight of the fast audio: 0 in the 1x parts, 1 inside the range, ramps across its edges
                                val wFast = when {
                                    !hasSeg -> 0f
                                    of < segA -> if (segA - of <= fade) 1f - (segA - of).toFloat() / fade else 0f
                                    of < segB -> 1f
                                    of - segB < fade && segB < totalOut -> 1f - (of - segB).toFloat() / fade
                                    else -> 0f
                                }
                                for (c in 0 until ch) {
                                    var v = 0f
                                    if (wFast < 1f) v += (1f - wFast) * stream.at(src(of), c)
                                    if (wFast > 0f) v += wFast * FAST_GAIN * fast(of, c)
                                    out[j * ch + c] = v.toInt().coerceIn(-32768, 32767).toShort()
                                }
                            }
                            outBytes.clear()
                            outBytes.asShortBuffer().put(out, 0, n * ch)
                            val ib = enc.getInputBuffer(i)!!
                            ib.clear()
                            ib.put(outBytes.array(), 0, n * ch * 2)
                            enc.queueInputBuffer(i, 0, n * ch * 2, f * 1_000_000L / rate, 0)
                            f += n
                        }
                    }
                }
                while (true) {
                    val o = enc.dequeueOutputBuffer(eInfo, 0L)
                    if (o < 0) break
                    val ob = enc.getOutputBuffer(o)
                    if (ob != null && eInfo.size > 0 && eInfo.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) {
                        muxer.writeSampleData(muxTrack, ob, eInfo)
                    }
                    val eos = eInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                    enc.releaseOutputBuffer(o, false)
                    if (eos) {
                        outDone = true
                        break
                    }
                }
            }
        } finally {
            runCatching { enc.stop() }
            enc.release()
            stream.close()
        }
    }
}
