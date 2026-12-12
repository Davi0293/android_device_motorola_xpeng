package org.xpeng.parts

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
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
