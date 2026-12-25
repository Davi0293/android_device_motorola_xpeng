package org.xpeng.camera

import android.Manifest
import android.content.pm.PackageManager
import android.os.Bundle
import android.os.SystemClock
import android.view.KeyEvent
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.ui.CameraScreen
import org.xpeng.camera.ui.CameraViewModel
import org.xpeng.camera.ui.theme.XpengCameraTheme

open class MainActivity : ComponentActivity() {
    protected val vm: CameraViewModel by viewModels()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (savedInstanceState == null && intent?.action == ACTION_SLIDE_SWITCH) {
            // The system clears our task for every change of the switch, so a camera that was in front has just been
            // paused: that press means "exit". On xpeng the switch is a button, its position says nothing.
            if (SystemClock.uptimeMillis() - leftAt < SWITCH_EXIT_MS) {
                finish()
                return
            }
            vm.startIn(if (intent.getIntExtra(EXTRA_SWITCH_MODE, 1) == 2) CameraMode.VIDEO else CameraMode.PHOTO)
        }
        enableEdgeToEdge()
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContent { XpengCameraTheme { PermissionGate { CameraScreen(vm) } } }
    }

    override fun onPause() {
        super.onPause()
        leftAt = SystemClock.uptimeMillis()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        when (keyCode) {
            KeyEvent.KEYCODE_VOLUME_UP, KeyEvent.KEYCODE_VOLUME_DOWN -> {
                if (event.repeatCount == 0 && vm.onVolumeKey(keyCode == KeyEvent.KEYCODE_VOLUME_UP)) return true
                if (vm.ui.value.settings.volumeKeys != org.xpeng.camera.model.VolumeKeyAction.VOLUME) return true
            }
            KeyEvent.KEYCODE_CAMERA -> {
                if (event.repeatCount == 0) vm.onShutter()
                return true
            }
        }
        return super.onKeyDown(keyCode, event)
    }

    private companion object {
        /** RedMagic OS, SlideKeysCtrl.launchCamera(); the extra is 1 street, 2 video, 3 photo */
        const val ACTION_SLIDE_SWITCH = "QUICK_STREET"
        const val EXTRA_SWITCH_MODE = "camera_mode"
        const val SWITCH_EXIT_MS = 1000L
        var leftAt = -SWITCH_EXIT_MS
    }
}

@Composable
private fun PermissionGate(content: @Composable () -> Unit) {
    val context = LocalContext.current
    fun granted(p: String) = ContextCompat.checkSelfPermission(context, p) == PackageManager.PERMISSION_GRANTED
    var cameraGranted by remember { mutableStateOf(granted(Manifest.permission.CAMERA)) }
    val launcher = rememberLauncherForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) {
        cameraGranted = it[Manifest.permission.CAMERA] == true || granted(Manifest.permission.CAMERA)
    }
    LaunchedEffect(Unit) {
        if (!cameraGranted || !granted(Manifest.permission.RECORD_AUDIO)) {
            launcher.launch(arrayOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO))
        }
    }
    if (cameraGranted) {
        content()
    } else {
        Surface(color = MaterialTheme.colorScheme.background, modifier = Modifier.fillMaxSize()) {
            Column(
                modifier = Modifier.fillMaxSize().padding(32.dp),
                verticalArrangement = Arrangement.Center,
                horizontalAlignment = Alignment.CenterHorizontally,
            ) {
                Text(stringResource(R.string.permission_title), style = MaterialTheme.typography.headlineSmall)
                Text(stringResource(R.string.permission_text), modifier = Modifier.padding(vertical = 16.dp))
                Button(onClick = {
                    launcher.launch(arrayOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO))
                }) { Text(stringResource(R.string.permission_grant)) }
            }
        }
    }
}
