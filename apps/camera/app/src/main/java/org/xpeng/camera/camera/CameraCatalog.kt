package org.xpeng.camera.camera

import android.graphics.ImageFormat
import android.graphics.Rect
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CameraMetadata
import android.util.Log
import android.util.Range
import android.util.Size
import org.xpeng.camera.camera.VendorKeys.getVendor

/** One camera ID as the app sees it. */
class CameraDeviceInfo(val id: String, val chars: CameraCharacteristics) {
    val facing: Int = chars[CameraCharacteristics.LENS_FACING] ?: CameraMetadata.LENS_FACING_BACK
    private val capabilities: IntArray = chars[CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES] ?: IntArray(0)
    val isLogical: Boolean =
        CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA in capabilities
    val physicalIds: Set<String> = if (isLogical) chars.physicalCameraIds else emptySet()
    val isMono: Boolean = chars[CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT] ==
        CameraMetadata.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_MONO
    val supportsHighSpeed: Boolean =
        CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO in capabilities
    val supportsManual: Boolean = CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR in capabilities
    val supportsRaw: Boolean = CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_RAW in capabilities
    val pixelArray: Size = chars[CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE] ?: Size(0, 0)
    val activeArray: Rect = chars[CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE] ?: Rect()
    val focalLength: Float = chars[CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS]?.minOrNull() ?: 0f
    /** Diopters; 0 = fixed focus. */
    val minFocusDiopters: Float = chars[CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE] ?: 0f
    val hasAutoFocus: Boolean = minFocusDiopters > 0f
    val zoomRange: Range<Float> = chars[CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE] ?: Range(1f, 1f)
    val sensorOrientation: Int = chars[CameraCharacteristics.SENSOR_ORIENTATION] ?: 90
    val hasFlash: Boolean = chars[CameraCharacteristics.FLASH_INFO_AVAILABLE] ?: false
    val faceDetect: Boolean = chars[CameraCharacteristics.STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES]
        ?.contains(CameraMetadata.STATISTICS_FACE_DETECT_MODE_SIMPLE) == true
    /** Sensor timestamps are CLOCK_BOOTTIME (REALTIME source) rather than CLOCK_MONOTONIC. */
    val timestampBoottime: Boolean = chars[CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE] ==
        CameraMetadata.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME
    val isoRange: Range<Int>? = chars[CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE]
    val exposureRange: Range<Long>? = chars[CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE]
    val evRange: Range<Int> = chars[CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE] ?: Range(0, 0)
    val evStep: Float = chars[CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP]?.toFloat() ?: 0f
    val fpsRanges: List<Range<Int>> = chars[CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES]?.toList()
        ?: emptyList()
    val stabilizationModes: IntArray =
        chars[CameraCharacteristics.CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES] ?: IntArray(0)

    /** Full Quad-CFA resolution (12000x9000 on the main camera), when the HAL exposes remosaic. */
    val qcfaSize: Size? = run {
        val isQcfa = chars.getVendor(VendorKeys.QCFA_IS_SENSOR)?.toInt() == 1
        val dim = chars.getVendor(VendorKeys.QCFA_DIMENSION)
        if (isQcfa && dim != null && dim.size >= 2) Size(dim[0], dim[1]) else null
    }

    /** Sizes the HAL can deliver in a Quad-CFA session (12000x9000, 12000x6750, ...). */
    val qcfaSizes: List<Size> = chars.getVendor(VendorKeys.QCFA_HIGH_RES_SIZES)?.let { a ->
        (0 until a.size / 2).map { Size(a[2 * it], a[2 * it + 1]) }
    } ?: listOfNotNull(qcfaSize)

    /** Video sizes the HAL supports beyond the stream configuration map (8K24 on the main camera). */
    val qcfaVideoConfigs: List<Pair<Size, Int>> = chars.getVendor(VendorKeys.QCFA_VIDEO_CONFIG)?.let { a ->
        (0 until a.size / 3).map { Size(a[3 * it], a[3 * it + 1]) to a[3 * it + 2] / 1000 }
    } ?: emptyList()

    private val streamMap = chars[CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP]

    fun outputSizes(format: Int): List<Size> =
        streamMap?.getOutputSizes(format)?.toList()?.sortedByDescending { it.width.toLong() * it.height } ?: emptyList()

    /** The stream map's minimum frame duration of [size] in [format] (0: not listed). */
    fun minFrameDurationNs(format: Int, size: Size): Long =
        try {
            streamMap?.getOutputMinFrameDuration(format, size) ?: 0L
        } catch (_: IllegalArgumentException) {
            0L
        }

    fun previewSizes(): List<Size> =
        streamMap?.getOutputSizes(android.view.SurfaceHolder::class.java)?.toList() ?: emptyList()

    fun highSpeedFpsFor(size: Size): List<Range<Int>> =
        try {
            streamMap?.getHighSpeedVideoFpsRangesFor(size)?.toList() ?: emptyList()
        } catch (e: IllegalArgumentException) {
            emptyList()
        }

    fun highSpeedSizes(): List<Size> = streamMap?.highSpeedVideoSizes?.toList() ?: emptyList()

    /** Largest JPEG of the given aspect (long/short) in the regular stream configuration map. */
    fun largestJpeg(aspect: Float): Size? =
        outputSizes(ImageFormat.JPEG).firstOrNull { kotlin.math.abs(it.width.toFloat() / it.height - aspect) < 0.01f }

    override fun toString(): String =
        "cam $id facing=$facing logical=$isLogical$physicalIds mono=$isMono px=$pixelArray f=$focalLength " +
            "minFocus=$minFocusDiopters zoom=$zoomRange qcfa=$qcfaSize hs=$supportsHighSpeed"
}

/**
 * Maps the HAL's camera IDs to lenses by their characteristics (not by number): on xpeng 0 = main 108 MP,
 * 1 = front, 2 = mono depth, 3 = ultrawide (2.5 cm close focus: Moto's "macro vision" lens),
 * 4 = logical {3, 0, 2} with 0.5x-10x seamless zoom.
 */
class CameraCatalog(manager: CameraManager) {
    val devices: List<CameraDeviceInfo> = manager.cameraIdList.map { CameraDeviceInfo(it, manager.getCameraCharacteristics(it)) }

    private val backPhysical = devices.filter {
        it.facing == CameraMetadata.LENS_FACING_BACK && !it.isLogical && !it.isMono
    }

    /** Main camera: the Quad-CFA one, else the longest focal length (first such ID). */
    val main: CameraDeviceInfo? = backPhysical.firstOrNull { it.qcfaSize != null }
        ?: backPhysical.maxByOrNull { it.focalLength }

    val ultrawide: CameraDeviceInfo? = backPhysical
        .filter { it.id != main?.id && it.focalLength < (main?.focalLength ?: 0f) }
        .minByOrNull { it.focalLength }

    /** Seamless-zoom logical camera covering ultrawide and main. */
    val logicalBack: CameraDeviceInfo? = devices.firstOrNull {
        it.facing == CameraMetadata.LENS_FACING_BACK && it.isLogical && it.zoomRange.lower < 1f
    }

    val front: CameraDeviceInfo? = devices.firstOrNull { it.facing == CameraMetadata.LENS_FACING_FRONT && !it.isMono }

    /** The ultrawide focuses closest, so it is the macro lens. */
    val macro: CameraDeviceInfo? = ultrawide?.takeIf { it.minFocusDiopters >= 20f }

    fun byId(id: String): CameraDeviceInfo? = devices.firstOrNull { it.id == id }

    init {
        devices.forEach { Log.i("CameraCatalog", it.toString()) }
        Log.i(
            "CameraCatalog",
            "main=${main?.id} uw=${ultrawide?.id} logical=${logicalBack?.id} front=${front?.id} macro=${macro?.id}",
        )
    }
}
