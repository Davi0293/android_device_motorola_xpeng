package org.xpeng.parts

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Bundle

/**
 * The summary of the Settings > Battery tile (default profile, and how many apps have their own): Settings calls the first path segment of the tile's summary_uri
 * ("getDynamicSummary") and shows the bundle's com.android.settings.summary. Read-only, nothing else is served.
 */
class SummaryProvider : ContentProvider() {
    override fun onCreate(): Boolean = true

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
        if (method != "getDynamicSummary") return null
        val ctx = context ?: return null
        val key = extras?.getString("com.android.settings.keyhint")
            ?: arg?.let { Uri.parse(it).lastPathSegment }
        return Bundle().apply {
            val summary = when (key) {
                "touch_polling", "xpeng_touch_polling" -> {
                    val rate = TouchPolling.shortLabel(ctx, TouchPolling.defaultHz())
                    val apps = TouchAppRates.all(ctx).size
                    if (apps == 0) rate else ctx.resources.getQuantityString(R.plurals.tile_summary_apps, apps, rate, apps)
                }
                "refresh_rate", "xpeng_refresh_rate" -> {
                    val apps = AppRefreshRates.all(ctx).size
                    if (apps == 0) ctx.getString(R.string.refresh_apps_entry_none)
                    else ctx.resources.getQuantityString(R.plurals.refresh_apps_entry_count, apps, apps)
                }
                else -> {
                    val profile = ctx.getString(ThermalProfiles.default().title)
                    val apps = AppProfiles.all(ctx).size
                    if (apps == 0) profile else ctx.resources.getQuantityString(R.plurals.tile_summary_apps, apps, profile, apps)
                }
            }
            putString("com.android.settings.summary", summary)
        }
    }

    override fun query(uri: Uri, projection: Array<out String>?, selection: String?, selectionArgs: Array<out String>?,
                       sortOrder: String?): Cursor? = null
    override fun getType(uri: Uri): String? = null
    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
    override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0
}
