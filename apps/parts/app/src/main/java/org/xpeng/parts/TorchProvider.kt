package org.xpeng.parts

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.Process

/**
 * Camera session torch strength for org.xpeng.camera (which cannot set vendor properties directly):
 * call("get_camera") for anyone, call("set_camera", "<percent>") from org.xpeng.camera or the system only.
 * Answers {percent, levels}. Changes are notified on URI.
 */
class TorchProvider : ContentProvider() {
    override fun onCreate(): Boolean = true

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? = when (method) {
        "get_camera" -> answer()
        "set_camera" -> {
            if (!mayChange()) throw SecurityException("torch strength: $CAMERA or the system only")
            val pct = arg?.toIntOrNull() ?: throw IllegalArgumentException("torch strength: percent expected")
            val ok = TorchStrength.setCamera(requireNotNull(context), pct)
            answer().apply { putBoolean("ok", ok) }
        }
        else -> null
    }

    private fun answer() = Bundle().apply {
        putInt("percent", TorchStrength.getCamera())
        putIntArray("levels", TorchStrength.CAMERA_LEVELS)
    }

    private fun mayChange(): Boolean {
        val uid = Binder.getCallingUid()
        if (uid == Process.SYSTEM_UID || uid == Process.myUid()) return true
        val pkgs = context?.packageManager?.getPackagesForUid(uid) ?: return false
        return CAMERA in pkgs && callingPackage == CAMERA
    }

    override fun query(uri: Uri, projection: Array<out String>?, selection: String?, selectionArgs: Array<out String>?,
                       sortOrder: String?): Cursor? = null
    override fun getType(uri: Uri): String? = null
    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
    override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0

    companion object {
        const val AUTHORITY = "org.xpeng.parts.torch"
        const val CAMERA = "org.xpeng.camera"
        val URI: Uri = Uri.parse("content://$AUTHORITY")
    }
}
