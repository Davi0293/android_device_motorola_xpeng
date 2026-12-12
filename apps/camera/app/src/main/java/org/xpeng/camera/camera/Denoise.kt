package org.xpeng.camera.camera

import android.graphics.Bitmap
import android.os.SharedMemory
import android.system.OsConstants
import org.xpeng.camera.nativelib.NativeLib

/**
 * AI denoise of a merged dark picture: NAFNet (trained on smartphone noise, SIDD) on the NPU service ([NnService])
 * cleans a downscaled copy, and the correction is added back at full resolution (cpp/denoise.cpp). At 1/4 it takes
 * out the blotchy low-frequency noise and colour mottling a burst merge leaves; a second pass at 1/2 on that result
 * takes out the finer speckles. Full resolution is not used: 16 s, and it misses the blotches. On the V68 NPU a 12 MP
 * picture costs ~1.5 s at 1/4 and ~5.5 s for both passes, in the background queue.
 *
 * How much is decided by the merge's residual noise ([BurstMerger.residualNoise]: 3x3-mean sigma at the picture's
 * median level, brightening included). Development overrides (debug.xpcam.*): dn = 0/1 (off / always, both passes),
 * dn_passes = "4,2", dn_strength, dn_low / dn_high (the thresholds).
 */
object Denoise {
    /** Below this residual noise the picture is left alone; from [HIGH] it gets both passes. */
    private const val LOW = 1.5f
    private const val HIGH = 3f

    data class Plan(val passes: List<Int>, val strength: Float, val residual: Float)

    /** Whether a shot is dark enough that it may want denoising (the model is then loaded during the capture). */
    fun wanted(iso: Int, aeSaturated: Boolean, night: Boolean, dbg: Map<String, String>): Boolean = when (dbg["dn"]) {
        "0" -> false
        "1" -> true
        else -> night || aeSaturated || iso >= 1600
    }

    fun plan(residual: Float, dbg: Map<String, String>): Plan {
        val strength = dbg["dn_strength"]?.toFloatOrNull()?.coerceIn(0f, 1.5f) ?: 1f
        dbg["dn_passes"]?.let { s ->
            return Plan(s.split(',').mapNotNull { it.trim().toIntOrNull()?.takeIf { v -> v in 1..8 } }, strength, residual)
        }
        if (dbg["dn"] == "1") return Plan(listOf(4, 2), strength, residual)
        val low = dbg["dn_low"]?.toFloatOrNull() ?: LOW
        val high = dbg["dn_high"]?.toFloatOrNull() ?: HIGH
        val passes = when {
            residual < low -> emptyList()
            residual < high -> listOf(4)
            else -> listOf(4, 2)
        }
        return Plan(passes, strength, residual)
    }

    /**
     * Denoises [bitmap] (RGBA_8888) in place by [plan]. Returns a log line; throws when the service fails (the picture
     * may then have had a first pass). Call while holding a [NnService.DENOISE] reference.
     */
    fun apply(bitmap: Bitmap, plan: Plan): String {
        val log = StringBuilder("; denoise (residual %.2f)".format(plan.residual))
        if (plan.passes.isEmpty()) return log.append(": none").toString()
        for (s in plan.passes) {
            val lw = bitmap.width / s
            val lh = bitmap.height / s
            if (lw < 16 || lh < 16) continue
            SharedMemory.create("xpcam-dn-low", lw * lh * 4).use { low ->
                SharedMemory.create("xpcam-dn-out", lw * lh * 4).use { out ->
                    val lowBuf = low.mapReadWrite()
                    try {
                        check(NativeLib.denoiseDown(bitmap, s, lowBuf, lw, lh)) { "downscale failed" }
                    } finally {
                        SharedMemory.unmap(lowBuf)
                    }
                    // the service only reads it
                    low.setProtect(OsConstants.PROT_READ)
                    val r = NnService.denoise(low, lw, lh, out)
                    val a = low.mapReadOnly()
                    val b = out.mapReadOnly()
                    try {
                        check(NativeLib.denoiseApply(bitmap, s, a, b, lw, lh, plan.strength)) { "correction failed" }
                    } finally {
                        SharedMemory.unmap(a)
                        SharedMemory.unmap(b)
                    }
                    log.append(", 1/%d: %d tiles, NPU %.0f ms of %.0f%s".format(
                        s, r.tiles, r.runMs, r.totalMs, if (r.loadMs > 0) ", model load %.0f".format(r.loadMs) else "",
                    ))
                }
            }
        }
        return log.toString()
    }
}
