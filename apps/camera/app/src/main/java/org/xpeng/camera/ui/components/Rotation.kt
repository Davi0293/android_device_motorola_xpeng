package org.xpeng.camera.ui.components

import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember

/**
 * The UI stays portrait; icons turn with the device. Returns an animated rotation (degrees) that keeps them upright,
 * always taking the short way round.
 */
@Composable
fun rememberIconRotation(deviceOrientation: Int): Float {
    val accumulated = remember { mutableFloatStateOf(0f) }
    val target = -deviceOrientation.toFloat()
    var delta = (target - accumulated.floatValue) % 360f
    if (delta > 180f) delta -= 360f
    if (delta < -180f) delta += 360f
    accumulated.floatValue += delta
    val angle by animateFloatAsState(accumulated.floatValue, MaterialTheme.motionScheme.defaultSpatialSpec(), label = "iconRotation")
    return angle
}
