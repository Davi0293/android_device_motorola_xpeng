package org.xpeng.camera.ui.components

import android.graphics.Bitmap
import android.graphics.SurfaceTexture
import android.media.MediaMetadataRetriever
import android.media.MediaPlayer
import android.media.PlaybackParams
import android.os.SystemClock
import android.view.Surface
import android.view.TextureView
import androidx.activity.compose.BackHandler
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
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
import androidx.compose.material.icons.rounded.WarningAmber
import androidx.compose.material3.Button
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface as M3Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import org.xpeng.camera.R
import org.xpeng.camera.camera.SuperSlowMotion
import org.xpeng.camera.ui.PendingSlowMo
import org.xpeng.camera.ui.SlowMoExportState
import kotlin.math.abs
import kotlin.math.roundToInt

internal enum class DragTarget { NONE, START, END, WINDOW }

/**
 * Post-recording popup shown right after stopping a slow-motion recording. Lets the user preview the recorded clip,
 * drag start/end handles on a filmstrip to pick which segment is slowed down (or tap "Full video"), and save or
 * discard.
 */
@Composable
fun SlowMotionDialog(
    pending: PendingSlowMo,
    onSave: (startFraction: Float, endFraction: Float) -> Unit,
    onDiscard: () -> Unit,
) {
    BackHandler { onDiscard() }

    val durationMs = pending.durationMs.coerceAtLeast(200L)
    val minSpan = (250f / durationMs).coerceIn(0.04f, 0.4f)
    val defaultFull = durationMs < 2_500L
    var startFrac by remember(pending.file) { mutableFloatStateOf(if (defaultFull) 0f else 0.25f) }
    var endFrac by remember(pending.file) { mutableFloatStateOf(if (defaultFull) 1f else 0.75f) }
    var playhead by remember(pending.file) { mutableFloatStateOf(0f) }
    var playing by remember(pending.file) { mutableStateOf(true) }
    var thumbs by remember(pending.file) { mutableStateOf<List<Bitmap>>(emptyList()) }

    val latestStart by rememberUpdatedState(startFrac)
    val latestEnd by rememberUpdatedState(endFrac)
    val latestPlaying by rememberUpdatedState(playing)

    // Extract evenly spaced filmstrip thumbnails in the background
    LaunchedEffect(pending.file) {
        thumbs = withContext(Dispatchers.IO) { extractFilmstrip(pending.file.absolutePath, durationMs, 9) }
    }

    // MediaPlayer lifecycle for live preview
    var player by remember(pending.file) { mutableStateOf<MediaPlayer?>(null) }
    var playerSurface by remember(pending.file) { mutableStateOf<Surface?>(null) }

    DisposableEffect(pending.file) {
        onDispose {
            runCatching { player?.stop() }
            runCatching { player?.release() }
            player = null
            playerSurface?.release()
            playerSurface = null
        }
    }

    // Live playhead tracker & dynamic preview slow-down / audio mute inside [startFrac..endFrac]
    LaunchedEffect(player) {
        val mp = player ?: return@LaunchedEffect
        var lastSlow: Boolean? = null
        while (true) {
            delay(40)
            if (latestPlaying) {
                val dur = runCatching { mp.duration }.getOrDefault(0).coerceAtLeast(1)
                val pos = runCatching { mp.currentPosition }.getOrDefault(0).coerceIn(0, dur)
                val frac = pos.toFloat() / dur
                playhead = frac
                val inSlow = frac in latestStart..latestEnd
                if (inSlow != lastSlow) {
                    lastSlow = inSlow
                    runCatching {
                        val speed = if (inSlow) 0.25f else 1.0f
                        mp.playbackParams = PlaybackParams().setSpeed(speed).setPitch(speed)
                        mp.setVolume(1f, 1f)
                    }
                }
            }
        }
    }

    val isFull = startFrac <= 0.005f && endFrac >= 0.995f
    val slowFactor = pending.profile.fps / 30f
    val rawSec = durationMs / 1000f
    val slowPartSec = rawSec * (endFrac - startFrac)
    val normalPartSec = rawSec - slowPartSec
    val outSec = normalPartSec + slowPartSec * slowFactor

    val portraitVideo = pending.rotation == 90 || pending.rotation == 270
    val previewAspect = if (portraitVideo) 9f / 16f else 16f / 9f

    // Full-screen modal backdrop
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
                // Header: title + mode badge + output duration
                Row(
                    Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Column {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Text(
                                stringResource(R.string.slow_mo_title),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            val badgeText = buildString {
                                append("${pending.profile.height}p · ${pending.profile.fps} fps")
                                if (pending.npuAvailable) {
                                    append(" · ")
                                    append(stringResource(R.string.slow_mo_npu_badge))
                                }
                            }
                            Text(
                                badgeText,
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
                                R.string.slow_mo_summary,
                                formatDuration(slowPartSec),
                                formatDuration(rawSec),
                                formatDuration(outSec),
                                slowFactor.toInt(),
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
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
                        "%.1fs".format(slowPartSec),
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
                    stringResource(R.string.slow_mo_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.align(Alignment.CenterHorizontally),
                )

                // Slow-motion duration / processing time warning banner
                val isInstantRemux = pending.profile.factor == 1 && isFull
                val estProcessSec = when {
                    isInstantRemux -> 0f
                    pending.profile.factor > 1 -> (slowPartSec * pending.profile.captureFps * 0.066f + normalPartSec * 0.25f)
                        .coerceAtLeast(1f)
                    else -> ((normalPartSec * 30f + slowPartSec * pending.profile.captureFps) * 0.0055f).coerceAtLeast(1f)
                }
                val warnText = when {
                    pending.profile.factor > 1 && (slowPartSec >= 1.0f || outSec >= 30f) ->
                        stringResource(
                            R.string.slow_mo_warn_long,
                            formatDuration(slowPartSec),
                            pending.profile.fps,
                            formatDuration(outSec),
                            formatEta(estProcessSec),
                        )
                    !isInstantRemux && (slowPartSec >= 2.0f || outSec >= 20f) ->
                        stringResource(
                            R.string.slow_mo_warn_long,
                            formatDuration(slowPartSec),
                            pending.profile.fps,
                            formatDuration(outSec),
                            formatEta(estProcessSec),
                        )
                    isInstantRemux && outSec >= 20f ->
                        stringResource(
                            R.string.slow_mo_warn_instant,
                            formatDuration(slowPartSec),
                            pending.profile.fps,
                            formatDuration(outSec),
                        )
                    else -> null
                }
                if (warnText != null) {
                    Row(
                        Modifier
                            .fillMaxWidth()
                            .clip(RoundedCornerShape(14.dp))
                            .background(MaterialTheme.colorScheme.tertiaryContainer.copy(alpha = 0.72f))
                            .padding(horizontal = 12.dp, vertical = 9.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        Icon(
                            Icons.Rounded.WarningAmber,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onTertiaryContainer,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            warnText,
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onTertiaryContainer,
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
                        onClick = { onSave(startFrac, endFrac) },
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

@Composable
internal fun FilmstripRangeSelector(
    thumbs: List<Bitmap>,
    startFrac: Float,
    endFrac: Float,
    playhead: Float,
    minSpan: Float,
    onRangeChange: (start: Float, end: Float, scrub: Float) -> Unit,
    onScrub: (Float) -> Unit,
) {
    val accent = MaterialTheme.colorScheme.primary
    val handleBg = MaterialTheme.colorScheme.onPrimary
    val latestStart by rememberUpdatedState(startFrac)
    val latestEnd by rememberUpdatedState(endFrac)
    val latestOnRange by rememberUpdatedState(onRangeChange)
    val latestOnScrub by rememberUpdatedState(onScrub)

    BoxWithConstraints(
        Modifier
            .fillMaxWidth()
            .height(60.dp)
            .clip(RoundedCornerShape(12.dp))
            .background(Color(0xFF1A1A1A))
            .border(1.dp, Color.White.copy(alpha = 0.14f), RoundedCornerShape(12.dp)),
    ) {
        val widthPx = constraints.maxWidth.toFloat().coerceAtLeast(1f)

        // Filmstrip thumbnails row
        if (thumbs.isNotEmpty()) {
            Row(Modifier.fillMaxSize()) {
                for (bmp in thumbs) {
                    Image(
                        bitmap = bmp.asImageBitmap(),
                        contentDescription = null,
                        contentScale = ContentScale.Crop,
                        modifier = Modifier.weight(1f).fillMaxHeight(),
                    )
                }
            }
        }

        // Interactive overlay: dimmed non-slow zones, accent bracket + handles, playhead
        var dragTarget by remember { mutableStateOf(DragTarget.NONE) }
        Canvas(
            Modifier
                .fillMaxSize()
                .pointerInput(widthPx, minSpan) {
                    detectTapGestures { offset ->
                        latestOnScrub((offset.x / widthPx).coerceIn(0f, 1f))
                    }
                }
                .pointerInput(widthPx, minSpan) {
                    detectHorizontalDragGestures(
                        onDragStart = { offset ->
                            val x = (offset.x / widthPx).coerceIn(0f, 1f)
                            val s = latestStart
                            val e = latestEnd
                            val touchTol = (28.dp.toPx() / widthPx).coerceAtLeast(0.06f)
                            val dStart = abs(x - s)
                            val dEnd = abs(x - e)
                            dragTarget = when {
                                dStart <= touchTol && dStart <= dEnd -> DragTarget.START
                                dEnd <= touchTol -> DragTarget.END
                                x in s..e && (e - s) < 0.99f -> DragTarget.WINDOW
                                dStart < dEnd -> DragTarget.START
                                else -> DragTarget.END
                            }
                        },
                        onDragEnd = { dragTarget = DragTarget.NONE },
                        onDragCancel = { dragTarget = DragTarget.NONE },
                        onHorizontalDrag = { change, dragAmount ->
                            change.consume()
                            val dx = dragAmount / widthPx
                            val s = latestStart
                            val e = latestEnd
                            when (dragTarget) {
                                DragTarget.START -> {
                                    val ns = (s + dx).coerceIn(0f, (e - minSpan).coerceAtLeast(0f))
                                    latestOnRange(ns, e, ns)
                                }
                                DragTarget.END -> {
                                    val ne = (e + dx).coerceIn((s + minSpan).coerceAtMost(1f), 1f)
                                    latestOnRange(s, ne, ne)
                                }
                                DragTarget.WINDOW -> {
                                    val span = e - s
                                    val ns = (s + dx).coerceIn(0f, 1f - span)
                                    latestOnRange(ns, ns + span, ns)
                                }
                                DragTarget.NONE -> Unit
                            }
                        },
                    )
                },
        ) {
            val w = size.width
            val h = size.height
            val sx = startFrac * w
            val ex = endFrac * w

            // Dim regions outside the slowed range
            if (sx > 0f) drawRect(Color.Black.copy(alpha = 0.62f), Offset.Zero, Size(sx, h))
            if (ex < w) drawRect(Color.Black.copy(alpha = 0.62f), Offset(ex, 0f), Size(w - ex, h))

            // Playhead line
            val px = (playhead * w).coerceIn(1f, w - 1f)
            drawLine(Color.White, Offset(px, 0f), Offset(px, h), strokeWidth = 2.dp.toPx())

            // Selected range highlight frame
            val strokeW = 3.dp.toPx()
            drawRoundRect(
                color = accent,
                topLeft = Offset(sx, strokeW / 2f),
                size = Size((ex - sx).coerceAtLeast(strokeW), h - strokeW),
                cornerRadius = CornerRadius(6.dp.toPx()),
                style = Stroke(width = strokeW),
            )

            // Left & right draggable pill handles
            val hw = 14.dp.toPx()
            val hh = h
            val leftX = sx.coerceIn(0f, w - hw)
            val rightX = (ex - hw).coerceIn(0f, w - hw)
            drawRoundRect(accent, Offset(leftX, 0f), Size(hw, hh), CornerRadius(6.dp.toPx()))
            drawRoundRect(accent, Offset(rightX, 0f), Size(hw, hh), CornerRadius(6.dp.toPx()))

            // Grip bars inside handles
            val gripW = 2.dp.toPx()
            val gripH = h * 0.4f
            val gripY = (h - gripH) / 2f
            drawRoundRect(handleBg, Offset(leftX + (hw - gripW) / 2f, gripY), Size(gripW, gripH), CornerRadius(gripW))
            drawRoundRect(handleBg, Offset(rightX + (hw - gripW) / 2f, gripY), Size(gripW, gripH), CornerRadius(gripW))
        }
    }
}

internal fun extractFilmstrip(path: String, durationMs: Long, count: Int): List<Bitmap> {
    val mmr = MediaMetadataRetriever()
    val out = ArrayList<Bitmap>(count)
    try {
        mmr.setDataSource(path)
        for (i in 0 until count) {
            val tUs = ((i + 0.5) / count * durationMs * 1000.0).toLong()
            val bmp = mmr.getScaledFrameAtTime(tUs, MediaMetadataRetriever.OPTION_CLOSEST_SYNC, 160, 160)
                ?: mmr.getFrameAtTime(tUs, MediaMetadataRetriever.OPTION_CLOSEST_SYNC)
            if (bmp != null) out.add(bmp)
        }
    } catch (_: Exception) {
    } finally {
        runCatching { mmr.release() }
    }
    return out
}

/**
 * Blocking modal dialog shown while a slow-motion video is being processed/encoded so the user cannot interact with
 * the camera behind it, reporting live percentage, frame count, stage, and ETA.
 */
@Composable
fun SlowMotionProcessingDialog(
    state: SlowMoExportState,
    onCancel: () -> Unit,
) {
    val badge = buildString {
        append("${state.profile.fps} fps")
        if (state.npuAvailable) {
            append(" · ")
            append(stringResource(R.string.slow_mo_npu_badge))
        }
    }
    ExportProgressDialog(
        title = stringResource(R.string.slow_mo_export_title),
        badge = badge,
        progress = state.progress,
        framesDone = state.framesDone,
        totalFrames = state.totalFrames,
        stage = state.stage,
        cancelling = state.cancelling,
        startedAtMs = state.startedAtMs,
        onCancel = onCancel,
    )
}

/**
 * The blocking progress modal of a post-recording export (slow motion, time-lapse): percentage, frame count, stage,
 * ETA and Cancel.
 */
@Composable
internal fun ExportProgressDialog(
    title: String,
    badge: String,
    progress: Float,
    framesDone: Int,
    totalFrames: Int,
    stage: SuperSlowMotion.ExportStage,
    cancelling: Boolean,
    startedAtMs: Long,
    onCancel: () -> Unit,
) {
    // Strictly block back navigation while processing
    BackHandler(enabled = true) {}

    val animatedProgress by animateFloatAsState(
        targetValue = progress.coerceIn(0f, 1f),
        animationSpec = tween(durationMillis = 120),
        label = "exportProgress",
    )
    val pct = (progress * 100f).roundToInt().coerceIn(0, 100)
    val elapsedSec = ((SystemClock.elapsedRealtime() - startedAtMs) / 1000f).coerceAtLeast(0f)
    val etaSec = if (progress in 0.04f..0.97f && elapsedSec >= 0.4f) {
        (elapsedSec * (1f - progress) / progress).coerceAtLeast(1f)
    } else {
        null
    }

    Box(
        Modifier
            .fillMaxSize()
            .background(Color.Black.copy(alpha = 0.86f))
            .pointerInput(Unit) { detectTapGestures {} }
            .statusBarsPadding()
            .navigationBarsPadding()
            .padding(horizontal = 24.dp),
        contentAlignment = Alignment.Center,
    ) {
        M3Surface(
            shape = RoundedCornerShape(28.dp),
            color = MaterialTheme.colorScheme.surfaceContainerHigh,
            tonalElevation = 8.dp,
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(
                Modifier.padding(22.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp),
            ) {
                Row(
                    Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        title,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    Text(
                        badge,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onPrimaryContainer,
                        modifier = Modifier
                            .clip(RoundedCornerShape(8.dp))
                            .background(MaterialTheme.colorScheme.primaryContainer)
                            .padding(horizontal = 8.dp, vertical = 3.dp),
                    )
                }

                Text(
                    stringResource(R.string.slow_mo_export_wait),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                Row(
                    Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.Bottom,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        "$pct%",
                        style = MaterialTheme.typography.headlineMedium,
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.primary,
                    )
                    val statusText = when {
                        cancelling -> stringResource(R.string.slow_mo_export_cancelling)
                        stage == SuperSlowMotion.ExportStage.AUDIO -> stringResource(R.string.slow_mo_export_audio)
                        stage == SuperSlowMotion.ExportStage.FINALIZING -> stringResource(R.string.slow_mo_export_finalizing)
                        totalFrames > 0 -> stringResource(R.string.slow_mo_export_frames, framesDone, totalFrames)
                        else -> ""
                    }
                    Column(horizontalAlignment = Alignment.End) {
                        if (statusText.isNotEmpty()) {
                            Text(
                                statusText,
                                style = MaterialTheme.typography.labelMedium,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                        }
                        if (etaSec != null && !cancelling) {
                            Text(
                                stringResource(R.string.slow_mo_export_eta, formatEta(etaSec)),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                }

                LinearProgressIndicator(
                    progress = { animatedProgress },
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(10.dp)
                        .clip(RoundedCornerShape(5.dp)),
                )

                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    TextButton(
                        onClick = onCancel,
                        enabled = !cancelling,
                    ) {
                        Text(
                            stringResource(
                                if (cancelling) R.string.slow_mo_export_cancelling else R.string.slow_mo_export_cancel,
                            ),
                        )
                    }
                }
            }
        }
    }
}

internal fun formatDuration(sec: Float): String {
    val s = sec.coerceAtLeast(0f)
    return if (s >= 60f) {
        val m = (s / 60f).toInt()
        val r = (s - m * 60f).roundToInt()
        if (r == 60) "${m + 1}m 0s" else "${m}m ${r}s"
    } else {
        "%.1fs".format(s)
    }
}

internal fun formatEta(sec: Float): String {
    val s = sec.roundToInt().coerceAtLeast(1)
    return if (s >= 60) "${s / 60}m ${s % 60}s" else "${s}s"
}
