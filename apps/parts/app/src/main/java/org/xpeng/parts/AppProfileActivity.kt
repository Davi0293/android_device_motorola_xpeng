package org.xpeng.parts

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource

/** One app's thermal profile: the default or one of the four. */
class AppProfileActivity : ComponentActivity() {
    companion object {
        const val EXTRA_PACKAGE = "org.xpeng.parts.PACKAGE"
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        val pkg = intent.getStringExtra(EXTRA_PACKAGE)
        val label = pkg?.let {
            runCatching { packageManager.getApplicationInfo(it, 0).loadLabel(packageManager).toString() }.getOrNull()
        }
        if (pkg == null || label == null) {
            finish()
            return
        }
        setContent { XpengTheme { AppProfileScreen(pkg, label, onBack = { finish() }) } }
    }
}

@Composable
fun AppProfileScreen(pkg: String, label: String, onBack: () -> Unit) {
    val context = LocalContext.current
    var chosen by remember { mutableStateOf(AppProfiles.get(context, pkg)) }
    val default = remember { ThermalProfiles.default() }
    val options: List<ThermalProfile?> = listOf(null) + ThermalProfile.entries

    SettingsPage(stringResource(R.string.thermal_title), onBack) {
        item { AppHeader(pkg, label) }
        itemsIndexed(options, key = { _, p -> p?.id ?: "default" }) { index, profile ->
            RadioPreference(
                title = if (profile == null) stringResource(R.string.app_default_option) else stringResource(profile.title),
                summary = if (profile == null) stringResource(R.string.app_default_option_desc, stringResource(default.title))
                else stringResource(profile.description),
                selected = chosen == profile,
                pos = Pos.of(index, options.size),
            ) {
                if (chosen == profile) return@RadioPreference
                chosen = profile
                AppProfiles.set(context, pkg, profile)
            }
        }
        item { Footer(stringResource(R.string.app_footer)) }
    }
}

/** One app's touch polling rate: follow the default or set a custom Hz cap. */
class TouchAppRateActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        val pkg = intent.getStringExtra(AppProfileActivity.EXTRA_PACKAGE)
        val label = pkg?.let {
            runCatching { packageManager.getApplicationInfo(it, 0).loadLabel(packageManager).toString() }.getOrNull()
        }
        if (pkg == null || label == null) {
            finish()
            return
        }
        setContent { XpengTheme { TouchAppRateScreen(pkg, label, onBack = { finish() }) } }
    }
}

@Composable
fun TouchAppRateScreen(pkg: String, label: String, onBack: () -> Unit) {
    val context = LocalContext.current
    val defaultHz = remember { TouchPolling.defaultHz() }
    val initialCustom = remember { TouchAppRates.get(context, pkg) }
    var useCustom by remember { mutableStateOf(initialCustom != null) }
    var sliderIdx by remember {
        mutableIntStateOf(
            TouchPolling.indexOf(initialCustom ?: if (defaultHz == TouchPolling.RATES.last()) 0 else TouchPolling.RATES.last()),
        )
    }
    val chosenHz = TouchPolling.RATES[sliderIdx]

    SettingsPage(stringResource(R.string.touch_polling_title), onBack) {
        item { AppHeader(pkg, label) }
        item {
            SwitchPreference(
                title = stringResource(R.string.touch_app_custom_toggle),
                summary = if (useCustom) TouchPolling.label(context, chosenHz)
                else stringResource(R.string.touch_app_default_desc, TouchPolling.shortLabel(context, defaultHz)),
                checked = useCustom,
                pos = if (useCustom) Pos.FIRST else Pos.SINGLE,
                onCheckedChange = { custom ->
                    useCustom = custom
                    TouchAppRates.set(context, pkg, if (custom) TouchPolling.RATES[sliderIdx] else null)
                },
            )
        }
        if (useCustom) {
            item {
                SliderPreference(
                    title = stringResource(R.string.touch_polling_slider_title),
                    valueLabel = TouchPolling.label(context, chosenHz),
                    summary = TouchPolling.description(context, chosenHz),
                    minLabel = stringResource(R.string.touch_polling_default),
                    maxLabel = stringResource(R.string.touch_polling_hz, TouchPolling.RATES.last()),
                    index = sliderIdx,
                    count = TouchPolling.RATES.size,
                    pos = Pos.LAST,
                    onIndexChange = { sliderIdx = it },
                    onIndexChangeFinished = {
                        TouchAppRates.set(context, pkg, TouchPolling.RATES[sliderIdx])
                    },
                )
            }
        }
        item { Footer(stringResource(R.string.touch_app_footer)) }
    }
}

/** One app's display refresh rate: follow the system setting or set a custom peak Hz (+ optional VRR lock). */
class RefreshAppRateActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        val pkg = intent.getStringExtra(AppProfileActivity.EXTRA_PACKAGE)
        val label = pkg?.let {
            runCatching { packageManager.getApplicationInfo(it, 0).loadLabel(packageManager).toString() }.getOrNull()
        }
        if (pkg == null || label == null) {
            finish()
            return
        }
        setContent { XpengTheme { RefreshAppRateScreen(pkg, label, onBack = { finish() }) } }
    }
}

@Composable
fun RefreshAppRateScreen(pkg: String, label: String, onBack: () -> Unit) {
    val context = LocalContext.current
    val supported = remember { RefreshRates.supportedRates(context) }
    val globalLabel = remember { RefreshRates.currentGlobalLabel(context) }
    var chosen by remember { mutableStateOf(AppRefreshRates.get(context, pkg)) }
    val options: List<Int?> = listOf(null) + supported

    SettingsPage(stringResource(R.string.refresh_apps_title), onBack) {
        item { AppHeader(pkg, label) }
        itemsIndexed(options, key = { _, hz -> hz?.toString() ?: "default" }) { index, hz ->
            RadioPreference(
                title = if (hz == null) stringResource(R.string.app_default_option)
                else stringResource(R.string.touch_polling_hz, hz),
                summary = if (hz == null) stringResource(R.string.refresh_app_default_desc, globalLabel) else null,
                selected = chosen?.hz == hz,
                pos = Pos.of(index, options.size),
            ) {
                if (chosen?.hz == hz) return@RadioPreference
                val next = hz?.let {
                    RefreshRateRule(it, locked = (chosen?.locked == true) && it > RefreshRates.MIN_SUPPORTED_HZ)
                }
                chosen = next
                AppRefreshRates.set(context, pkg, next)
            }
        }
        val activeRule = chosen
        if (activeRule != null && activeRule.hz > RefreshRates.MIN_SUPPORTED_HZ) {
            item { CategoryTitle(stringResource(R.string.refresh_app_category_behavior)) }
            item {
                SwitchPreference(
                    title = stringResource(R.string.refresh_app_lock_title),
                    summary = stringResource(R.string.refresh_app_lock_desc, activeRule.hz),
                    checked = activeRule.locked,
                    pos = Pos.SINGLE,
                    onCheckedChange = { locked ->
                        val next = activeRule.copy(locked = locked)
                        chosen = next
                        AppRefreshRates.set(context, pkg, next)
                    },
                )
            }
        }
        item { Footer(stringResource(R.string.refresh_app_footer)) }
    }
}
