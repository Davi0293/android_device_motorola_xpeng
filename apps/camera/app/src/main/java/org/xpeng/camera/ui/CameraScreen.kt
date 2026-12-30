package org.xpeng.camera.ui

import android.content.ActivityNotFoundException
import android.view.WindowManager
import androidx.activity.compose.BackHandler
import androidx.activity.compose.LocalActivity
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import org.xpeng.camera.R
import androidx.compose.ui.res.stringResource
import org.xpeng.camera.ui.components.FreezeFrame
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.delay
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.draw.blur
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.foundation.layout.wrapContentSize
import androidx.compose.foundation.Image
import androidx.compose.foundation.Canvas
import androidx.compose.animation.core.tween
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.Animatable
import androidx.compose.material3.MaterialTheme
import androidx.compose.animation.core.animateDpAsState
import org.xpeng.camera.ui.components.ShutterDiameter
import org.xpeng.camera.model.AspectRatio
import org.xpeng.camera.model.Facing
import org.xpeng.camera.model.PhotoResolution
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.core.view.WindowCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.ui.components.Badge
import org.xpeng.camera.ui.components.BottomRow
import org.xpeng.camera.ui.components.CountdownOverlay
import org.xpeng.camera.ui.components.FocusIndicator
import org.xpeng.camera.ui.components.CodeChip
import org.xpeng.camera.ui.components.AidsOverlay
import org.xpeng.camera.ui.components.GridOverlay
import org.xpeng.camera.ui.components.HistogramOverlay
import org.xpeng.camera.ui.components.LevelOverlay
import org.xpeng.camera.ui.components.LensSelector
import org.xpeng.camera.ui.components.ModeCarousel
import org.xpeng.camera.ui.components.ProPanel
import org.xpeng.camera.ui.components.TopBarHeight
import org.xpeng.camera.ui.components.TopBar
import org.xpeng.camera.ui.components.QuickPanel
import org.xpeng.camera.ui.components.SlowMotionDialog
import org.xpeng.camera.ui.components.SlowMotionProcessingDialog
import org.xpeng.camera.ui.components.TimeLapseDialog
import org.xpeng.camera.ui.components.TimeLapseProcessingDialog
import org.xpeng.camera.ui.components.Viewfinder
import org.xpeng.camera.ui.components.rememberIconRotation
import org.xpeng.camera.ui.theme.Chrome
import org.xpeng.camera.ui.theme.LocalChrome
import org.xpeng.camera.ui.theme.XpengCameraTheme

@Composable
fun CameraScreen(vm: CameraViewModel) {
    val state by vm.ui.collectAsStateWithLifecycle()
    ScreenBrightness(full = state.screenFlash || state.screenLight)
    val chrome = if (state.screenLight) Chrome.Light else Chrome.Dark
    val bar by animateColorAsState(chrome.bar, tween(250), label = "bar")
    val ink by animateColorAsState(chrome.ink, tween(250), label = "ink")
    XpengCameraTheme(light = state.screenLight) {
        CompositionLocalProvider(LocalChrome provides chrome.copy(bar = bar, ink = ink)) {
            CameraContent(vm, state)
        }
    }
}

/** The front camera's flash and light: this window at the display's highest brightness, with dark system bar icons. */
@Composable
private fun ScreenBrightness(full: Boolean) {
    val window = LocalActivity.current?.window ?: return
    LaunchedEffect(window, full) {
        window.attributes = window.attributes.apply {
            screenBrightness = if (full) {
                WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_FULL
            } else {
                WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE
            }
        }
        WindowCompat.getInsetsController(window, window.decorView).run {
            isAppearanceLightStatusBars = full
            isAppearanceLightNavigationBars = full
        }
    }
}

@Composable
private fun CameraContent(vm: CameraViewModel, state: UiState) {
    val chrome = LocalChrome.current
    val rotation = rememberIconRotation(state.deviceOrientation)
    val context = LocalContext.current
    val snackbar = remember { SnackbarHostState() }

    LaunchedEffect(state.message) {
        state.message?.let {
            snackbar.showSnackbar(it)
            vm.clearMessage()
        }
    }
    val lifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            when (event) {
                Lifecycle.Event.ON_RESUME -> vm.onResume()
                Lifecycle.Event.ON_PAUSE -> vm.onPause()
                else -> Unit
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }
    BackHandler(enabled = state.showSettings) { vm.showSettings(false) }
    var quickOpen by rememberSaveable { mutableStateOf(false) }
    // the quick panel closes when the capture changes under it
    LaunchedEffect(state.mode, state.facing, state.recording, state.showSettings) { quickOpen = false }
    BackHandler(enabled = quickOpen) { quickOpen = false }
    // the flashlight tile may have changed the torch strength meanwhile
    LaunchedEffect(quickOpen) { if (quickOpen) vm.refreshTorchStrength() }

    val freeze = remember { FreezeFrame() }
    val latest by rememberUpdatedState(state)
    val freezeAlpha = remember { Animatable(0f) }
    // show the frozen frame only if the stream really stops, hide it on the new session's first frame
    LaunchedEffect(freeze.token) {
        if (freeze.token == 0) return@LaunchedEffect
        val epoch = latest.streamEpoch
        val size = latest.previewSize
        val interrupted = withTimeoutOrNull(600) {
            snapshotFlow { Triple(latest.cameraReady, latest.previewSize, latest.streamEpoch) }
                .first { (ready, sz, e) -> !ready || sz != size || e != epoch }
        } != null
        if (interrupted) {
            freeze.showing = true
            freezeAlpha.snapTo(1f)
            withTimeoutOrNull(5000) { snapshotFlow { latest.streamEpoch }.first { it != epoch } }
            delay(40) // the first frame reaches the screen
            freezeAlpha.animateTo(0f, tween(200))
        }
        freeze.clear()
    }

    BoxWithConstraints(Modifier.fillMaxSize().background(chrome.bar)) {
        val screenW = maxWidth
        val screenH = maxHeight
        val statusTop = WindowInsets.statusBars.asPaddingValues().calculateTopPadding()
        val navBottom = WindowInsets.navigationBars.asPaddingValues().calculateBottomPadding()
        val barBottom = statusTop + TopBarHeight

        // --- geometry -------------------------------------------------------------------------------------
        // photo modes follow the chosen ratio; video modes are always 16:9
        val photoLike = !state.mode.isVideo
        val ratio = if (photoLike) state.settings.aspect else AspectRatio.RATIO_16_9
        val full = photoLike && ratio == AspectRatio.FULL
        // target window of the picture: under the black top bar, or the whole screen for Full
        val targetH = screenW * ratio.value
        val targetTop = if (full) (screenH - targetH) / 2 else barBottom
        val frameSpec = spring<Dp>(dampingRatio = 0.9f, stiffness = 380f)
        val winTop by animateDpAsState(targetTop, frameSpec, label = "winTop")
        val winH by animateDpAsState(targetH, frameSpec, label = "winH")
        val winBottom = winTop + winH
        // shutter row: never cut through by the edge of the picture; fully below it if there is room,
        // otherwise fully on it
        val targetBottom = targetTop + targetH
        val rowH = ShutterDiameter
        var rowBottom = screenH - navBottom - 20.dp
        if (!full && targetBottom > rowBottom - rowH - 12.dp && targetBottom < rowBottom + 12.dp) {
            val below = screenH - navBottom - targetBottom
            rowBottom = if (below >= rowH + 24.dp) targetBottom + 12.dp + rowH else targetBottom - 16.dp
        }
        val controlsBottom by animateDpAsState(screenH - rowBottom, frameSpec, label = "controlsBottom")
        var controlsHeight by remember { mutableStateOf(0.dp) }
        val density = LocalDensity.current

        // the stream (and the frozen frame) keep their own shape and fill the window, cropping what is outside
        fun fillWindow(aspect: Float): Pair<Dp, Dp> =
            if (screenW / winH > aspect) screenW to screenW / aspect else winH * aspect to winH
        val streamAspect = state.previewSize?.let { it.height.toFloat() / it.width } ?: (1f / ratio.streamValue)
        // gyro-stabilized video shows the stream's centre: the viewfinder enlarged to the same field of view
        val (surfaceW, surfaceH) = fillWindow(streamAspect).let { (w, h) -> w * state.viewfinderScale to h * state.viewfinderScale }

        // --- picture ------------------------------------------------------------------------------------------
        Viewfinder(
            previewSize = state.previewSize,
            onSurface = vm::onSurfaceAvailable,
            onSurfaceDestroyed = vm::onSurfaceDestroyed,
            onTap = vm::onTapFocus,
            onPinch = { f -> vm.setZoom(state.zoom * f) },
            freeze = freeze,
            modifier = Modifier.placeAt((screenW - surfaceW) / 2, winTop + (winH - surfaceH) / 2, surfaceW, surfaceH),
        ) {
            FocusIndicator(state.focusPoint)
        }
        val frozen = freeze.image
        if (frozen != null && freezeAlpha.value > 0f) {
            val (fw, fh) = fillWindow(freeze.aspect)
            Image(
                frozen,
                contentDescription = null,
                contentScale = ContentScale.FillBounds,
                modifier = Modifier
                    .placeAt((screenW - fw) / 2, winTop + (winH - fh) / 2, fw, fh)
                    .graphicsLayer { alpha = freezeAlpha.value }
                    .blur(28.dp),
            )
        }
        // the bars outside the window (covers the cropped parts of the stream)
        Box(Modifier.fillMaxWidth().height(winTop.coerceAtLeast(0.dp)).background(chrome.bar))
        Box(Modifier.offset(y = winBottom).fillMaxWidth().height((screenH - winBottom).coerceAtLeast(0.dp)).background(chrome.bar))
        // scrims, only where they lie on the picture: under the top bar (Full) and behind the bottom controls
        Canvas(Modifier.fillMaxSize()) {
            clipRect(top = winTop.toPx(), bottom = winBottom.toPx()) {
                val topEnd = (barBottom + 56.dp).toPx()
                drawRect(
                    Brush.verticalGradient(chrome.scrim(TopScrim), startY = 0f, endY = topEnd),
                    size = Size(size.width, topEnd),
                )
                val bottomStart = (screenH - controlsBottom - controlsHeight - 40.dp).toPx()
                val bottomEnd = winBottom.toPx()
                if (bottomEnd > bottomStart) {
                    drawRect(
                        Brush.verticalGradient(chrome.scrim(BottomScrim), startY = bottomStart, endY = bottomEnd),
                        topLeft = Offset(0f, bottomStart),
                        size = Size(size.width, bottomEnd - bottomStart),
                    )
                }
            }
        }
        Box(Modifier.placeAt(0.dp, winTop, screenW, winH)) {
            if (state.settings.gridLines) GridOverlay()
            if (state.mode == CameraMode.PRO) {
                val aids by vm.engine.aids.collectAsStateWithLifecycle()
                AidsOverlay(aids, vm.engine.catalog.byId(state.activeCameraId ?: "")?.sensorOrientation ?: 90)
                val hist by vm.engine.histogram.collectAsStateWithLifecycle()
                // below the top bar when the picture runs under it (Full)
                HistogramOverlay(hist, Modifier.align(Alignment.TopEnd).padding(top = (barBottom - winTop).coerceAtLeast(0.dp) + 12.dp, end = 12.dp))
            }
            if (state.settings.level) {
                val tilt by vm.tilt.collectAsStateWithLifecycle()
                LevelOverlay(tilt)
            }
            CountdownOverlay(state.countdown, rotation, Modifier.align(Alignment.Center))
        }

        // --- top --------------------------------------------------------------------------------------------
        TopBar(
            state = state,
            iconRotation = rotation,
            quickOpen = quickOpen,
            onQuick = { quickOpen = !quickOpen },
            onFlash = vm::cycleFlash,
            onTimer = vm::cycleTimer,
            onAspect = { freeze.capture { vm.setAspect(it) } },
            onSettings = { vm.showSettings(true) },
            modifier = Modifier
                .align(Alignment.TopCenter)
                .windowInsetsPadding(WindowInsets.statusBars),
        )

        // --- bottom -----------------------------------------------------------------------------------------
        Column(
            Modifier
                .align(Alignment.BottomCenter)
                .padding(bottom = controlsBottom)
                .fillMaxWidth()
                .onSizeChanged { controlsHeight = with(density) { it.height.toDp() } },
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            if (state.ultraResActive && !state.busy) {
                Badge("${PhotoResolution.MP108.label(state.facing == Facing.FRONT)} MP", Modifier.padding(bottom = 10.dp))
            }
            state.code?.let { text ->
                CodeChip(text, onClick = { vm.useCode(context, text) }, modifier = Modifier.padding(bottom = 10.dp))
            }
            if (state.nightProgress != null) {
                Badge(stringResource(R.string.night_hold_still), Modifier.padding(bottom = 10.dp))
            } else if (state.mode == CameraMode.NIGHT && state.steady && !state.busy) {
                Badge(stringResource(R.string.night_steady), Modifier.padding(bottom = 10.dp))
            }
            if (state.mode == CameraMode.PRO) {
                ProPanel(
                    pro = state.pro,
                    caps = state.proCaps,
                    live = state.live,
                    iconRotation = rotation,
                    onChange = vm::updatePro,
                    modifier = Modifier.padding(bottom = 8.dp),
                )
            }
            LensSelector(
                lenses = state.lenses,
                selected = state.lens,
                zoom = state.displayZoom,
                iconRotation = rotation,
                onSelect = {
                    freeze.capture { vm.selectLens(it) }
                },
                modifier = Modifier.padding(bottom = 10.dp),
            )
            ModeCarousel(
                selected = state.mode,
                enabled = !state.recording && !state.busy,
                onSelect = {
                    freeze.capture { vm.setMode(it) }
                },
                modifier = Modifier.fillMaxWidth().padding(bottom = 14.dp),
            )
            BottomRow(
                thumbnail = state.thumbnail,
                video = state.mode.isVideo,
                recording = state.recording,
                busy = state.busy,
                progress = state.nightProgress,
                processing = state.processing > 0,
                canFlip = !state.recording && !state.busy,
                iconRotation = rotation,
                onThumbnail = {
                    vm.galleryIntent()?.let {
                        try {
                            context.startActivity(it)
                        } catch (_: ActivityNotFoundException) {
                        }
                    }
                },
                onShutter = vm::onShutter,
                onFlip = {
                    freeze.capture { vm.toggleFacing() }
                },
                modifier = Modifier.fillMaxWidth(),
            )
        }

        // the front camera's flash: white over everything, the picture just visible through it
        if (state.screenFlash) {
            Canvas(Modifier.fillMaxSize().pointerInput(Unit) {}) {
                val top = winTop.toPx().coerceAtLeast(0f)
                val bottom = winBottom.toPx().coerceAtMost(size.height)
                drawRect(Color.White, size = Size(size.width, top))
                drawRect(Color.White.copy(alpha = FLASH_OVER_PICTURE), Offset(0f, top), Size(size.width, bottom - top))
                drawRect(Color.White, Offset(0f, bottom), Size(size.width, size.height - bottom))
            }
        }

        SnackbarHost(snackbar, Modifier.align(Alignment.Center))

        QuickPanel(
            visible = quickOpen && !state.recording,
            state = state,
            top = barBottom,
            onDismiss = { quickOpen = false },
            onUpdate = { vm.updateSettings(it) },
            onPhotoResolution = { freeze.capture { vm.setPhotoResolution(it) } },
            onVideoProfile = { freeze.capture { vm.setVideoProfile(it) } },
            onSlowMotion = { freeze.capture { vm.setSlowMotion(it) } },
            onTimelapse = { speed -> freeze.capture { vm.setTimelapseSpeed(speed) } },
            onTorchStrength = { vm.setTorchStrength(it) },
        )

        AnimatedVisibility(
            visible = state.showSettings,
            enter = slideInVertically { it / 3 } + fadeIn(),
            exit = slideOutVertically { it / 3 } + fadeOut(),
        ) {
            SettingsScreen(settings = state.settings, onUpdate = { vm.updateSettings(it) }, onBack = { vm.showSettings(false) })
        }

        state.pendingSlowMo?.let { pending ->
            SlowMotionDialog(
                pending = pending,
                onSave = vm::savePendingSlowMo,
                onDiscard = vm::discardPendingSlowMo,
            )
        }

        state.slowMoExport?.let { export ->
            SlowMotionProcessingDialog(
                state = export,
                onCancel = vm::cancelSlowMoExport,
            )
        }

        state.pendingTimeLapse?.let { pending ->
            TimeLapseDialog(
                pending = pending,
                onSave = vm::savePendingTimeLapse,
                onDiscard = vm::discardPendingTimeLapse,
            )
        }

        state.timeLapseExport?.let { export ->
            TimeLapseProcessingDialog(
                state = export,
                onCancel = vm::cancelTimeLapseExport,
            )
        }
    }
}

/** Places a child at an absolute position and size inside the full-screen box, even if it is bigger than the screen. */
private fun Modifier.placeAt(x: Dp, y: Dp, w: Dp, h: Dp): Modifier =
    offset(x, y).wrapContentSize(Alignment.TopStart, unbounded = true).size(w, h)

/** The front camera's flash over the picture: most of the light, and one still sees oneself. */
private const val FLASH_OVER_PICTURE = 0.7f

/** Eased scrims: many stops so the darkening has no visible edge. */
private val TopScrim = listOf(0.42f, 0.34f, 0.22f, 0.11f, 0.04f, 0f)
private val BottomScrim = listOf(0f, 0.03f, 0.09f, 0.17f, 0.26f, 0.34f)

/** Dark ink needs more behind it than white ink does. */
private fun Chrome.scrim(stops: List<Float>): List<Color> =
    stops.map { bar.copy(alpha = if (bar.luminance() > 0.5f) (it * 2.8f).coerceAtMost(0.95f) else it) }
