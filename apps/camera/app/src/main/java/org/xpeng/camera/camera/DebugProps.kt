package org.xpeng.camera.camera

/** Tuning knobs for development: `adb shell setprop debug.xpcam.<name> <value>`, read at capture time. */
object DebugProps {
    fun read(): Map<String, String> = try {
        val p = ProcessBuilder("getprop").redirectErrorStream(true).start()
        p.inputStream.bufferedReader().readLines()
            .mapNotNull { Regex("""^\[debug\.xpcam\.([^\]]+)\]: \[(.*)\]$""").find(it) }
            .associate { it.groupValues[1] to it.groupValues[2] }
            .also { p.waitFor() }
    } catch (_: Exception) {
        emptyMap()
    }
}
