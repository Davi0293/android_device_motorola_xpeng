package org.xpeng.camera.camera

import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CaptureRequest
import android.util.Log

/**
 * Vendor tags of the xpeng camera HAL (Qualcomm CamX + Motorola/Lenovo extensions), from its static metadata
 * (`dumpsys media.camera`) and how the stock camera uses them. 108 MP and other "privileged" stream sizes also need
 * the package in persist.vendor.camera.privapp.list (cameraserver then keeps exact YUV/JPEG sizes).
 */
object VendorKeys {
    private const val TAG = "VendorKeys"

    // --- request / session keys (all Byte flags unless noted) ---
    /** Session mode of the Moto HAL; 2 = Quad-CFA (full-resolution remosaic) session. */
    val SESSION_MODE = requestKey<Byte>("com.lenovo.moto.control.session_mode")
    const val SESSION_MODE_QCFA: Byte = 2

    /** Per-capture: remosaic the Quad-CFA sensor output to full resolution (hardware remosaic). */
    val DO_REMOSAIC = requestKey<Byte>("com.lenovo.moto.quadra_cfa.do_remosaic")

    /** Session key telling the HAL that the client is a Moto-style camera app. */
    val IS_MOT_CAMERA = requestKey<Byte>("com.lenovo.moto.clientapp.is_motcamera2")

    /** Macro mode on the ultrawide (close-focus tuning). */
    val IS_MACRO_MODE = requestKey<Byte>("com.lenovo.moto.clientapp.is_macro_mode")

    /** Qualcomm manual white balance: mode 1 = colour temperature (Kelvin in COLOR_TEMPERATURE). */
    val MANUAL_WB_MODE = requestKey<Int>("org.codeaurora.qcamera3.manualWB.partial_mwb_mode")
    val MANUAL_WB_CCT = requestKey<Int>("org.codeaurora.qcamera3.manualWB.color_temperature")

    /**
     * Qualcomm ISO/exposure priority: select 0 = ISO priority (value: ISO mode index), 1 = exposure-time priority
     * (value: nanoseconds); the AE then picks the other side, including the ISP's digital gain.
     */
    val ISO_EXP_SELECT = requestKey<Int>("org.codeaurora.qcamera3.iso_exp_priority.select_priority")
    val ISO_EXP_VALUE = requestKey<Long>("org.codeaurora.qcamera3.iso_exp_priority.use_iso_exp_priority")
    const val PRIORITY_ISO = 0
    const val PRIORITY_EXPOSURE = 1

    // --- static characteristics ---
    val QCFA_IS_SENSOR = characteristicsKey<Byte>("com.lenovo.moto.quadra_cfa.is_qcfa_sensor")
    val QCFA_DIMENSION = characteristicsKey<IntArray>("com.lenovo.moto.quadra_cfa.qcfa_dimension")
    val QCFA_HIGH_RES_SIZES = characteristicsKey<IntArray>("com.lenovo.moto.quadra_cfa.high_resolution_sizes")
    val QCFA_VIDEO_CONFIG = characteristicsKey<IntArray>("com.lenovo.moto.quadra_cfa.video_config")
    val SENSOR_MODE_TABLE = characteristicsKey<IntArray>("org.quic.camera2.sensormode.info.SensorModeTable")
    val WB_CCT_RANGE = characteristicsKey<IntArray>("org.codeaurora.qcamera3.manualWB.color_temperature_range")

    private inline fun <reified T : Any> requestKey(name: String): CaptureRequest.Key<T> =
        CaptureRequest.Key(name, T::class.javaObjectType)

    private inline fun <reified T : Any> characteristicsKey(name: String): CameraCharacteristics.Key<T> =
        CameraCharacteristics.Key(name, T::class.javaObjectType)

    /** Sets a vendor key, ignoring HALs/cameras that do not define it. */
    fun <T> CaptureRequest.Builder.setVendor(key: CaptureRequest.Key<T>, value: T) {
        try {
            set(key, value)
        } catch (e: IllegalArgumentException) {
            Log.w(TAG, "vendor key ${key.name} not supported: ${e.message}")
        }
    }

    fun <T> CameraCharacteristics.getVendor(key: CameraCharacteristics.Key<T>): T? =
        try {
            get(key)
        } catch (e: IllegalArgumentException) {
            null
        }
}
