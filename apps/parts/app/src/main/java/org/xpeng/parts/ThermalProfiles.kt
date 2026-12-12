package org.xpeng.parts

import androidx.annotation.StringRes

/**
 * The xpeng thermal profiles: each is a thermal-engine config in /vendor/etc (thermal-engine-xpeng-<id>.conf,
 * tools/k66/thermal/mkprofiles.py). The ids must match the enums in odm_property_contexts. The order here is the
 * order on the pages (ids and stored values do not depend on it).
 */
enum class ThermalProfile(val id: String, @param:StringRes val title: Int, @param:StringRes val description: Int) {
    COOL("cool", R.string.profile_cool, R.string.profile_cool_desc),
    BALANCED("balanced", R.string.profile_balanced, R.string.profile_balanced_desc),
    GAMING("gaming", R.string.profile_gaming, R.string.profile_gaming_desc),
    // last: no thermal-engine limits at all (for an external cooler)
    PERFORMANCE("performance", R.string.profile_performance, R.string.profile_performance_desc);

    companion object {
        /** unset or unknown = balanced, as in init_thermal-engine.rc (${...:-balanced}) */
        fun fromId(id: String?): ThermalProfile = entries.firstOrNull { it.id == id } ?: BALANCED
        fun fromIdOrNull(id: String?): ThermalProfile? = entries.firstOrNull { it.id == id }
    }
}

/**
 * DEFAULT: the user's profile (persist.vendor.xpeng.thermal_profile). ACTIVE: what thermal-engine runs
 * (vendor.xpeng.thermal_active): init copies the default into it whenever the default changes, PerAppThermal sets it
 * while an app with its own profile is in the foreground (init_thermal-engine.rc restarts the engine on a change).
 */
object ThermalProfiles {
    const val DEFAULT = "persist.vendor.xpeng.thermal_profile"
    const val ACTIVE = "vendor.xpeng.thermal_active"

    fun default(): ThermalProfile = ThermalProfile.fromId(SysProp.get(DEFAULT))
    fun active(): ThermalProfile = ThermalProfile.fromId(SysProp.get(ACTIVE))

    /** true when the property reads back as the new default */
    fun setDefault(profile: ThermalProfile): Boolean = SysProp.set(DEFAULT, profile.id).also {
        if (it) PerAppThermal.onDefaultChanged()
    }
}
