package org.xpeng.camera.camera

import android.media.Image

/**
 * Our own contrast autofocus for dark scenes, where the camera's gives up (it parks the lens near 0.42 D, or reports
 * "focused" at infinity) although the picture does pass through focus during its scan: the noise hides the peak from
 * its statistics. Here each frame of a lens sweep is measured after a 4x4 box average (noise averaged 16x; defocus
 * of a few pixels and more still shows) and the peak is fitted across the sweep.
 */
object FocusSweep {
    /** One frame of a sweep: the lens position it was exposed at, its contrast, and the measured crop (dumps). */
    class Point(val diopters: Float, val contrast: Double, val mean: Double, val crop: ByteArray?, val cropW: Int, val cropH: Int)

    /**
     * Contrast of the luma around ([cx], [cy]) (normalized frame coordinates), over a third of the frame each way:
     * the gradient energy of the 4x4-box-averaged picture relative to its mean level squared (a brightness change
     * between frames does not count).
     */
    fun measure(img: Image, cx: Float, cy: Float, keepCrop: Boolean): Point? {
        val plane = img.planes.firstOrNull() ?: return null
        if (plane.pixelStride != 1) return null
        val s = 4
        val w = (img.width / 3) / s * s
        val h = (img.height / 3) / s * s
        val x0 = (cx * img.width - w / 2).toInt().coerceIn(0, img.width - w)
        val y0 = (cy * img.height - h / 2).toInt().coerceIn(0, img.height - h)
        val buf = plane.buffer.duplicate()
        val crop = ByteArray(w * h)
        for (j in 0 until h) {
            buf.position((y0 + j) * plane.rowStride + x0)
            buf.get(crop, j * w, w)
        }
        val cw = w / s
        val ch = h / s
        val cell = FloatArray(cw * ch)
        for (j in 0 until h) {
            val row = j * w
            val cr = (j / s) * cw
            for (i in 0 until w) cell[cr + i / s] += (crop[row + i].toInt() and 0xff).toFloat()
        }
        var sum = 0.0
        for (k in cell.indices) {
            cell[k] /= (s * s).toFloat()
            sum += cell[k]
        }
        val mean = sum / cell.size
        var e = 0.0
        for (j in 0 until ch - 1) {
            for (i in 0 until cw - 1) {
                val v = cell[j * cw + i]
                val a = cell[j * cw + i + 1] - v
                val b = cell[(j + 1) * cw + i] - v
                e += a * a + b * b
            }
        }
        val contrast = e / ((cw - 1) * (ch - 1)) / (mean * mean).coerceAtLeast(1.0)
        return Point(-1f, contrast, mean, if (keepCrop) crop else null, w, h)
    }

    /**
     * The lens position of best focus from a sweep (diopters, contrast), or null without a clear peak: the contrast
     * smoothed across neighbouring positions (a shaken frame is one low point), its maximum refined by a parabola
     * through its neighbours. [confidence] is the peak over the median.
     */
    class Peak(val diopters: Float, val confidence: Double)

    // 1.15: a dark, featureless view gave 1.12 from noise (a real plateau of subjects at several depths: 1.17)
    fun peak(points: List<Pair<Float, Double>>, minConfidence: Double = 1.15): Peak? {
        val p = points.filter { it.first >= 0f }.sortedBy { it.first }
        if (p.size < 3) return null
        val d = p.map { it.first.toDouble() }
        val c = p.map { it.second }
        val sm = DoubleArray(c.size) { i ->
            val a = c[maxOf(0, i - 1)]
            val b = c[minOf(c.size - 1, i + 1)]
            (a + 2 * c[i] + b) / 4
        }
        val i = sm.indices.maxByOrNull { sm[it] } ?: return null
        val median = sm.sorted()[sm.size / 2]
        val confidence = sm[i] / median.coerceAtLeast(1e-12)
        if (confidence < minConfidence) return null
        if (i == 0 || i == sm.size - 1) return Peak(d[i].toFloat(), confidence)
        // vertex of the parabola through three points with unequal spacing
        val (x1, x2, x3) = Triple(d[i - 1], d[i], d[i + 1])
        val (y1, y2, y3) = Triple(sm[i - 1], sm[i], sm[i + 1])
        val den = (x1 - x2) * (x1 - x3) * (x2 - x3)
        val a = (x3 * (y2 - y1) + x2 * (y1 - y3) + x1 * (y3 - y2)) / den
        val b = (x3 * x3 * (y1 - y2) + x2 * x2 * (y3 - y1) + x1 * x1 * (y2 - y3)) / den
        val x = if (a < 0) (-b / (2 * a)).coerceIn(x1, x3) else x2
        return Peak(x.toFloat(), confidence)
    }
}
