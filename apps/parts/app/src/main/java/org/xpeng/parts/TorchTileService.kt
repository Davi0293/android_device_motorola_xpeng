package org.xpeng.parts

import android.hardware.camera2.CameraManager
import android.os.Handler
import android.os.Looper
import android.service.quicksettings.Tile
import android.service.quicksettings.TileService

/**
 * Quick Settings flashlight tile with a strength: tap = on/off, the subtitle shows the strength (TorchLevelTileService
 * changes it), a long press opens the camera (TorchTileLongPressActivity). The stock tile cannot get a slider: the
 * prebuilt LineageOS cameraserver refuses torch strength for HIDL camera providers, so the strength lives in the
 * camera module.
 */
class TorchTileService : TileService() {
    private val cm by lazy { getSystemService(CameraManager::class.java) }
    private var cameraId: String? = null
    private var on = false
    private var available = true
    private var registered = false

    private val callback = object : CameraManager.TorchCallback() {
        override fun onTorchModeChanged(id: String, enabled: Boolean) {
            if (id != cameraId) return
            on = enabled; available = true; update()
        }

        override fun onTorchModeUnavailable(id: String) {
            if (id != cameraId) return
            on = false; available = false; update()
        }
    }

    override fun onStartListening() {
        if (cameraId == null) cameraId = TorchStrength.cameraId(cm)
        if (!registered) {
            // calls back right away with the current state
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
        val id = cameraId ?: return
        if (!available) return
        runCatching { cm.setTorchMode(id, !on) }
    }

    private fun update() {
        val tile = qsTile ?: return
        tile.state = when {
            cameraId == null || !available -> Tile.STATE_UNAVAILABLE
            on -> Tile.STATE_ACTIVE
            else -> Tile.STATE_INACTIVE
        }
        tile.subtitle = if (tile.state == Tile.STATE_UNAVAILABLE) getString(R.string.torch_unavailable)
        else getString(R.string.torch_level, TorchStrength.get())
        tile.updateTile()
    }
}
