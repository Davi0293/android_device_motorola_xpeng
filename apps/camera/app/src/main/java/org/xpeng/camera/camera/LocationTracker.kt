package org.xpeng.camera.camera

import android.Manifest
import android.annotation.SuppressLint
import android.content.Context
import android.content.pm.PackageManager
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.os.Looper
import android.util.Log

/**
 * Last known position for geotagging, followed only while the camera is open and the setting is on (fused
 * provider when the system has one, else GPS and network).
 */
class LocationTracker(private val context: Context) {
    private val manager = context.getSystemService(LocationManager::class.java)
    private val listener = LocationListener { location ->
        if (isBetter(location)) last = location
    }
    private var running = false

    @Volatile var last: Location? = null
        private set

    val permitted: Boolean
        get() = context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED ||
            context.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED

    @SuppressLint("MissingPermission")
    fun start() {
        val lm = manager ?: return
        if (running || !permitted) return
        val providers = lm.getProviders(true)
        val wanted = if (LocationManager.FUSED_PROVIDER in providers) {
            listOf(LocationManager.FUSED_PROVIDER)
        } else {
            providers.filter { it == LocationManager.GPS_PROVIDER || it == LocationManager.NETWORK_PROVIDER }
        }
        for (p in wanted) {
            try {
                lm.getLastKnownLocation(p)?.let { if (isBetter(it)) last = it }
                lm.requestLocationUpdates(p, 5_000L, 5f, listener, Looper.getMainLooper())
            } catch (e: Exception) {
                Log.w(TAG, "location provider $p", e)
            }
        }
        running = wanted.isNotEmpty()
    }

    fun stop() {
        if (!running) return
        manager?.removeUpdates(listener)
        running = false
    }

    /** A fix for geotagging: recent enough (10 min) to describe where the picture is taken. */
    fun current(): Location? = last?.takeIf { System.currentTimeMillis() - it.time < 10 * 60_000L }

    private fun isBetter(l: Location): Boolean {
        val cur = last ?: return true
        return l.time > cur.time + 30_000L || l.accuracy <= cur.accuracy || l.time >= cur.time && cur.accuracy > 100f
    }

    private companion object {
        const val TAG = "LocationTracker"
    }
}
