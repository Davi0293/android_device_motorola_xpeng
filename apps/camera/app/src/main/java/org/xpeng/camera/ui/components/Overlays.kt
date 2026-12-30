package org.xpeng.camera.ui.components

import android.graphics.Bitmap
import android.os.SystemClock
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.scaleIn
import androidx.compose.animation.scaleOut
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Cameraswitch
import androidx.compose.material.icons.rounded.QrCode2
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.LoadingIndicator
import androidx.compose.material3.MaterialShapes
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.toShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.draw.scale
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.rotate
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay
import org.xpeng.camera.R
import org.xpeng.camera.ui.theme.LocalChrome
import java.util.Locale

@Composable
fun GridOverlay(modifier: Modifier = Modifier) {
    Canvas(modifier.fillMaxSize()) {
        val c = Color.White.copy(alpha = 0.35f)
        val w = 1.dp.toPx()
        for (i in 1..2) {
            val x = size.width * i / 3f
            val y = size.height * i / 3f
            drawLine(c, Offset(x, 0f), Offset(x, size.height), w)
            drawLine(c, Offset(0f, y), Offset(size.width, y), w)
        }
    }
}

/**
 * Level: a horizon line through the middle of the picture that stays level with the world as the phone tilts, and
 * turns to the accent colour within 1 degree of the nearest straight orientation.
 */
@Composable
fun LevelOverlay(tilt: Float?, modifier: Modifier = Modifier) {
    if (tilt == null) return
    // deviation from the nearest multiple of 90 degrees (portrait or landscape)
    val dev = ((tilt % 90f) + 135f) % 90f - 45f
    val level = kotlin.math.abs(dev) < 1f
    val accent = MaterialTheme.colorScheme.primary
    Canvas(modifier.fillMaxSize()) {
        val c = Offset(size.width / 2, size.height / 2)
        val half = size.width * 0.16f
        val w = if (level) 3.dp.toPx() else 2.dp.toPx()
        val color = if (level) accent else Color.White.copy(alpha = 0.8f)
        // fixed short marks at the ends show where level is
        val gap = half + 8.dp.toPx()
        drawLine(Color.White.copy(alpha = 0.5f), Offset(c.x - gap - 18.dp.toPx(), c.y), Offset(c.x - gap, c.y), 2.dp.toPx())
        drawLine(Color.White.copy(alpha = 0.5f), Offset(c.x + gap, c.y), Offset(c.x + gap + 18.dp.toPx(), c.y), 2.dp.toPx())
        rotate(if (level) 0f else -dev, pivot = c) {
            drawLine(color, Offset(c.x - half, c.y), Offset(c.x + half, c.y), w)
        }
    }
}

/** Expressive focus point: a soft-burst shape that pops in where the viewfinder was tapped. */
@Composable
fun FocusIndicator(point: Pair<Float, Float>?, modifier: Modifier = Modifier) {
    BoxWithConstraints(modifier.fillMaxSize()) {
        val target = if (point != null) 1f else 0f
        val scale by animateFloatAsState(target, MaterialTheme.motionScheme.fastSpatialSpec(), label = "focusScale")
        val last = remember { mutableFloatStateOf(0f) }
        val lastY = remember { mutableFloatStateOf(0f) }
        if (point != null) {
            last.floatValue = point.first
            lastY.floatValue = point.second
        }
        if (scale > 0.01f) {
            val size = 72.dp
            Box(
                Modifier
                    .offset(maxWidth * last.floatValue - size / 2, maxHeight * lastY.floatValue - size / 2)
                    .size(size)
                    .scale(scale)
                    .clip(MaterialShapes.SoftBurst.toShape())
                    .background(Color.White.copy(alpha = 0.22f)),
            )
        }
    }
}

@Composable
fun RecordingChip(startedAt: Long, modifier: Modifier = Modifier) {
    var now by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(startedAt) {
        while (true) {
            now = SystemClock.elapsedRealtime()
            delay(250)
        }
    }
    val secs = ((now - startedAt) / 1000).coerceAtLeast(0)
    Surface(shape = RoundedCornerShape(50), color = Color.Black.copy(alpha = 0.55f), modifier = modifier) {
        Row(Modifier.padding(horizontal = 12.dp, vertical = 6.dp), verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.size(10.dp).clip(CircleShape).background(RecordRed))
            Spacer(Modifier.size(8.dp))
            Text(
                String.format(Locale.US, "%02d:%02d", secs / 60, secs % 60),
                color = Color.White,
                style = MaterialTheme.typography.labelLarge,
            )
        }
    }
}

@Composable
fun CountdownOverlay(seconds: Int, rotation: Float, modifier: Modifier = Modifier) {
    val pop = MaterialTheme.motionScheme.fastSpatialSpec<Float>()
    AnimatedContent(
        targetState = seconds,
        transitionSpec = { (scaleIn(pop) + fadeIn()) togetherWith (scaleOut() + fadeOut()) },
        modifier = modifier,
        label = "countdown",
    ) { s ->
        if (s > 0) {
            Text(
                s.toString(),
                color = Color.White,
                fontSize = 120.sp,
                fontWeight = FontWeight.Black,
                modifier = Modifier.rotate(rotation),
            )
        }
    }
}

/**
 * Pro aids (focus peaking, zebra) drawn over the picture: the mask is in sensor orientation, so it is turned by the
 * sensor's orientation and stretched over the window (the analysis stream has the picture's shape).
 */
@Composable
fun AidsOverlay(mask: Bitmap?, sensorOrientation: Int, modifier: Modifier = Modifier) {
    if (mask == null) return
    val image = remember(mask) { mask.asImageBitmap() }
    Canvas(modifier.fillMaxSize()) {
        val quarter = sensorOrientation % 180 != 0
        val dw = if (quarter) size.height else size.width
        val dh = if (quarter) size.width else size.height
        rotate(sensorOrientation.toFloat(), pivot = center) {
            drawImage(
                image,
                dstOffset = androidx.compose.ui.unit.IntOffset((center.x - dw / 2).toInt(), (center.y - dh / 2).toInt()),
                dstSize = androidx.compose.ui.unit.IntSize(dw.toInt(), dh.toInt()),
                filterQuality = androidx.compose.ui.graphics.FilterQuality.None,
            )
        }
    }
}

/** Live luma histogram (Pro mode): shadows left, highlights right; the last bin turns red when it clips. */
@Composable
fun HistogramOverlay(bins: FloatArray?, modifier: Modifier = Modifier) {
    if (bins == null) return
    val clipping = bins.last() > 0.05f
    Surface(shape = RoundedCornerShape(12.dp), color = Color.Black.copy(alpha = 0.45f), modifier = modifier.size(132.dp, 64.dp)) {
        Canvas(Modifier.padding(8.dp).fillMaxSize()) {
            val bw = size.width / bins.size
            for (i in bins.indices) {
                val h = size.height * kotlin.math.sqrt(bins[i]) // sqrt: the small bins stay visible
                val c = if (i == bins.lastIndex && clipping) Color(0xFFFF5252) else Color.White.copy(alpha = 0.85f)
                drawRect(c, Offset(i * bw, size.height - h), androidx.compose.ui.geometry.Size(bw * 0.9f, h))
            }
        }
    }
}

/** A QR code in view: tap opens a link or copies the text. */
@Composable
fun CodeChip(text: String, onClick: () -> Unit, modifier: Modifier = Modifier) {
    Surface(
        onClick = onClick,
        shape = RoundedCornerShape(50),
        color = MaterialTheme.colorScheme.primaryContainer,
        contentColor = MaterialTheme.colorScheme.onPrimaryContainer,
        modifier = modifier.padding(horizontal = 24.dp),
    ) {
        Row(Modifier.padding(horizontal = 14.dp, vertical = 8.dp), verticalAlignment = Alignment.CenterVertically) {
            Icon(Icons.Rounded.QrCode2, null, Modifier.size(20.dp))
            Spacer(Modifier.size(8.dp))
            Text(
                text,
                style = MaterialTheme.typography.labelLarge,
                maxLines = 1,
                overflow = androidx.compose.ui.text.style.TextOverflow.Ellipsis,
            )
        }
    }
}

@Composable
fun Badge(text: String, modifier: Modifier = Modifier) {
    Surface(shape = RoundedCornerShape(50), color = Color.Black.copy(alpha = 0.55f), modifier = modifier) {
        Text(
            text,
            color = Color.White,
            style = MaterialTheme.typography.labelLarge,
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
        )
    }
}

/** Thumbnail, shutter and camera switch. */
@Composable
fun BottomRow(
    thumbnail: Bitmap?,
    video: Boolean,
    recording: Boolean,
    busy: Boolean,
    progress: Float? = null,
    processing: Boolean = false,
    canFlip: Boolean,
    iconRotation: Float,
    onThumbnail: () -> Unit,
    onShutter: () -> Unit,
    onFlip: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Row(modifier, horizontalArrangement = Arrangement.SpaceEvenly, verticalAlignment = Alignment.CenterVertically) {
        Box(contentAlignment = Alignment.Center) {
        // a picture is still being merged in the background
        if (processing) {
            CircularProgressIndicator(
                modifier = Modifier.size(68.dp),
                color = MaterialTheme.colorScheme.primary,
                trackColor = Color.Transparent,
                strokeWidth = 3.dp,
            )
        }
        Box(
            Modifier
                .size(56.dp)
                .rotate(iconRotation)
                .clip(MaterialShapes.Cookie9Sided.toShape())
                // dark, not white-ish: stays visible over bright scenes
                .background(LocalChrome.current.button)
                .border(1.5.dp, LocalChrome.current.ink.copy(alpha = 0.75f), MaterialShapes.Cookie9Sided.toShape())
                .clickable(enabled = thumbnail != null, onClick = onThumbnail),
            contentAlignment = Alignment.Center,
        ) {
            thumbnail?.let {
                Image(it.asImageBitmap(), stringResource(R.string.cd_gallery), Modifier.fillMaxSize(), contentScale = ContentScale.Crop)
            }
        }
        }
        Box(contentAlignment = Alignment.Center) {
            ShutterButton(video = video, recording = recording, busy = busy, onClick = onShutter)
            if (progress != null) {
                // a long capture (Night): how much of the burst is in
                val shown by animateFloatAsState(progress, MaterialTheme.motionScheme.defaultEffectsSpec(), label = "burst")
                CircularProgressIndicator(
                    progress = { shown },
                    modifier = Modifier.size(ShutterDiameter + 12.dp),
                    color = MaterialTheme.colorScheme.primary,
                    trackColor = LocalChrome.current.ink.copy(alpha = 0.25f),
                    strokeWidth = 5.dp,
                )
            } else if (busy && !video) {
                LoadingIndicator(Modifier.size(40.dp), color = MaterialTheme.colorScheme.primary)
            }
        }
        var spins by remember { mutableFloatStateOf(0f) }
        val flipAngle by animateFloatAsState(spins, MaterialTheme.motionScheme.defaultSpatialSpec(), label = "flip")
        FilledTonalIconButton(
            onClick = {
                spins += 180f
                onFlip()
            },
            enabled = canFlip,
            colors = IconButtonDefaults.filledTonalIconButtonColors(
                containerColor = LocalChrome.current.button,
                contentColor = LocalChrome.current.ink,
            ),
            modifier = Modifier.size(56.dp).rotate(iconRotation),
        ) {
            Icon(Icons.Rounded.Cameraswitch, stringResource(R.string.cd_switch_camera), Modifier.rotate(flipAngle))
        }
    }
}
