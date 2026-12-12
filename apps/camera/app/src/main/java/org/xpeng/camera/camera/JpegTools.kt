package org.xpeng.camera.camera

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.BitmapRegionDecoder
import android.graphics.Rect
import java.util.Locale
import java.util.Date
import java.text.SimpleDateFormat
import android.os.Build
import android.hardware.camera2.TotalCaptureResult
import android.hardware.camera2.CaptureResult
import android.util.Log
import androidx.exifinterface.media.ExifInterface
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File

/** JPEG helpers for the capture path. */
object JpegTools {
    private const val TAG = "JpegTools"

    fun size(jpeg: ByteArray): Pair<Int, Int> {
        val o = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size, o)
        return o.outWidth to o.outHeight
    }

    /**
     * Centre square of a JPEG, for 1:1 pictures when the HAL's encoder crop did not apply. Keeps the EXIF tags.
     * Only for images that fit comfortably in memory (12 MP class); larger ones are returned unchanged.
     */
    fun cropSquare(jpeg: ByteArray, scratchDir: File, quality: Int = 95): ByteArray {
        val (w, h) = size(jpeg)
        if (w <= 0 || h <= 0 || w == h) return jpeg
        if (w.toLong() * h > 20_000_000L) {
            Log.w(TAG, "${w}x$h too large to crop in memory, kept as is")
            return jpeg
        }
        val side = minOf(w, h)
        val rect = Rect((w - side) / 2, (h - side) / 2, (w - side) / 2 + side, (h - side) / 2 + side)
        val bmp: Bitmap = BitmapRegionDecoder.newInstance(jpeg, 0, jpeg.size)!!.let { d ->
            try {
                d.decodeRegion(rect, null)
            } finally {
                d.recycle()
            }
        }
        val out = ByteArrayOutputStream(jpeg.size)
        bmp.compress(Bitmap.CompressFormat.JPEG, quality, out)
        bmp.recycle()
        // copy the EXIF of the original (orientation, time, exposure...) onto the crop
        val tmp = File.createTempFile("square", ".jpg", scratchDir)
        return try {
            tmp.writeBytes(out.toByteArray())
            val src = ExifInterface(ByteArrayInputStream(jpeg))
            val dst = ExifInterface(tmp.absolutePath)
            for (tag in COPIED_TAGS) src.getAttribute(tag)?.let { dst.setAttribute(tag, it) }
            dst.setAttribute(ExifInterface.TAG_IMAGE_WIDTH, side.toString())
            dst.setAttribute(ExifInterface.TAG_IMAGE_LENGTH, side.toString())
            dst.saveAttributes()
            tmp.readBytes()
        } finally {
            tmp.delete()
        }
    }

    /** Mirrors a JPEG's pixels (rows or columns), keeping its EXIF. */
    fun flip(jpeg: ByteArray, rows: Boolean, scratchDir: File, quality: Int = 95): ByteArray {
        val src = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size) ?: return jpeg
        val m = android.graphics.Matrix().apply { if (rows) preScale(1f, -1f) else preScale(-1f, 1f) }
        val flipped = Bitmap.createBitmap(src, 0, 0, src.width, src.height, m, false)
        src.recycle()
        val out = ByteArrayOutputStream(jpeg.size)
        flipped.compress(Bitmap.CompressFormat.JPEG, quality, out)
        flipped.recycle()
        val tmp = File.createTempFile("flip", ".jpg", scratchDir)
        return try {
            tmp.writeBytes(out.toByteArray())
            val from = ExifInterface(ByteArrayInputStream(jpeg))
            val to = ExifInterface(tmp.absolutePath)
            for (tag in COPIED_TAGS) from.getAttribute(tag)?.let { to.setAttribute(tag, it) }
            to.saveAttributes()
            tmp.readBytes()
        } finally {
            tmp.delete()
        }
    }

    /**
     * Encodes a processed picture (sensor-oriented pixels) as JPEG with EXIF: rotation by [orientation] degrees and
     * the capture's exposure data from [result].
     */
    fun encode(
        bitmap: Bitmap,
        quality: Int,
        orientation: Int,
        result: TotalCaptureResult?,
        scratchDir: File,
        location: android.location.Location? = null,
    ): ByteArray {
        val out = ByteArrayOutputStream(bitmap.width * bitmap.height / 3)
        bitmap.compress(Bitmap.CompressFormat.JPEG, quality, out)
        val tmp = File.createTempFile("merged", ".jpg", scratchDir)
        return try {
            tmp.writeBytes(out.toByteArray())
            val exif = ExifInterface(tmp.absolutePath)
            exif.setAttribute(
                ExifInterface.TAG_ORIENTATION,
                when ((orientation % 360 + 360) % 360) {
                    90 -> ExifInterface.ORIENTATION_ROTATE_90
                    180 -> ExifInterface.ORIENTATION_ROTATE_180
                    270 -> ExifInterface.ORIENTATION_ROTATE_270
                    else -> ExifInterface.ORIENTATION_NORMAL
                }.toString(),
            )
            val now = SimpleDateFormat("yyyy:MM:dd HH:mm:ss", Locale.US).format(Date())
            exif.setAttribute(ExifInterface.TAG_DATETIME, now)
            exif.setAttribute(ExifInterface.TAG_DATETIME_ORIGINAL, now)
            exif.setAttribute(ExifInterface.TAG_DATETIME_DIGITIZED, now)
            exif.setAttribute(ExifInterface.TAG_MAKE, Build.MANUFACTURER)
            exif.setAttribute(ExifInterface.TAG_MODEL, Build.MODEL)
            exif.setAttribute(ExifInterface.TAG_SOFTWARE, "org.xpeng.camera")
            exif.setAttribute(ExifInterface.TAG_IMAGE_WIDTH, bitmap.width.toString())
            exif.setAttribute(ExifInterface.TAG_IMAGE_LENGTH, bitmap.height.toString())
            exif.setAttribute(ExifInterface.TAG_FLASH, "0")
            exif.setAttribute(ExifInterface.TAG_WHITE_BALANCE, ExifInterface.WHITE_BALANCE_AUTO.toString())
            result?.get(CaptureResult.SENSOR_EXPOSURE_TIME)?.let {
                exif.setAttribute(ExifInterface.TAG_EXPOSURE_TIME, (it / 1e9).toString())
            }
            result?.get(CaptureResult.SENSOR_SENSITIVITY)?.let {
                exif.setAttribute(ExifInterface.TAG_PHOTOGRAPHIC_SENSITIVITY, it.toString())
            }
            result?.get(CaptureResult.LENS_APERTURE)?.let { exif.setAttribute(ExifInterface.TAG_F_NUMBER, it.toString()) }
            result?.get(CaptureResult.LENS_FOCAL_LENGTH)?.let {
                exif.setAttribute(ExifInterface.TAG_FOCAL_LENGTH, "${(it * 1000).toInt()}/1000")
            }
            location?.let { exif.setGpsInfo(it) }
            exif.saveAttributes()
            tmp.readBytes()
        } finally {
            tmp.delete()
        }
    }

    private val COPIED_TAGS = listOf(
        ExifInterface.TAG_ORIENTATION, ExifInterface.TAG_DATETIME, ExifInterface.TAG_DATETIME_ORIGINAL,
        ExifInterface.TAG_DATETIME_DIGITIZED, ExifInterface.TAG_MAKE, ExifInterface.TAG_MODEL,
        ExifInterface.TAG_EXPOSURE_TIME, ExifInterface.TAG_F_NUMBER, ExifInterface.TAG_PHOTOGRAPHIC_SENSITIVITY,
        ExifInterface.TAG_FOCAL_LENGTH, ExifInterface.TAG_WHITE_BALANCE, ExifInterface.TAG_FLASH,
        ExifInterface.TAG_SUBSEC_TIME, ExifInterface.TAG_OFFSET_TIME,
    )
}
