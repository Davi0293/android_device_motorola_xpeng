package org.xpeng.parts

import android.annotation.SuppressLint
import android.content.Context
import android.content.res.Resources
import android.graphics.Typeface
import android.util.LruCache
import androidx.compose.foundation.Image
import androidx.compose.foundation.clickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.rounded.Check
import androidx.compose.material.icons.rounded.Close
import androidx.compose.material.icons.rounded.Search
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExperimentalMaterial3ExpressiveApi
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.MaterialExpressiveTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.MotionScheme
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Slider
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.TextField
import androidx.compose.material3.TextFieldDefaults
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.material3.Typography
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.PathParser
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.graphics.drawable.toBitmap
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/*
 * Android 17 Settings look, from SettingsLib's expressive theme (frameworks/base/packages/SettingsLib/SettingsTheme
 * res, the -v36 directories) and measured on this phone's Settings: page surfaceContainer, items surfaceBright (selected/pressed
 * surfaceContainerHigh) inset 16 dp, groups with 20 dp outer / 4 dp inner corners and 2 dp gaps, titles 16/24 sp,
 * summaries 14/20 sp onSurfaceVariant, category titles 14 sp bold primary, footer = info icon over secondary text,
 * main switch bar primaryContainer with 42 dp corners and 72 dp min height; a 56 dp toolbar with a 40 dp
 * surfaceContainerHighest circle at 24 dp holding a 16 dp arrow (onSurfaceVariant), the 22 sp title at 84 dp.
 * Fonts: the framework's config_*FontFamily families (google-sans-flex on this build), as TextAppearance.DeviceDefault*:
 * item and category titles bodyMedium, summaries body, the toolbar title headlineMedium.
 */

/** The system's font families (framework config strings; fall back to sans-serif). */
private object SysFonts {
    @SuppressLint("DiscouragedApi")
    private fun family(config: String, fallback: String): FontFamily {
        val res = Resources.getSystem()
        val id = res.getIdentifier(config, "string", "android")
        val name = (if (id != 0) runCatching { res.getString(id) }.getOrNull() else null)
            ?.takeIf { it.isNotBlank() } ?: fallback
        return FontFamily(Typeface.create(name, Typeface.NORMAL))
    }

    val body by lazy { family("config_bodyFontFamily", "sans-serif") }
    val bodyMedium by lazy { family("config_bodyFontFamilyMedium", "sans-serif-medium") }
    val headline by lazy { family("config_headlineFontFamily", "sans-serif") }
    val headlineMedium by lazy { family("config_headlineFontFamilyMedium", "sans-serif-medium") }
}

private fun systemTypography(): Typography {
    val t = Typography()
    val h = SysFonts.headline
    val b = SysFonts.body
    val m = SysFonts.bodyMedium
    return t.copy(
        displayLarge = t.displayLarge.copy(fontFamily = h), displayMedium = t.displayMedium.copy(fontFamily = h),
        displaySmall = t.displaySmall.copy(fontFamily = h), headlineLarge = t.headlineLarge.copy(fontFamily = h),
        headlineMedium = t.headlineMedium.copy(fontFamily = h), headlineSmall = t.headlineSmall.copy(fontFamily = h),
        titleLarge = t.titleLarge.copy(fontFamily = SysFonts.headlineMedium), titleMedium = t.titleMedium.copy(fontFamily = m),
        titleSmall = t.titleSmall.copy(fontFamily = m), bodyLarge = t.bodyLarge.copy(fontFamily = b),
        bodyMedium = t.bodyMedium.copy(fontFamily = b), bodySmall = t.bodySmall.copy(fontFamily = b),
        labelLarge = t.labelLarge.copy(fontFamily = m), labelMedium = t.labelMedium.copy(fontFamily = m),
        labelSmall = t.labelSmall.copy(fontFamily = m),
    )
}

/** SettingsLib's expressive back arrow (settingslib_expressive_icon_back.xml), 16 dp. */
private val BackArrow: ImageVector by lazy {
    ImageVector.Builder("back", 16.dp, 16.dp, 16f, 16f, autoMirror = true).addPath(
        PathParser().parsePathString(
            "M3.626,9L8.526,13.9C8.726,14.1 8.817,14.333 8.801,14.6C8.801,14.867 8.701,15.1 8.501,15.3C8.301,15.483 " +
                "8.067,15.583 7.801,15.6C7.534,15.6 7.301,15.5 7.101,15.3L0.501,8.7C0.401,8.6 0.326,8.492 0.276,8.375" +
                "C0.242,8.258 0.226,8.133 0.226,8C0.226,7.867 0.242,7.742 0.276,7.625C0.326,7.508 0.401,7.4 0.501,7.3" +
                "L7.101,0.7C7.284,0.517 7.509,0.425 7.776,0.425C8.059,0.425 8.301,0.517 8.501,0.7C8.701,0.9 8.801,1.142 " +
                "8.801,1.425C8.801,1.692 8.701,1.925 8.501,2.125L3.626,7H14.801C15.084,7 15.317,7.1 15.501,7.3" +
                "C15.701,7.483 15.801,7.717 15.801,8C15.801,8.283 15.701,8.525 15.501,8.725C15.317,8.908 15.084,9 " +
                "14.801,9H3.626Z"
        ).toNodes(),
        fill = SolidColor(Color.White),
    ).build()
}

/** Material 3 Expressive with the system's dynamic colors. */
@OptIn(ExperimentalMaterial3ExpressiveApi::class)
@Composable
fun XpengTheme(content: @Composable () -> Unit) {
    val context = LocalContext.current
    val scheme = if (isSystemInDarkTheme()) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
    val typography = remember { systemTypography() }
    MaterialExpressiveTheme(
        colorScheme = scheme,
        motionScheme = MotionScheme.expressive(),
        typography = typography,
        content = content,
    )
}

private val TitleStyle get() = TextStyle(fontFamily = SysFonts.bodyMedium, fontSize = 16.sp, lineHeight = 24.sp)
private val SummaryStyle get() = TextStyle(fontFamily = SysFonts.body, fontSize = 14.sp, lineHeight = 20.sp)
private val OuterRadius = 20.dp
private val InnerRadius = 4.dp
private val GroupGap = 2.dp

/** A Settings page: round back button and inline title, then a list of groups. */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun SettingsPage(
    title: String,
    onBack: () -> Unit,
    snackbar: SnackbarHostState? = null,
    content: LazyListScope.() -> Unit,
) {
    val colors = MaterialTheme.colorScheme
    val scroll = TopAppBarDefaults.pinnedScrollBehavior()
    Scaffold(
        modifier = Modifier.nestedScroll(scroll.nestedScrollConnection),
        containerColor = colors.surfaceContainer,
        topBar = {
            TopAppBar(
                title = {
                    Text(
                        title,
                        style = TextStyle(fontFamily = SysFonts.headlineMedium, fontSize = 22.sp, lineHeight = 28.sp),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    // bar inset 4 + 16 + (48 - 40) / 2 = circle at 24 dp; + 48 + 12 + title inset 4 = title at 84 dp
                    FilledTonalIconButton(
                        onClick = onBack,
                        modifier = Modifier.padding(start = 16.dp, end = 12.dp),
                        colors = IconButtonDefaults.filledTonalIconButtonColors(
                            containerColor = colors.surfaceContainerHighest,
                            contentColor = colors.onSurfaceVariant,
                        ),
                    ) {
                        Icon(BackArrow, contentDescription = stringResource(R.string.navigate_up), modifier = Modifier.size(16.dp))
                    }
                },
                expandedHeight = 56.dp,
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = colors.surfaceContainer,
                    scrolledContainerColor = colors.surfaceContainer,
                ),
                scrollBehavior = scroll,
            )
        },
        snackbarHost = { snackbar?.let { SnackbarHost(it) } },
    ) { padding ->
        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(
                start = 16.dp, end = 16.dp,
                top = padding.calculateTopPadding() + 8.dp,
                bottom = padding.calculateBottomPadding() + 24.dp,
            ),
            content = content,
        )
    }
}

/** Where an item sits in its group: decides its corners and the gap above it. */
enum class Pos {
    SINGLE, FIRST, MIDDLE, LAST;

    val shape: Shape
        get() {
            val top = if (this == SINGLE || this == FIRST) OuterRadius else InnerRadius
            val bottom = if (this == SINGLE || this == LAST) OuterRadius else InnerRadius
            return RoundedCornerShape(topStart = top, topEnd = top, bottomStart = bottom, bottomEnd = bottom)
        }
    val gapAbove: Dp get() = if (this == SINGLE || this == FIRST) 0.dp else GroupGap

    companion object {
        fun of(index: Int, count: Int) = when {
            count <= 1 -> SINGLE
            index == 0 -> FIRST
            index == count - 1 -> LAST
            else -> MIDDLE
        }
    }
}

/** The item container: surfaceBright, grouped corners (a selected radio item is shown by its button only). */
@Composable
private fun ItemSurface(pos: Pos, interaction: Modifier, content: @Composable () -> Unit) {
    val colors = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = pos.gapAbove)
            .clip(pos.shape)
            .then(interaction),
        shape = pos.shape,
        color = colors.surfaceBright,
        content = content,
    )
}

@Composable
private fun ItemRow(
    title: String,
    summary: String?,
    enabled: Boolean,
    leading: (@Composable () -> Unit)?,
    trailing: (@Composable () -> Unit)?,
) {
    val colors = MaterialTheme.colorScheme
    val alpha = if (enabled) 1f else 0.38f
    Row(
        modifier = Modifier.heightIn(min = 72.dp).padding(horizontal = 16.dp, vertical = 16.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (leading != null) {
            Box(Modifier.padding(end = 16.dp), contentAlignment = Alignment.Center) { leading() }
        }
        Column(Modifier.weight(1f)) {
            Text(title, style = TitleStyle, color = colors.onSurface.copy(alpha = alpha))
            if (!summary.isNullOrEmpty()) {
                Text(summary, style = SummaryStyle, color = colors.onSurfaceVariant.copy(alpha = alpha))
            }
        }
        if (trailing != null) {
            Box(Modifier.padding(start = 16.dp), contentAlignment = Alignment.Center) { trailing() }
        }
    }
}

/** A plain preference: title, summary, optional icon/trailing widget; clickable when onClick is given. */
@Composable
fun Preference(
    title: String,
    pos: Pos,
    summary: String? = null,
    enabled: Boolean = true,
    leading: (@Composable () -> Unit)? = null,
    trailing: (@Composable () -> Unit)? = null,
    onClick: (() -> Unit)? = null,
) = ItemSurface(
    pos,
    interaction = if (onClick != null) Modifier.clickable(enabled = enabled, onClick = onClick) else Modifier,
) { ItemRow(title, summary, enabled, leading, trailing) }

/** A radio item (SelectorWithWidgetPreference): radio button first; the selection shows only in the button. */
@Composable
fun RadioPreference(title: String, summary: String?, selected: Boolean, pos: Pos, onClick: () -> Unit) = ItemSurface(
    pos,
    interaction = Modifier.selectable(selected = selected, role = Role.RadioButton, onClick = onClick),
) {
    ItemRow(title, summary, enabled = true, leading = { RadioButton(selected = selected, onClick = null) }, trailing = null)
}

/** The expressive switch: a check or a cross in the thumb. */
@Composable
fun XSwitch(checked: Boolean, enabled: Boolean = true) = Switch(
    checked = checked,
    onCheckedChange = null,
    enabled = enabled,
    thumbContent = {
        Icon(
            if (checked) Icons.Rounded.Check else Icons.Rounded.Close,
            contentDescription = null,
            modifier = Modifier.size(SwitchDefaults.IconSize),
        )
    },
)

/** A switch item. */
@Composable
fun SwitchPreference(
    title: String,
    summary: String?,
    checked: Boolean,
    pos: Pos,
    enabled: Boolean = true,
    onCheckedChange: (Boolean) -> Unit,
) = ItemSurface(
    pos,
    interaction = Modifier.toggleable(value = checked, enabled = enabled, role = Role.Switch, onValueChange = onCheckedChange),
) { ItemRow(title, summary, enabled, leading = null, trailing = { XSwitch(checked, enabled) }) }

/** A discrete stepped slider item inside a grouped Settings card. */
@Composable
fun SliderPreference(
    title: String,
    valueLabel: String,
    summary: String,
    minLabel: String,
    maxLabel: String,
    index: Int,
    count: Int,
    pos: Pos,
    enabled: Boolean = true,
    onIndexChange: (Int) -> Unit,
    onIndexChangeFinished: () -> Unit,
) = ItemSurface(pos, Modifier) {
    val colors = MaterialTheme.colorScheme
    val alpha = if (enabled) 1f else 0.38f
    Column(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 16.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(title, style = TitleStyle, color = colors.onSurface.copy(alpha = alpha), modifier = Modifier.weight(1f))
            Text(
                valueLabel,
                style = TextStyle(fontFamily = SysFonts.bodyMedium, fontSize = 14.sp, lineHeight = 20.sp),
                color = colors.primary.copy(alpha = alpha),
            )
        }
        Spacer(Modifier.height(4.dp))
        Text(summary, style = SummaryStyle, color = colors.onSurfaceVariant.copy(alpha = alpha))
        Spacer(Modifier.height(8.dp))
        Slider(
            value = index.toFloat(),
            onValueChange = { onIndexChange(kotlin.math.round(it).toInt().coerceIn(0, count - 1)) },
            onValueChangeFinished = onIndexChangeFinished,
            valueRange = 0f..(count - 1).toFloat(),
            steps = (count - 2).coerceAtLeast(0),
            enabled = enabled,
            modifier = Modifier.fillMaxWidth(),
        )
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(minLabel, style = SummaryStyle, color = colors.onSurfaceVariant.copy(alpha = alpha))
            Text(maxLabel, style = SummaryStyle, color = colors.onSurfaceVariant.copy(alpha = alpha))
        }
    }
}

/** The page's main switch (MainSwitchPreference): a large primaryContainer bar. */
@Composable
fun MainSwitchBar(title: String, checked: Boolean, enabled: Boolean = true, onCheckedChange: (Boolean) -> Unit) {
    val colors = MaterialTheme.colorScheme
    val shape = RoundedCornerShape(42.dp)
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .padding(bottom = 16.dp)
            .clip(shape)
            .toggleable(value = checked, enabled = enabled, role = Role.Switch, onValueChange = onCheckedChange),
        shape = shape,
        color = if (enabled) colors.primaryContainer else colors.onSurface.copy(alpha = 0.12f),
    ) {
        Row(
            modifier = Modifier.heightIn(min = 72.dp).padding(start = 32.dp, end = 20.dp, top = 16.dp, bottom = 16.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                title,
                // SettingsLib: TitleMedium.Emphasized (bold); a bold request on the system family renders regular
                // here, the medium family matches Settings' switch bar
                style = TitleStyle,
                color = if (enabled) colors.onPrimaryContainer else colors.onSurface.copy(alpha = 0.38f),
                modifier = Modifier.weight(1f),
            )
            Spacer(Modifier.size(16.dp))
            XSwitch(checked, enabled)
        }
    }
}

/** A category title above a group (PreferenceCategory). */
@Composable
fun CategoryTitle(text: String, first: Boolean = false) = Text(
    text,
    style = TextStyle(fontFamily = SysFonts.bodyMedium, fontSize = 14.sp, lineHeight = 20.sp),
    color = MaterialTheme.colorScheme.primary,
    modifier = Modifier.padding(start = 8.dp, end = 8.dp, top = if (first) 8.dp else 24.dp, bottom = 8.dp),
)

/** The page footer (FooterPreference): an info icon over the explanation. */
@Composable
fun Footer(text: String) {
    val colors = MaterialTheme.colorScheme
    Column(Modifier.padding(start = 8.dp, end = 8.dp, top = 24.dp, bottom = 8.dp)) {
        Icon(Icons.Outlined.Info, contentDescription = null, tint = colors.onSurfaceVariant)
        Spacer(Modifier.height(16.dp))
        Text(text, style = SummaryStyle, color = colors.onSurfaceVariant)
    }
}

/** A pill-shaped search field. */
@Composable
fun SearchField(value: String, onValueChange: (String) -> Unit, placeholder: String) {
    val colors = MaterialTheme.colorScheme
    TextField(
        value = value,
        onValueChange = onValueChange,
        modifier = Modifier.fillMaxWidth().padding(bottom = 8.dp),
        singleLine = true,
        placeholder = { Text(placeholder) },
        leadingIcon = { Icon(Icons.Rounded.Search, contentDescription = null) },
        shape = RoundedCornerShape(28.dp),
        colors = TextFieldDefaults.colors(
            focusedContainerColor = colors.surfaceContainerHighest,
            unfocusedContainerColor = colors.surfaceContainerHighest,
            focusedIndicatorColor = colors.surfaceContainerHighest,
            unfocusedIndicatorColor = colors.surfaceContainerHighest,
        ),
    )
}

/** App icons, drawn once with the system's icon mask and cached. */
object IconCache {
    private val cache = LruCache<String, ImageBitmap>(256)

    fun peek(pkg: String, px: Int): ImageBitmap? = cache.get("$pkg@$px")

    suspend fun load(ctx: Context, pkg: String, px: Int): ImageBitmap? = withContext(Dispatchers.IO) {
        runCatching {
            ctx.packageManager.getApplicationIcon(pkg).toBitmap(px, px).asImageBitmap()
        }.getOrNull()?.also { cache.put("$pkg@$px", it) }
    }
}

@Composable
fun AppIcon(pkg: String, size: Dp) {
    val ctx = LocalContext.current
    val px = with(LocalDensity.current) { size.roundToPx() }
    val bitmap by produceState(IconCache.peek(pkg, px), pkg, px) {
        if (value == null) value = IconCache.load(ctx, pkg, px)
    }
    Box(Modifier.size(size)) {
        bitmap?.let { Image(it, contentDescription = null, modifier = Modifier.fillMaxSize()) }
    }
}

/** The app header of an app's page (EntityHeader): large icon, name. */
@Composable
fun AppHeader(pkg: String, label: String) = Column(
    modifier = Modifier.fillMaxWidth().padding(top = 8.dp, bottom = 24.dp),
    horizontalAlignment = Alignment.CenterHorizontally,
    verticalArrangement = Arrangement.spacedBy(12.dp),
) {
    AppIcon(pkg, 64.dp)
    Text(
        label,
        style = MaterialTheme.typography.titleLarge,
        color = MaterialTheme.colorScheme.onSurface,
        textAlign = TextAlign.Center,
    )
}
