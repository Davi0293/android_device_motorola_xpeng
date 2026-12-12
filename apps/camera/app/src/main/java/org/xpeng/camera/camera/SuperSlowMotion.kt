package org.xpeng.camera.camera

import android.content.Context
import android.media.Image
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
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread

/**
 * Super slow motion: turns a 240 fps recording into a 960 fps one (frames interpolated natively, cpp/interp.*),
 * written as a 30 fps video (32x slower than real time) into the gallery.
 */
object SuperSlowMotion {
    private const val TAG = "SuperSlowMotion"
    private const val TIMEOUT_US = 10_000L
    private const val PLAYBACK_FPS = 30
    private const val OPERATING_RATE = 960

    /**
     * Offline work: without an operating rate the codec is clocked for the stream's own frame rate (30 fps here,
     * ~175 fps measured flat out); ask for the fastest it can go at background priority, or configure plainly if
     * the codec refuses.
     */
    private fun configureFast(codec: MediaCodec, format: MediaFormat, flags: Int) {
        try {
            val fast = MediaFormat(format).apply {
                setInteger(MediaFormat.KEY_PRIORITY, 1)
                setInteger(MediaFormat.KEY_OPERATING_RATE, OPERATING_RATE)
            }
            codec.configure(fast, null, null, flags)
        } catch (e: Exception) {
            Log.w(TAG, "${codec.name}: no operating rate ($e)")
            codec.reset()
            codec.configure(format, null, null, flags)
        }
    }

    fun process(context: Context, input: File, factor: Int, codec: VideoCodec): Uri? {
        val t0 = SystemClock.elapsedRealtime()
        val extractor = MediaExtractor().apply { setDataSource(input.absolutePath) }
        val track = (0 until extractor.trackCount).firstOrNull {
            extractor.getTrackFormat(it).getString(MediaFormat.KEY_MIME)?.startsWith("video/") == true
        } ?: error("no video track")
        extractor.selectTrack(track)
        val inFormat = extractor.getTrackFormat(track)
        val width = inFormat.getInteger(MediaFormat.KEY_WIDTH)
        val height = inFormat.getInteger(MediaFormat.KEY_HEIGHT)
        val rotation = if (inFormat.containsKey(MediaFormat.KEY_ROTATION)) inFormat.getInteger(MediaFormat.KEY_ROTATION) else 0

        val decoder = MediaCodec.createDecoderByType(inFormat.getString(MediaFormat.KEY_MIME)!!)
        inFormat.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
        configureFast(decoder, inFormat, 0)
        val outMime = if (codec == VideoCodec.HEVC) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
        val encoder = MediaCodec.createEncoderByType(outMime)
        configureFast(
            encoder,
            MediaFormat.createVideoFormat(outMime, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
                setInteger(MediaFormat.KEY_BIT_RATE, 24_000_000)
                setInteger(MediaFormat.KEY_FRAME_RATE, PLAYBACK_FPS)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
            },
            MediaCodec.CONFIGURE_FLAG_ENCODE,
        )
        val pending = MediaSaver.createVideo(context, System.currentTimeMillis()) ?: error("cannot create the video")
        val muxer = MediaMuxer(pending.pfd.fileDescriptor, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        muxer.setOrientationHint(rotation)
        val interp = NativeLib.interpCreate(width, height, DebugProps.read()["interpgpu"] != "0")
        var muxTrack = -1
        var written = 0L
        var interpNs = 0L
        var waitEncNs = 0L
        var pushNs = 0L
        var decWaitNs = 0L
        var getImgNs = 0L
        var queueNs = 0L
        var drainNs = 0L
        var loopStart = 0L
        var ok = false
        val info = MediaCodec.BufferInfo()
        // The encoder's input queueing (the framework copies each YUV frame, ~1 ms) and its output draining run on
        // their own threads, overlapped with decoding and interpolation.
        val queueExec = Executors.newSingleThreadExecutor { Thread(it, "ssm-queue") }
        val failure = AtomicReference<Throwable?>(null)
        val abort = java.util.concurrent.atomic.AtomicBoolean(false)
        var drainer: Thread? = null
        val outInfo = MediaCodec.BufferInfo()

        // drain thread only: until the end of stream (or abort)
        fun drainEncoder() {
            val info = outInfo
            while (!abort.get()) {
                val i = encoder.dequeueOutputBuffer(info, TIMEOUT_US)
                when {
                    i == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                        muxTrack = muxer.addTrack(encoder.outputFormat)
                        muxer.start()
                    }
                    i >= 0 -> {
                        val buf = encoder.getOutputBuffer(i)!!
                        if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0 && info.size > 0 && muxTrack >= 0) {
                            muxer.writeSampleData(muxTrack, buf, info)
                        }
                        encoder.releaseOutputBuffer(i, false)
                        if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) return
                    }
                }
            }
        }
        fun checkFailure() = failure.get()?.let { throw it }

        // one output frame: fill the encoder's input image (interpolated, or the decoded frame itself)
        fun encodeFrame(t: Float) {
            while (true) {
                val w0 = System.nanoTime()
                val i = encoder.dequeueInputBuffer(TIMEOUT_US)
                waitEncNs += System.nanoTime() - w0
                if (i < 0) {
                    checkFailure()
                    continue
                }
                val g0 = System.nanoTime()
                val img = encoder.getInputImage(i) ?: error("no encoder input image")
                val p = img.planes
                getImgNs += System.nanoTime() - g0
                val i0 = System.nanoTime()
                NativeLib.interpWrite(interp, t, p[0].buffer, p[0].rowStride, p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride)
                interpNs += System.nanoTime() - i0
                val pts = written * 1_000_000L / PLAYBACK_FPS
                queueExec.execute {
                    val q0 = System.nanoTime()
                    try {
                        encoder.queueInputBuffer(i, 0, width * height * 3 / 2, pts, 0)
                    } catch (t: Throwable) {
                        failure.compareAndSet(null, t)
                    }
                    queueNs += System.nanoTime() - q0
                }
                written++
                return
            }
        }

        try {
            decoder.start()
            encoder.start()
            loopStart = SystemClock.elapsedRealtime()
            drainer = thread(name = "ssm-drain") {
                try {
                    val r0 = System.nanoTime()
                    drainEncoder()
                    drainNs = System.nanoTime() - r0
                } catch (t: Throwable) {
                    failure.compareAndSet(null, t)
                }
            }
            var inputDone = false
            var decoded = 0
            while (true) {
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
                        val img: Image = decoder.getOutputImage(o) ?: error("no decoder output image")
                        val p = img.planes
                        val p0 = System.nanoTime()
                        val ready = NativeLib.interpPush(interp, p[0].buffer, p[0].rowStride, p[1].buffer, p[2].buffer, p[1].rowStride, p[1].pixelStride)
                        pushNs += System.nanoTime() - p0
                        img.close()
                        decoded++
                        if (ready) {
                            NativeLib.interpPrepare(interp, factor)
                            for (k in 1 until factor) encodeFrame(k.toFloat() / factor)
                        }
                        encodeFrame(1f)
                    }
                    decoder.releaseOutputBuffer(o, false)
                    if (eos) break
                }
                checkFailure()
            }
            // end of stream, after the queued frames
            while (true) {
                val i = encoder.dequeueInputBuffer(TIMEOUT_US)
                if (i >= 0) {
                    val pts = written * 1_000_000L / PLAYBACK_FPS
                    queueExec.execute {
                        try {
                            encoder.queueInputBuffer(i, 0, 0, pts, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                        } catch (t: Throwable) {
                            failure.compareAndSet(null, t)
                        }
                    }
                    break
                }
                checkFailure()
            }
            queueExec.shutdown()
            queueExec.awaitTermination(10, TimeUnit.SECONDS)
            drainer.join(10_000)
            checkFailure()
            ok = !drainer.isAlive && written > 0 && muxTrack >= 0
            Log.i(TAG, "${width}x$height: $decoded frames -> $written at ${PLAYBACK_FPS} fps (x$factor) in ${SystemClock.elapsedRealtime() - t0} ms" +
                " (setup ${loopStart - t0} ms, push ${pushNs / 1_000_000} ms, interpolate+write ${interpNs / 1_000_000} ms," +
                " waiting for the decoder ${decWaitNs / 1_000_000} ms, the encoder ${waitEncNs / 1_000_000} ms;" +
                " input images ${getImgNs / 1_000_000} ms, queue ${queueNs / 1_000_000} ms, drain ${drainNs / 1_000_000} ms)")
        } finally {
            abort.set(true)
            queueExec.shutdownNow()
            queueExec.awaitTermination(2, TimeUnit.SECONDS)
            drainer?.join(2_000)
            NativeLib.interpDestroy(interp)
            runCatching { decoder.stop() }
            decoder.release()
            runCatching { encoder.stop() }
            encoder.release()
            extractor.release()
            if (muxTrack >= 0) runCatching { muxer.stop() }
            muxer.release()
            pending.pfd.close()
            if (ok) MediaSaver.publish(context, pending.uri) else MediaSaver.delete(context, pending.uri)
        }
        return pending.uri.takeIf { ok }
    }
}
