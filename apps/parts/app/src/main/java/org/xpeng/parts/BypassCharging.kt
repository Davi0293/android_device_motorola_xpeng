package org.xpeng.parts

import android.annotation.SuppressLint
import android.content.Context
import android.content.res.Resources
import android.hardware.display.DisplayManager
import android.provider.Settings
import android.util.Log
import android.view.Display
import kotlin.math.roundToInt

/**
 * Bypass charging: persist.vendor.xpeng.bypass_charging (0 | 1). The odm init.xpeng66.power.rc writes it to the
 * mmi_charger node bypass_charging: with a charger connected the battery is not charged and the phone runs from the
 * charger; below FLOOR_PERCENT the battery charges again up to FLOOR_PERCENT + 5.
 */
object BypassCharging {
    const val PROPERTY = "persist.vendor.xpeng.bypass_charging"
    const val FLOOR_PERCENT = 20
    const val REFILL_PERCENT = 25

    fun isOn(): Boolean = SysProp.get(PROPERTY) == "1"

    fun set(on: Boolean): Boolean = SysProp.set(PROPERTY, if (on) "1" else "0")
}

/**
 * Touch polling rate: persist.vendor.xpeng.touch_polling (default) and vendor.xpeng.touch_polling_active (active
 * foreground override). init.xpeng.rc writes active to /sys/class/touchscreen/primary/polling_rate (0 = native
 * hardware default; 120..576 = Hz cap, enabling Novatek 0x71 0x03 interpolation above 144 Hz, uncapped at 576 Hz).
 */
object TouchPolling {
    const val PROPERTY = "persist.vendor.xpeng.touch_polling"
    const val ACTIVE = "vendor.xpeng.touch_polling_active"
    val RATES = listOf(0, 120, 180, 240, 360, 480, 576)

    fun parseOrNull(raw: String?): Int? {
        val v = raw?.toIntOrNull() ?: return null
        if (v == 1) return RATES.last()
        return if (v in RATES) v else null
    }

    fun defaultHz(): Int = parseOrNull(SysProp.get(PROPERTY)) ?: 0

    fun setDefault(hz: Int): Boolean {
        val v = if (hz in RATES) hz else 0
        val ok = SysProp.set(PROPERTY, v.toString())
        if (ok) PerAppThermal.onTouchDefaultChanged()
        return ok
    }

    fun indexOf(hz: Int): Int = RATES.indexOf(hz).takeIf { it >= 0 } ?: 0

    fun label(ctx: Context, hz: Int): String = when (hz) {
        0 -> ctx.getString(R.string.touch_polling_default)
        RATES.last() -> ctx.getString(R.string.touch_polling_hz_max, hz)
        else -> ctx.getString(R.string.touch_polling_hz, hz)
    }

    fun shortLabel(ctx: Context, hz: Int): String = when (hz) {
        0 -> ctx.getString(R.string.touch_polling_default)
        else -> ctx.getString(R.string.touch_polling_hz, hz)
    }

    fun description(ctx: Context, hz: Int): String = when {
        hz == 0 -> ctx.getString(R.string.touch_polling_desc_default)
        hz <= 144 -> ctx.getString(R.string.touch_polling_desc_low, hz)
        hz >= RATES.last() -> ctx.getString(R.string.touch_polling_desc_max, hz)
        else -> ctx.getString(R.string.touch_polling_desc_mid, hz)
    }
}

/** Per-app display refresh rate override: peak Hz and whether to lock min == peak (VRR off). */
data class RefreshRateRule(val hz: Int, val locked: Boolean = false)

/**
 * Per-app display refresh rate via Settings.System.PEAK_REFRESH_RATE and MIN_REFRESH_RATE (same keys AOSPA's
 * RefreshRateSettings uses). Snapshots the user's global peak/min into SharedPreferences before applying an
 * override and restores them when leaving, so global Refresh Rate settings are never clobbered even across
 * crashes or reboots.
 */
object RefreshRates {
    private const val TAG = "XpengRefreshRates"
    private const val STATE_FILE = "refresh_rate_state"
    private const val KEY_ACTIVE = "override_active"
    private const val KEY_SAVED_PEAK = "saved_peak"
    private const val KEY_SAVED_MIN = "saved_min"
    const val MIN_SUPPORTED_HZ = 60

    fun supportedRates(ctx: Context): List<Int> {
        val dm = ctx.getSystemService(DisplayManager::class.java)
        val display = dm?.getDisplay(Display.DEFAULT_DISPLAY)
        val rates = display?.supportedModes
            ?.map { it.refreshRate.roundToInt() }
            ?.filter { it >= MIN_SUPPORTED_HZ }
            ?.distinct()
            ?.sorted()
            .orEmpty()
        return rates.ifEmpty { listOf(60, 90, 120, 144) }
    }

    @SuppressLint("DiscouragedApi")
    private fun defaultPeakFallback(ctx: Context): Float {
        val res = Resources.getSystem()
        val id = res.getIdentifier("config_defaultPeakRefreshRate", "integer", "android")
        val cfg = if (id != 0) runCatching { res.getInteger(id) }.getOrDefault(0) else 0
        return if (cfg >= MIN_SUPPORTED_HZ) cfg.toFloat() else supportedRates(ctx).last().toFloat()
    }

    private fun statePrefs(ctx: Context) =
        ctx.applicationContext.getSharedPreferences(STATE_FILE, Context.MODE_PRIVATE)

    fun currentGlobalLabel(ctx: Context): String {
        val rates = supportedRates(ctx)
        val prefs = statePrefs(ctx)
        val cr = ctx.contentResolver
        val rawPeak = if (prefs.getBoolean(KEY_ACTIVE, false)) {
            prefs.getFloat(KEY_SAVED_PEAK, defaultPeakFallback(ctx))
        } else {
            Settings.System.getFloat(cr, Settings.System.PEAK_REFRESH_RATE, defaultPeakFallback(ctx))
        }
        val rawMin = if (prefs.getBoolean(KEY_ACTIVE, false)) {
            prefs.getFloat(KEY_SAVED_MIN, 0f)
        } else {
            Settings.System.getFloat(cr, Settings.System.MIN_REFRESH_RATE, 0f)
        }
        val peakHz = when {
            rawPeak.isInfinite() || rawPeak <= 0f -> rates.last()
            else -> rates.minBy { kotlin.math.abs(it - rawPeak.roundToInt()) }
        }
        val locked = rawMin >= peakHz - 0.5f && peakHz > MIN_SUPPORTED_HZ
        return ruleLabel(ctx, RefreshRateRule(peakHz, locked))
    }

    fun ruleLabel(ctx: Context, rule: RefreshRateRule): String =
        if (rule.locked && rule.hz > MIN_SUPPORTED_HZ) ctx.getString(R.string.refresh_hz_locked, rule.hz)
        else ctx.getString(R.string.touch_polling_hz, rule.hz)

    @Synchronized
    fun applyForForeground(ctx: Context, rule: RefreshRateRule?) {
        val cr = ctx.contentResolver
        val prefs = statePrefs(ctx)
        val active = prefs.getBoolean(KEY_ACTIVE, false)
        val fallbackPeak = defaultPeakFallback(ctx)

        if (rule != null) {
            if (!active) {
                val curPeak = Settings.System.getFloat(cr, Settings.System.PEAK_REFRESH_RATE, fallbackPeak)
                val curMin = Settings.System.getFloat(cr, Settings.System.MIN_REFRESH_RATE, 0f)
                prefs.edit()
                    .putBoolean(KEY_ACTIVE, true)
                    .putFloat(KEY_SAVED_PEAK, curPeak)
                    .putFloat(KEY_SAVED_MIN, curMin)
                    .commit()
            }
            val wantPeak = rule.hz.toFloat()
            val wantMin = if (rule.locked && rule.hz > MIN_SUPPORTED_HZ) rule.hz.toFloat() else 0f
            val curPeak = Settings.System.getFloat(cr, Settings.System.PEAK_REFRESH_RATE, -1f)
            val curMin = Settings.System.getFloat(cr, Settings.System.MIN_REFRESH_RATE, -1f)
            if (curPeak != wantPeak || curMin != wantMin) {
                runCatching {
                    Settings.System.putFloat(cr, Settings.System.PEAK_REFRESH_RATE, wantPeak)
                    Settings.System.putFloat(cr, Settings.System.MIN_REFRESH_RATE, wantMin)
                    Log.i(TAG, "active refresh rate -> ${rule.hz} Hz (locked=${rule.locked && rule.hz > MIN_SUPPORTED_HZ})")
                }.onFailure { Log.w(TAG, "failed to apply refresh rate override", it) }
            }
        } else if (active) {
            val savedPeak = prefs.getFloat(KEY_SAVED_PEAK, fallbackPeak)
            val savedMin = prefs.getFloat(KEY_SAVED_MIN, 0f)
            runCatching {
                Settings.System.putFloat(cr, Settings.System.PEAK_REFRESH_RATE, savedPeak)
                Settings.System.putFloat(cr, Settings.System.MIN_REFRESH_RATE, savedMin)
                prefs.edit().putBoolean(KEY_ACTIVE, false).commit()
                Log.i(TAG, "restored system refresh rate -> peak=$savedPeak min=$savedMin")
            }.onFailure { Log.w(TAG, "failed to restore system refresh rate", it) }
        }
    }
}
