package org.xpeng.camera.data

import android.content.Context
import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.booleanPreferencesKey
import androidx.datastore.preferences.core.edit
import androidx.datastore.preferences.core.intPreferencesKey
import androidx.datastore.preferences.core.stringPreferencesKey
import androidx.datastore.preferences.preferencesDataStore
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.map
import org.xpeng.camera.model.HdrMode
import org.xpeng.camera.model.AspectRatio
import org.xpeng.camera.model.CameraMode
import org.xpeng.camera.model.FlashMode
import org.xpeng.camera.model.PhotoResolution
import org.xpeng.camera.model.SlowMotionProfile
import org.xpeng.camera.model.TimerMode
import org.xpeng.camera.model.VideoCodec
import org.xpeng.camera.model.VideoProfile
import org.xpeng.camera.model.VolumeKeyAction

/** Everything the user chooses that should survive a restart. */
data class AppSettings(
    val gridLines: Boolean = false,
    val shutterSound: Boolean = true,
    val volumeKeys: VolumeKeyAction = VolumeKeyAction.SHUTTER,
    val videoCodec: VideoCodec = VideoCodec.HEVC,
    val stabilization: Boolean = true,
    val recordAudio: Boolean = true,
    val saveRaw: Boolean = false,
    /** Photo mode merges a burst of frames (native align + merge) instead of one HAL JPEG. */
    val enhancedProcessing: Boolean = true,
    /** Photo mode keeps recent frames, so the merged picture is the moment of the press. */
    val zeroShutterLag: Boolean = true,
    /** Photo HDR: underexposed frames fused in (when highlights clip, or always), dark regions lifted locally. */
    val hdr: HdrMode = HdrMode.AUTO,
    /** Front-camera pictures saved as the preview shows them (mirrored). */
    val mirrorSelfies: Boolean = true,
    /** Geotag pictures and videos (asks for the location permission when turned on). */
    val saveLocation: Boolean = false,
    /** A horizon line in the viewfinder. */
    val level: Boolean = false,
    /** Photo mode looks for QR codes in the viewfinder. */
    val scanCodes: Boolean = true,
    // last-used capture choices
    val mode: CameraMode = CameraMode.PHOTO,
    val aspect: AspectRatio = AspectRatio.RATIO_4_3,
    val photoResolution: PhotoResolution = PhotoResolution.MP12,
    val videoProfile: VideoProfile = VideoProfile.UHD30,
    val slowMotion: SlowMotionProfile = SlowMotionProfile.FHD240,
    val timelapseSpeed: Int = 10,
    val flash: FlashMode = FlashMode.OFF,
    /** The front camera has no flash, the screen is one: [FlashMode.TORCH] keeps it white (see UiState.screenLight). */
    val frontFlash: FlashMode = FlashMode.OFF,
    val timer: TimerMode = TimerMode.OFF,
    /**
     * Camera torch strength (FLASH_MODE_TORCH), percent of the HAL's 60 mA per LED, up to 250: one for slow motion,
     * whose short exposures want the most light (240 fps, dim room: 60 mA = viewfinder 36/255, 150 mA = 53), one for
     * the other modes. See data/TorchStrength.kt.
     */
    val torchStrength: Int = 100,
    val slowMotionTorchStrength: Int = 250,
    /** Portrait background blur, percent of the largest (2.5 % of the picture's long side). */
    val portraitBlur: Int = 60,
) {
    /** The camera torch strength for the current mode. */
    val cameraTorch: Int
        get() = if (mode == CameraMode.SLOW_MOTION) slowMotionTorchStrength else torchStrength

    /** 108 MP photo: chosen and possible (1:1 is cut from a 12 MP frame until the native encoder can crop 108 MP). */
    val ultraRes: Boolean
        get() = mode == CameraMode.PHOTO && photoResolution == PhotoResolution.MP108 && aspect != AspectRatio.RATIO_1_1
}

private val Context.dataStore: DataStore<Preferences> by preferencesDataStore(name = "settings")

class SettingsRepository(private val context: Context) {
    private object K {
        val GRID = booleanPreferencesKey("grid")
        val SOUND = booleanPreferencesKey("shutter_sound")
        val VOLUME = stringPreferencesKey("volume_keys")
        val CODEC = stringPreferencesKey("video_codec")
        val STAB = booleanPreferencesKey("stabilization")
        val AUDIO = booleanPreferencesKey("record_audio")
        val RAW = booleanPreferencesKey("save_raw")
        val ENHANCED = booleanPreferencesKey("enhanced_processing")
        val ZSL = booleanPreferencesKey("zero_shutter_lag")
        val HDR = booleanPreferencesKey("auto_hdr") // before the HDR modes: read once, as AUTO / OFF
        val HDR_MODE = stringPreferencesKey("hdr_mode")
        val MIRROR = booleanPreferencesKey("mirror_selfies")
        val LOCATION = booleanPreferencesKey("save_location")
        val LEVEL = booleanPreferencesKey("level")
        val CODES = booleanPreferencesKey("scan_codes")
        val MODE = stringPreferencesKey("mode")
        val ASPECT = stringPreferencesKey("aspect")
        val PHOTO_RES = stringPreferencesKey("photo_resolution")
        val VIDEO = intPreferencesKey("video_profile")
        val SLOWMO = intPreferencesKey("slow_motion")
        val TIMELAPSE = intPreferencesKey("timelapse_speed")
        val TORCH = intPreferencesKey("torch_strength")
        val TORCH_SLOWMO = intPreferencesKey("slowmo_torch_strength")
        val PORTRAIT_BLUR = intPreferencesKey("portrait_blur")
        val FLASH = stringPreferencesKey("flash")
        val FRONT_FLASH = stringPreferencesKey("front_flash")
        val TIMER = stringPreferencesKey("timer")
    }

    val settings: Flow<AppSettings> = context.dataStore.data.map { readFrom(it) }

    suspend fun update(transform: (AppSettings) -> AppSettings) {
        context.dataStore.edit { p ->
            val new = transform(readFrom(p))
            p[K.GRID] = new.gridLines
            p[K.SOUND] = new.shutterSound
            p[K.VOLUME] = new.volumeKeys.name
            p[K.CODEC] = new.videoCodec.name
            p[K.STAB] = new.stabilization
            p[K.AUDIO] = new.recordAudio
            p[K.RAW] = new.saveRaw
            p[K.ENHANCED] = new.enhancedProcessing
            p[K.ZSL] = new.zeroShutterLag
            p[K.HDR_MODE] = new.hdr.name
            p[K.MIRROR] = new.mirrorSelfies
            p[K.LOCATION] = new.saveLocation
            p[K.LEVEL] = new.level
            p[K.CODES] = new.scanCodes
            p[K.MODE] = new.mode.name
            p[K.ASPECT] = new.aspect.name
            p[K.PHOTO_RES] = new.photoResolution.name
            p[K.VIDEO] = VideoProfile.ALL.indexOf(new.videoProfile).coerceAtLeast(0)
            p[K.SLOWMO] = SlowMotionProfile.ALL.indexOf(new.slowMotion).coerceAtLeast(0)
            p[K.TIMELAPSE] = new.timelapseSpeed
            p[K.TORCH] = new.torchStrength
            p[K.TORCH_SLOWMO] = new.slowMotionTorchStrength
            p[K.PORTRAIT_BLUR] = new.portraitBlur
            p[K.FLASH] = new.flash.name
            p[K.FRONT_FLASH] = new.frontFlash.name
            p[K.TIMER] = new.timer.name
        }
    }

    private fun readFrom(p: Preferences): AppSettings {
        val d = AppSettings()
        return AppSettings(
            gridLines = p[K.GRID] ?: d.gridLines,
            shutterSound = p[K.SOUND] ?: d.shutterSound,
            volumeKeys = enumOr(p[K.VOLUME], d.volumeKeys),
            videoCodec = enumOr(p[K.CODEC], d.videoCodec),
            stabilization = p[K.STAB] ?: d.stabilization,
            recordAudio = p[K.AUDIO] ?: d.recordAudio,
            saveRaw = p[K.RAW] ?: d.saveRaw,
            enhancedProcessing = p[K.ENHANCED] ?: d.enhancedProcessing,
            zeroShutterLag = p[K.ZSL] ?: d.zeroShutterLag,
            hdr = p[K.HDR_MODE]?.let { enumOr(it, d.hdr) } ?: if (p[K.HDR] == false) HdrMode.OFF else d.hdr,
            mirrorSelfies = p[K.MIRROR] ?: d.mirrorSelfies,
            saveLocation = p[K.LOCATION] ?: d.saveLocation,
            level = p[K.LEVEL] ?: d.level,
            scanCodes = p[K.CODES] ?: d.scanCodes,
            mode = enumOr(p[K.MODE], d.mode),
            aspect = enumOr(p[K.ASPECT], d.aspect),
            photoResolution = enumOr(p[K.PHOTO_RES], d.photoResolution),
            videoProfile = VideoProfile.ALL.getOrNull(p[K.VIDEO] ?: -1) ?: d.videoProfile,
            slowMotion = SlowMotionProfile.ALL.getOrNull(p[K.SLOWMO] ?: -1) ?: d.slowMotion,
            timelapseSpeed = p[K.TIMELAPSE]?.takeIf { it in org.xpeng.camera.model.TIMELAPSE_SPEEDS } ?: d.timelapseSpeed,
            flash = enumOr(p[K.FLASH], d.flash),
            frontFlash = enumOr(p[K.FRONT_FLASH], d.frontFlash),
            timer = enumOr(p[K.TIMER], d.timer),
            torchStrength = p[K.TORCH]?.takeIf { it in 1..250 } ?: d.torchStrength,
            slowMotionTorchStrength = p[K.TORCH_SLOWMO]?.takeIf { it in 1..250 } ?: d.slowMotionTorchStrength,
            portraitBlur = p[K.PORTRAIT_BLUR]?.takeIf { it in 0..100 } ?: d.portraitBlur,
        )
    }

    private inline fun <reified E : Enum<E>> enumOr(name: String?, default: E): E =
        name?.let { n -> enumValues<E>().firstOrNull { it.name == n } } ?: default
}
