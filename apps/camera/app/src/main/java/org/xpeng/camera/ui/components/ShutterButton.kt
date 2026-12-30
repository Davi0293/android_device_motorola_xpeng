package org.xpeng.camera.ui.components

import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.size
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asComposePath
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.rotate
import androidx.compose.ui.graphics.drawscope.scale
import androidx.compose.ui.graphics.drawscope.translate
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.graphics.shapes.CornerRounding
import androidx.graphics.shapes.Morph
import androidx.graphics.shapes.RoundedPolygon
import androidx.graphics.shapes.circle
import androidx.graphics.shapes.rectangle
import androidx.graphics.shapes.star
import androidx.graphics.shapes.toPath
import org.xpeng.camera.ui.theme.LocalChrome

private val Circle = RoundedPolygon.circle(numVertices = 12)
private val Cookie = RoundedPolygon.star(
    numVerticesPerRadius = 9,
    innerRadius = 0.82f,
    rounding = CornerRounding(0.35f),
    innerRounding = CornerRounding(0.35f),
)
private val RoundedSquare = RoundedPolygon.rectangle(width = 1.5f, height = 1.5f, rounding = CornerRounding(0.35f))
private val PressMorph = Morph(Circle, Cookie)
private val RecordMorph = Morph(Circle, RoundedSquare)

val RecordRed = Color(0xFFE5484D)

val ShutterDiameter = 84.dp

/**
 * Shutter: photo = white disc (black while the screen is the light) that morphs into a cookie when pressed and spins while a capture is processed;
 * video = red disc that morphs into a rounded square while recording.
 */
@Composable
fun ShutterButton(
    video: Boolean,
    recording: Boolean,
    busy: Boolean,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    diameter: Dp = ShutterDiameter,
) {
    val interaction = remember { MutableInteractionSource() }
    val pressed by interaction.collectIsPressedAsState()
    val motion = MaterialTheme.motionScheme
    val pressProgress by animateFloatAsState(
        if (pressed || busy) 1f else 0f, motion.fastSpatialSpec(), label = "press",
    )
    val recordProgress by animateFloatAsState(
        if (recording) 1f else 0f, motion.defaultSpatialSpec(), label = "record",
    )
    val innerScale by animateFloatAsState(
        when {
            recording -> 0.48f
            pressed || busy -> 0.66f
            else -> 0.78f
        },
        motion.fastSpatialSpec(), label = "scale",
    )
    val ink = LocalChrome.current.ink
    val innerColor by animateColorAsState(
        if (video) RecordRed else ink, motion.defaultEffectsSpec(), label = "color",
    )
    val spin = rememberInfiniteTransition(label = "spin")
    val spinAngle by spin.animateFloat(
        0f, 360f, infiniteRepeatable(tween(1400, easing = LinearEasing), RepeatMode.Restart), label = "spinAngle",
    )
    val androidPath = remember { android.graphics.Path() }

    Canvas(
        modifier
            .size(diameter)
            .clickable(interactionSource = interaction, indication = null, role = Role.Button, onClick = onClick),
    ) {
        val r = size.minDimension / 2f
        // dark halo and gap fill: keeps the white shutter readable over bright scenes
        drawCircle(Color.Black.copy(alpha = 0.22f), radius = r)
        drawCircle(ink.copy(alpha = 0.95f), radius = r - 3.dp.toPx(), style = Stroke(width = 4.dp.toPx()))
        val morph = if (video) RecordMorph else PressMorph
        val progress = if (video) recordProgress else pressProgress
        morph.toPath(progress, androidPath)
        val path = androidPath.asComposePath()
        val angle = if (busy && !video) spinAngle else 0f
        drawShape(path, center, r * innerScale, angle, innerColor)
    }
}

private fun DrawScope.drawShape(
    path: androidx.compose.ui.graphics.Path,
    c: Offset,
    radius: Float,
    angle: Float,
    color: Color,
) {
    translate(c.x, c.y) {
        rotate(angle, pivot = Offset.Zero) {
            scale(radius, radius, pivot = Offset.Zero) {
                drawPath(path, color)
            }
        }
    }
}
