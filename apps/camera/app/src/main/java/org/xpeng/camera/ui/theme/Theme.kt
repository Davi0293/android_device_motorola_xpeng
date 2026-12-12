package org.xpeng.camera.ui.theme

import androidx.compose.material3.MaterialExpressiveTheme
import androidx.compose.material3.MotionScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.platform.LocalContext

/** The camera UI is always dark (viewfinder), with the wallpaper's dynamic colors and expressive motion. */
@Composable
fun XpengCameraTheme(content: @Composable () -> Unit) {
    MaterialExpressiveTheme(
        colorScheme = dynamicDarkColorScheme(LocalContext.current),
        motionScheme = MotionScheme.expressive(),
        content = content,
    )
}
