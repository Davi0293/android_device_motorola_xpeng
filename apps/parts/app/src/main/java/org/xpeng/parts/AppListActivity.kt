package org.xpeng.parts

import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.material3.LoadingIndicator
import androidx.compose.material3.ExperimentalMaterial3ExpressiveApi
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.foundation.layout.Box
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.LifecycleResumeEffect
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.text.Collator

/** Thermal profile > App profiles: the launchable apps, the ones with their own profile first. */
class AppListActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent { XpengTheme { AppListScreen(onBack = { finish() }) } }
    }
}

data class AppEntry(val pkg: String, val label: String)

/** apps with a launcher icon (visible through the manifest's <queries>), by name, this app left out */
private fun loadApps(ctx: Context): List<AppEntry> {
    val pm = ctx.packageManager
    val launcher = Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
    val collator = Collator.getInstance()
    return pm.queryIntentActivities(launcher, PackageManager.ResolveInfoFlags.of(0))
        .map { it.activityInfo.applicationInfo }
        .distinctBy { it.packageName }
        .filter { it.packageName != ctx.packageName }
        .map { AppEntry(it.packageName, it.loadLabel(pm).toString()) }
        .sortedWith(compareBy(collator) { it.label })
}

@OptIn(ExperimentalMaterial3ExpressiveApi::class)
@Composable
fun AppListScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val apps by produceState<List<AppEntry>?>(null) { value = withContext(Dispatchers.IO) { loadApps(context) } }
    var assigned by remember { mutableStateOf(AppProfiles.all(context)) }
    var default by remember { mutableStateOf(ThermalProfiles.default()) }
    LifecycleResumeEffect(Unit) {
        assigned = AppProfiles.all(context)
        default = ThermalProfiles.default()
        onPauseOrDispose { }
    }
    var query by rememberSaveable { mutableStateOf("") }
    val open = { app: AppEntry ->
        context.startActivity(Intent(context, AppProfileActivity::class.java).putExtra(AppProfileActivity.EXTRA_PACKAGE, app.pkg))
    }

    SettingsPage(stringResource(R.string.apps_title), onBack) {
        item { SearchField(query, { query = it }, stringResource(R.string.apps_search)) }
        val list = apps
        if (list == null) {
            item {
                Box(Modifier.fillMaxWidth().padding(top = 48.dp), contentAlignment = Alignment.Center) { LoadingIndicator() }
            }
            return@SettingsPage
        }
        val q = query.trim()
        val shown = if (q.isEmpty()) list else list.filter { it.label.contains(q, ignoreCase = true) || it.pkg.contains(q, ignoreCase = true) }
        val custom = shown.filter { it.pkg in assigned }
        val others = shown.filter { it.pkg !in assigned }
        if (custom.isNotEmpty()) {
            item { CategoryTitle(stringResource(R.string.apps_category_custom), first = true) }
            appItems(custom, assigned, default, open)
        }
        if (others.isNotEmpty()) {
            item { CategoryTitle(stringResource(R.string.apps_category_all), first = custom.isEmpty()) }
            appItems(others, assigned, default, open)
        }
        if (shown.isEmpty()) {
            item {
                Text(
                    stringResource(R.string.apps_none_found),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 24.dp),
                )
            }
        }
    }
}

private fun LazyListScope.appItems(
    list: List<AppEntry>,
    assigned: Map<String, ThermalProfile>,
    default: ThermalProfile,
    open: (AppEntry) -> Unit,
) = itemsIndexed(list, key = { _, app -> app.pkg }) { index, app ->
    val own = assigned[app.pkg]
    Preference(
        title = app.label,
        summary = if (own != null) stringResource(own.title)
        else stringResource(R.string.app_uses_default, stringResource(default.title)),
        pos = Pos.of(index, list.size),
        leading = { AppIcon(app.pkg, 36.dp) },
        onClick = { open(app) },
    )
}

/** Touch polling rate > App polling rates: launchable apps, customized ones first. */
class TouchAppListActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent { XpengTheme { TouchAppListScreen(onBack = { finish() }) } }
    }
}

@OptIn(ExperimentalMaterial3ExpressiveApi::class)
@Composable
fun TouchAppListScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val apps by produceState<List<AppEntry>?>(null) { value = withContext(Dispatchers.IO) { loadApps(context) } }
    var assigned by remember { mutableStateOf(TouchAppRates.all(context)) }
    var defaultHz by remember { mutableStateOf(TouchPolling.defaultHz()) }
    LifecycleResumeEffect(Unit) {
        assigned = TouchAppRates.all(context)
        defaultHz = TouchPolling.defaultHz()
        onPauseOrDispose { }
    }
    var query by rememberSaveable { mutableStateOf("") }
    val open = { app: AppEntry ->
        context.startActivity(Intent(context, TouchAppRateActivity::class.java).putExtra(AppProfileActivity.EXTRA_PACKAGE, app.pkg))
    }

    SettingsPage(stringResource(R.string.touch_apps_title), onBack) {
        item { SearchField(query, { query = it }, stringResource(R.string.apps_search)) }
        val list = apps
        if (list == null) {
            item {
                Box(Modifier.fillMaxWidth().padding(top = 48.dp), contentAlignment = Alignment.Center) { LoadingIndicator() }
            }
            return@SettingsPage
        }
        val q = query.trim()
        val shown = if (q.isEmpty()) list else list.filter { it.label.contains(q, ignoreCase = true) || it.pkg.contains(q, ignoreCase = true) }
        val custom = shown.filter { it.pkg in assigned }
        val others = shown.filter { it.pkg !in assigned }
        if (custom.isNotEmpty()) {
            item { CategoryTitle(stringResource(R.string.touch_apps_category_custom), first = true) }
            touchAppItems(custom, assigned, defaultHz, open)
        }
        if (others.isNotEmpty()) {
            item { CategoryTitle(stringResource(R.string.apps_category_all), first = custom.isEmpty()) }
            touchAppItems(others, assigned, defaultHz, open)
        }
        if (shown.isEmpty()) {
            item {
                Text(
                    stringResource(R.string.apps_none_found),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 24.dp),
                )
            }
        }
    }
}

private fun LazyListScope.touchAppItems(
    list: List<AppEntry>,
    assigned: Map<String, Int>,
    defaultHz: Int,
    open: (AppEntry) -> Unit,
) = itemsIndexed(list, key = { _, app -> app.pkg }) { index, app ->
    val context = LocalContext.current
    val own = assigned[app.pkg]
    Preference(
        title = app.label,
        summary = if (own != null) TouchPolling.shortLabel(context, own)
        else stringResource(R.string.app_uses_default, TouchPolling.shortLabel(context, defaultHz)),
        pos = Pos.of(index, list.size),
        leading = { AppIcon(app.pkg, 36.dp) },
        onClick = { open(app) },
    )
}

/** Settings > Display > Refresh rate > Per-app refresh rate: launchable apps, customized ones first. */
class RefreshAppListActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        setContent { XpengTheme { RefreshAppListScreen(onBack = { finish() }) } }
    }
}

@OptIn(ExperimentalMaterial3ExpressiveApi::class)
@Composable
fun RefreshAppListScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val apps by produceState<List<AppEntry>?>(null) { value = withContext(Dispatchers.IO) { loadApps(context) } }
    var assigned by remember { mutableStateOf(AppRefreshRates.all(context)) }
    var globalLabel by remember { mutableStateOf(RefreshRates.currentGlobalLabel(context)) }
    LifecycleResumeEffect(Unit) {
        assigned = AppRefreshRates.all(context)
        globalLabel = RefreshRates.currentGlobalLabel(context)
        onPauseOrDispose { }
    }
    var query by rememberSaveable { mutableStateOf("") }
    val open = { app: AppEntry ->
        context.startActivity(Intent(context, RefreshAppRateActivity::class.java).putExtra(AppProfileActivity.EXTRA_PACKAGE, app.pkg))
    }

    SettingsPage(stringResource(R.string.refresh_apps_title), onBack) {
        item { SearchField(query, { query = it }, stringResource(R.string.apps_search)) }
        val list = apps
        if (list == null) {
            item {
                Box(Modifier.fillMaxWidth().padding(top = 48.dp), contentAlignment = Alignment.Center) { LoadingIndicator() }
            }
            return@SettingsPage
        }
        val q = query.trim()
        val shown = if (q.isEmpty()) list else list.filter { it.label.contains(q, ignoreCase = true) || it.pkg.contains(q, ignoreCase = true) }
        val custom = shown.filter { it.pkg in assigned }
        val others = shown.filter { it.pkg !in assigned }
        if (custom.isNotEmpty()) {
            item { CategoryTitle(stringResource(R.string.refresh_apps_category_custom), first = true) }
            refreshAppItems(custom, assigned, globalLabel, open)
        }
        if (others.isNotEmpty()) {
            item { CategoryTitle(stringResource(R.string.apps_category_all), first = custom.isEmpty()) }
            refreshAppItems(others, assigned, globalLabel, open)
        }
        if (shown.isEmpty()) {
            item {
                Text(
                    stringResource(R.string.apps_none_found),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 24.dp),
                )
            }
        }
    }
}

private fun LazyListScope.refreshAppItems(
    list: List<AppEntry>,
    assigned: Map<String, RefreshRateRule>,
    globalLabel: String,
    open: (AppEntry) -> Unit,
) = itemsIndexed(list, key = { _, app -> app.pkg }) { index, app ->
    val context = LocalContext.current
    val own = assigned[app.pkg]
    Preference(
        title = app.label,
        summary = if (own != null) RefreshRates.ruleLabel(context, own)
        else stringResource(R.string.app_uses_default, globalLabel),
        pos = Pos.of(index, list.size),
        leading = { AppIcon(app.pkg, 36.dp) },
        onClick = { open(app) },
    )
}
