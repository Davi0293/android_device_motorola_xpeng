package org.xpeng.camera.data

import android.content.ContentResolver
import android.net.Uri
import android.os.Bundle

/**
 * The camera torch strength (FLASH_MODE_TORCH; the flashlight has its own), owned by org.xpeng.parts (ROM app; this
 * app cannot set vendor properties): percent of the camera HAL's torch current (60 mA per LED), up to 250 for slow
 * motion, applied live by the camera kernel module and not to the photo pre-flash. Talks to its provider; null when the
 * provider is missing (another ROM) or refuses.
 */
object TorchStrength {
    private val URI: Uri = Uri.parse("content://org.xpeng.parts.torch")

    data class Info(val percent: Int, val levels: List<Int>)

    fun get(cr: ContentResolver): Info? = runCatching { cr.call(URI, "get_camera", null, null)?.info() }.getOrNull()

    fun set(cr: ContentResolver, percent: Int): Info? = runCatching {
        cr.call(URI, "set_camera", percent.toString(), null)?.takeIf { it.getBoolean("ok") }?.info()
    }.getOrNull()

    private fun Bundle.info(): Info? {
        val levels = getIntArray("levels")?.toList()?.takeIf { it.isNotEmpty() } ?: return null
        return Info(getInt("percent", 100), levels)
    }
}
