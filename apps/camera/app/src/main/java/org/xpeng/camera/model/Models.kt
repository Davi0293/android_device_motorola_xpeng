package org.xpeng.camera.model

import android.util.Size
import androidx.annotation.StringRes
import org.xpeng.camera.R

/** Capture modes, in carousel order. */
enum class CameraMode(@StringRes val label: Int) {
    TIMELAPSE(R.string.mode_timelapse),
    SLOW_MOTION(R.string.mode_slow_motion),
    VIDEO(R.string.mode_video),
    PHOTO(R.string.mode_photo),
    PORTRAIT(R.string.mode_portrait),
    NIGHT(R.string.mode_night),
    PRO(R.string.mode_pro);

    val isVideo: Boolean get() = this == VIDEO || this == SLOW_MOTION || this == TIMELAPSE
}

enum class Facing { BACK, FRONT }

/** Back-camera lens choices. Ultrawide, main and 2x run on the logical camera (seamless zoom) when possible. */
enum class Lens(val zoom: Float) {
    ULTRAWIDE(0.5f),
    MAIN(1f),
    TELE(2f),
    MACRO(1f),
}

enum class FlashMode { OFF, AUTO, ON, TORCH }

/** Photo HDR: darker frames when highlights clip (AUTO) or always (ON); local tone mapping unless OFF. */
enum class HdrMode { AUTO, OFF, ON }

enum class TimerMode(val seconds: Int) { OFF(0), THREE(3), TEN(10) }

enum class AspectRatio(val w: Int, val h: Int) {
    RATIO_1_1(1, 1),
    RATIO_4_3(4, 3),
    RATIO_16_9(16, 9),
    /** The screen's own shape (20.5:9); the sensors have 4000x1756 / 12000x5268 for it. */
    FULL(4000, 1756);

    /** Long side over short side of the picture. */
    val value: Float get() = w.toFloat() / h

    /** Long side over short side of the camera stream behind it (1:1 is cut out of 4:3). */
    val streamValue: Float get() = if (this == RATIO_1_1) 4f / 3f else value
}

/**
 * Still resolution: the binned mode or the Quad-CFA remosaic (main camera 12 / 108 MP, front 4 / 16 MP).
 * The names are the main camera's.
 */
enum class PhotoResolution {
    MP12,
    MP108;

    /** Megapixels shown for this choice on the given side. */
    fun label(front: Boolean): String = when (this) {
        MP12 -> if (front) "4" else "12"
        MP108 -> if (front) "16" else "108"
    }
}

enum class VideoCodec { HEVC, AVC }

data class VideoProfile(val width: Int, val height: Int, val fps: Int) {
    val size: Size get() = Size(width, height)
    val label: String
        get() = when (height) {
            4320 -> "8K"
            2160 -> "4K"
            1080 -> "1080p"
            720 -> "720p"
            else -> "${height}p"
        }

    companion object {
        val FHD30 = VideoProfile(1920, 1080, 30)
        val FHD60 = VideoProfile(1920, 1080, 60)
        val UHD30 = VideoProfile(3840, 2160, 30)
        val UHD60 = VideoProfile(3840, 2160, 60)
        /** Native 7680x4320@24 sensor mode of the 108 MP main camera. */
        val UHD8K24 = VideoProfile(7680, 4320, 24)
        val ALL = listOf(FHD30, FHD60, UHD30, UHD60, UHD8K24)
    }
}

/**
 * Constrained high-speed recordings, played back at 30 fps (slowdown = fps / 30). With [factor] > 1 the camera
 * records at fps / factor and the frames in between are interpolated afterwards (960 = 240 x 4).
 */
data class SlowMotionProfile(val width: Int, val height: Int, val fps: Int, val factor: Int = 1) {
    val size: Size get() = Size(width, height)
    val captureFps: Int get() = fps / factor

    companion object {
        val FHD120 = SlowMotionProfile(1920, 1080, 120)
        val FHD240 = SlowMotionProfile(1920, 1080, 240)
        val HD360 = SlowMotionProfile(1280, 720, 360)
        val FHD960 = SlowMotionProfile(1920, 1080, 960, factor = 4)

        /** Saved by index: append only. */
        val ALL = listOf(FHD120, FHD240, HD360, FHD960)
    }
}

enum class WhiteBalance(@StringRes val label: Int) {
    AUTO(R.string.wb_auto),
    DAYLIGHT(R.string.wb_daylight),
    CLOUDY(R.string.wb_cloudy),
    FLUORESCENT(R.string.wb_fluorescent),
    INCANDESCENT(R.string.wb_incandescent),
    MANUAL(R.string.wb_manual),
}

/** Manual controls of Pro mode; null means automatic. */
data class ProSettings(
    val iso: Int? = null,
    val exposureNs: Long? = null,
    val whiteBalance: WhiteBalance = WhiteBalance.AUTO,
    val kelvin: Int = 5000,
    val focusDiopters: Float? = null,
    val evSteps: Int = 0,
)

/** Time-lapse speeds (one frame kept every speed/30 s, played at 30 fps). */
val TIMELAPSE_SPEEDS = listOf(5, 10, 30, 120)

enum class VolumeKeyAction { SHUTTER, ZOOM, VOLUME }
