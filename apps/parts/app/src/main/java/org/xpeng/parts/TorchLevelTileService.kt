package org.xpeng.parts

import android.graphics.drawable.Icon
import android.hardware.camera2.CameraManager
import android.os.Handler
import android.os.Looper
import android.service.quicksettings.Tile
import android.service.quicksettings.TileService

/**
 * Quick Settings flashlight strength tile, next to TorchTileService: a tap goes to the next level (after the brightest,
 * back to the dimmest), applied live to a lit flashlight, without leaving Quick Settings (an app tile cannot hold a
 * slider, and a long press always collapses Quick Settings to open a screen). The icon is a gauge around a flashlight,
 * its five segments lit up to the level, so a small tile shows the level too.
 * Highlighted while the flashlight is on.
 */
class TorchLevelTileService : TileService() {
    private val cm by lazy { getSystemService(CameraManager::class.java) }
    private var cameraId: String? = null
    private var on = false
    private var registered = false

    private val callback = object : CameraManager.TorchCallback() {
        override fun onTorchModeChanged(id: String, enabled: Boolean) {
            if (id == cameraId) { on = enabled; update() }
        }

        override fun onTorchModeUnavailable(id: String) {
            if (id == cameraId) { on = false; update() }
        }
    }

    override fun onStartListening() {
        if (cameraId == null) cameraId = TorchStrength.cameraId(cm)
        if (!registered && cameraId != null) {
            cm.registerTorchCallback(callback, Handler(Looper.getMainLooper()))
            registered = true
        }
        update()
    }

    override fun onStopListening() {
        if (registered) cm.unregisterTorchCallback(callback)
        registered = false
    }

    override fun onClick() {
        val levels = TorchStrength.LEVELS
        val next = (TorchStrength.index() + 1) % levels.size
        TorchStrength.set(this, levels[next])
        update()
    }

    private fun update() {
        val tile = qsTile ?: return
        val level = TorchStrength.index()
        tile.icon = Icon.createWithResource(this, ICONS[level])
        tile.state = if (on) Tile.STATE_ACTIVE else Tile.STATE_INACTIVE
        tile.subtitle = getString(R.string.torch_level, TorchStrength.LEVELS[level])
        tile.stateDescription = tile.subtitle
        tile.updateTile()
    }

    private companion object {
        val ICONS = intArrayOf(
            R.drawable.ic_torch_level_1, R.drawable.ic_torch_level_2, R.drawable.ic_torch_level_3,
            R.drawable.ic_torch_level_4, R.drawable.ic_torch_level_5,
        )
    }
}
