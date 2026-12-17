package org.xpeng.camera.camera

import android.annotation.SuppressLint
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.AudioTimestamp
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.MediaMuxer
import android.media.MediaRecorder
import android.os.Bundle
import android.util.Log
import android.util.Size
import android.view.Surface
import org.xpeng.camera.model.VideoCodec
import java.io.FileDescriptor
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread
import org.xpeng.camera.nativelib.NativeLib

/**
 * Video recorder on MediaCodec + MediaMuxer (this Android 17 build has only Codec2 encoders, and MediaRecorder's
 * persistent-surface path needs OMX).
 *
 * One encoder lives as long as the camera session ([prepare] returns its input surface for the session). It runs
 * suspended (input frames dropped) until [start] opens a file, resumes it and asks for a key frame; [stop] suspends
 * it again and finalizes the file. So starting a recording never reconfigures the camera, and constrained
 * high-speed sessions (CamX HFR runs in 4-frame batches and stalls on requests without the video stream) can feed
 * the encoder all the time.
 *
 * Timestamps: video PTS are the camera's sensor timestamps; audio PTS come from AudioRecord in the same clock.
 * Slow motion: frames are encoded at the capture rate and their PTS stretched by captureFps / playbackFps, so the
 * file plays slowed down in any player (no audio then).
 */
class VideoRecorder {
    data class Config(
        val size: Size,
        val captureFps: Int,
        val playbackFps: Int,
        val codec: VideoCodec,
        val audio: Boolean,
        val orientationHint: Int,
        /** Time-lapse speed: the encoder keeps captureFps / timelapse frames per second, played at playbackFps. */
        val timelapse: Int = 1,
    ) {
        val slowMotion: Boolean get() = captureFps > playbackFps
        val mime: String get() = if (codec == VideoCodec.HEVC) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
        fun sameEncoder(o: Config) = size == o.size && captureFps == o.captureFps && playbackFps == o.playbackFps &&
            codec == o.codec && timelapse == o.timelapse
    }

    private var encoder: Encoder? = null

    /**
     * Called (on the encoder's thread) when the system took the encoder away: the media resource manager reclaims it
     * for a more important process (MediaProvider's thumbnail decoder of a new 8K file: the video hardware cannot run
     * an 8K encoder and an 8K decoder at once). The next [prepare] makes a new one.
     */
    @Volatile var onEncoderLost: (() -> Unit)? = null

    /**
     * The file stopped taking samples (the muxer failed: storage full, or the card went away). Called once per file,
     * on a recorder thread; nothing more is written to it.
     */
    @Volatile var onWriteFailed: (() -> Unit)? = null

    /** The current encoder's video bit rate plus the audio's, in bytes per second (0: none): what a recording costs. */
    val bytesPerSecond: Long get() = encoder?.config?.let { (bitrate(it).toLong() + 256_000L) / 8 } ?: 0L

    /** The session's encoder input surface (created or reused for this geometry/codec; [fresh]: always a new one). */
    fun prepare(config: Config, fresh: Boolean = false): Surface {
        encoder?.let { if (!fresh && it.config.sameEncoder(config) && !it.dead) return it.surface }
        releaseEncoder()
        return Encoder(config).also { encoder = it }.surface
    }

    val isRecording: Boolean get() = encoder?.recording == true

    /** An encoder is ready for [start]. */
    val isPrepared: Boolean get() = encoder?.dead == false

    /** The current encoder's frame size, if any. */
    val encoderSize: Size? get() = encoder?.config?.size

    fun start(orientationHint: Int, audio: Boolean, output: FileDescriptor, location: android.location.Location? = null) {
        val e = encoder ?: error("no encoder prepared")
        e.startFile(orientationHint, audio, output, location)
    }

    /** Returns false when nothing usable was recorded. */
    fun stop(): Boolean = encoder?.stopFile() ?: false

    fun releaseEncoder() {
        encoder?.release()
        encoder = null
    }

    private inner class Encoder(val config: Config) {
        private val codec: MediaCodec = MediaCodec.createEncoderByType(config.mime)
        val surface: Surface
        private val lock = Object()
        private val alive = AtomicBoolean(true)
        /** The codec was taken away (released by the resource manager) or failed: unusable. */
        @Volatile var dead = false
        private val drainThread: Thread
        private var outputFormat: MediaFormat? = null

        private var startNs = 0L
        private var firstAudioUs = -1L
        private var lastAudioUs = -1L
        private var lastVideoUs = -1L
        @Volatile private var lastRawVideoUs = -1L
        @Volatile private var audioEndUs = Long.MAX_VALUE

        // current file (guarded by lock)
        @Volatile var recording = false
        private var muxer: MediaMuxer? = null
        private var videoTrack = -1
        private var audioTrack = -1
        private var muxerStarted = false
        private var firstPtsUs = -1L
        private var waitingKeyFrame = true
        private var csdBytes: ByteArray? = null
        /** The muxer refused a sample: the rest of this file is dropped (under [lock]). */
        private var writeFailed = false

        /** The output format with its parameter sets, once the codec has produced them (under [lock]). */
        private fun trackFormat(): MediaFormat? {
            val live = runCatching { codec.outputFormat }.getOrNull()
            live?.takeIf { it.containsKey("csd-0") }?.let { return it }
            val f = outputFormat ?: live ?: return null
            if (f.containsKey("csd-0")) return f
            val csd = csdBytes ?: return null
            return MediaFormat(f).apply { setByteBuffer("csd-0", java.nio.ByteBuffer.wrap(csd)) }
        }
        private var frames = 0
        private var audio: AudioPart? = null

        init {
            var s: Surface? = null
            try {
                codec.configure(videoFormat(config), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                s = codec.createInputSurface()
                codec.start()
                // When the video hardware is in use, start() takes it from a lower-priority app (the gallery playing
                // an 8K clip) and then resets and configures the codec again, without the input surface: start()
                // succeeds, but the surface we hold is abandoned and a camera session on it fails.
                check(NativeLib.surfaceConnected(s)) { "the video hardware was busy (input surface lost)" }
                suspend(true)
            } catch (e: Exception) {
                runCatching { codec.release() }
                s?.release()
                throw e
            }
            surface = checkNotNull(s)
            drainThread = thread(name = "xpcam-venc") { drain() }
        }

        /** Suspends or resumes the encoder; with [atUs] only from that input timestamp on (camera clock). */
        private fun suspend(on: Boolean, atUs: Long? = null) {
            codec.setParameters(
                Bundle().apply {
                    putInt(MediaCodec.PARAMETER_KEY_SUSPEND, if (on) 1 else 0)
                    atUs?.let { putLong(MediaCodec.PARAMETER_KEY_SUSPEND_TIME, it) }
                },
            )
        }

        /**
         * Now on the clock of the encoder's input timestamps: CLOCK_MONOTONIC (the record stream's timestamp base).
         * It has to be: the codec's input surface refuses a timed suspend/resume later than systemTime() (MONOTONIC),
         * so on BOOTTIME (ahead of MONOTONIC once the phone has slept) the encoder never resumed and files were empty.
         */
        private fun nowUs(): Long = System.nanoTime() / 1000

        fun startFile(orientationHint: Int, withAudio: Boolean, output: FileDescriptor, location: android.location.Location?) {
            synchronized(lock) {
                check(!recording) { "already recording" }
                check(!dead) { "the encoder was taken away" }
                val m = MediaMuxer(output, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
                m.setOrientationHint(orientationHint)
                location?.let { m.setLocation(it.latitude.toFloat(), it.longitude.toFloat()) }
                muxer = m
                videoTrack = -1
                audioTrack = -1
                muxerStarted = false
                firstPtsUs = -1L
                waitingKeyFrame = true
                writeFailed = false
                frames = 0
                // a codec that already produced output knows its format (with csd)
                // A codec that already produced output will not announce its format again: add the track now. Its
                // parameter sets (csd) came in a codec-config buffer that the format may not include.
                trackFormat()?.let { videoTrack = m.addTrack(it) }
                audio = if (withAudio && !config.slowMotion && config.timelapse <= 1) AudioPart.create() else null
                audio?.let { audioTrack = -2 } // pending until its format is known
                recording = true
                // without audio nothing else would start it (slow motion, timelapse)
                maybeStartMuxer()
            }
            startNs = System.nanoTime()
            firstAudioUs = -1L
            lastAudioUs = -1L
            lastVideoUs = -1L
            lastRawVideoUs = -1L
            audioEndUs = Long.MAX_VALUE
            audio?.start(::onAudioFormat, ::writeAudio)
            // the file starts at the press: frames exposed before it (still in the pipeline) are not part of it
            suspend(false, nowUs())
            codec.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
        }

        fun stopFile(): Boolean {
            if (!recording) return false
            val stopNs = System.nanoTime()
            // frames exposed before the press are still in the camera/encoder pipeline (~0.5 s): suspend at the
            // press's timestamp and let them reach the file
            val stopUs = nowUs()
            audioEndUs = stopUs
            // a dead codec: keep what reached the file
            runCatching { suspend(true, stopUs) }
            val frameUs = 1_000_000L / config.captureFps.coerceAtLeast(1)
            val deadline = android.os.SystemClock.elapsedRealtime() + 700
            while (!dead && lastRawVideoUs < stopUs - 2 * frameUs && android.os.SystemClock.elapsedRealtime() < deadline) {
                Thread.sleep(10)
            }
            audio?.stop()
            val ok: Boolean
            synchronized(lock) {
                recording = false
                var finished = muxerStarted && frames > 0
                try {
                    if (muxerStarted) muxer?.stop()
                } catch (e: Exception) {
                    // no index written (the storage filled up): the file does not play, so it is not kept
                    Log.w(TAG, "muxer stop", e)
                    finished = false
                }
                ok = finished
                muxer?.release()
                muxer = null
                audio = null
                Log.i(TAG, "recording stopped: $frames video frames, ok=$ok${if (writeFailed) ", write failed" else ""}")
                // A/V timing, ms relative to the start/stop presses (monotonic clock)
                Log.i(TAG, "timing: video ${(firstPtsUs * 1000 - startNs) / 1_000_000}..${(lastRawVideoUs * 1000 - stopNs) / 1_000_000} ms" +
                    if (firstAudioUs >= 0) ", audio ${(firstAudioUs * 1000 - startNs) / 1_000_000}..${(lastAudioUs * 1000 - stopNs) / 1_000_000} ms" else "")
            }
            return ok
        }

        private fun onAudioFormat(format: MediaFormat) = synchronized(lock) {
            val m = muxer ?: return@synchronized
            if (!muxerStarted) {
                audioTrack = m.addTrack(format)
                maybeStartMuxer()
            }
        }

        private fun writeAudio(buf: java.nio.ByteBuffer, info: MediaCodec.BufferInfo) = synchronized(lock) {
            val m = muxer ?: return@synchronized
            // nothing before the first video frame (the file starts with picture), nothing after the stop press
            // either (the recorder waits a moment for the last video frames)
            if (muxerStarted && audioTrack >= 0 && firstPtsUs >= 0 && info.presentationTimeUs >= firstPtsUs &&
                info.presentationTimeUs <= audioEndUs
            ) {
                if (writeFailed) return@synchronized
                if (firstAudioUs < 0) firstAudioUs = info.presentationTimeUs
                lastAudioUs = info.presentationTimeUs
                write(m, audioTrack, buf, info)
            }
        }

        /** One sample into the file; a failure ends the file's writing (see [onWriteFailed]). Under [lock]. */
        private fun write(m: MediaMuxer, track: Int, buf: java.nio.ByteBuffer, info: MediaCodec.BufferInfo): Boolean {
            if (writeFailed) return false
            return try {
                m.writeSampleData(track, buf, info)
                true
            } catch (e: Exception) {
                // an uncaught exception here (the encoder's or the audio thread) took the whole app down
                Log.e(TAG, "the file stopped taking samples", e)
                writeFailed = true
                onWriteFailed?.let { cb -> thread(name = "xpcam-write-failed") { cb() } }
                false
            }
        }

        private fun maybeStartMuxer() {
            if (!muxerStarted && videoTrack >= 0 && audioTrack != -2) {
                muxer?.start()
                muxerStarted = true
                // frames before the muxer started were dropped: start the file on a fresh key frame
                codec.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
            }
        }

        private fun drain() {
            val info = MediaCodec.BufferInfo()
            val stretch = when {
                config.slowMotion -> config.captureFps.toDouble() / config.playbackFps
                config.timelapse > 1 -> 1.0 / config.timelapse
                else -> 1.0
            }
            while (alive.get()) {
                val idx = try {
                    codec.dequeueOutputBuffer(info, 20_000)
                } catch (e: IllegalStateException) {
                    if (alive.get()) {
                        Log.w(TAG, "encoder lost: ${e.message}")
                        dead = true
                        onEncoderLost?.invoke()
                    }
                    break
                }
                if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    synchronized(lock) {
                        outputFormat = codec.outputFormat
                        val m = muxer
                        if (recording && m != null && videoTrack < 0) {
                            videoTrack = m.addTrack(codec.outputFormat)
                            maybeStartMuxer()
                        }
                    }
                    continue
                }
                if (idx < 0) continue
                val buf = codec.getOutputBuffer(idx)
                val csd = info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0
                if (csd && buf != null && info.size > 0) {
                    val bytes = ByteArray(info.size)
                    buf.position(info.offset)
                    buf.get(bytes)
                    synchronized(lock) { csdBytes = bytes }
                }
                if (buf != null && info.size > 0 && !csd) {
                    synchronized(lock) {
                        val m = muxer
                        if (recording && m != null && muxerStarted) {
                            val key = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                            if (waitingKeyFrame && key) waitingKeyFrame = false
                            if (!waitingKeyFrame && !writeFailed) {
                                if (firstPtsUs < 0) firstPtsUs = info.presentationTimeUs
                                lastRawVideoUs = info.presentationTimeUs
                                info.presentationTimeUs = firstPtsUs + ((info.presentationTimeUs - firstPtsUs) * stretch).toLong()
                                if (write(m, videoTrack, buf, info)) {
                                    lastVideoUs = info.presentationTimeUs
                                    frames++
                                }
                            }
                        }
                    }
                }
                codec.releaseOutputBuffer(idx, false)
            }
        }

        fun release() {
            if (recording) stopFile()
            alive.set(false)
            drainThread.join(1000)
            runCatching { codec.stop() }
            codec.release()
            surface.release()
        }
    }

    private fun videoFormat(c: Config): MediaFormat = MediaFormat.createVideoFormat(c.mime, c.size.width, c.size.height).apply {
        setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
        setInteger(MediaFormat.KEY_BIT_RATE, bitrate(c))
        setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR)
        setInteger(MediaFormat.KEY_FRAME_RATE, c.captureFps)
        setInteger(MediaFormat.KEY_OPERATING_RATE, c.captureFps)
        setInteger(MediaFormat.KEY_PRIORITY, 0)
        setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
        // time-lapse: the encoder's input drops frames down to the kept rate
        if (c.timelapse > 1) setFloat(MediaFormat.KEY_MAX_FPS_TO_ENCODER, c.captureFps.toFloat() / c.timelapse)
    }

    /** Bits per second of capture time. */
    private fun bitrate(c: Config): Int {
        val pixelsPerSecond = c.size.width.toLong() * c.size.height * c.captureFps
        val bpp = when {
            c.captureFps >= 120 -> if (c.codec == VideoCodec.HEVC) 0.14 else 0.18
            c.codec == VideoCodec.HEVC -> 0.12
            else -> 0.17
        }
        return (pixelsPerSecond * bpp).toLong().coerceIn(12_000_000L, 160_000_000L).toInt()
    }

    /** AudioRecord (camcorder mic, 48 kHz stereo) into AAC, on its own thread. */
    private class AudioPart private constructor(
        private val rec: AudioRecord,
        private val enc: MediaCodec,
    ) {
        private val running = AtomicBoolean(false)
        private var worker: Thread? = null

        fun start(onFormat: (MediaFormat) -> Unit, write: (java.nio.ByteBuffer, MediaCodec.BufferInfo) -> Unit) {
            enc.start()
            rec.startRecording()
            running.set(true)
            worker = thread(name = "xpcam-aenc") { loop(onFormat, write) }
        }

        fun stop() {
            running.set(false)
            worker?.join(3000)
            runCatching { rec.stop() }
            rec.release()
            runCatching { enc.stop() }
            enc.release()
        }

        private fun loop(onFormat: (MediaFormat) -> Unit, write: (java.nio.ByteBuffer, MediaCodec.BufferInfo) -> Unit) {
            val info = MediaCodec.BufferInfo()
            val ts = AudioTimestamp()
            val timebase = AudioTimestamp.TIMEBASE_MONOTONIC
            var framesRead = 0L
            var eosQueued = false
            while (true) {
                if (!eosQueued) {
                    val inIdx = enc.dequeueInputBuffer(10_000)
                    if (inIdx >= 0) {
                        val inBuf = enc.getInputBuffer(inIdx)!!
                        if (!running.get()) {
                            enc.queueInputBuffer(inIdx, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            eosQueued = true
                        } else {
                            inBuf.clear()
                            val n = rec.read(inBuf, minOf(inBuf.capacity(), 8192))
                            if (n > 0) {
                                val ptsUs = if (rec.getTimestamp(ts, timebase) == AudioRecord.SUCCESS) {
                                    (ts.nanoTime + (framesRead - ts.framePosition) * 1_000_000_000L / SAMPLE_RATE) / 1000
                                } else {
                                    System.nanoTime() / 1000
                                }
                                framesRead += n / 4
                                enc.queueInputBuffer(inIdx, 0, n, ptsUs, 0)
                            } else {
                                enc.queueInputBuffer(inIdx, 0, 0, 0, 0)
                            }
                        }
                    }
                }
                val outIdx = enc.dequeueOutputBuffer(info, 10_000)
                if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    onFormat(enc.outputFormat)
                } else if (outIdx >= 0) {
                    val buf = enc.getOutputBuffer(outIdx)
                    if (buf != null && info.size > 0 && info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) write(buf, info)
                    val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                    enc.releaseOutputBuffer(outIdx, false)
                    if (eos) break
                }
            }
        }

        companion object {
            @SuppressLint("MissingPermission")
            fun create(): AudioPart? = try {
                val min = AudioRecord.getMinBufferSize(SAMPLE_RATE, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT)
                val rec = AudioRecord(
                    MediaRecorder.AudioSource.CAMCORDER, SAMPLE_RATE, AudioFormat.CHANNEL_IN_STEREO,
                    AudioFormat.ENCODING_PCM_16BIT, maxOf(min, 8192) * 2,
                )
                if (rec.state != AudioRecord.STATE_INITIALIZED) {
                    rec.release()
                    null
                } else {
                    val fmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, SAMPLE_RATE, 2).apply {
                        setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
                        setInteger(MediaFormat.KEY_BIT_RATE, 256_000)
                        setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
                    }
                    val enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
                    enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                    AudioPart(rec, enc)
                }
            } catch (e: Exception) {
                Log.w(TAG, "audio unavailable, recording without it", e)
                null
            }
        }
    }

    private companion object {
        const val TAG = "VideoRecorder"
        const val SAMPLE_RATE = 48_000
    }
}
