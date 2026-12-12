package org.xpeng.parts

/**
 * android.os.SystemProperties through reflection (a hidden API: this system app declares usesNonSdkApi). The odm
 * SELinux policy lets only the xpeng_parts_app domain set the xpeng properties, each limited to an enum of values.
 */
object SysProp {
    private val cls: Class<*> by lazy { Class.forName("android.os.SystemProperties") }

    fun get(name: String, default: String = ""): String = runCatching {
        cls.getMethod("get", String::class.java, String::class.java).invoke(null, name, default) as String
    }.getOrDefault(default)

    /** true when the property reads back as [value] (a refused write leaves the old value) */
    fun set(name: String, value: String): Boolean {
        runCatching { cls.getMethod("set", String::class.java, String::class.java).invoke(null, name, value) }
        return get(name) == value
    }
}
