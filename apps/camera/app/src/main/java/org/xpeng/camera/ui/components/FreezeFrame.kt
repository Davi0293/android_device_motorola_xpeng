package org.xpeng.camera.ui.components

import android.graphics.Bitmap
import android.os.Handler
import android.os.Looper
import android.view.PixelCopy
import android.view.SurfaceView
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap

/**
 * Last viewfinder frame, copied right before an action that may reopen the camera (ratio, mode, lens, facing...).
 * The screen shows it, blurred, only while the stream is really interrupted, and fades it out on the new session's
 * first frame.
 */
@Stable
class FreezeFrame {
    internal var view: SurfaceView? = null
    private val main = Handler(Looper.getMainLooper())

    var image by mutableStateOf<ImageBitmap?>(null)
        private set

    /** Portrait width / height of [image] as it was on screen. */
    var aspect by mutableFloatStateOf(0.75f)
        private set

    /** Bumped on every capture request; the screen restarts its show/hide logic on it. */
    var token by mutableIntStateOf(0)
        private set

    /** Set by the screen while the frozen frame is on screen. */
    var showing by mutableStateOf(false)

    /**
     * Copies the current frame, then runs [then]. The copy must come first: once the change resizes the viewfinder
     * buffers, PixelCopy waits for the new session's first frame.
     */
    fun capture(then: () -> Unit) {
        if (showing && image != null) {
            // another change while still frozen: keep the picture, wait for the newest session
            token++
            then()
            return
        }
        val v = view
        val w = v?.width ?: 0
        val h = v?.height ?: 0
        if (v == null || w <= 0 || h <= 0 || !v.holder.surface.isValid) {
            then()
            return
        }
        var done = false
        val proceed = Runnable {
            if (!done) {
                done = true
                then()
            }
        }
        // a quarter of the size: it is blurred anyway
        val bmp = Bitmap.createBitmap((w / 4).coerceAtLeast(1), (h / 4).coerceAtLeast(1), Bitmap.Config.ARGB_8888)
        try {
            PixelCopy.request(v, bmp, { result ->
                if (result == PixelCopy.SUCCESS && !done) {
                    image = bmp.asImageBitmap()
                    aspect = w.toFloat() / h
                    token++
                }
                proceed.run()
            }, main)
            main.postDelayed(proceed, 150) // never hold a change back for long
        } catch (_: IllegalArgumentException) {
            proceed.run()
        }
    }

    fun clear() {
        image = null
        showing = false
    }
}
