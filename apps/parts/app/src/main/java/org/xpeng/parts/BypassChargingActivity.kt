package org.xpeng.parts

import android.content.Intent
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.material3.SnackbarHostState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.lifecycle.compose.LifecycleResumeEffect
import kotlinx.coroutines.launch

/** Settings > Battery > Bypass charging (the tile's title opens this page; its switch goes to SwitchProvider). */
class BypassChargingActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent { XpengTheme { BypassScreen(onBack = { finish() }) } }
    }
}

@Composable
fun BypassScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    var on by remember { mutableStateOf(BypassCharging.isOn()) }
    LifecycleResumeEffect(Unit) {
        on = BypassCharging.isOn()
        onPauseOrDispose { }
    }
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()

    SettingsPage(stringResource(R.string.bypass_title), onBack, snackbar) {
        item {
            MainSwitchBar(stringResource(R.string.bypass_switch), on) { want ->
                if (BypassCharging.set(want)) {
                    on = want
                    context.contentResolver.notifyChange(SwitchProvider.URI, null)
                } else scope.launch {
                    snackbar.currentSnackbarData?.dismiss()
                    snackbar.showSnackbar(context.getString(R.string.apply_failed))
                }
            }
        }
        item {
            Preference(
                title = stringResource(R.string.bypass_how),
                summary = stringResource(R.string.bypass_how_desc),
                pos = Pos.FIRST,
            )
        }
        item {
            Preference(
                title = stringResource(R.string.bypass_floor, BypassCharging.FLOOR_PERCENT),
                summary = stringResource(R.string.bypass_floor_desc, BypassCharging.FLOOR_PERCENT, BypassCharging.REFILL_PERCENT),
                pos = Pos.LAST,
            )
        }
        item { Footer(stringResource(R.string.bypass_intro) + "\n\n" + stringResource(R.string.bypass_footer)) }
    }
}

/** Settings > Display > Touch polling rate (default Hz slider + per-app overrides). */
class TouchPollingActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent { XpengTheme { TouchPollingScreen(onBack = { finish() }) } }
    }
}

@Composable
fun TouchPollingScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    var committedIdx by remember { mutableIntStateOf(TouchPolling.indexOf(TouchPolling.defaultHz())) }
    var sliderIdx by remember { mutableIntStateOf(committedIdx) }
    var appCount by remember { mutableIntStateOf(0) }
    LifecycleResumeEffect(Unit) {
        committedIdx = TouchPolling.indexOf(TouchPolling.defaultHz())
        sliderIdx = committedIdx
        appCount = TouchAppRates.all(context).size
        onPauseOrDispose { }
    }
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()
    val shownHz = TouchPolling.RATES[sliderIdx]

    SettingsPage(stringResource(R.string.touch_polling_title), onBack, snackbar) {
        item { CategoryTitle(stringResource(R.string.touch_polling_category_default), first = true) }
        item {
            SliderPreference(
                title = stringResource(R.string.touch_polling_slider_title),
                valueLabel = TouchPolling.label(context, shownHz),
                summary = TouchPolling.description(context, shownHz),
                minLabel = stringResource(R.string.touch_polling_default),
                maxLabel = stringResource(R.string.touch_polling_hz, TouchPolling.RATES.last()),
                index = sliderIdx,
                count = TouchPolling.RATES.size,
                pos = Pos.SINGLE,
                onIndexChange = { sliderIdx = it },
                onIndexChangeFinished = {
                    val want = TouchPolling.RATES[sliderIdx]
                    if (TouchPolling.setDefault(want)) {
                        committedIdx = sliderIdx
                    } else {
                        sliderIdx = committedIdx
                        scope.launch {
                            snackbar.currentSnackbarData?.dismiss()
                            snackbar.showSnackbar(context.getString(R.string.touch_polling_apply_failed))
                        }
                    }
                },
            )
        }
        item { CategoryTitle(stringResource(R.string.touch_polling_category_apps)) }
        item {
            Preference(
                title = stringResource(R.string.touch_apps_title),
                summary = if (appCount == 0) stringResource(R.string.touch_apps_entry_none)
                else pluralStringResource(R.plurals.touch_apps_entry_count, appCount, appCount),
                pos = Pos.SINGLE,
                onClick = { context.startActivity(Intent(context, TouchAppListActivity::class.java)) },
            )
        }
        item { Footer(stringResource(R.string.touch_polling_footer)) }
    }
}
