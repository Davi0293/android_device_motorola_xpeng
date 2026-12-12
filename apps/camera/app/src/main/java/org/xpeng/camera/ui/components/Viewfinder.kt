package org.xpeng.camera.ui.components

import android.util.Size
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.detectTransformGestures
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.viewinterop.AndroidView

/**
 * Camera preview: a SurfaceView whose buffers have the session's preview size (sensor-oriented, landscape); the
 * camera service applies rotation and mirroring. Taps report normalized portrait coordinates, pinches a scale factor.
 */
@Composable
fun Viewfinder(
    previewSize: Size?,
    onSurface: (Surface, Int, Int) -> Unit,
    onSurfaceDestroyed: () -> Unit,
    onTap: (Float, Float) -> Unit,
    onPinch: (Float) -> Unit,
    modifier: Modifier = Modifier,
    freeze: FreezeFrame? = null,
    content: @Composable () -> Unit = {},
) {
    val surfaceCb by rememberUpdatedState(onSurface)
    val destroyedCb by rememberUpdatedState(onSurfaceDestroyed)
    val tapCb by rememberUpdatedState(onTap)
    val pinchCb by rememberUpdatedState(onPinch)
    val callback = remember {
        object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) = Unit
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) =
                surfaceCb(holder.surface, width, height)

            override fun surfaceDestroyed(holder: SurfaceHolder) = destroyedCb()
        }
    }
    Box(
        modifier
            .pointerInput(Unit) {
                detectTapGestures(onTap = { o -> tapCb(o.x / size.width, o.y / size.height) })
            }
            .pointerInput(Unit) {
                detectTransformGestures { _, _, zoom, _ -> if (zoom != 1f) pinchCb(zoom) }
            },
    ) {
        AndroidView(
            modifier = Modifier.fillMaxSize(),
            factory = { ctx -> SurfaceView(ctx).apply { holder.addCallback(callback) }.also { freeze?.view = it } },
            onRelease = { if (freeze?.view === it) freeze.view = null },
            update = { view -> previewSize?.let { view.holder.setFixedSize(it.width, it.height) } },
        )
        content()
    }
}
