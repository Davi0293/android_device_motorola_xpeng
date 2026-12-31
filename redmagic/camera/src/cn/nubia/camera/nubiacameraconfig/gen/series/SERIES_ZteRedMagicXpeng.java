package cn.nubia.camera.nubiacameraconfig.gen.series;

import java.io.BufferedReader;
import java.io.FileReader;
import java.util.Map;

/**
 * What RedMagic's camera app offers on the Moto g200. The app loads this class by name (ro.vendor.feature.camera_series_info) over
 * its own defaults, in which nearly everything is off. The names and values are those of its SERIES_ZteRedMagic12.
 */
public class SERIES_ZteRedMagicXpeng {
    private static final boolean TEST = false;                  // redmagic-camera.py --test
    private static final String TEST_FILE = "/sdcard/Android/data/com.android.camera/files/features.txt";

    private static final String[] ON = {
        "ProMode", "NightSceneMode", "PrettyMode", "StarTrackMode", "StarrySkyMode", "EletronicFnoMode", "LightDrawMode",
        "LongExposureMode", "MultiExposureMode", "SlowMotionMode", "TimeLapseMode", "CloneMode", "TrajectoryMode", "MicroSpurMode",
        "PanoramaMode", "ZoomBlurMode", "FreezeVideoMode", "EleFnoVideoMode", "VlogMode", "HitchcockMode", "PrismaMode",
        "DocumentMode", "MultiRecordMode", "CartoonMode", "SunsetMode", "VideoAntiShake", "1080p_60fpsVideo", "4k_60fps",
        "VideoPretty", "VideoEffect", "EffectMultiSelect", "BokehEffect", "HighQualitySize4Pano", "QRcodeScan", "NewWatermarkStyle",
        "LivePhoto", "MultiPointFocus", "SmartComposition", "HistogramWarning", "FocalLenInfo", "IsForceOnlyShowZoomX",
        "GestureControl", "QuickStreetModeLaunch", "QcfaMode", "VideoWatermark", "StarTrackAutoE", "StarrySkyRaw", "StarrySkyTimelapse", "NightSceneRawCapture",
        "SuperPanorama", "ProSurroundEffectSupport",    // 12 pictures joined; one press, three exposures or white balances
        "SportCapture",         // Motion capture, see Lenses.MOTION
        // RedMagic's camera driver does these, here com.xpeng.camera.Finish does
        "HALEffect", "HALPretty", "HALMirror",
        "Normal_AI",            // scene recognition, with the model below
    };

    private static final String[] VALUES = {
        // Lenses: 24 mm, 0.5x is the ultrawide (16 mm), front 28 mm
        "ZoomType", "3",        // the app changes the camera itself: the joined one (4) gives empty full-size pictures
        "ZoomMainFocalLen", "24", "ZoomFocalLenMap", "0.5-16,1.5-35,2-48,3-70", "FrontCameraFocalLengthIn35mm", "28.0",
        "WideZoom", "0.5", "HalWideZoom", "0.645",    // by the lens data; so both cameras show the same at 1
        "FarZoom", null, "HalFarZoom", null, "StreetZoom", "2",
        "ZoomKeyPhoto", "0.5-1-2-5-10", "ZoomKeyVideo", "0.5-1-2-5-10",
        "ZoomRange", "wide-0.5-1,main-1-10,sat-0.5-10,micro-1-3",
        "ZoomCameraPhoto", "wide-main", "ZoomCameraVideo", "wide-main", "ZoomCameraHighVideo", "wide-main",
        "ZoomCameraHdrVideo", "main", "ZoomShortcut", "1+0.5-1-2,18+0.5-1-2,33+1-2",
        "SatZoomPairs", "18+0.5-0.7-1.0-1.0-10-10,1+0.5-0.7-1.0-1.0-10-10", "SatAdvanceZoom", "true",
        "MemberZoomRange", "13-0.5-2,53-0.5-2,55-0.5-2,56-0.5-2", "WideVideoMaxZoom", "3", "MainVideoMaxZoom", "10",
        "PhotoShortcutMap", "wide+0.5,main+1-1.5,street+2-5-10", "VideoShortcutMap", "wide+0.5,main+1-1.5,street+2",
        "ZoomArcButton", "1+0.5-1-2-3-5-10,18+0.5-1-2-3-10",
        // Close-ups: the ultrawide focuses down to 2.5 cm, the main camera to 10 cm
        "MicroCameraId", "wide", "IsMicroZoom", "true", "MircoShortcutMap", "main+1,street+2",
        "memberDefaultZoom", "33-1",     // without it Macro starts at 0.7, which is below its range: the camera driver stops
        "UseArcSoftBeautifyTwoInOne", "2",
        "PortraitSingleBokeh", "halArc",        // also done in Finish
        "SceneClassifyModel", "0",              // MultiScenePictureClassifier.tflite, on the GPU; the newer one (1) needs a newer NPU
        "AutoFocusTrack", "1-18",               // Photo and Video: Qualcomm's tracker, press and hold
        "SupportChangeVideoSoundSource", "18-51",
        "ImmersionMode", "1",                   // double tap for a full screen preview; 1: without RedMagic's voice assistant
        // Done by the app itself: this phone's camera driver has none of RedMagic's processing
        "HALWaterMark", "false", "HALHdr", "false",
        "PortraitLight", "false",               // off on all RedMagic phones too: the app comes without the library for it
        "SensorUnSupportedVideoQuality", "wide/8-120&8k-30&6-60",
    };

    public static void overwriteFeatures(Map<String, String> features) {
        for (String name : ON) features.put(name, "true");
        for (int i = 0; i < VALUES.length; i += 2) features.put(VALUES[i], VALUES[i + 1]);
        if (!TEST) return;
        try (BufferedReader lines = new BufferedReader(new FileReader(TEST_FILE))) {
            for (String line; (line = lines.readLine()) != null; ) {
                int at = line.indexOf('=');
                if (at > 0) features.put(line.substring(0, at), line.substring(at + 1));
            }
        } catch (java.io.IOException none) {
        }
    }
}
