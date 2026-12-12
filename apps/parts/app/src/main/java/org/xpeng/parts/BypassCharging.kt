package org.xpeng.parts

/**
 * Bypass charging: persist.vendor.xpeng.bypass_charging (0 | 1). The odm init.xpeng66.power.rc writes it to the
 * mmi_charger node bypass_charging: with a charger connected the battery is not charged and the phone runs from the
 * charger; below FLOOR_PERCENT the battery charges again up to FLOOR_PERCENT + 5 (tools/k66/patches/mmi_charger).
 */
object BypassCharging {
    const val PROPERTY = "persist.vendor.xpeng.bypass_charging"
    const val FLOOR_PERCENT = 20
    const val REFILL_PERCENT = 25

    fun isOn(): Boolean = SysProp.get(PROPERTY) == "1"

    fun set(on: Boolean): Boolean = SysProp.set(PROPERTY, if (on) "1" else "0")
}
