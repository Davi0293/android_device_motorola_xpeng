package org.xpeng.parts

import android.app.Application

/** android:persistent: the system keeps this process running, so the per-app thermal monitor always runs. */
class XpengPartsApp : Application() {
    override fun onCreate() {
        super.onCreate()
        // the main process only: the NPU service (nn.NnProvider) runs in its own process, :nn
        if (Application.getProcessName() == packageName) PerAppThermal.start(this)
    }
}
