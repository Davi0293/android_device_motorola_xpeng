package org.xpeng.parts

import android.content.Context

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
