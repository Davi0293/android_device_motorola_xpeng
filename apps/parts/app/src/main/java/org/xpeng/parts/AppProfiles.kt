package org.xpeng.parts

import android.app.ActivityManager
import android.content.Context
import android.content.SharedPreferences
import android.os.Handler
import android.os.Looper
import android.util.Log
import java.lang.reflect.Proxy

/** Per-app thermal profiles: package -> profile id (credential-protected storage of this app). */
object AppProfiles {
    private const val FILE = "app_profiles"

    private fun prefs(ctx: Context): SharedPreferences =
        ctx.applicationContext.getSharedPreferences(FILE, Context.MODE_PRIVATE)

    fun all(ctx: Context): Map<String, ThermalProfile> = prefs(ctx).all.mapNotNull { (pkg, id) ->
        ThermalProfile.fromIdOrNull(id as? String)?.let { pkg to it }
    }.toMap()

    fun get(ctx: Context, pkg: String): ThermalProfile? = ThermalProfile.fromIdOrNull(prefs(ctx).getString(pkg, null))

    /** null = the app follows the default profile */
    fun set(ctx: Context, pkg: String, profile: ThermalProfile?) {
        prefs(ctx).edit().apply { if (profile == null) remove(pkg) else putString(pkg, profile.id) }.apply()
        PerAppThermal.refresh()
    }
}

/** Per-app touch polling rate: package -> Hz from TouchPolling.RATES (null = follow default). */
object TouchAppRates {
    private const val FILE = "touch_app_rates"

    private fun prefs(ctx: Context): SharedPreferences =
        ctx.applicationContext.getSharedPreferences(FILE, Context.MODE_PRIVATE)

    fun all(ctx: Context): Map<String, Int> = prefs(ctx).all.mapNotNull { (pkg, v) ->
        val hz = (v as? Int)?.takeIf { it in TouchPolling.RATES }
        hz?.let { pkg to it }
    }.toMap()

    fun get(ctx: Context, pkg: String): Int? =
        if (prefs(ctx).contains(pkg)) prefs(ctx).getInt(pkg, -1).takeIf { it in TouchPolling.RATES } else null

    /** null = the app follows the default polling rate */
    fun set(ctx: Context, pkg: String, hz: Int?) {
        prefs(ctx).edit().apply {
            if (hz == null || hz !in TouchPolling.RATES) remove(pkg) else putInt(pkg, hz)
        }.apply()
        PerAppThermal.refresh()
    }
}

/** Per-app display refresh rate: package -> RefreshRateRule (null = follow system refresh rate). */
object AppRefreshRates {
    private const val FILE = "refresh_app_rates"

    private fun prefs(ctx: Context): SharedPreferences =
        ctx.applicationContext.getSharedPreferences(FILE, Context.MODE_PRIVATE)

    private fun parse(raw: String?, supported: List<Int>): RefreshRateRule? {
        val parts = raw?.split(':') ?: return null
        val hz = parts.getOrNull(0)?.toIntOrNull()?.takeIf { it in supported } ?: return null
        val locked = parts.getOrNull(1) == "1" && hz > RefreshRates.MIN_SUPPORTED_HZ
        return RefreshRateRule(hz, locked)
    }

    fun all(ctx: Context): Map<String, RefreshRateRule> {
        val supported = RefreshRates.supportedRates(ctx)
        return prefs(ctx).all.mapNotNull { (pkg, v) ->
            parse(v as? String, supported)?.let { pkg to it }
        }.toMap()
    }

    fun get(ctx: Context, pkg: String): RefreshRateRule? =
        parse(prefs(ctx).getString(pkg, null), RefreshRates.supportedRates(ctx))

    /** null = the app follows the system refresh rate */
    fun set(ctx: Context, pkg: String, rule: RefreshRateRule?) {
        val supported = RefreshRates.supportedRates(ctx)
        prefs(ctx).edit().apply {
            if (rule == null || rule.hz !in supported) {
                remove(pkg)
            } else {
                val lockFlag = if (rule.locked && rule.hz > RefreshRates.MIN_SUPPORTED_HZ) 1 else 0
                putString(pkg, "${rule.hz}:$lockFlag")
            }
        }.apply()
        PerAppThermal.refresh()
    }
}

/**
 * Makes vendor.xpeng.thermal_active follow the foreground app. Runs in this app's persistent process (started by
 * the system after unlock, restarted if it dies). Foreground changes come from ActivityManager's uid importance
 * listener (event driven; a SystemApi, called through reflection: PACKAGE_USAGE_STATS, privileged allowlist in
 * /odm/etc/permissions). The most recent foreground app with its own profile wins; otherwise the default. Applied
 * after SETTLE_MS without change (a trip through recents or a dialog does not restart the engine), and only when
 * the active profile actually changes.
 */
object PerAppThermal {
    private const val TAG = "XpengPerAppThermal"
    private const val IMPORTANCE_FOREGROUND = 100   // ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
    private const val SETTLE_MS = 800L
    private const val DEFAULT_SETTLE_MS = 1500L     // after a default change, init copies it first

    private val main = Handler(Looper.getMainLooper())
    private val foreground = LinkedHashSet<Int>()   // uids at foreground importance, most recent last
    private var ctx: Context? = null

    private val apply = Runnable { applyNow() }

    fun start(context: Context) {
        if (ctx != null) return
        ctx = context.applicationContext
        val am = context.getSystemService(ActivityManager::class.java)
        try {
            val listenerClass = Class.forName("android.app.ActivityManager\$OnUidImportanceListener")
            val listener = Proxy.newProxyInstance(listenerClass.classLoader, arrayOf(listenerClass)) { proxy, method, args ->
                when (method.name) {
                    "onUidImportance" -> {
                        val uid = args!![0] as Int
                        val importance = args[1] as Int
                        main.post { onImportance(uid, importance) }
                        null
                    }
                    "equals" -> proxy === args?.get(0)
                    "hashCode" -> System.identityHashCode(proxy)
                    "toString" -> TAG
                    else -> null
                }
            }
            ActivityManager::class.java.getMethod("addOnUidImportanceListener", listenerClass, Int::class.javaPrimitiveType)
                .invoke(am, listener, IMPORTANCE_FOREGROUND)
        } catch (e: Exception) {
            Log.e(TAG, "no foreground listener (privileged permission missing?): per-app profiles off", e)
            return
        }
        seed(am)
        main.post(apply)
    }

    /** the assigned apps already in front when the process (re)starts */
    private fun seed(am: ActivityManager) {
        val c = ctx ?: return
        val getImportance = runCatching {
            ActivityManager::class.java.getMethod("getUidImportance", Int::class.javaPrimitiveType)
        }.getOrNull() ?: return
        for (pkg in AppProfiles.all(c).keys + TouchAppRates.all(c).keys + AppRefreshRates.all(c).keys) {
            val uid = runCatching { c.packageManager.getPackageUid(pkg, 0) }.getOrNull() ?: continue
            val importance = runCatching { getImportance.invoke(am, uid) as Int }.getOrNull() ?: continue
            if (importance <= IMPORTANCE_FOREGROUND) foreground.add(uid)
        }
    }

    private fun onImportance(uid: Int, importance: Int) {
        foreground.remove(uid)
        if (importance <= IMPORTANCE_FOREGROUND) foreground.add(uid)
        schedule(SETTLE_MS)
    }

    /** an app's profile changed */
    fun refresh() = schedule(0)

    /** the user changed the default: init copies it to the active profile; check afterwards */
    fun onDefaultChanged() = schedule(DEFAULT_SETTLE_MS)

    /** the user changed the default touch polling rate: init copies it to active; check afterwards */
    fun onTouchDefaultChanged() = schedule(DEFAULT_SETTLE_MS)

    private fun schedule(delay: Long) {
        main.removeCallbacks(apply)
        main.postDelayed(apply, delay)
    }

    private fun applyNow() {
        val c = ctx ?: return
        val pm = c.packageManager
        val assigned = AppProfiles.all(c)
        val target = foreground.reversed().firstNotNullOfOrNull { uid ->
            pm.getPackagesForUid(uid)?.firstNotNullOfOrNull { assigned[it] }
        } ?: ThermalProfiles.default()
        if (SysProp.get(ThermalProfiles.ACTIVE) != target.id) {
            val ok = SysProp.set(ThermalProfiles.ACTIVE, target.id)
            Log.i(TAG, "active profile -> ${target.id}" + if (ok) "" else " (refused)")
        }

        val touchAssigned = TouchAppRates.all(c)
        val targetTouch = foreground.reversed().firstNotNullOfOrNull { uid ->
            pm.getPackagesForUid(uid)?.firstNotNullOfOrNull { touchAssigned[it] }
        } ?: TouchPolling.defaultHz()
        val wantTouch = targetTouch.toString()
        if (SysProp.get(TouchPolling.ACTIVE) != wantTouch) {
            val ok = SysProp.set(TouchPolling.ACTIVE, wantTouch)
            Log.i(TAG, "active touch polling -> $wantTouch Hz" + if (ok) "" else " (refused)")
        }

        val refreshAssigned = AppRefreshRates.all(c)
        val targetRefresh = foreground.reversed().firstNotNullOfOrNull { uid ->
            pm.getPackagesForUid(uid)?.firstNotNullOfOrNull { refreshAssigned[it] }
        }
        RefreshRates.applyForForeground(c, targetRefresh)
    }
}
