package org.xpeng.camera

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.provider.MediaStore
import android.util.Log
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.xpeng.camera.camera.MediaSaver
import org.xpeng.camera.model.CameraMode

/**
 * ACTION_IMAGE_CAPTURE / ACTION_VIDEO_CAPTURE from other apps: the normal camera screen locked to photo or video.
 * The first photo or video taken goes back to the caller: written to EXTRA_OUTPUT when given (the gallery copy is
 * then removed), otherwise a small "data" bitmap for a photo or the MediaStore uri for a video.
 */
class CaptureActivity : MainActivity() {
    private val video get() = intent?.action == MediaStore.ACTION_VIDEO_CAPTURE
    private var delivering = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setResult(Activity.RESULT_CANCELED)
        vm.startIntentCapture(if (video) CameraMode.VIDEO else CameraMode.PHOTO)
        lifecycleScope.launch {
            vm.intentResult.collect { (uri, mime) -> deliver(uri, mime) }
        }
    }

    private suspend fun deliver(uri: Uri, mime: String) {
        if (delivering) return
        delivering = true
        val output = intent.getParcelableExtra(MediaStore.EXTRA_OUTPUT, Uri::class.java)
        val result = withContext(Dispatchers.IO) {
            runCatching {
                when {
                    output != null -> {
                        contentResolver.openInputStream(uri).use { input ->
                            requireNotNull(input) { "cannot read $uri" }
                            val out = runCatching { contentResolver.openOutputStream(output, "wt") }.getOrNull()
                                ?: contentResolver.openOutputStream(output, "w")
                            requireNotNull(out) { "cannot write $output" }.use { input.copyTo(it) }
                        }
                        MediaSaver.delete(this@CaptureActivity, uri)
                        Intent().setData(output)
                    }
                    mime == MediaSaver.MIME_MP4 ->
                        Intent().setData(uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    else -> Intent().putExtra("data", MediaSaver.thumbnail(this@CaptureActivity, uri, 320))
                }
            }
        }
        result.onSuccess { setResult(Activity.RESULT_OK, it) }
            .onFailure { Log.e(TAG, "returning $uri to the caller failed", it) }
        finish()
    }

    private companion object {
        const val TAG = "XpengCapture"
    }
}
