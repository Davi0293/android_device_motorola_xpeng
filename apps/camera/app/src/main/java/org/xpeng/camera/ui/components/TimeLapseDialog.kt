package org.xpeng.camera.ui.components

import android.graphics.Bitmap
import android.graphics.SurfaceTexture
import android.media.MediaPlayer
import android.media.PlaybackParams
import android.view.Surface
import android.view.TextureView
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Check
import androidx.compose.material.icons.rounded.DeleteOutline
import androidx.compose.material.icons.rounded.Pause
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.Schedule
import androidx.compose.material3.Button
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface as M3Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import org.xpeng.camera.R
import org.xpeng.camera.model.TIMELAPSE_SPEEDS
import org.xpeng.camera.ui.PendingTimeLapse
import org.xpeng.camera.ui.TimeLapseExportState

/**
 * Post-recording popup shown right after stopping a time-lapse recording (the slow-motion popup's layout): preview
 * the clip, pick the speed and, on the filmstrip, which part is sped up (the whole clip by default), then save or
 * discard. The preview plays the selected part fast: with the player's own speed up to [PREVIEW_MAX_RATE]x, by
 * skipping ahead past that.
 */
@Composable
fun TimeLapseDialog(
    pending: PendingTimeLapse,
    onSave: (startFraction: Float, endFraction: Float, speed: Int) -> Unit,
    onDiscard: () -> Unit,
) {
    BackHandler { onDiscard() }

    val durationMs = pending.durationMs.coerceAtLeast(200L)
    val minSpan = (1_000f / durationMs).coerceIn(0.04f, 0.5f)
    val speeds = TIMELAPSE_SPEEDS
    var speed by remember(pending.file) {
        mutableIntStateOf(if (pending.speed in speeds) pending.speed else speeds.first())
    }
    var startFrac by remember(pending.file) { mutableFloatStateOf(0f) }
    var endFrac by remember(pending.file) { mutableFloatStateOf(1f) }
    var playhead by remember(pending.file) { mutableFloatStateOf(0f) }
    var playing by remember(pending.file) { mutableStateOf(true) }
    var thumbs by remember(pending.file) { mutableStateOf<List<Bitmap>>(emptyList()) }

    val latestStart by rememberUpdatedState(startFrac)
    val latestEnd by rememberUpdatedState(endFrac)
    val latestPlaying by rememberUpdatedState(playing)
    val latestSpeed by rememberUpdatedState(speed)

    LaunchedEffect(pending.file) {
        thumbs = withContext(Dispatchers.IO) { extractFilmstrip(pending.file.absolutePath, durationMs, 9) }
    }

    var player by remember(pending.file) { mutableStateOf<MediaPlayer?>(null) }
    var playerSurface by remember(pending.file) { mutableStateOf<Surface?>(null) }
    // a skip-ahead seek in flight (the next waits for it)
    var seeking by remember(pending.file) { mutableStateOf(false) }

    DisposableEffect(pending.file) {
        onDispose {
            runCatching { player?.stop() }
            runCatching { player?.release() }
            player = null
            playerSurface?.release()
            playerSurface = null
        }
    }

    // Playhead tracker; inside [startFrac..endFrac] the preview runs at the chosen speed
    LaunchedEffect(player) {
        val mp = player ?: return@LaunchedEffect
        mp.setOnSeekCompleteListener { seeking = false }
        // 0: 1x, 1: player rate, 2: skipping ahead
        var mode = -1
        var modeSpeed = 0
        var lastTick = System.nanoTime()
        while (true) {
            delay(40)
            val now = System.nanoTime()
            val tickMs = (now - lastTick) / 1_000_000L
            lastTick = now
            if (!latestPlaying) continue
            val dur = runCatching { mp.duration }.getOrDefault(0).coerceAtLeast(1)
            val pos = runCatching { mp.currentPosition }.getOrDefault(0).coerceIn(0, dur)
            val frac = pos.toFloat() / dur
            playhead = frac
            val inSeg = frac >= latestStart && frac < latestEnd
            val k = latestSpeed
            var want = if (!inSeg) 0 else if (k <= PREVIEW_MAX_RATE) 1 else 2
            if (want != mode || (want == 1 && k != modeSpeed)) {
                val rateOk = runCatching {
                    val r = if (want == 1) k.toFloat() else 1f
                    mp.playbackParams = PlaybackParams().setSpeed(r).setPitch(1f)
                    mp.setVolume(if (want == 2) 0f else 1f, if (want == 2) 0f else 1f)
                }.isSuccess
                if (!rateOk && want == 1) {
                    // the player cannot go that fast: skip ahead instead
                    want = 2
                    runCatching {
                        mp.playbackParams = PlaybackParams().setSpeed(1f).setPitch(1f)
                        mp.setVolume(0f, 0f)
                    }
                }
                mode = want
                modeSpeed = k
            }
            if (mode == 2 && !seeking) {
                val endMs = (latestEnd * dur).toLong()
                val target = (pos + (k - 1) * tickMs).coerceAtMost(endMs)
                seeking = true
                runCatching { mp.seekTo(target, MediaPlayer.SEEK_CLOSEST_SYNC) }.onFailure { seeking = false }
            }
        }
    }

    val isFull = startFrac <= 0.005f && endFrac >= 0.995f
    val rawSec = durationMs / 1000f
    val fastPartSec = rawSec * (endFrac - startFrac)
    val normalPartSec = rawSec - fastPartSec
    val outSec = normalPartSec + fastPartSec / speed

    val portraitVideo = pending.rotation == 90 || pending.rotation == 270
    val previewAspect = if (portraitVideo) 9f / 16f else 16f / 9f

    Box(
        Modifier
            .fillMaxSize()
            .background(Color.Black.copy(alpha = 0.82f))
            .pointerInput(Unit) { detectTapGestures {} }
            .statusBarsPadding()
            .navigationBarsPadding()
            .padding(horizontal = 16.dp, vertical = 12.dp),
        contentAlignment = Alignment.Center,
    ) {
        M3Surface(
            shape = RoundedCornerShape(28.dp),
            color = MaterialTheme.colorScheme.surfaceContainerHigh,
            tonalElevation = 6.dp,
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(
                Modifier.padding(18.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                // Header: title + speed badge + output duration
                Column {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            stringResource(R.string.mode_timelapse),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                        Text(
                            if (pending.videoHeight > 0) "${pending.videoHeight}p · ${speed}x" else "${speed}x",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onPrimaryContainer,
                            modifier = Modifier
                                .clip(RoundedCornerShape(8.dp))
                                .background(MaterialTheme.colorScheme.primaryContainer)
                                .padding(horizontal = 8.dp, vertical = 3.dp),
                        )
                    }
                    Text(
                        stringResource(
                            R.string.timelapse_summary,
                            formatDuration(fastPartSec),
                            formatDuration(rawSec),
                            formatDuration(outSec),
                            speed,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                // Live video preview (tap to pause/resume)
                Box(
                    Modifier
                        .fillMaxWidth()
                        .height(260.dp)
                        .clip(RoundedCornerShape(18.dp))
                        .background(Color.Black)
                        .clickable {
                            val mp = player ?: return@clickable
                            if (playing) {
                                runCatching { mp.pause() }
                                playing = false
                            } else {
                                runCatching { mp.start() }
                                playing = true
                            }
                        },
                    contentAlignment = Alignment.Center,
                ) {
                    AndroidView(
                        factory = { ctx ->
                            TextureView(ctx).apply {
                                surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                                    override fun onSurfaceTextureAvailable(st: SurfaceTexture, w: Int, h: Int) {
                                        val s = Surface(st)
                                        playerSurface = s
                                        val mp = MediaPlayer()
                                        runCatching {
                                            mp.setDataSource(pending.file.absolutePath)
                                            mp.setSurface(s)
                                            mp.isLooping = true
                                            mp.setOnPreparedListener {
                                                it.start()
                                                playing = true
                                            }
                                            mp.prepareAsync()
                                            player = mp
                                        }.onFailure {
                                            mp.release()
                                        }
                                    }

                                    override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, w: Int, h: Int) = Unit
                                    override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                                        runCatching { player?.stop() }
                                        runCatching { player?.release() }
                                        player = null
                                        playerSurface?.release()
                                        playerSurface = null
                                        return true
                                    }

                                    override fun onSurfaceTextureUpdated(st: SurfaceTexture) = Unit
                                }
                            }
                        },
                        modifier = Modifier
                            .fillMaxHeight()
                            .aspectRatio(previewAspect, matchHeightConstraintsFirst = true),
                    )
                    if (!playing) {
                        Box(
                            Modifier
                                .size(52.dp)
                                .clip(CircleShape)
                                .background(Color.Black.copy(alpha = 0.55f)),
                            contentAlignment = Alignment.Center,
                        ) {
                            Icon(Icons.Rounded.PlayArrow, contentDescription = null, tint = Color.White, modifier = Modifier.size(32.dp))
                        }
                    } else {
                        Box(
                            Modifier
                                .align(Alignment.BottomEnd)
                                .padding(8.dp)
                                .size(28.dp)
                                .clip(CircleShape)
                                .background(Color.Black.copy(alpha = 0.45f)),
                            contentAlignment = Alignment.Center,
                        ) {
                            Icon(Icons.Rounded.Pause, contentDescription = null, tint = Color.White, modifier = Modifier.size(16.dp))
                        }
                    }
                }

                // Speed chips
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    for (s in speeds) {
                        FilterChip(
                            selected = speed == s,
                            onClick = { speed = s },
                            label = {
                                Text(
                                    "${s}x",
                                    modifier = Modifier.fillMaxWidth(),
                                    textAlign = androidx.compose.ui.text.style.TextAlign.Center,
                                )
                            },
                            modifier = Modifier.weight(1f),
                        )
                    }
                }

                // Quick preset chips: Full video vs Selected part
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    FilterChip(
                        selected = isFull,
                        onClick = {
                            startFrac = 0f
                            endFrac = 1f
                        },
                        label = { Text(stringResource(R.string.slow_mo_full)) },
                        modifier = Modifier.weight(1f),
                    )
                    FilterChip(
                        selected = !isFull,
                        onClick = {
                            if (isFull) {
                                startFrac = 0.25f
                                endFrac = 0.75f
                            }
                        },
                        label = { Text(stringResource(R.string.slow_mo_segment)) },
                        modifier = Modifier.weight(1f),
                    )
                }

                // Filmstrip + two-handle range selector
                FilmstripRangeSelector(
                    thumbs = thumbs,
                    startFrac = startFrac,
                    endFrac = endFrac,
                    playhead = playhead,
                    minSpan = minSpan,
                    onRangeChange = { s, e, scrub ->
                        startFrac = s
                        endFrac = e
                        playhead = scrub
                        player?.let { mp ->
                            val dur = runCatching { mp.duration }.getOrDefault(0)
                            if (dur > 0) runCatching { mp.seekTo((scrub * dur).toInt()) }
                        }
                    },
                    onScrub = { f ->
                        playhead = f
                        player?.let { mp ->
                            val dur = runCatching { mp.duration }.getOrDefault(0)
                            if (dur > 0) runCatching { mp.seekTo((f * dur).toInt()) }
                        }
                    },
                )

                // Timestamps row
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        "%.1fs".format(startFrac * rawSec),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.primary,
                    )
                    Text(
                        "%.1fs".format(fastPartSec),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Text(
                        "%.1fs".format(endFrac * rawSec),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                Text(
                    stringResource(R.string.timelapse_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.align(Alignment.CenterHorizontally),
                )

                // Processing time note: every recorded frame is decoded, the kept ones encoded again
                val estProcessSec = rawSec * 30f / PROCESS_DECODE_FPS + outSec * 30f / PROCESS_ENCODE_FPS
                if (estProcessSec >= 10f) {
                    Row(
                        Modifier
                            .fillMaxWidth()
                            .clip(RoundedCornerShape(14.dp))
                            .background(MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.72f))
                            .padding(horizontal = 12.dp, vertical = 9.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        Icon(
                            Icons.Rounded.Schedule,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onSecondaryContainer,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            stringResource(R.string.timelapse_process_note, formatEta(estProcessSec)),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSecondaryContainer,
                        )
                    }
                }

                // Discard / Save buttons
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    OutlinedButton(
                        onClick = onDiscard,
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(Icons.Rounded.DeleteOutline, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text(stringResource(R.string.slow_mo_discard))
                    }
                    Button(
                        onClick = { onSave(startFrac, endFrac, speed) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(Icons.Rounded.Check, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text(stringResource(R.string.slow_mo_save))
                    }
                }
            }
        }
    }
}

/** Blocking progress modal while a time-lapse is exported. */
@Composable
fun TimeLapseProcessingDialog(
    state: TimeLapseExportState,
    onCancel: () -> Unit,
) {
    ExportProgressDialog(
        title = stringResource(R.string.timelapse_export_title),
        badge = "${state.speed}x",
        progress = state.progress,
        framesDone = state.framesDone,
        totalFrames = state.totalFrames,
        stage = state.stage,
        cancelling = state.cancelling,
        startedAtMs = state.startedAtMs,
        onCancel = onCancel,
    )
}

/** Fastest preview speed left to the player itself; faster ones skip ahead. */
private const val PREVIEW_MAX_RATE = 10

// rough export rates (frames per second) for the processing-time note
private const val PROCESS_DECODE_FPS = 240f
private const val PROCESS_ENCODE_FPS = 120f
