package org.xpeng.camera.ui.components

import androidx.compose.animation.core.Animatable
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.layout.layout
import androidx.compose.ui.graphics.lerp
import androidx.compose.runtime.withFrameNanos
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.wrapContentWidth
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.LocalFlorist
import androidx.compose.material3.ButtonGroupDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.ToggleButton
import androidx.compose.material3.ToggleButtonDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.launch
import org.xpeng.camera.R
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.model.Lens
import org.xpeng.camera.ui.theme.LocalChrome
import java.util.Locale
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Mode carousel. The selected mode sits in the middle, right above the shutter.
 *
 * The highlight pill is its own element: while dragging it follows the finger, resizing between the modes it
 * passes (with elastic resistance past the ends); near the screen edges the labels scroll under it, so off-screen
 * modes come into view. On release it lands on the nearest mode and the strip recentres it. The pill squashes and stretches with its speed and recoils when it lands (an
 * underdamped spring), like the springy notification shade.
 */
@Composable
fun ModeCarousel(
    selected: CameraMode,
    enabled: Boolean,
    onSelect: (CameraMode) -> Unit,
    modifier: Modifier = Modifier,
) {
    val modes = CameraMode.entries
    val index = modes.indexOf(selected)
    val widths = remember { mutableStateListOf<Int>().apply { repeat(modes.size) { add(0) } } }
    var containerWidth by remember { mutableIntStateOf(0) }
    val density = LocalDensity.current
    val spacing = with(density) { 4.dp.toPx() }
    val ready = containerWidth > 0 && widths.none { it == 0 }

    fun left(i: Int): Float = (0 until i).sumOf { widths[it].toDouble() }.toFloat() + i * spacing
    fun center(i: Int): Float = left(i) + widths[i] / 2f
    fun stripTarget(i: Int): Float = containerWidth / 2f - center(i)

    /** Pill width for a centre position between two modes (linear between their widths). */
    fun widthAt(c: Float): Float {
        if (c <= center(0)) return widths[0].toFloat()
        for (i in 0 until modes.lastIndex) {
            val a = center(i)
            val b = center(i + 1)
            if (c <= b) return widths[i] + (widths[i + 1] - widths[i]) * ((c - a) / (b - a))
        }
        return widths.last().toFloat()
    }

    val strip = remember { Animatable(0f) }
    val pillCenter = remember { Animatable(0f) }
    val pillWidth = remember { Animatable(0f) }
    var placed by remember { mutableStateOf(false) }
    val stripSpec = spring<Float>(dampingRatio = 0.72f, stiffness = 380f)
    val landSpec = spring<Float>(dampingRatio = 0.6f, stiffness = 450f)

    LaunchedEffect(index, ready, containerWidth) {
        if (!ready) return@LaunchedEffect
        if (!placed) {
            strip.snapTo(stripTarget(index))
            pillCenter.snapTo(center(index))
            pillWidth.snapTo(widths[index].toFloat())
            placed = true
            return@LaunchedEffect
        }
        launch { strip.animateTo(stripTarget(index), stripSpec) }
        launch { pillCenter.animateTo(center(index), landSpec) }
        launch { pillWidth.animateTo(widths[index].toFloat(), landSpec) }
    }

    // dragging: touch events only move fingerX; one frame loop places the pill under the finger and scrolls the
    // strip near the edges (so no touch delta is ever lost and the pill never lags behind)
    var dragging by remember { mutableStateOf(false) }
    var fingerX by remember { mutableFloatStateOf(0f) }
    LaunchedEffect(dragging) {
        if (!dragging) return@LaunchedEffect
        var lastT = 0L
        while (dragging) {
            val dt = withFrameNanos { t ->
                val d = if (lastT == 0L) 0f else (t - lastT) / 1e9f
                lastT = t
                d
            }
            val zone = containerWidth * 0.2f
            val x = fingerX
            // edge auto-scroll, faster the deeper the finger is in the zone
            val v = when {
                x < zone -> (zone - x) / zone * EDGE_SCROLL_PX_S
                x > containerWidth - zone -> -(x - (containerWidth - zone)) / zone * EDGE_SCROLL_PX_S
                else -> 0f
            }
            val nextStrip = (strip.value + v * dt).coerceIn(stripTarget(modes.lastIndex), stripTarget(0))
            val lo = center(0)
            val hi = center(modes.lastIndex)
            var target = x - nextStrip
            // rubber band past the first/last mode
            if (target < lo) target = lo - (lo - target) * 0.3f else if (target > hi) target = hi + (target - hi) * 0.3f
            // very fast catch-up (~30 ms): the pill reaches the finger without jumping when a drag starts elsewhere
            val c = pillCenter.value + (target - pillCenter.value) * (dt * 33f).coerceIn(0f, 1f)
            strip.snapTo(nextStrip)
            pillCenter.snapTo(c)
            pillWidth.snapTo(widthAt(c.coerceIn(lo, hi)))
        }
    }

    // pill speed (px/s) from frame to frame, for squash and stretch
    var speed by remember { mutableFloatStateOf(0f) }
    LaunchedEffect(Unit) {
        var lastX = pillCenter.value
        var lastT = 0L
        while (true) {
            withFrameNanos { t ->
                if (lastT != 0L) {
                    val dt = (t - lastT) / 1e9f
                    if (dt > 0f) speed = (pillCenter.value - lastX) / dt
                }
                lastT = t
                lastX = pillCenter.value
            }
        }
    }
    val stretch by animateFloatAsState(
        (abs(speed) / 4500f).coerceAtMost(0.3f),
        spring(dampingRatio = 0.38f, stiffness = 600f),
        label = "pillStretch",
    )

    val scope = rememberCoroutineScope()
    val current by rememberUpdatedState(index)
    val select by rememberUpdatedState(onSelect)
    val pillColor = MaterialTheme.colorScheme.primaryContainer
    val onPill = MaterialTheme.colorScheme.onPrimaryContainer

    Box(
        modifier
            .height(48.dp)
            .onSizeChanged { containerWidth = it.width }
            .clipToBounds()
            .graphicsLayer { compositingStrategy = CompositingStrategy.Offscreen }
            .drawWithContent {
                drawContent()
                drawRect(
                    Brush.horizontalGradient(
                        0f to Color.Transparent, 0.12f to Color.Black, 0.88f to Color.Black, 1f to Color.Transparent,
                    ),
                    blendMode = BlendMode.DstIn,
                )
            }
            .pointerInput(enabled, ready) {
                if (!enabled || !ready) return@pointerInput
                detectHorizontalDragGestures(
                    onDragStart = { start ->
                        scope.launch { strip.stop(); pillCenter.stop(); pillWidth.stop() }
                        fingerX = start.x
                        dragging = true
                    },
                    onHorizontalDrag = { change, amount ->
                        change.consume()
                        fingerX += amount
                    },
                    onDragEnd = {
                        dragging = false
                        val nearest = modes.indices.minBy { abs(center(it) - pillCenter.value) }
                        if (nearest == current) {
                            scope.launch { strip.animateTo(stripTarget(current), stripSpec) }
                            scope.launch { pillCenter.animateTo(center(current), landSpec) }
                            scope.launch { pillWidth.animateTo(widths[current].toFloat(), landSpec) }
                        } else {
                            select(modes[nearest])
                        }
                    },
                    onDragCancel = {
                        dragging = false
                        scope.launch { strip.animateTo(stripTarget(current), stripSpec) }
                        scope.launch { pillCenter.animateTo(center(current), landSpec) }
                        scope.launch { pillWidth.animateTo(widths[current].toFloat(), landSpec) }
                    },
                )
            },
        contentAlignment = Alignment.CenterStart,
    ) {
        Box(
            Modifier
                .wrapContentWidth(align = Alignment.Start, unbounded = true)
                .offset { IntOffset(strip.value.roundToInt(), 0) },
            contentAlignment = Alignment.CenterStart,
        ) {
            if (placed) {
                Box(
                    Modifier
                        .layout { measurable, _ ->
                            val w = pillWidth.value.roundToInt().coerceAtLeast(1)
                            val h = 40.dp.roundToPx()
                            val p = measurable.measure(Constraints.fixed(w, h))
                            layout(w, h) { p.place((pillCenter.value - w / 2f).roundToInt(), 0) }
                        }
                        .graphicsLayer {
                            scaleX = 1f + stretch
                            scaleY = 1f - stretch * 0.3f
                        }
                        .clip(RoundedCornerShape(50))
                        .background(pillColor),
                )
            }
            Row(
                horizontalArrangement = Arrangement.spacedBy(4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                modes.forEachIndexed { i, m ->
                    // how much of this label the pill covers: drives its text colour
                    val coverage = if (!placed || widths[i] == 0) {
                        if (m == selected) 1f else 0f
                    } else {
                        (1f - abs(center(i) - pillCenter.value) / (widths[i] * 0.75f)).coerceIn(0f, 1f)
                    }
                    val base = LocalChrome.current.ink.copy(alpha = if (enabled) 0.85f else 0.35f)
                    ModeLabel(
                        label = stringResource(m.label),
                        color = lerp(base, onPill, coverage),
                        onClick = { if (enabled && m != selected) onSelect(m) },
                        modifier = Modifier.onSizeChanged { widths[i] = it.width },
                    )
                }
            }
        }
    }
}

@Composable
private fun ModeLabel(label: String, color: Color, onClick: () -> Unit, modifier: Modifier = Modifier) {
    Box(
        modifier
            .height(40.dp)
            .clip(RoundedCornerShape(50))
            .clickable(interactionSource = remember { MutableInteractionSource() }, indication = null, onClick = onClick)
            .padding(horizontal = 16.dp),
        contentAlignment = Alignment.Center,
    ) {
        Text(label, color = color, style = MaterialTheme.typography.labelLarge, maxLines = 1, softWrap = false)
    }
}

private const val EDGE_SCROLL_PX_S = 1600f

private val TabularDigits = TextStyle(fontFeatureSettings = "tnum")

/**
 * Lens buttons as a connected group. Every button has a fixed size, so the live zoom ratio (1x -> 1.4x) never
 * changes the layout; only the label turns with the device, the group's shapes stay put.
 */
@Composable
fun LensSelector(
    lenses: List<Lens>,
    selected: Lens,
    zoom: Float,
    iconRotation: Float,
    onSelect: (Lens) -> Unit,
    modifier: Modifier = Modifier,
) {
    if (lenses.isEmpty()) return
    Row(
        modifier,
        horizontalArrangement = Arrangement.spacedBy(ButtonGroupDefaults.ConnectedSpaceBetween),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        lenses.forEachIndexed { i, lens ->
            val shapes = when {
                lenses.size == 1 -> ToggleButtonDefaults.shapesFor(44.dp)
                i == 0 -> ButtonGroupDefaults.connectedLeadingButtonShapes()
                i == lenses.lastIndex -> ButtonGroupDefaults.connectedTrailingButtonShapes()
                else -> ButtonGroupDefaults.connectedMiddleButtonShapes()
            }
            val checked = lens == selected
            ToggleButton(
                checked = checked,
                onCheckedChange = { onSelect(lens) },
                shapes = shapes,
                colors = ToggleButtonDefaults.toggleButtonColors(
                    containerColor = Color.Black.copy(alpha = 0.45f),
                    contentColor = Color.White,
                    disabledContainerColor = Color.Black.copy(alpha = 0.3f),
                    disabledContentColor = Color.White.copy(alpha = 0.4f),
                    checkedContainerColor = MaterialTheme.colorScheme.primary,
                    checkedContentColor = MaterialTheme.colorScheme.onPrimary,
                ),
                contentPadding = androidx.compose.foundation.layout.PaddingValues(0.dp),
                modifier = Modifier.size(width = 60.dp, height = 44.dp),
            ) {
                Box(Modifier.fillMaxWidth().rotate(iconRotation), contentAlignment = Alignment.Center) {
                    if (lens == Lens.MACRO) {
                        Icon(Icons.Rounded.LocalFlorist, stringResource(R.string.lens_macro), Modifier.size(18.dp))
                    } else {
                        Text(
                            lensLabel(lens, checked, zoom),
                            style = MaterialTheme.typography.labelLarge.merge(TabularDigits),
                            maxLines = 1,
                            softWrap = false,
                        )
                    }
                }
            }
        }
    }
}

private fun lensLabel(lens: Lens, checked: Boolean, zoom: Float): String {
    val value = if (checked && abs(zoom - lens.zoom) > 0.05f && lens != Lens.MACRO) zoom else lens.zoom
    return formatZoom(value)
}

fun formatZoom(z: Float): String =
    if (abs(z - z.roundToInt()) < 0.05f && z >= 1f) "${z.roundToInt()}×" else String.format(Locale.US, "%.1f×", z)
