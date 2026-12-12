package org.xpeng.parts

import android.content.ComponentName
import android.content.Context
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.service.quicksettings.TileService
import kotlin.math.abs

/**
 * Torch strength, in percent of the current the camera HAL asks for a torch (Moto's CamX: 60 mA per LED). The odm
 * init.xpeng66.camera.rc writes the properties to the camera module, which applies them live to a torch that is on and
 * leaves the photo pre-flash alone (6.6/port-notes/camera/TORCH-STRENGTH-6.6.md). Two of them:
 *  - the flashlight (setTorchMode: these tiles, the stock tile, any flashlight app): LEVELS = 5, 10, 20, 35, 60 mA,
 *    about even steps to the eye (the torch channels have a 5 mA current step);
 *  - the camera torch (FLASH_MODE_TORCH, set by org.xpeng.camera through TorchProvider): CAMERA_LEVELS = 10, 20, 30,
 *    60, 100, 150 mA. Above stock for slow motion, whose short exposures need more light (240 fps in a dim room:
 *    viewfinder 36/255 at 60 mA, 53 at 150 mA; 150 mA is the pre-flash current, the channel limit is 500 mA).
 * Unset = 100 (stock).
 */
object TorchStrength {
    const val PROPERTY = "persist.vendor.xpeng.torch_strength"
    const val CAMERA_PROPERTY = "persist.vendor.xpeng.camera_torch_strength"
    val LEVELS = intArrayOf(8, 17, 33, 58, 100)
    val CAMERA_LEVELS = intArrayOf(17, 33, 50, 100, 167, 250)

    fun get(): Int = read(PROPERTY, 100)

    fun getCamera(): Int = read(CAMERA_PROPERTY, 250)

    private fun read(prop: String, max: Int) = SysProp.get(prop).toIntOrNull()?.coerceIn(1, max) ?: 100

    /** the index in [levels] nearest to [pct] */
    fun index(pct: Int = get(), levels: IntArray = LEVELS): Int = levels.indices.minBy { abs(levels[it] - pct) }

    fun set(context: Context, pct: Int): Boolean = write(context, PROPERTY, pct.coerceIn(1, 100))

    fun setCamera(context: Context, pct: Int): Boolean = write(context, CAMERA_PROPERTY, pct.coerceIn(1, 250))

    private fun write(context: Context, prop: String, pct: Int): Boolean {
        val ok = SysProp.set(prop, pct.toString())
        if (ok) {
            // the tiles and the camera app's panel follow
            for (tile in listOf(TorchTileService::class.java, TorchLevelTileService::class.java))
                TileService.requestListeningState(context, ComponentName(context, tile))
            context.contentResolver.notifyChange(TorchProvider.URI, null)
        }
        return ok
    }

    /** the back camera with a flash unit (the one the flashlight uses), or null */
    fun cameraId(cm: CameraManager): String? = runCatching {
        cm.cameraIdList.firstOrNull { id ->
            val c = cm.getCameraCharacteristics(id)
            c.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true &&
                c.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK
        }
    }.getOrNull()
}
