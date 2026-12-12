package org.xpeng.camera.camera

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.IBinder
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import org.xpeng.camera.R

/**
 * Keeps the process at foreground-service priority while [ProcessingQueue] has work, so a shot still being merged
 * (or a 960 fps clip being interpolated) survives the user switching to the gallery right away: a cached
 * background process is the first one the system kills for memory, and a burst holds hundreds of MB.
 */
class ProcessingService : Service() {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main)

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        try {
            startForeground(NOTIFICATION_ID, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROCESSING)
        } catch (e: Exception) {
            Log.w(TAG, "cannot go foreground", e)
            stopSelf()
            return START_NOT_STICKY
        }
        scope.launch {
            ProcessingQueue.processing.first { it == 0 }
            // only the latest start stops the service: a shot submitted meanwhile started it again
            if (stopSelfResult(startId)) stopForeground(STOP_FOREGROUND_REMOVE)
        }
        return START_NOT_STICKY
    }

    override fun onTimeout(startId: Int, fgsType: Int) {
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    override fun onDestroy() {
        scope.cancel()
        super.onDestroy()
    }

    private fun notification(): Notification {
        val nm = getSystemService(NotificationManager::class.java)
        if (nm.getNotificationChannel(CHANNEL) == null) {
            nm.createNotificationChannel(
                NotificationChannel(CHANNEL, getString(R.string.processing_channel), NotificationManager.IMPORTANCE_MIN),
            )
        }
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_stat_processing)
            .setContentTitle(getString(R.string.processing_notification))
            .setOngoing(true)
            .setProgress(0, 0, true)
            .build()
    }

    companion object {
        private const val TAG = "ProcessingService"
        private const val CHANNEL = "processing"
        private const val NOTIFICATION_ID = 1

        /** Called when the queue gets work, right after a capture (the app is in front then). */
        fun start(context: Context) {
            try {
                context.startForegroundService(Intent(context, ProcessingService::class.java))
            } catch (e: Exception) {
                // started from the background (not allowed): the work still runs, at normal priority
                Log.w(TAG, "not started: $e")
            }
        }
    }
}
