package org.xpeng.parts

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.Process

/**
 * The switch of the Settings > Battery > Bypass charging tile (meta-data com.android.settings.switch_uri + keyhint):
 * Settings calls "isChecked" and "onCheckedChanged" (SettingsLib EntriesProvider). Only the system uid (Settings)
 * may change the state: the provider is exported for Settings, and charging must not be switchable by any app.
 */
class SwitchProvider : ContentProvider() {
    override fun onCreate(): Boolean = true

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? = when (method) {
        "isChecked" -> Bundle().apply { putBoolean(CHECKED, BypassCharging.isOn()) }
        "onCheckedChanged" -> {
            if (Binder.getCallingUid() != Process.SYSTEM_UID) throw SecurityException("not Settings")
            val ok = extras != null && BypassCharging.set(extras.getBoolean(CHECKED))
            if (ok) notifyChanged()
            Bundle().apply {
                putBoolean(ERROR, !ok)
                if (!ok) putString(ERROR_MESSAGE, context?.getString(R.string.apply_failed))
            }
        }
        else -> null
    }

    private fun notifyChanged() {
        context?.contentResolver?.notifyChange(URI, null)
    }

    override fun query(uri: Uri, projection: Array<out String>?, selection: String?, selectionArgs: Array<out String>?,
                       sortOrder: String?): Cursor? = null
    override fun getType(uri: Uri): String? = null
    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
    override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0

    companion object {
        const val AUTHORITY = "org.xpeng.parts.switch"
        const val KEY = "xpeng_bypass_charging"
        /** what Settings observes for the tile's switch state */
        val URI: Uri = Uri.parse("content://$AUTHORITY/isChecked/$KEY")
        private const val CHECKED = "checked_state"
        private const val ERROR = "set_checked_error"
        private const val ERROR_MESSAGE = "set_checked_error_message"
    }
}
