package org.xpeng.camera.camera

import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import java.io.File
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean

/**
 * A recording's audio track, decoded on demand into a sliding window of 16-bit PCM, for the exporters (slow motion,
 * time-lapse) that read it front to back. Memory stays at a few blocks whatever the recording's length: decoding the
 * whole track first held ~11.5 MB per minute of 48 kHz stereo about three times over (byte stream, array copy, shorts),
 * which long recordings could not afford.
 *
 * Frame 0 is the first decoded frame, at [firstPtsUs]. Reads may step back a little ([fill]'s caller keeps a margin):
 * the exporters' piecewise mappings can jump back a few frames where the speed changes.
 */
internal class PcmStream(input: File, track: Int) : AutoCloseable {
    private val ex = MediaExtractor().apply {
        try {
            setDataSource(input.absolutePath)
            selectTrack(track)
        } catch (e: Exception) {
            release()
            throw e
        }
    }
    val format: MediaFormat = ex.getTrackFormat(track)
    val rate: Int = format.getInteger(MediaFormat.KEY_SAMPLE_RATE)
    var channels: Int = format.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
        private set

    /** PTS of the first audio packet (µs), Long.MIN_VALUE until [start] read it. */
    var firstPtsUs = Long.MIN_VALUE
        private set

    private var pcm = ShortArray(0)
    /** Frame index of pcm[0]; frames [base, base + size) are buffered. */
    private var base = 0L
    private var size = 0
    private var inDone = false
    private var outDone = false
    private val info = MediaCodec.BufferInfo()

    private val dec: MediaCodec = try {
        MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME)!!).also {
            try {
                it.configure(format, null, null, 0)
                it.start()
            } catch (e: Exception) {
                it.release()
                throw e
            }
        }
    } catch (e: Exception) {
        ex.release()
        throw e
    }

    /** Queues packets until the first one is in (its PTS anchors frame 0). False when the track is empty. */
    fun start(): Boolean {
        while (firstPtsUs == Long.MIN_VALUE && !inDone) feed()
        return firstPtsUs != Long.MIN_VALUE
    }

    private fun feed() {
        if (inDone) return
        val i = dec.dequeueInputBuffer(TIMEOUT_US)
        if (i < 0) return
        val n = ex.readSampleData(dec.getInputBuffer(i)!!, 0)
        if (n < 0) {
            dec.queueInputBuffer(i, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
            inDone = true
        } else {
            if (firstPtsUs == Long.MIN_VALUE) firstPtsUs = ex.sampleTime
            dec.queueInputBuffer(i, 0, n, ex.sampleTime, 0)
            ex.advance()
        }
    }

    /**
     * Makes frames [from, upTo) readable with [at], as far as the stream goes. Buffered frames before [from] are
     * dropped, and decoded ones before it skipped, so [from] should trail what will still be read.
     */
    fun fill(from: Long, upTo: Long, cancelled: AtomicBoolean) {
        val drop = (from - base).coerceIn(0L, size.toLong()).toInt()
        if (drop > 0) {
            System.arraycopy(pcm, drop * channels, pcm, 0, (size - drop) * channels)
            size -= drop
            base += drop
        }
        while (!outDone && base + size < upTo && !cancelled.get()) {
            feed()
            val o = dec.dequeueOutputBuffer(info, TIMEOUT_US)
            if (o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                // the decoder's own channel count wins (before anything is buffered in the other layout)
                if (size == 0) runCatching { channels = dec.outputFormat.getInteger(MediaFormat.KEY_CHANNEL_COUNT) }
                continue
            }
            if (o < 0) continue
            if (info.size > 0) {
                val sb = dec.getOutputBuffer(o)!!.order(ByteOrder.LITTLE_ENDIAN).let {
                    it.position(info.offset)
                    it.limit(info.offset + info.size)
                    it.asShortBuffer()
                }
                val n = info.size / 2 / channels
                // nothing buffered and this block starts before [from] (a skipped stretch): skip into it
                var skip = 0
                if (size == 0 && base < from) {
                    skip = (from - base).coerceAtMost(n.toLong()).toInt()
                    base += skip
                }
                val keep = n - skip
                if (keep > 0) {
                    if ((size + keep) * channels > pcm.size) pcm = pcm.copyOf(maxOf((size + keep) * channels * 2, rate * channels))
                    sb.position(skip * channels)
                    sb.get(pcm, size * channels, keep * channels)
                    size += keep
                }
            }
            if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) outDone = true
            dec.releaseOutputBuffer(o, false)
        }
    }

    /** Channel [c] of frame [i]; 0 outside what is buffered (before the track, after its end, or dropped). */
    fun at(i: Long, c: Int): Short =
        if (i >= base && i < base + size) pcm[((i - base) * channels + c.coerceIn(0, channels - 1)).toInt()] else 0

    override fun close() {
        runCatching { dec.stop() }
        dec.release()
        ex.release()
    }

    companion object {
        private const val TIMEOUT_US = 10_000L

        /** How far behind the frames being read [fill] keeps (the mappings' small steps back): 250 ms at 48 kHz. */
        const val MARGIN_FRAMES = 12_000L
    }
}
