package org.xpeng.camera.ui.components

import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Close
import androidx.compose.material.icons.rounded.KeyboardArrowDown
import androidx.compose.material.icons.rounded.FlashAuto
import androidx.compose.material.icons.rounded.FlashOff
import androidx.compose.material.icons.rounded.FlashOn
import androidx.compose.material.icons.rounded.FlashlightOn
import androidx.compose.material.icons.rounded.LightMode
import androidx.compose.material.icons.rounded.Settings
import androidx.compose.material.icons.rounded.Timer10
import androidx.compose.material.icons.rounded.Timer3
import androidx.compose.material.icons.rounded.TimerOff
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.material3.ButtonGroupDefaults
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.ToggleButton
import androidx.compose.material3.ToggleButtonDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import org.xpeng.camera.R
import org.xpeng.camera.model.AspectRatio
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.model.Facing
import org.xpeng.camera.model.FlashMode
import org.xpeng.camera.model.TimerMode
import org.xpeng.camera.ui.UiState
import org.xpeng.camera.ui.theme.LocalChrome

private enum class TopContent { MAIN, ASPECT, RECORDING }

/** Height of the top bar; the viewfinder always starts below it, so nothing here ever covers the image. */
val TopBarHeight = 64.dp

/**
 * Top bar: at most four icons around the middle button, which opens the quick panel ([QuickPanel]: HDR, MP, RAW,
 * video quality, grid, level...). Photo modes: flash and timer, then ratio and settings; video modes: flash and
 * settings. One animated slot shows the main row, the ratio options (replacing the row, with a close button,
 * instead of dropping down over the viewfinder) or, while recording, the timer.
 */
@Composable
fun TopBar(
    state: UiState,
    iconRotation: Float,
    quickOpen: Boolean,
    onQuick: () -> Unit,
    onFlash: () -> Unit,
    onTimer: () -> Unit,
    onAspect: (AspectRatio) -> Unit,
    onSettings: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var panel by remember { mutableStateOf(TopContent.MAIN) }
    LaunchedEffect(state.mode, state.facing) { panel = TopContent.MAIN }
    val content = when {
        state.recording -> TopContent.RECORDING
        state.busy -> TopContent.MAIN
        else -> panel
    }
    val spatial = MaterialTheme.motionScheme.fastSpatialSpec<androidx.compose.ui.unit.IntOffset>()
    val effects = MaterialTheme.motionScheme.fastEffectsSpec<Float>()

    AnimatedContent(
        targetState = content,
        transitionSpec = {
            (fadeIn(effects) + slideInVertically(spatial) { -it / 2 }) togetherWith
                (fadeOut(effects) + slideOutVertically(spatial) { it / 2 })
        },
        contentAlignment = Alignment.Center,
        modifier = modifier.fillMaxWidth().height(TopBarHeight),
        label = "topBar",
    ) { c ->
        Box(Modifier.fillMaxSize().padding(horizontal = 8.dp), contentAlignment = Alignment.Center) {
            when (c) {
                TopContent.MAIN -> MainRow(state, iconRotation, quickOpen, onQuick, onFlash, onTimer, onSettings) {
                    panel = TopContent.ASPECT
                }
                TopContent.RECORDING -> RecordingRow(state, iconRotation, onFlash)
                TopContent.ASPECT -> AspectRow(
                    state = state,
                    onClose = { panel = TopContent.MAIN },
                    onAspect = { onAspect(it); panel = TopContent.MAIN },
                )
            }
        }
    }
}

@Composable
private fun MainRow(
    state: UiState,
    rotation: Float,
    quickOpen: Boolean,
    onQuick: () -> Unit,
    onFlash: () -> Unit,
    onTimer: () -> Unit,
    onSettings: () -> Unit,
    openAspect: () -> Unit,
) {
    val mode = state.mode
    val set = state.settings
    // each side keeps two slots, so the icons stay put when one of them is not there (Night)
    val slot = Modifier.size(52.dp)
    Box(Modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
        Row(Modifier.align(Alignment.CenterStart), verticalAlignment = Alignment.CenterVertically) {
            Box(slot, contentAlignment = Alignment.Center) {
                // Portrait on the back needs the burst, which the LED does not light; the screen does
                if (mode != CameraMode.NIGHT && (mode != CameraMode.PORTRAIT || state.facing == Facing.FRONT)) {
                    FlashButton(state, rotation, onFlash)
                }
            }
            if (!mode.isVideo) {
                val timerIcon = when (set.timer) {
                    TimerMode.OFF -> Icons.Rounded.TimerOff
                    TimerMode.THREE -> Icons.Rounded.Timer3
                    TimerMode.TEN -> Icons.Rounded.Timer10
                }
                BarIcon(timerIcon, stringResource(R.string.cd_timer), rotation, onTimer)
            }
        }
        QuickButton(quickOpen, onQuick)
        Row(Modifier.align(Alignment.CenterEnd), verticalAlignment = Alignment.CenterVertically) {
            if (!mode.isVideo) {
                val landscape = state.deviceOrientation % 180 == 90
                BarChip(aspectLabel(set.aspect, stringResource(R.string.aspect_full), landscape), null, rotation, openAspect)
            }
            BarIcon(Icons.Rounded.Settings, stringResource(R.string.cd_settings), rotation, onSettings)
        }
    }
}

/** Middle of the bar: opens the quick panel; the chevron turns over while it is open. */
@Composable
private fun QuickButton(open: Boolean, onClick: () -> Unit) {
    val turn by animateFloatAsState(if (open) 180f else 0f, MaterialTheme.motionScheme.fastSpatialSpec(), label = "quickTurn")
    FilledTonalIconButton(
        onClick = onClick,
        colors = IconButtonDefaults.filledTonalIconButtonColors(
            containerColor = if (open) MaterialTheme.colorScheme.primary else LocalChrome.current.ink.copy(alpha = 0.14f),
            contentColor = if (open) MaterialTheme.colorScheme.onPrimary else LocalChrome.current.ink,
        ),
        modifier = Modifier.size(width = 56.dp, height = 36.dp),
    ) {
        Icon(Icons.Rounded.KeyboardArrowDown, stringResource(R.string.cd_quick), Modifier.rotate(turn))
    }
}

@Composable
private fun RecordingRow(state: UiState, rotation: Float, onFlash: () -> Unit) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(16.dp)) {
        if (state.mode == CameraMode.VIDEO) FlashButton(state, rotation, onFlash)
        RecordingChip(state.recordingStartedAt)
    }
}

@Composable
private fun FlashButton(state: UiState, rotation: Float, onFlash: () -> Unit) {
    val video = state.mode.isVideo
    val icon: ImageVector = when (state.flash) {
        FlashMode.OFF -> Icons.Rounded.FlashOff
        FlashMode.AUTO -> if (video) Icons.Rounded.FlashOff else Icons.Rounded.FlashAuto
        FlashMode.ON -> if (video) Icons.Rounded.FlashOff else Icons.Rounded.FlashOn
        FlashMode.TORCH -> if (state.facing == Facing.FRONT) Icons.Rounded.LightMode else Icons.Rounded.FlashlightOn
    }
    BarIcon(icon, stringResource(R.string.cd_flash), rotation, onFlash)
}

@Composable
private fun AspectRow(state: UiState, onClose: () -> Unit, onAspect: (AspectRatio) -> Unit) {
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        IconButton(onClick = onClose, colors = IconButtonDefaults.iconButtonColors(contentColor = LocalChrome.current.ink)) {
            Icon(Icons.Rounded.Close, stringResource(R.string.back))
        }
        val full = stringResource(R.string.aspect_full)
        val landscape = state.deviceOrientation % 180 == 90
        OptionGroup(AspectRatio.entries, state.settings.aspect, { aspectLabel(it, full, landscape) }, { null }, onAspect)
    }
}

/** Ratio as the picture is held: 3:4 and 9:16 upright, 4:3 and 16:9 sideways. */
internal fun aspectLabel(a: AspectRatio, full: String, landscape: Boolean): String = when (a) {
    AspectRatio.RATIO_1_1 -> "1:1"
    AspectRatio.RATIO_4_3 -> if (landscape) "4:3" else "3:4"
    AspectRatio.RATIO_16_9 -> if (landscape) "16:9" else "9:16"
    AspectRatio.FULL -> full
}

@Composable
private fun BarIcon(icon: ImageVector, description: String, rotation: Float, onClick: () -> Unit) {
    IconButton(
        onClick = onClick,
        colors = IconButtonDefaults.iconButtonColors(contentColor = LocalChrome.current.ink),
        modifier = Modifier.size(52.dp).rotate(rotation),
    ) {
        Icon(icon, description)
    }
}

/** Plain stacked-text button ("108 / MP", "4K / 30"), styled like the icon buttons: no backdrop. */
@Composable
private fun BarChip(top: String, bottom: String?, rotation: Float, onClick: () -> Unit) {
    IconButton(
        onClick = onClick,
        colors = IconButtonDefaults.iconButtonColors(contentColor = LocalChrome.current.ink),
        modifier = Modifier.size(52.dp).rotate(rotation),
    ) {
        StackedLabel(top, bottom)
    }
}

@Composable
internal fun StackedLabel(top: String, bottom: String?) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Text(top, style = MaterialTheme.typography.labelLarge, fontWeight = FontWeight.SemiBold, maxLines = 1, softWrap = false)
        bottom?.let { Text(it, style = MaterialTheme.typography.labelSmall, maxLines = 1, softWrap = false) }
    }
}

@Composable
internal fun <T> OptionGroup(
    options: List<T>,
    selected: T,
    top: (T) -> String,
    bottom: (T) -> String?,
    onPick: (T) -> Unit,
) {
    Row(horizontalArrangement = Arrangement.spacedBy(ButtonGroupDefaults.ConnectedSpaceBetween)) {
        options.forEachIndexed { i, o ->
            val shapes = when {
                options.size == 1 -> ToggleButtonDefaults.shapesFor(48.dp)
                i == 0 -> ButtonGroupDefaults.connectedLeadingButtonShapes()
                i == options.lastIndex -> ButtonGroupDefaults.connectedTrailingButtonShapes()
                else -> ButtonGroupDefaults.connectedMiddleButtonShapes()
            }
            ToggleButton(
                checked = o == selected,
                onCheckedChange = { onPick(o) },
                shapes = shapes,
                colors = ToggleButtonDefaults.toggleButtonColors(
                    containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
                    contentColor = MaterialTheme.colorScheme.onSurface,
                    disabledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                    disabledContentColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.4f),
                    checkedContainerColor = MaterialTheme.colorScheme.primary,
                    checkedContentColor = MaterialTheme.colorScheme.onPrimary,
                ),
                contentPadding = PaddingValues(horizontal = 10.dp),
                modifier = Modifier.height(48.dp),
            ) {
                StackedLabel(top(o), bottom(o))
            }
        }
    }
}
