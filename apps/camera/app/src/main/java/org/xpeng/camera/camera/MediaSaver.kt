package org.xpeng.camera.camera

import android.content.ContentValues
import android.content.Context
import android.graphics.Bitmap
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.MediaStore
import android.util.Log
import android.util.Size
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/** Writes captures to DCIM/Camera through MediaStore (pending until complete, so the gallery never sees halves). */
object MediaSaver {
    private const val TAG = "MediaSaver"
    private const val DIR = "DCIM/Camera"
    const val MIME_JPEG = "image/jpeg"
    const val MIME_DNG = "image/x-adobe-dng"
    const val MIME_MP4 = "video/mp4"

    private fun stamp(time: Long): String = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date(time))

    fun saveImage(context: Context, bytes: ByteArray, mime: String, time: Long): Uri? {
        val ext = if (mime == MIME_DNG) "dng" else "jpg"
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, "IMG_${stamp(time)}.$ext")
            put(MediaStore.MediaColumns.MIME_TYPE, mime)
            put(MediaStore.MediaColumns.RELATIVE_PATH, DIR)
            put(MediaStore.MediaColumns.DATE_TAKEN, time)
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        val resolver = context.contentResolver
        val uri = resolver.insert(MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), values)
            ?: return null
        return try {
            resolver.openOutputStream(uri)?.use { it.write(bytes) } ?: error("no output stream")
            publish(context, uri)
            uri
        } catch (e: Exception) {
            Log.e(TAG, "save failed", e)
            resolver.delete(uri, null, null)
            null
        }
    }

    class PendingVideo(val uri: Uri, val pfd: ParcelFileDescriptor)

    fun createVideo(context: Context, time: Long): PendingVideo? {
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, "VID_${stamp(time)}.mp4")
            put(MediaStore.MediaColumns.MIME_TYPE, MIME_MP4)
            put(MediaStore.MediaColumns.RELATIVE_PATH, DIR)
            put(MediaStore.MediaColumns.DATE_TAKEN, time)
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        val resolver = context.contentResolver
        val uri = resolver.insert(MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), values)
            ?: return null
        val pfd = resolver.openFileDescriptor(uri, "rw") ?: run {
            resolver.delete(uri, null, null)
            return null
        }
        return PendingVideo(uri, pfd)
    }

    fun publish(context: Context, uri: Uri) {
        val values = ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) }
        context.contentResolver.update(uri, values, null, null)
    }

    fun delete(context: Context, uri: Uri) {
        try {
            context.contentResolver.delete(uri, null, null)
        } catch (e: Exception) {
            Log.w(TAG, "delete $uri failed", e)
        }
    }

    fun thumbnail(context: Context, uri: Uri, px: Int = 192): Bitmap? =
        try {
            context.contentResolver.loadThumbnail(uri, Size(px, px), null)
        } catch (e: Exception) {
            Log.w(TAG, "thumbnail $uri failed", e)
            null
        }
}
