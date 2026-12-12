package org.xpeng.parts

import android.content.Intent
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.lazy.itemsIndexed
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

/** Settings > Battery > Thermal profile (injected tile, see AndroidManifest.xml). */
class ThermalProfileActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent { XpengTheme { ThermalScreen(onBack = { finish() }) } }
    }
}

@Composable
fun ThermalScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    var current by remember { mutableStateOf(ThermalProfiles.default()) }
    var appCount by remember { mutableIntStateOf(0) }
    // the values can change elsewhere (adb, the app pages): re-read whenever the screen comes back
    LifecycleResumeEffect(Unit) {
        current = ThermalProfiles.default()
        appCount = AppProfiles.all(context).size
        onPauseOrDispose { }
    }
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()
    val profiles = ThermalProfile.entries

    SettingsPage(stringResource(R.string.thermal_title), onBack, snackbar) {
        item { CategoryTitle(stringResource(R.string.thermal_category_default), first = true) }
        itemsIndexed(profiles, key = { _, p -> p.id }) { index, profile ->
            RadioPreference(
                title = stringResource(profile.title),
                summary = stringResource(profile.description),
                selected = profile == current,
                pos = Pos.of(index, profiles.size),
            ) {
                if (profile == current) return@RadioPreference
                if (ThermalProfiles.setDefault(profile)) current = profile
                else scope.launch {
                    snackbar.currentSnackbarData?.dismiss()
                    snackbar.showSnackbar(context.getString(R.string.apply_failed))
                }
            }
        }
        item { CategoryTitle(stringResource(R.string.thermal_category_apps)) }
        item {
            Preference(
                title = stringResource(R.string.apps_title),
                summary = if (appCount == 0) stringResource(R.string.apps_entry_none)
                else pluralStringResource(R.plurals.apps_entry_count, appCount, appCount),
                pos = Pos.SINGLE,
                onClick = { context.startActivity(Intent(context, AppListActivity::class.java)) },
            )
        }
        item { Footer(stringResource(R.string.thermal_footer)) }
    }
}
