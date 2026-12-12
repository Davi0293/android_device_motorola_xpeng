package org.xpeng.camera.ui.components

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.ui.unit.IntSize
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.material3.Surface
import androidx.compose.material3.Icon
import androidx.compose.material.icons.rounded.Tune
import androidx.compose.material.icons.rounded.ExpandLess
import androidx.compose.material.icons.Icons
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.horizontalScroll
import androidx.compose.material3.ButtonGroupDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.ToggleButton
import androidx.compose.material3.ToggleButtonDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import org.xpeng.camera.R
import org.xpeng.camera.camera.LiveInfo
import org.xpeng.camera.model.ProSettings
import org.xpeng.camera.model.WhiteBalance
import org.xpeng.camera.ui.ProCaps
import java.util.Locale
import kotlin.math.roundToInt

private enum class Dial { ISO, SHUTTER, WB, FOCUS, EV }

private val ISO_STOPS = listOf(50, 100, 200, 400, 800, 1600, 3200, 6400, 12800)
private val SHUTTER_STOPS_NS = listOf(
    125_000L, 250_000L, 500_000L, 1_000_000L, 2_000_000L, 4_000_000L, 8_000_000L, 16_666_667L, 33_333_333L,
    66_666_667L, 125_000_000L, 250_000_000L, 500_000_000L, 1_000_000_000L, 2_000_000_000L, 4_000_000_000L,
    8_000_000_000L, 15_000_000_000L, 30_000_000_000L,
)

/** Pro mode: ISO, shutter, white balance, manual focus and EV. Each dial is "Auto" until moved. */
@Composable
fun ProPanel(
    pro: ProSettings,
    caps: ProCaps?,
    live: LiveInfo,
    iconRotation: Float,
    onChange: ((ProSettings) -> ProSettings) -> Unit,
    modifier: Modifier = Modifier,
) {
    var open by remember { mutableStateOf<Dial?>(null) }
    val isoStops = caps?.let { c -> ISO_STOPS.filter { it in c.isoRange } } ?: ISO_STOPS
    val shutterStops = caps?.let { c -> SHUTTER_STOPS_NS.filter { it in c.exposureRange } } ?: SHUTTER_STOPS_NS

    var expanded by rememberSaveable { mutableStateOf(false) }
    val isoText = pro.iso?.toString() ?: autoValue(live.iso.toString())
    val shutterText = pro.exposureNs?.let(::formatShutter) ?: autoValue(formatShutter(live.exposureNs))
    val wbText = if (pro.whiteBalance == WhiteBalance.MANUAL) "${pro.kelvin}K" else stringResource(pro.whiteBalance.label)
    val sizeSpec = MaterialTheme.motionScheme.defaultSpatialSpec<IntSize>()
    val arrow by animateFloatAsState(
        if (expanded) 180f else 0f, MaterialTheme.motionScheme.defaultSpatialSpec(), label = "proArrow",
    )

    Column(modifier.fillMaxWidth(), horizontalAlignment = Alignment.CenterHorizontally) {
        // the dials live in a panel that grows out of the summary pill
        AnimatedVisibility(
            visible = expanded,
            enter = expandVertically(sizeSpec, expandFrom = Alignment.Bottom) + fadeIn(),
            exit = shrinkVertically(sizeSpec, shrinkTowards = Alignment.Bottom) + fadeOut(),
        ) {
            Surface(
                shape = RoundedCornerShape(28.dp),
                color = MaterialTheme.colorScheme.surfaceContainer.copy(alpha = 0.94f),
                modifier = Modifier.padding(horizontal = 12.dp).padding(bottom = 8.dp),
            ) {
                Column(Modifier.padding(vertical = 10.dp)) {
                AnimatedVisibility(
                    visible = open != null,
                    enter = expandVertically(MaterialTheme.motionScheme.fastSpatialSpec()) + fadeIn(),
                    exit = shrinkVertically(MaterialTheme.motionScheme.fastSpatialSpec()) + fadeOut(),
                ) {
                    Column(Modifier.fillMaxWidth().padding(horizontal = 24.dp)) {
                        when (open) {
                            Dial.ISO -> StopSlider(isoStops.size, pro.iso?.let { isoStops.indexOf(it) }) { i ->
                                onChange { it.copy(iso = i?.let { idx -> isoStops[idx] }) }
                            }
                            Dial.SHUTTER -> StopSlider(shutterStops.size, pro.exposureNs?.let { shutterStops.indexOf(it) }) { i ->
                                onChange { it.copy(exposureNs = i?.let { idx -> shutterStops[idx] }) }
                            }
                            Dial.WB -> {
                                Row(
                                    Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                                    horizontalArrangement = Arrangement.spacedBy(ButtonGroupDefaults.ConnectedSpaceBetween),
                                ) {
                                    WhiteBalance.entries.forEachIndexed { i, wb ->
                                        ToggleButton(
                                            checked = pro.whiteBalance == wb,
                                            onCheckedChange = { onChange { p -> p.copy(whiteBalance = wb) } },
                                            shapes = when (i) {
                                                0 -> ButtonGroupDefaults.connectedLeadingButtonShapes()
                                                WhiteBalance.entries.lastIndex -> ButtonGroupDefaults.connectedTrailingButtonShapes()
                                                else -> ButtonGroupDefaults.connectedMiddleButtonShapes()
                                            },
                                        ) { Text(stringResource(wb.label), style = MaterialTheme.typography.labelMedium) }
                                    }
                                }
                                if (pro.whiteBalance == WhiteBalance.MANUAL) {
                                    Slider(
                                        value = pro.kelvin.toFloat(),
                                        onValueChange = { v -> onChange { it.copy(kelvin = (v / 100).roundToInt() * 100) } },
                                        valueRange = 2000f..10000f,
                                        colors = sliderColors(),
                                    )
                                }
                            }
                            Dial.FOCUS -> {
                                val max = caps?.minFocusDiopters ?: 10f
                                Slider(
                                    value = pro.focusDiopters ?: 0f,
                                    onValueChange = { v -> onChange { it.copy(focusDiopters = v) } },
                                    valueRange = 0f..max,
                                    colors = sliderColors(),
                                )
                                ResetRow { onChange { it.copy(focusDiopters = null) } }
                            }
                            Dial.EV -> {
                                val range = caps?.evRange ?: android.util.Range(-12, 12)
                                Slider(
                                    value = pro.evSteps.toFloat(),
                                    onValueChange = { v -> onChange { it.copy(evSteps = v.roundToInt()) } },
                                    valueRange = range.lower.toFloat()..range.upper.toFloat(),
                                    steps = (range.upper - range.lower - 1).coerceAtLeast(0),
                                    colors = sliderColors(),
                                )
                            }
                            null -> Unit
                        }
                    }
                }
                Row(Modifier.fillMaxWidth().padding(top = 4.dp), horizontalArrangement = Arrangement.SpaceEvenly) {
                    DialButton(stringResource(R.string.pro_iso), isoText, open == Dial.ISO, iconRotation) {
                        open = if (open == Dial.ISO) null else Dial.ISO
                    }
                    DialButton(stringResource(R.string.pro_shutter), shutterText, open == Dial.SHUTTER, iconRotation) {
                        open = if (open == Dial.SHUTTER) null else Dial.SHUTTER
                    }
                    DialButton(
                        stringResource(R.string.pro_wb),
                        wbText,
                        open == Dial.WB, iconRotation,
                    ) { open = if (open == Dial.WB) null else Dial.WB }
                    DialButton(stringResource(R.string.pro_focus), pro.focusDiopters?.let(::formatFocus) ?: stringResource(R.string.auto), open == Dial.FOCUS, iconRotation) {
                        open = if (open == Dial.FOCUS) null else Dial.FOCUS
                    }
                    DialButton(stringResource(R.string.pro_ev), formatEv(pro.evSteps, caps?.evStep ?: 1f / 6), open == Dial.EV, iconRotation) {
                        open = if (open == Dial.EV) null else Dial.EV
                    }
                }
                }
            }
        }
        // collapsed: one pill with the live values; tap to open/close the dials
        ToggleButton(
            checked = expanded,
            onCheckedChange = {
                expanded = it
                if (!it) open = null
            },
            colors = ToggleButtonDefaults.toggleButtonColors(
                containerColor = Color.Black.copy(alpha = 0.45f),
                contentColor = Color.White,
                disabledContainerColor = Color.Black.copy(alpha = 0.3f),
                disabledContentColor = Color.White.copy(alpha = 0.4f),
                checkedContainerColor = MaterialTheme.colorScheme.secondaryContainer,
                checkedContentColor = MaterialTheme.colorScheme.onSecondaryContainer,
            ),
            contentPadding = PaddingValues(start = 14.dp, end = 10.dp),
        ) {
            Icon(Icons.Rounded.Tune, null, Modifier.size(18.dp))
            Spacer(Modifier.width(8.dp))
            Text(
                "${stringResource(R.string.pro_iso)} $isoText · $shutterText · $wbText",
                style = MaterialTheme.typography.labelLarge,
                maxLines = 1,
                softWrap = false,
            )
            Spacer(Modifier.width(4.dp))
            Icon(Icons.Rounded.ExpandLess, null, Modifier.size(20.dp).rotate(arrow))
        }
    }
}

/** Slider over discrete stops, with an "Auto" position at the far left. */
@Composable
private fun StopSlider(count: Int, index: Int?, onPick: (Int?) -> Unit) {
    Slider(
        value = (index?.plus(1) ?: 0).toFloat(),
        onValueChange = { v -> val i = v.roundToInt(); onPick(if (i == 0) null else i - 1) },
        valueRange = 0f..count.toFloat(),
        steps = (count - 1).coerceAtLeast(0),
        colors = sliderColors(),
    )
}

@Composable
private fun ResetRow(onReset: () -> Unit) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End) {
        ToggleButton(checked = false, onCheckedChange = { onReset() }) { Text(stringResource(R.string.auto)) }
    }
}

@Composable
private fun sliderColors() = SliderDefaults.colors(
    thumbColor = MaterialTheme.colorScheme.primary,
    activeTrackColor = MaterialTheme.colorScheme.primary,
    inactiveTrackColor = MaterialTheme.colorScheme.surfaceContainerHighest,
)

@Composable
private fun DialButton(label: String, value: String, checked: Boolean, rotation: Float, onClick: () -> Unit) {
    ToggleButton(
        checked = checked,
        onCheckedChange = { onClick() },
        colors = ToggleButtonDefaults.toggleButtonColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainerHighest,
            contentColor = MaterialTheme.colorScheme.onSurface,
            disabledContainerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
            disabledContentColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.4f),
            checkedContainerColor = MaterialTheme.colorScheme.primary,
            checkedContentColor = MaterialTheme.colorScheme.onPrimary,
        ),
        contentPadding = PaddingValues(2.dp),
        // square, so turning with the device never clips the text
        modifier = Modifier.size(64.dp).rotate(rotation),
    ) {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Text(
                value,
                style = MaterialTheme.typography.labelMedium,
                maxLines = 1,
                textAlign = TextAlign.Center,
                softWrap = false,
            )
            Text(label, style = MaterialTheme.typography.labelSmall, maxLines = 1, softWrap = false)
        }
    }
}

@Composable
private fun autoValue(liveValue: String): String = "${stringResource(R.string.auto_short)} $liveValue"

fun formatShutter(ns: Long): String {
    if (ns <= 0) return "-"
    val s = ns / 1e9
    return if (s >= 1.0) String.format(Locale.US, "%.0f\"", s) else "1/${(1.0 / s).roundToInt()}"
}

private fun formatFocus(d: Float): String =
    if (d < 0.05f) "∞" else String.format(Locale.US, "%.2fm", 1f / d)

private fun formatEv(steps: Int, step: Float): String {
    val ev = steps * step
    return if (ev == 0f) "±0" else String.format(Locale.US, "%+.1f", ev)
}
