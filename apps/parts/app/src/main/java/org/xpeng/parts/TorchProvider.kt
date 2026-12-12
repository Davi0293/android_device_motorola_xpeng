package org.xpeng.parts

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.Process

/**
 * The torch strengths for the camera app (org.xpeng.camera runs as an untrusted app and cannot set vendor properties):
 * call("get"/"get_camera") for anyone, call("set"/"set_camera", "<percent>") from the camera app or the system only;
 * "camera" = its FLASH_MODE_TORCH, the others = the flashlight. All answer {percent, levels}. Changes are notified on
 * URI.
 */
class TorchProvider : ContentProvider() {
    override fun onCreate(): Boolean = true

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? = when (method) {
        "get" -> answer(false)
        "get_camera" -> answer(true)
        "set", "set_camera" -> {
            if (!mayChange()) throw SecurityException("torch strength: $CAMERA or the system only")
            val pct = arg?.toIntOrNull() ?: throw IllegalArgumentException("torch strength: percent expected")
            val camera = method == "set_camera"
            val ctx = requireNotNull(context)
            val ok = if (camera) TorchStrength.setCamera(ctx, pct) else TorchStrength.set(ctx, pct)
            answer(camera).apply { putBoolean("ok", ok) }
        }
        else -> null
    }

    private fun answer(camera: Boolean) = Bundle().apply {
        putInt("percent", if (camera) TorchStrength.getCamera() else TorchStrength.get())
        putIntArray("levels", if (camera) TorchStrength.CAMERA_LEVELS else TorchStrength.LEVELS)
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
