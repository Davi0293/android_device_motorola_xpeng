package org.xpeng.parts

import android.content.Context

/**
 * Camera session torch strength (FLASH_MODE_TORCH, set by org.xpeng.camera through TorchProvider), in percent of the
 * current the camera HAL asks for a torch (Moto's CamX: 60 mA per LED). init.xpeng.rc writes the property to the
 * camera module, which applies it live to a lit session torch and leaves the photo pre-flash alone.
 *
 * CAMERA_LEVELS = 10, 20, 30, 60, 100, 150 mA (above stock for slow motion, whose short exposures need more light).
 * Unset = 100 (stock). Standalone flashlight strength is handled natively by libcameraservice_ext_xpeng.
 */
object TorchStrength {
    const val CAMERA_PROPERTY = "persist.vendor.xpeng.camera_torch_strength"
    val CAMERA_LEVELS = intArrayOf(17, 33, 50, 100, 167, 250)

    fun getCamera(): Int = SysProp.get(CAMERA_PROPERTY).toIntOrNull()?.coerceIn(1, 250) ?: 100

    fun setCamera(context: Context, pct: Int): Boolean {
        val ok = SysProp.set(CAMERA_PROPERTY, pct.coerceIn(1, 250).toString())
        if (ok) {
            context.contentResolver.notifyChange(TorchProvider.URI, null)
        }
        return ok
    }
}
