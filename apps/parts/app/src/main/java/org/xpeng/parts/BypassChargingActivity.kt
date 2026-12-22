package org.xpeng.parts

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.material3.SnackbarHostState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.platform.LocalContext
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

/** Settings > Display > High touch polling rate (tile title opens this page; switch goes to SwitchProvider). */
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
    var on by remember { mutableStateOf(TouchPolling.isOn()) }
    LifecycleResumeEffect(Unit) {
        on = TouchPolling.isOn()
        onPauseOrDispose { }
    }
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()

    SettingsPage(stringResource(R.string.touch_polling_title), onBack, snackbar) {
        item {
            MainSwitchBar(stringResource(R.string.touch_polling_switch), on) { want ->
                if (TouchPolling.set(want)) {
                    on = want
                    context.contentResolver.notifyChange(SwitchProvider.URI_TOUCH_POLLING, null)
                } else scope.launch {
                    snackbar.currentSnackbarData?.dismiss()
                    snackbar.showSnackbar(context.getString(R.string.touch_polling_apply_failed))
                }
            }
        }
        item {
            Preference(
                title = stringResource(R.string.touch_polling_how),
                summary = stringResource(R.string.touch_polling_how_desc),
                pos = Pos.SINGLE,
            )
        }
        item { Footer(stringResource(R.string.touch_polling_footer)) }
    }
}
