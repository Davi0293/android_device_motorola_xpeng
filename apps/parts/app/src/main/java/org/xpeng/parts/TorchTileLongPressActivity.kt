package org.xpeng.parts

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import android.provider.MediaStore

/**
 * Long press on the flashlight tiles (QS_TILE_PREFERENCES; SystemUI sends every tile of this package here): opens the
 * camera, as the stock flashlight tile does. Not its generic MediaStore.INTENT_ACTION_STILL_IMAGE_CAMERA: this ROM has
 * two cameras and no default, so that would show a chooser; org.xpeng.camera directly, the generic intent only if it is
 * missing. No window of its own (Theme.NoDisplay).
 * This used to be a strength dialog; SystemUI collapses Quick Settings to show any activity, so the strength moved to
 * TorchLevelTileService (tap = next level, inside Quick Settings).
 */
class TorchTileLongPressActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val camera = packageManager.getLaunchIntentForPackage(CAMERA)
            ?: Intent(MediaStore.INTENT_ACTION_STILL_IMAGE_CAMERA).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        runCatching { startActivity(camera) }
        finish()
    }

    private companion object {
        const val CAMERA = "org.xpeng.camera"
    }
}
