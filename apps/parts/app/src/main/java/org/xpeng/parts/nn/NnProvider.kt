package org.xpeng.parts.nn

import android.content.ComponentCallbacks2.TRIM_MEMORY_BACKGROUND
import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.os.SharedMemory
import android.os.SystemClock
import android.util.Log
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Properties

/**
 * The NPU service, in its own process (:nn): models on the Hexagon V68 NPU (cDSP) through ONNX Runtime + QNN in
 * libxpnn. ROM side: the runtime and the models ship in system_ext with this app (nn/build-nn.sh), so the camera app
 * carries none of them.
 *
 * Models ([MODELS]): "depth" (Depth-Anything-V2: relative depth of a picture) and "denoise" (NAFNet-SIDD: an image
 * to image denoiser on 256 x 256 tiles). Each loads on first use (or "warmup") and unloads on its own.
 *
 * - call("info"[, model]): version, the models, the model's (default depth) input/output sizes, whether it is loaded.
 * - call("warmup"[, model]): load the model (default depth) now, so that the next call is fast. Returns load_ms.
 * - call("depth", extras): "rgba" = SharedMemory holding an RGBA8888 image of "width" x "height" (at most 4096 each;
 *   "stride" = bytes per row, default width * 4); "out" = SharedMemory of at least output_width * output_height
 *   floats, which receives the relative inverse depth (larger = nearer; arbitrary scale and offset), row major, at
 *   the model's output size (the image is stretched to the model's input: the aspect ratio is not kept). Returns
 *   ok, output_width/height, min, max, pre_ms, run_ms, post_ms, total_ms (and load_ms when it loaded the model); or
 *   ok = false with error.
 * - call("denoise", extras): "rgba", "width", "height", "stride" as for depth (at most 4096 x 4096); "out" =
 *   SharedMemory of at least width * height * 4 bytes, which receives the denoised RGBA8888 image (rows width * 4
 *   bytes, alpha 255); "overlap" = pixels shared by neighbouring tiles (default 32). The model sees the image at the
 *   size it is sent: the caller chooses the scale. Returns ok, tiles, run_ms (the NPU), total_ms (and load_ms).
 * - call("release"[, model]): unload that model now, or all of them.
 * - call("selftest"[, model]): runs on a synthetic image, for adb (unloads again if it loaded the model):
 *   adb shell content call --uri content://org.xpeng.parts.nn --method selftest [--arg denoise]
 *
 * Callers: org.xpeng.camera, the system, this app; "selftest" also the shell.
 * Client protocol: hold an unstable client (ContentResolver.acquireUnstableContentProviderClient) for as long as
 * a model may be wanted (the camera: while Portrait mode is open, or while a dark shot is processed), call "warmup"
 * when taking it and "release" before closing it. While a client holds it, this process runs at the client's priority
 * (foreground: the big cores, not frozen); without one it is a cached process that the system freezes within seconds,
 * so a timer cannot unload the models then: the client's "release", or [onTrimMemory] if the system sends it, does.
 * The idle timer ([IDLE_MS]) only covers a client that keeps the connection but stops calling. Unstable: if this
 * process dies (a crash in the native runtime), the call fails with a DeadObjectException instead of the system
 * killing the client.
 */
class NnProvider : ContentProvider() {
    /** A model of /system_ext/etc/xpeng/nn/<name>/<name>.properties and its session (guarded by [lock]). */
    private class Model(val name: String) {
        val props: Properties by lazy {
            Properties().apply { File(dir, "$name.properties").inputStream().use { load(it) } }
        }
        val dir get() = File(MODEL_ROOT, name)
        var net = 0L
        var outW = 0
        var outH = 0
        var outC = 0
        fun int(key: String) = props.getProperty(key).toInt()
    }

    private val lock = Any()
    private val models = MODELS.associateWith { Model(it) }
    private val handler by lazy { Handler(Looper.getMainLooper()) }
    private val idleUnload = Runnable { synchronized(lock) { models.values.forEach { unloadLocked(it, "idle") } } }

    override fun onCreate() = true

    /** cached (no client holds the provider any more): free the models and the DSP memory before the freezer stops us */
    override fun onTrimMemory(level: Int) {
        if (level >= TRIM_MEMORY_BACKGROUND) synchronized(lock) { models.values.forEach { unloadLocked(it, "trim $level") } }
    }

    private fun model(name: String?): Model =
        models[name ?: "depth"] ?: throw IllegalArgumentException("unknown model $name (${MODELS.joinToString()})")

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
        if (!callerAllowed(method == "selftest")) {
            throw SecurityException("$AUTHORITY: $CAMERA, the system or (selftest) the shell only")
        }
        val result = when (method) {
            "info" -> info(model(arg))
            "warmup" -> model(arg).let { m -> attempt { putFloat("load_ms", synchronized(lock) { loadLocked(m) }) } }
            "depth" -> depth(extras ?: throw IllegalArgumentException("depth: extras expected"))
            "denoise" -> denoise(extras ?: throw IllegalArgumentException("denoise: extras expected"))
            "vfi" -> vfi(extras ?: throw IllegalArgumentException("vfi: extras expected"))
            "release" -> {
                synchronized(lock) {
                    if (arg == null) models.values.forEach { unloadLocked(it, "release") } else unloadLocked(model(arg), "release")
                }
                Bundle().apply { putBoolean("ok", true) }
            }
            "selftest" -> selftest(model(arg))
            else -> return null
        }
        if (method != "release" && method != "info") {
            handler.removeCallbacks(idleUnload)
            handler.postDelayed(idleUnload, IDLE_MS)
        }
        return result
    }

    private fun info(m: Model) = Bundle().apply {
        putInt("version", VERSION)
        putStringArray("models", MODELS.toTypedArray())
        putString("model", m.props.getProperty("name"))
        putInt("input_width", m.int("input_width"))
        putInt("input_height", m.int("input_height"))
        putInt("output_width", m.int("output_width"))
        putInt("output_height", m.int("output_height"))
        putString(
            "output",
            when (m.name) {
                "depth" -> "float32 relative inverse depth (larger = nearer), row major"
                "vfi" -> "float32 5 x H x W (f0x, f0y, f1x, f1y, mask)"
                else -> "RGBA8888"
            },
        )
        putBoolean("loaded", synchronized(lock) { m.net != 0L })
        putString("lib_dir", libDir().path)
    }

    /** loads the model when it is not loaded; the time it took in ms (0 when it was loaded) */
    private fun loadLocked(m: Model): Float {
        if (m.net != 0L) return 0f
        val t0 = SystemClock.elapsedRealtimeNanos()
        val lib = libDir()
        XpNn.load(lib)
        val p = m.props
        val romDsp = File(MODEL_ROOT, "dsp")
        val dspDir = if (romDsp.isDirectory) romDsp else lib
        val n = XpNn.open(
            File(m.dir, p.getProperty("model")).path, lib.path,
            // the DSP loader's path: our skel first, then the unsigned PD shell and the DSP C++ runtime. Not
            // /vendor/lib/rfsa/adsp: it holds the vendor's QNN 1.9 skel.
            "${dspDir.path};/vendor/dsp/cdsp;/vendor/dsp", "burst",
            p.getProperty("input_scale").toFloat(), p.getProperty("input_zero_point").toInt(),
            p.getProperty("output_scale").toFloat(), p.getProperty("output_zero_point").toInt(),
        )
        val s = XpNn.shape(n)
        if (s[2] != m.int("output_width") || s[3] != m.int("output_height")) {
            XpNn.close(n)
            throw IllegalStateException("model output ${s[2]}x${s[3]} differs from ${m.name}.properties")
        }
        m.net = n
        m.outW = s[2]
        m.outH = s[3]
        m.outC = s[4]
        val ms = (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f
        Log.i(TAG, "${m.name} loaded in %.0f ms (%s)".format(ms, lib))
        return ms
    }

    private fun unloadLocked(m: Model, why: String) {
        if (m.net == 0L) return
        XpNn.close(m.net)
        m.net = 0L
        Log.i(TAG, "${m.name} unloaded ($why)")
    }

    /** the image extras of depth/denoise, checked: width, height, stride */
    private fun imageArgs(what: String, extras: Bundle, rgba: SharedMemory): Triple<Int, Int, Int> {
        val w = extras.getInt("width")
        val h = extras.getInt("height")
        val stride = extras.getInt("stride", w * 4)
        require(w in 1..MAX_SIDE && h in 1..MAX_SIDE) { "$what: width and height must be 1..$MAX_SIDE" }
        require(stride >= w * 4) { "$what: stride < width * 4" }
        require(rgba.size.toLong() >= stride.toLong() * (h - 1) + w * 4L) { "$what: rgba is smaller than the image" }
        return Triple(w, h, stride)
    }

    private fun depth(extras: Bundle): Bundle {
        val rgba = extras.getParcelable("rgba", SharedMemory::class.java)
        val out = extras.getParcelable("out", SharedMemory::class.java)
        try {
            require(rgba != null && out != null) { "depth: rgba and out (SharedMemory) expected" }
            val (w, h, stride) = imageArgs("depth", extras, rgba)
            val m = model("depth")
            return attempt {
                val t0 = SystemClock.elapsedRealtimeNanos()
                synchronized(lock) {
                    val load = loadLocked(m)
                    if (load > 0) putFloat("load_ms", load)
                    require(out.size.toLong() >= m.outW.toLong() * m.outH * 4) { "depth: out must hold ${m.outW}x${m.outH} floats" }
                    val src = rgba.mapReadOnly()
                    val dst = out.mapReadWrite()
                    try {
                        putRun(m, XpNn.run(m.net, src, w, h, stride, dst))
                    } finally {
                        SharedMemory.unmap(src)
                        SharedMemory.unmap(dst)
                    }
                }
                putFloat("total_ms", (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f)
            }
        } finally {
            rgba?.close()
            out?.close()
        }
    }

    private fun denoise(extras: Bundle): Bundle {
        val rgba = extras.getParcelable("rgba", SharedMemory::class.java)
        val out = extras.getParcelable("out", SharedMemory::class.java)
        try {
            require(rgba != null && out != null) { "denoise: rgba and out (SharedMemory) expected" }
            val (w, h, stride) = imageArgs("denoise", extras, rgba)
            require(out.size.toLong() >= w.toLong() * h * 4) { "denoise: out must hold ${w}x$h RGBA pixels" }
            val overlap = extras.getInt("overlap", 32)
            val m = model("denoise")
            return attempt {
                val t0 = SystemClock.elapsedRealtimeNanos()
                synchronized(lock) {
                    val load = loadLocked(m)
                    if (load > 0) putFloat("load_ms", load)
                    val src = rgba.mapReadOnly()
                    val dst = out.mapReadWrite()
                    try {
                        val r = XpNn.tiles(m.net, src, w, h, stride, dst, w * 4, overlap)
                        putInt("tiles", r[0].toInt())
                        putFloat("run_ms", r[1] / 1000)
                    } finally {
                        SharedMemory.unmap(src)
                        SharedMemory.unmap(dst)
                    }
                }
                putFloat("total_ms", (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f)
            }
        } finally {
            rgba?.close()
            out?.close()
        }
    }

    private fun vfi(extras: Bundle): Bundle {
        val rgba0 = extras.getParcelable("rgba0", SharedMemory::class.java)
        val rgba1 = extras.getParcelable("rgba1", SharedMemory::class.java)
        val out = extras.getParcelable("out", SharedMemory::class.java)
        try {
            require(rgba0 != null && rgba1 != null && out != null) { "vfi: rgba0, rgba1 and out (SharedMemory) expected" }
            val (w, h, stride) = imageArgs("vfi", extras, rgba0)
            require(rgba1.size.toLong() >= stride.toLong() * (h - 1) + w * 4L) { "vfi: rgba1 is smaller than the image" }
            val m = model("vfi")
            return attempt {
                val t0 = SystemClock.elapsedRealtimeNanos()
                synchronized(lock) {
                    val load = loadLocked(m)
                    if (load > 0) putFloat("load_ms", load)
                    require(out.size.toLong() >= 5L * m.outW * m.outH * 4) { "vfi: out must hold 5x${m.outW}x${m.outH} floats" }
                    val src0 = rgba0.mapReadOnly()
                    val src1 = rgba1.mapReadOnly()
                    val dst = out.mapReadWrite()
                    try {
                        val r = XpNn.vfi(m.net, src0, src1, w, h, stride, dst)
                        putInt("output_width", m.outW)
                        putInt("output_height", m.outH)
                        putFloat("pre_ms", r[0] / 1000)
                        putFloat("run_ms", r[1] / 1000)
                    } finally {
                        SharedMemory.unmap(src0)
                        SharedMemory.unmap(src1)
                        SharedMemory.unmap(dst)
                    }
                }
                putFloat("total_ms", (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f)
            }
        } finally {
            rgba0?.close()
            rgba1?.close()
            out?.close()
        }
    }

    private fun selftest(m: Model): Bundle = attempt {
        val w = 640
        val h = 480
        val img = ByteBuffer.allocateDirect(w * h * 4)
        var seed = 1
        for (y in 0 until h) for (x in 0 until w) {
            // a horizontal gradient with a bright square in the middle (and some noise for the denoiser)
            val square = x in 220 until 420 && y in 140 until 340
            seed = seed * 1103515245 + 12345
            val v = ((if (square) 230 else x * 200 / w) + ((seed ushr 16) and 31) - 16).coerceIn(0, 255)
            img.put((v).toByte()).put((v / 2).toByte()).put((255 - v).toByte()).put(255.toByte())
        }
        img.rewind()
        val runs = StringBuilder()
        synchronized(lock) {
            val load = loadLocked(m)
            putFloat("load_ms", load)
            repeat(3) {
                val t0 = SystemClock.elapsedRealtimeNanos()
                if (m.outC == 5) {
                    val out = ByteBuffer.allocateDirect(5 * m.outW * m.outH * 4).order(ByteOrder.nativeOrder())
                    val r = XpNn.vfi(m.net, img, img, w, h, w * 4, out)
                    runs.append("pre %.1f run %.1f total %.1f ms; ".format(
                        r[0] / 1000, r[1] / 1000, (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f))
                } else if (m.outC == 3) {
                    val out = ByteBuffer.allocateDirect(w * h * 4)
                    val r = XpNn.tiles(m.net, img, w, h, w * 4, out, w * 4, 32)
                    runs.append("%d tiles: NPU %.1f total %.1f ms; ".format(
                        r[0].toInt(), r[1] / 1000, (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f))
                } else {
                    val out = ByteBuffer.allocateDirect(m.outW * m.outH * 4).order(ByteOrder.nativeOrder())
                    val r = XpNn.run(m.net, img, w, h, w * 4, out)
                    runs.append("pre %.1f run %.1f post %.1f total %.1f ms; ".format(
                        r[0] / 1000, r[1] / 1000, r[2] / 1000, (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f))
                    putRun(m, r)
                }
            }
            if (load > 0) unloadLocked(m, "selftest")
        }
        putString("model", m.name)
        putString("runs", runs.toString().trimEnd(' ', ';'))
        putString("lib_dir", libDir().path)
    }

    private fun Bundle.putRun(m: Model, r: FloatArray) {
        putInt("output_width", m.outW)
        putInt("output_height", m.outH)
        putFloat("pre_ms", r[0] / 1000)
        putFloat("run_ms", r[1] / 1000)
        putFloat("post_ms", r[2] / 1000)
        putFloat("min", r[3])
        putFloat("max", r[4])
    }

    /** runs [block] into a result Bundle with ok = true, or returns ok = false and the error (native/runtime failures) */
    private inline fun attempt(block: Bundle.() -> Unit): Bundle = try {
        Bundle().apply { block(); putBoolean("ok", true) }
    } catch (e: IllegalArgumentException) {
        throw e
    } catch (e: RuntimeException) {
        Log.e(TAG, "failed", e)
        Bundle().apply {
            putBoolean("ok", false)
            putString("error", e.message ?: e.toString())
        }
    }

    /** the app's native library dir: /system_ext/priv-app/XpengParts/lib/arm64 (nn/build-nn.sh) */
    private fun libDir(): File {
        val info = requireNotNull(context).applicationInfo
        val native = info.nativeLibraryDir?.let(::File)
        if (native != null && File(native, "libxpnn.so").isFile) return native
        return File(File(info.sourceDir).parentFile, "lib/arm64")
    }

    private fun callerAllowed(shellToo: Boolean): Boolean {
        val uid = Binder.getCallingUid()
        if (uid == Process.SYSTEM_UID || uid == Process.myUid()) return true
        if (shellToo && uid == Process.SHELL_UID) return true
        val pkgs = context?.packageManager?.getPackagesForUid(uid) ?: return false
        return CAMERA in pkgs && callingPackage == CAMERA
    }

    override fun query(uri: Uri, projection: Array<out String>?, selection: String?, selectionArgs: Array<out String>?,
                       sortOrder: String?): Cursor? = null
    override fun getType(uri: Uri): String? = null
    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
    override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0

    companion object {
        const val AUTHORITY = "org.xpeng.parts.nn"
        const val CAMERA = "org.xpeng.camera"
        /** 1: depth only (Parts 1.9); 2: models by name, denoise; 3: vfi (RIFE flow+mask) */
        const val VERSION = 3
        val MODELS = listOf("depth", "denoise", "vfi")
        private const val TAG = "XpengNn"
        private const val MODEL_ROOT = "/system_ext/etc/xpeng/nn"
        private const val IDLE_MS = 60_000L
        private const val MAX_SIDE = 4096
    }
}
