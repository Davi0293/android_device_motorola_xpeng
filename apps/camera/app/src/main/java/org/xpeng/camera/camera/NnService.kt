package org.xpeng.camera.camera

import android.content.ContentProviderClient
import android.content.ContentResolver
import android.content.Context
import android.os.Bundle
import android.os.DeadObjectException
import android.os.SharedMemory
import android.util.Log
import java.util.concurrent.Executors

/**
 * org.xpeng.parts' NPU service (content://org.xpeng.parts.nn): models on the Hexagon NPU, ROM side (the runtime and
 * the models ship with the ROM; this app only sends pictures and carries no proprietary libraries).
 * - [DEPTH] (Parts 1.9+): relative depth from Depth-Anything-V2 (Portrait mode).
 * - [DENOISE] (Parts 1.10+, service version 2): NAFNet-SIDD over an image of any size, in tiles ([Denoise]).
 *
 * The service's protocol: hold an unstable client while a model may be wanted (the service then runs at this app's
 * priority; without a client it is a cached process that the system freezes), warm the model up when taking it,
 * release it when done. References are counted per model: Portrait holds [DEPTH] while it is open and per shot being
 * processed, a dark shot holds [DENOISE] until it is saved; a model's last release unloads it, the last release of
 * all lets the service go. Binder calls run one at a time on a thread of their own, so a release never overtakes the
 * warm-up or a call queued before it.
 */
object NnService {
    private const val TAG = "NnService"
    private const val AUTHORITY = "org.xpeng.parts.nn"
    const val DEPTH = "depth"
    const val DENOISE = "denoise"
    const val VFI = "vfi"

    /** Model input and output sizes. */
    data class Sizes(val inW: Int, val inH: Int, val outW: Int, val outH: Int)

    data class Result(val width: Int, val height: Int, val runMs: Float, val totalMs: Float, val loadMs: Float)

    data class DenoiseResult(val tiles: Int, val runMs: Float, val totalMs: Float, val loadMs: Float)

    data class VfiResult(val width: Int, val height: Int, val preMs: Float, val runMs: Float, val totalMs: Float, val loadMs: Float)

    private val calls = Executors.newSingleThreadExecutor { Thread(it, "xpcam-nn") }
    private var resolver: ContentResolver? = null
    private var client: ContentProviderClient? = null
    private val users = HashMap<String, Int>()
    /** the service's version, asked once per connection (1: depth only, 2: denoise, 3: vfi) */
    private var version = 0
    @Volatile private var sizes: Sizes? = null
    @Volatile private var vfiSizesCache: Sizes? = null

    /** Whether this ROM has the NPU service (a package manager query: no binder call to the service). */
    fun available(context: Context): Boolean = context.packageManager.resolveContentProvider(AUTHORITY, 0) != null

    /**
     * Takes a reference on [model]; false when this ROM has no NPU service. Does not block: connecting (which may
     * start the service's process) and loading the model happen on the calls thread. A model the service does not
     * have (an older ROM) is not loaded, and calls on it fail.
     */
    fun acquire(context: Context, model: String): Boolean {
        if (!available(context)) return false
        val first = synchronized(this) {
            resolver = context.applicationContext.contentResolver
            val n = (users[model] ?: 0) + 1
            users[model] = n
            n == 1
        }
        if (first) {
            calls.execute {
                if (synchronized(this) { (users[model] ?: 0) == 0 }) return@execute
                if (!hasModel(model)) {
                    Log.w(TAG, "the NPU service has no $model model (version $version)")
                    return@execute
                }
                val b = call("warmup", model, null)
                Log.i(TAG, "$model warm-up: ${b?.getFloat("load_ms")?.let { "%.0f ms".format(it) } ?: b?.getString("error")}")
            }
        }
        return true
    }

    /** Gives a reference on [model] back; its last one unloads it, the last of all lets the service go. */
    fun release(model: String) {
        synchronized(this) {
            val n = users[model] ?: return
            if (n > 1) {
                users[model] = n - 1
                return
            }
            users.remove(model)
        }
        calls.execute {
            // taken again meanwhile: keep it
            if (synchronized(this) { users.containsKey(model) }) return@execute
            val c = synchronized(this) { client } ?: return@execute
            // a version 1 service ignores the name: its release would unload depth, which may still be in use
            if (hasModel(model)) runCatching { c.call("release", model, null) }
            synchronized(this) {
                if (users.isNotEmpty() || client !== c) return@execute
                client = null
                version = 0
            }
            c.close()
        }
    }

    /** The depth model's sizes (asked once); null without the service. Call while holding a [DEPTH] reference. */
    fun sizes(): Sizes? = sizes ?: calls.submit<Bundle?> { call("info", DEPTH, null) }.get()?.let {
        Sizes(it.getInt("input_width"), it.getInt("input_height"), it.getInt("output_width"), it.getInt("output_height"))
            .takeIf { s -> s.inW > 0 && s.inH > 0 && s.outW > 0 && s.outH > 0 }
    }?.also { sizes = it }

    /**
     * Depth of the RGBA picture in [rgba] (w x h, tightly packed) into [out] (output width x height floats, larger =
     * nearer). Call while holding a [DEPTH] reference; throws when the service fails.
     */
    fun depth(rgba: SharedMemory, w: Int, h: Int, out: SharedMemory): Result {
        val extras = Bundle().apply {
            putParcelable("rgba", rgba)
            putInt("width", w)
            putInt("height", h)
            putParcelable("out", out)
        }
        val b = calls.submit<Bundle?> { call("depth", null, extras) }.get() ?: throw IllegalStateException("no depth service")
        if (!b.getBoolean("ok")) throw IllegalStateException(b.getString("error") ?: "depth failed")
        return Result(
            b.getInt("output_width"), b.getInt("output_height"), b.getFloat("run_ms"), b.getFloat("total_ms"),
            b.getFloat("load_ms"),
        )
    }

    /**
     * Denoises the RGBA picture in [rgba] (w x h, tightly packed) into [out] (the same size, RGBA). Call while holding
     * a [DENOISE] reference; throws when the service fails or has no denoiser.
     */
    fun denoise(rgba: SharedMemory, w: Int, h: Int, out: SharedMemory): DenoiseResult {
        val extras = Bundle().apply {
            putParcelable("rgba", rgba)
            putInt("width", w)
            putInt("height", h)
            putParcelable("out", out)
        }
        val b = calls.submit<Bundle?> {
            if (hasModel(DENOISE)) call("denoise", null, extras) else null
        }.get() ?: throw IllegalStateException("no denoise service")
        if (!b.getBoolean("ok")) throw IllegalStateException(b.getString("error") ?: "denoise failed")
        return DenoiseResult(b.getInt("tiles"), b.getFloat("run_ms"), b.getFloat("total_ms"), b.getFloat("load_ms"))
    }

    /** The VFI model's sizes (asked once); null when unavailable. Call while holding a [VFI] reference. */
    fun vfiSizes(): Sizes? = vfiSizesCache ?: calls.submit<Bundle?> {
        if (hasModel(VFI)) call("info", VFI, null) else null
    }.get()?.let {
        Sizes(it.getInt("input_width"), it.getInt("input_height"), it.getInt("output_width"), it.getInt("output_height"))
            .takeIf { s -> s.inW > 0 && s.inH > 0 && s.outW > 0 && s.outH > 0 }
    }?.also { vfiSizesCache = it }

    /**
     * Computes bidirectional optical flow + occlusion mask for RGBA frames [rgba0], [rgba1] ([w] x [h], tightly packed)
     * into [out] (5 x outW x outH float32 planes: f0x, f0y, f1x, f1y, mask). Call while holding a [VFI] reference.
     */
    fun vfi(rgba0: SharedMemory, rgba1: SharedMemory, w: Int, h: Int, out: SharedMemory): VfiResult {
        val extras = Bundle().apply {
            putParcelable("rgba0", rgba0)
            putParcelable("rgba1", rgba1)
            putInt("width", w)
            putInt("height", h)
            putParcelable("out", out)
        }
        val b = calls.submit<Bundle?> {
            if (hasModel(VFI)) call("vfi", null, extras) else null
        }.get() ?: throw IllegalStateException("no vfi service")
        if (!b.getBoolean("ok")) throw IllegalStateException(b.getString("error") ?: "vfi failed")
        return VfiResult(
            b.getInt("output_width"), b.getInt("output_height"), b.getFloat("pre_ms"),
            b.getFloat("run_ms"), b.getFloat("total_ms"), b.getFloat("load_ms"),
        )
    }

    // on the calls thread: whether the connected service has [model] (1: depth, 2: +denoise, 3: +vfi)
    private fun hasModel(model: String): Boolean {
        if (model == DEPTH) return true
        if (version == 0) version = call("info", null, null)?.getInt("version", 1) ?: 0
        return when (model) {
            VFI -> version >= 3
            DENOISE -> version >= 2
            else -> version >= 2
        }
    }

    // on the calls thread; reconnects once if the service's process died
    private fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
        repeat(2) {
            val c = synchronized(this) {
                client ?: resolver?.takeIf { users.isNotEmpty() }?.acquireUnstableContentProviderClient(AUTHORITY)
                    ?.also { client = it }
            } ?: return null
            try {
                return c.call(method, arg, extras)
            } catch (e: DeadObjectException) {
                Log.w(TAG, "NPU service died during $method, reconnecting")
                synchronized(this) {
                    if (client === c) {
                        client = null
                        version = 0
                    }
                }
                c.close()
            } catch (e: Exception) {
                Log.w(TAG, "$method failed", e)
                return null
            }
        }
        return null
    }
}
