package org.xpeng.camera.ui

import androidx.annotation.StringRes
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowBack
import androidx.compose.material3.ButtonGroupDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.ToggleButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.compose.rememberLauncherForActivityResult
import android.Manifest
import androidx.compose.ui.semantics.Role
import androidx.compose.foundation.selection.toggleable
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import org.xpeng.camera.BuildConfig
import org.xpeng.camera.R
import org.xpeng.camera.data.AppSettings
import org.xpeng.camera.model.VideoCodec
import org.xpeng.camera.model.VolumeKeyAction
import org.xpeng.camera.nativelib.NativeLib

@Composable
fun SettingsScreen(
    settings: AppSettings,
    onUpdate: ((AppSettings) -> AppSettings) -> Unit,
    onBack: () -> Unit,
) {
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.surface) {
        Column(Modifier.fillMaxSize()) {
            TopAppBar(
                title = { Text(stringResource(R.string.settings)) },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(Icons.AutoMirrored.Rounded.ArrowBack, stringResource(R.string.back))
                    }
                },
            )
            Column(Modifier.verticalScroll(rememberScrollState()).navigationBarsPadding()) {
                Section(R.string.section_photo)
                SwitchItem(R.string.setting_enhanced, R.string.setting_enhanced_summary, settings.enhancedProcessing) { v ->
                    onUpdate { it.copy(enhancedProcessing = v) }
                }
                SwitchItem(R.string.setting_zsl, R.string.setting_zsl_summary, settings.zeroShutterLag) { v ->
                    onUpdate { it.copy(zeroShutterLag = v) }
                }
                // HDR, ratio, timer, grid, level, QR codes, mirror, stabilization and audio: quick panel (top bar)
                Section(R.string.section_general)
                val askLocation = rememberLauncherForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) { r ->
                    if (r.values.any { it }) onUpdate { it.copy(saveLocation = true) }
                }
                SwitchItem(R.string.setting_location, R.string.setting_location_summary, settings.saveLocation) { v ->
                    if (v) {
                        askLocation.launch(arrayOf(Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION))
                    } else {
                        onUpdate { it.copy(saveLocation = false) }
                    }
                }
                SwitchItem(R.string.setting_shutter_sound, null, settings.shutterSound) { v -> onUpdate { it.copy(shutterSound = v) } }
                ChoiceItem(
                    R.string.setting_volume_keys,
                    VolumeKeyAction.entries,
                    settings.volumeKeys,
                    {
                        when (it) {
                            VolumeKeyAction.SHUTTER -> R.string.volume_shutter
                            VolumeKeyAction.ZOOM -> R.string.volume_zoom
                            VolumeKeyAction.VOLUME -> R.string.volume_volume
                        }
                    },
                ) { v -> onUpdate { it.copy(volumeKeys = v) } }

                Section(R.string.section_video)
                ChoiceItem(
                    R.string.setting_codec,
                    VideoCodec.entries,
                    settings.videoCodec,
                    { if (it == VideoCodec.HEVC) R.string.codec_hevc else R.string.codec_avc },
                ) { v -> onUpdate { it.copy(videoCodec = v) } }

                Section(R.string.section_pro)
                SwitchItem(R.string.setting_raw, R.string.setting_raw_summary, settings.saveRaw) { v -> onUpdate { it.copy(saveRaw = v) } }

                Section(R.string.section_about)
                ListItem(
                    headlineContent = { Text(stringResource(R.string.about_version, BuildConfig.VERSION_NAME)) },
                    supportingContent = { Text(NativeLib.version()) },
                )
            }
        }
    }
}

@Composable
private fun Section(@StringRes title: Int) {
    Text(
        stringResource(title),
        style = MaterialTheme.typography.titleSmall,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(start = 16.dp, top = 24.dp, bottom = 4.dp),
    )
}

@Composable
private fun SwitchItem(@StringRes title: Int, @StringRes summary: Int?, checked: Boolean, onChange: (Boolean) -> Unit) {
    // the whole row toggles (the switch alone is a small target)
    ListItem(
        headlineContent = { Text(stringResource(title)) },
        supportingContent = summary?.let { { Text(stringResource(it)) } },
        trailingContent = { Switch(checked = checked, onCheckedChange = null) },
        modifier = Modifier.toggleable(value = checked, role = Role.Switch, onValueChange = onChange),
    )
}

@Composable
private fun <T> ChoiceItem(
    @StringRes title: Int,
    options: List<T>,
    selected: T,
    label: (T) -> Int,
    onPick: (T) -> Unit,
) {
    ListItem(
        headlineContent = { Text(stringResource(title)) },
        supportingContent = {
            Row(
                Modifier.padding(top = 8.dp),
                horizontalArrangement = Arrangement.spacedBy(ButtonGroupDefaults.ConnectedSpaceBetween),
            ) {
                options.forEachIndexed { i, o ->
                    ToggleButton(
                        checked = o == selected,
                        onCheckedChange = { onPick(o) },
                        shapes = when (i) {
                            0 -> ButtonGroupDefaults.connectedLeadingButtonShapes()
                            options.lastIndex -> ButtonGroupDefaults.connectedTrailingButtonShapes()
                            else -> ButtonGroupDefaults.connectedMiddleButtonShapes()
                        },
                    ) { Text(stringResource(label(o))) }
                }
            }
        },
    )
}
