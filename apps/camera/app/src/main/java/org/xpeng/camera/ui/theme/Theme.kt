package org.xpeng.camera.ui.theme

import androidx.compose.material3.MaterialExpressiveTheme
import androidx.compose.material3.MotionScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext

/** The controls around the picture: [ink] on [bar]; [button] is the backdrop of round buttons. */
@Immutable
data class Chrome(val bar: Color, val ink: Color, val button: Color) {
    companion object {
        val Dark = Chrome(Color.Black, Color.White, Color.Black.copy(alpha = 0.5f))

        /** While the screen lights the face for the front camera. */
        val Light = Chrome(Color.White, Color.Black, Color.Black.copy(alpha = 0.08f))
    }
}

val LocalChrome = compositionLocalOf { Chrome.Dark }

/**
 * The camera UI is dark (viewfinder), with the wallpaper's dynamic colors and expressive motion; [light] while the
 * screen is the front camera's light.
 */
@Composable
fun XpengCameraTheme(light: Boolean = false, content: @Composable () -> Unit) {
    val context = LocalContext.current
    MaterialExpressiveTheme(
        colorScheme = if (light) dynamicLightColorScheme(context) else dynamicDarkColorScheme(context),
        motionScheme = MotionScheme.expressive(),
        content = content,
    )
}
