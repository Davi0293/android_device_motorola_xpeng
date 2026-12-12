package org.xpeng.camera.camera

import android.content.Context
import android.net.Uri
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.getAndUpdate
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withLock

/**
 * Processes captured bursts in the background, for the life of the process (a shot being merged is still saved
 * when the camera is closed), so the shutter is free again as soon as the frames are in.
 *
 * At most [MAX_IN_FLIGHT] bursts are held at once (a 12-frame 12 MP burst is ~260 MB of native memory): [reserve]
 * suspends the next capture until one is saved. Merges run one at a time; each already uses every core.
 */
object ProcessingQueue {
    private const val TAG = "ProcessingQueue"
    const val MAX_IN_FLIGHT = 2

    data class Saved(val uri: Uri?, val error: String?, val mime: String = MediaSaver.MIME_JPEG)

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val slots = Semaphore(MAX_IN_FLIGHT)
    private val worker = Mutex()

    private val _processing = MutableStateFlow(0)
    /** Bursts captured and not saved yet. */
    val processing: StateFlow<Int> = _processing

    @Volatile private var appContext: Context? = null

    /** The application context, for [ProcessingService] (which keeps the process up while there is work). */
    fun attach(context: Context) {
        appContext = context.applicationContext
    }

    private val _saved = MutableSharedFlow<Saved>(extraBufferCapacity = 8)
    val saved: SharedFlow<Saved> = _saved

    /** Takes a slot for a new burst; suspends while [MAX_IN_FLIGHT] are in flight. Pair with [submit] or [cancel]. */
    suspend fun reserve() = slots.acquire()

    /** Gives a reserved slot back without processing (the capture did not happen). */
    fun cancel() = slots.release()

    /** Runs [work] (merge, encode, save: returns the saved picture) for a reserved slot. */
    fun submit(mime: String = MediaSaver.MIME_JPEG, work: suspend () -> Uri?) {
        if (_processing.getAndUpdate { it + 1 } == 0) appContext?.let { ProcessingService.start(it) }
        scope.launch {
            try {
                val uri = worker.withLock { work() }
                _saved.emit(Saved(uri, null, mime))
            } catch (e: Exception) {
                Log.e(TAG, "processing failed", e)
                _saved.emit(Saved(null, e.message ?: e.javaClass.simpleName, mime))
            } finally {
                _processing.update { it - 1 }
                slots.release()
            }
        }
    }
}
