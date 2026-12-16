package org.xpeng.camera.ui.components

import androidx.annotation.StringRes
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.BlurOn
import androidx.compose.material.icons.rounded.FlashlightOn
import androidx.compose.material.icons.rounded.Flip
import androidx.compose.material.icons.rounded.Grid3x3
import androidx.compose.material.icons.rounded.HorizontalRule
import androidx.compose.material.icons.rounded.Mic
import androidx.compose.material.icons.rounded.QrCodeScanner
import androidx.compose.material.icons.rounded.RawOn
import androidx.compose.material.icons.rounded.VideoStable
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.ToggleButton
import androidx.compose.material3.ToggleButtonDefaults
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import org.xpeng.camera.R
import org.xpeng.camera.data.AppSettings
import org.xpeng.camera.model.AspectRatio
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.model.Facing
import org.xpeng.camera.model.FlashMode
import org.xpeng.camera.model.HdrMode
import org.xpeng.camera.model.PhotoResolution
import org.xpeng.camera.model.SlowMotionProfile
import org.xpeng.camera.model.TIMELAPSE_SPEEDS
import org.xpeng.camera.model.VideoProfile
import org.xpeng.camera.ui.UiState
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Quick panel: drops from under the top bar's middle button, over the top of the viewfinder. Holds the capture
 * options that are not in the bar, for the current mode: HDR and MP (photo), quality (video, slow motion,
 * timelapse) as choices, the torch strength where the flash button gives the torch, then toggles (RAW, grid, level, QR codes, mirror, stabilization, audio). Processing and
 * device-wide options stay in Settings. A tap anywhere outside closes it.
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun QuickPanel(
    visible: Boolean,
    state: UiState,
    top: Dp,
    onDismiss: () -> Unit,
    onUpdate: ((AppSettings) -> AppSettings) -> Unit,
    onPhotoResolution: (PhotoResolution) -> Unit,
    onVideoProfile: (VideoProfile) -> Unit,
    onSlowMotion: (SlowMotionProfile) -> Unit,
    onTimelapse: (Int) -> Unit,
    onTorchStrength: (Int) -> Unit,
) {
    if (visible) {
        Box(Modifier.fillMaxSize().pointerInput(Unit) { detectTapGestures { onDismiss() } })
    }
    val spatial = MaterialTheme.motionScheme.fastSpatialSpec<androidx.compose.ui.unit.IntSize>()
    val effects = MaterialTheme.motionScheme.fastEffectsSpec<Float>()
    AnimatedVisibility(
        visible = visible,
        enter = fadeIn(effects) + expandVertically(spatial, expandFrom = Alignment.Top),
        exit = fadeOut(effects) + shrinkVertically(spatial, shrinkTowards = Alignment.Top),
        modifier = Modifier.padding(top = top + 4.dp).padding(horizontal = 12.dp).fillMaxWidth(),
    ) {
        Surface(
            shape = RoundedCornerShape(28.dp),
            color = MaterialTheme.colorScheme.surfaceContainer.copy(alpha = 0.95f),
            // taps on the panel's background stay on the panel
            modifier = Modifier.fillMaxWidth().pointerInput(Unit) { detectTapGestures { } },
        ) {
            PanelContent(state, onUpdate, onPhotoResolution, onVideoProfile, onSlowMotion, onTimelapse, onTorchStrength)
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PanelContent(
    state: UiState,
    onUpdate: ((AppSettings) -> AppSettings) -> Unit,
    onPhotoResolution: (PhotoResolution) -> Unit,
    onVideoProfile: (VideoProfile) -> Unit,
    onSlowMotion: (SlowMotionProfile) -> Unit,
    onTimelapse: (Int) -> Unit,
    onTorchStrength: (Int) -> Unit,
) {
    val mode = state.mode
    val set = state.settings
    val front = state.facing == Facing.FRONT
    Column(Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
        if (mode == CameraMode.PHOTO || mode == CameraMode.PORTRAIT) {
            val auto = stringResource(R.string.opt_auto)
            val off = stringResource(R.string.opt_off)
            val on = stringResource(R.string.opt_on)
            ChoiceRow(R.string.quick_hdr) {
                OptionGroup(
                    HdrMode.entries, set.hdr,
                    {
                        when (it) {
                            HdrMode.AUTO -> auto
                            HdrMode.OFF -> off
                            HdrMode.ON -> on
                        }
                    },
                    { null },
                ) { v -> onUpdate { it.copy(hdr = v) } }
            }
        }
        // 1:1 is cut from a 12 MP frame: no choice there
        if (mode == CameraMode.PHOTO && set.aspect != AspectRatio.RATIO_1_1) {
            ChoiceRow(R.string.quick_resolution) {
                OptionGroup(PhotoResolution.entries, set.photoResolution, { it.label(front) }, { "MP" }, onPhotoResolution)
            }
        }
        // quality: the chips say what they are
        when (mode) {
            CameraMode.VIDEO -> Centered {
                OptionGroup(
                    VideoProfile.ALL.filter { !front || it.height <= 2160 }, set.videoProfile,
                    { it.label }, { it.fps.toString() }, onVideoProfile,
                )
            }
            CameraMode.SLOW_MOTION -> Centered {
                OptionGroup(SlowMotionProfile.ALL, set.slowMotion, { it.fps.toString() }, { "${it.height}p" }, onSlowMotion)
            }
            CameraMode.TIMELAPSE -> Centered {
                OptionGroup(TIMELAPSE_SPEEDS, set.timelapseSpeed, { "${it}x" }, { null }, onTimelapse)
            }
            else -> Unit
        }
        if (mode == CameraMode.PORTRAIT) {
            BlurRow(set.portraitBlur) { v -> onUpdate { it.copy(portraitBlur = v) } }
        }
        // torch strength: where the flash button gives the torch (video modes, or a photo mode set to torch)
        val levels = state.torchLevels
        if (levels != null && !front && (mode.isVideo || (mode != CameraMode.NIGHT && set.flash == FlashMode.TORCH))) {
            TorchRow(levels, set.cameraTorch, onTorchStrength)
        }
        FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            if (mode == CameraMode.PRO) {
                Toggle(Icons.Rounded.RawOn, R.string.quick_raw, set.saveRaw) { v -> onUpdate { it.copy(saveRaw = v) } }
            }
            Toggle(Icons.Rounded.Grid3x3, R.string.quick_grid, set.gridLines) { v -> onUpdate { it.copy(gridLines = v) } }
            Toggle(Icons.Rounded.HorizontalRule, R.string.quick_level, set.level) { v -> onUpdate { it.copy(level = v) } }
            if (mode == CameraMode.PHOTO) {
                Toggle(Icons.Rounded.QrCodeScanner, R.string.quick_codes, set.scanCodes) { v -> onUpdate { it.copy(scanCodes = v) } }
            }
            if (front && !mode.isVideo) {
                Toggle(Icons.Rounded.Flip, R.string.quick_mirror, set.mirrorSelfies) { v -> onUpdate { it.copy(mirrorSelfies = v) } }
            }
            if (mode == CameraMode.VIDEO) {
                Toggle(Icons.Rounded.VideoStable, R.string.quick_stabilization, set.stabilization) { v ->
                    onUpdate { it.copy(stabilization = v) }
                }
            }
            if (mode == CameraMode.VIDEO || mode == CameraMode.SLOW_MOTION) {
                Toggle(Icons.Rounded.Mic, R.string.quick_audio, set.recordAudio) { v -> onUpdate { it.copy(recordAudio = v) } }
            }
        }
    }
}

/** Camera torch strength slider (the levels org.xpeng.parts offers; slow motion has its own), the percent after it. */
@Composable
private fun TorchRow(levels: List<Int>, percent: Int, onChange: (Int) -> Unit) {
    val index = levels.indices.minBy { abs(levels[it] - percent) }
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Icon(
            Icons.Rounded.FlashlightOn, contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant, modifier = Modifier.size(20.dp),
        )
        Spacer(Modifier.width(8.dp))
        Text(
            stringResource(R.string.quick_torch),
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
        Spacer(Modifier.width(12.dp))
        Slider(
            value = index.toFloat(),
            onValueChange = { v ->
                val i = v.roundToInt().coerceIn(levels.indices)
                if (i != index) onChange(levels[i])
            },
            valueRange = 0f..(levels.size - 1).toFloat(),
            steps = (levels.size - 2).coerceAtLeast(0),
            modifier = Modifier.weight(1f),
        )
        Spacer(Modifier.width(8.dp))
        Text(
            "${levels[index]}%",
            style = MaterialTheme.typography.labelLarge,
            // the panel is not a Surface: without a colour this falls back to LocalContentColor's black
            color = MaterialTheme.colorScheme.onSurface,
            textAlign = TextAlign.End,
            modifier = Modifier.width(44.dp),
        )
    }
}

/** Portrait background blur, 10 % steps (applied to the picture after the shot), the percent after it. */
@Composable
private fun BlurRow(percent: Int, onChange: (Int) -> Unit) {
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Icon(
            Icons.Rounded.BlurOn, contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant, modifier = Modifier.size(20.dp),
        )
        Spacer(Modifier.width(8.dp))
        Text(
            stringResource(R.string.quick_blur),
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
        )
        Spacer(Modifier.width(12.dp))
        Slider(
            value = percent / 10f,
            onValueChange = { v ->
                val p = (v.roundToInt() * 10).coerceIn(10, 100)
                if (p != percent) onChange(p)
            },
            valueRange = 1f..10f,
            steps = 8,
            modifier = Modifier.weight(1f),
        )
        Spacer(Modifier.width(8.dp))
        Text(
            "$percent%",
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurface,
            textAlign = TextAlign.End,
            modifier = Modifier.width(44.dp),
        )
    }
}

@Composable
private fun Centered(content: @Composable () -> Unit) {
    Box(Modifier.fillMaxWidth(), contentAlignment = Alignment.Center) { content() }
}

@Composable
private fun ChoiceRow(@StringRes label: Int, group: @Composable () -> Unit) {
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Text(
            stringResource(label),
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            modifier = Modifier.weight(1f),
        )
        Spacer(Modifier.width(8.dp))
        group()
    }
}

@Composable
private fun Toggle(icon: ImageVector, @StringRes label: Int, checked: Boolean, onChange: (Boolean) -> Unit) {
    ToggleButton(
        checked = checked,
        onCheckedChange = onChange,
        colors = ToggleButtonDefaults.toggleButtonColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
            contentColor = MaterialTheme.colorScheme.onSurface,
            checkedContainerColor = MaterialTheme.colorScheme.primary,
            checkedContentColor = MaterialTheme.colorScheme.onPrimary,
        ),
        contentPadding = PaddingValues(start = 12.dp, end = 16.dp),
        modifier = Modifier.height(44.dp),
    ) {
        Icon(icon, null, Modifier.size(20.dp))
        Spacer(Modifier.width(8.dp))
        Text(stringResource(label), style = MaterialTheme.typography.labelLarge, maxLines = 1)
    }
}
