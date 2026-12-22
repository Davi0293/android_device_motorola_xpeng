package org.xpeng.parts

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.Process

/**
 * Switches for injected Settings tiles (meta-data com.android.settings.switch_uri + keyhint):
 *   - xpeng_bypass_charging (Settings > Battery > Bypass charging)
 *   - xpeng_touch_polling   (Settings > Display > High touch polling rate)
 * Settings calls "isChecked" and "onCheckedChanged" (SettingsLib EntriesProvider). Only the system uid (Settings)
 * may change state: the provider is exported for Settings, and hardware knobs must not be switchable by any app.
 */
class SwitchProvider : ContentProvider() {
    override fun onCreate(): Boolean = true

    private fun keyOf(arg: String?, extras: Bundle?): String =
        extras?.getString(KEYHINT)
            ?: arg?.let { Uri.parse(it).lastPathSegment }
            ?: KEY

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
        val key = keyOf(arg, extras)
        return when (method) {
            "isChecked" -> when (key) {
                KEY -> Bundle().apply { putBoolean(CHECKED, BypassCharging.isOn()) }
                KEY_TOUCH_POLLING -> Bundle().apply { putBoolean(CHECKED, TouchPolling.isOn()) }
                else -> null
            }
            "onCheckedChanged" -> {
                if (Binder.getCallingUid() != Process.SYSTEM_UID) throw SecurityException("not Settings")
                val want = extras?.getBoolean(CHECKED)
                val (ok, uri, failMsg) = when (key) {
                    KEY -> Triple(want != null && BypassCharging.set(want), URI, R.string.apply_failed)
                    KEY_TOUCH_POLLING -> Triple(
                        want != null && TouchPolling.set(want),
                        URI_TOUCH_POLLING,
                        R.string.touch_polling_apply_failed,
                    )
                    else -> return null
                }
                if (ok) context?.contentResolver?.notifyChange(uri, null)
                Bundle().apply {
                    putBoolean(ERROR, !ok)
                    if (!ok) putString(ERROR_MESSAGE, context?.getString(failMsg))
                }
            }
            else -> null
        }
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
        const val KEY_TOUCH_POLLING = "xpeng_touch_polling"
        /** what Settings observes for each tile's switch state */
        val URI: Uri = Uri.parse("content://$AUTHORITY/isChecked/$KEY")
        val URI_TOUCH_POLLING: Uri = Uri.parse("content://$AUTHORITY/isChecked/$KEY_TOUCH_POLLING")
        private const val KEYHINT = "com.android.settings.keyhint"
        private const val CHECKED = "checked_state"
        private const val ERROR = "set_checked_error"
        private const val ERROR_MESSAGE = "set_checked_error_message"
    }
}
