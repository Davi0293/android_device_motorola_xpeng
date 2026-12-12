package org.xpeng.camera.camera

import kotlin.math.sqrt

/**
 * The last seconds of gyroscope samples (rad/s about the device's axes; time = SensorEvent.timestamp, CLOCK_BOOTTIME
 * ns like the camera's results). Rotation about x and y moves the picture across the view (blur = focal length in
 * pixels x angle); rotation about z turns it around its centre.
 */
class GyroRing(private val capacity: Int = 4096) {
    private val t = LongArray(capacity)
    private val x = FloatArray(capacity)
    private val y = FloatArray(capacity)
    private val z = FloatArray(capacity)
    private var written = 0L

    @Synchronized
    fun add(ts: Long, wx: Float, wy: Float, wz: Float) {
        val i = (written % capacity).toInt()
        t[i] = ts
        x[i] = wx
        y[i] = wy
        z[i] = wz
        written++
    }

    /**
     * Rotation between [from] and [to] (ns): [0] the angle swept across the view (path length, rad), [1] the net
     * angle across it, [2] the angle swept around the optical axis. Each sample holds until the next one.
     */
    @Synchronized
    fun swept(from: Long, to: Long): FloatArray {
        var path = 0.0
        var nx = 0.0
        var ny = 0.0
        var roll = 0.0
        val first = maxOf(0L, written - capacity)
        for (k in first until written) {
            val i = (k % capacity).toInt()
            val t0 = t[i]
            val t1 = if (k + 1 < written) t[((k + 1) % capacity).toInt()] else t0
            val a = maxOf(t0, from)
            val b = minOf(t1, to)
            if (b <= a) continue
            val dt = (b - a) * 1e-9
            path += sqrt(x[i] * x[i] + y[i] * y[i]) * dt
            nx += x[i] * dt
            ny += y[i] * dt
            roll += kotlin.math.abs(z[i]) * dt
        }
        return floatArrayOf(path.toFloat(), sqrt(nx * nx + ny * ny).toFloat(), roll.toFloat())
    }

    /** Root mean square of the rotation rate across the view between [from] and [to] (rad/s), or null without samples. */
    @Synchronized
    fun rms(from: Long, to: Long): Float? {
        var s = 0.0
        var n = 0
        val first = maxOf(0L, written - capacity)
        for (k in first until written) {
            val i = (k % capacity).toInt()
            if (t[i] < from || t[i] > to) continue
            s += x[i] * x[i] + y[i] * y[i]
            n++
        }
        return if (n == 0) null else sqrt(s / n).toFloat()
    }
}
