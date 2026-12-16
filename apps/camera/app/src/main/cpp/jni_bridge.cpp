// JNI entry points of the camera's native processing library (libxpcam.so).
#include <android/bitmap.h>
#include <android/log.h>
#include <jni.h>

#include <cmath>
#include <cstdio>
#include <string>

#include "burst.h"
#include "denoise.h"
#include "interp.h"
#include "portrait.h"

#define LOG_TAG "xpcam"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {
xp::Burst* burst(jlong h) { return reinterpret_cast<xp::Burst*>(h); }

// The planes must hold the whole frame (rows x stride): a short buffer would be read past its end.
bool planesHold(JNIEnv* env, xp::Burst* b, jobject y, jint yRow, jobject u, jobject v, jint uvRow, jint uvPix) {
    const long w = b->width(), h = b->height();
    const long needY = (h - 1) * long(yRow) + w;
    const long needC = (h / 2 - 1) * long(uvRow) + (w / 2 - 1) * long(uvPix) + 1;
    return env->GetDirectBufferCapacity(y) >= needY && env->GetDirectBufferCapacity(u) >= needC &&
           env->GetDirectBufferCapacity(v) >= needC;
}
} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_version(JNIEnv* env, jclass) {
    return env->NewStringUTF("xpcam 0.2");
}

extern "C" JNIEXPORT jlong JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstCreate(JNIEnv*, jclass, jint w, jint h, jint maxFrames) {
    if (w <= 0 || h <= 0 || maxFrames <= 0) return 0;
    return reinterpret_cast<jlong>(new xp::Burst(w, h, maxFrames));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstAddFrame(JNIEnv* env, jclass, jlong h, jobject y, jint yRowStride,
                                                        jobject u, jobject v, jint uvRowStride, jint uvPixelStride) {
    auto* b = burst(h);
    if (!b) return JNI_FALSE;
    auto* py = static_cast<const uint8_t*>(env->GetDirectBufferAddress(y));
    auto* pu = static_cast<const uint8_t*>(env->GetDirectBufferAddress(u));
    auto* pv = static_cast<const uint8_t*>(env->GetDirectBufferAddress(v));
    if (!py || !pu || !pv) {
        ALOGE("burstAddFrame: planes are not direct buffers");
        return JNI_FALSE;
    }
    if (!planesHold(env, b, y, yRowStride, u, v, uvRowStride, uvPixelStride)) {
        ALOGE("burstAddFrame: planes shorter than the frame, skipped");
        return JNI_FALSE;
    }
    return b->addFrame(py, yRowStride, pu, pv, uvRowStride, uvPixelStride) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstAddShortFrame(JNIEnv* env, jclass, jlong h, jobject y, jint yRowStride,
                                                             jobject u, jobject v, jint uvRowStride, jint uvPixelStride) {
    auto* b = burst(h);
    if (!b) return JNI_FALSE;
    auto* py = static_cast<const uint8_t*>(env->GetDirectBufferAddress(y));
    auto* pu = static_cast<const uint8_t*>(env->GetDirectBufferAddress(u));
    auto* pv = static_cast<const uint8_t*>(env->GetDirectBufferAddress(v));
    if (!py || !pu || !pv || !planesHold(env, b, y, yRowStride, u, v, uvRowStride, uvPixelStride)) return JNI_FALSE;
    return b->addShortFrame(py, yRowStride, pu, pv, uvRowStride, uvPixelStride) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jfloat JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstLastClip(JNIEnv*, jclass, jlong h) {
    auto* b = burst(h);
    return b ? b->lastClip() : 0.f;
}

extern "C" JNIEXPORT jfloat JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstResidualNoise(JNIEnv*, jclass, jlong h) {
    auto* b = burst(h);
    return b ? b->residualNoise() : 0.f;
}

extern "C" JNIEXPORT jint JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstCount(JNIEnv*, jclass, jlong h) {
    auto* b = burst(h);
    return b ? b->count() : 0;
}

// Writes the merged picture, cropped at (cropX, cropY) to the bitmap's size, into an RGBA_8888 bitmap.
extern "C" JNIEXPORT jstring JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstProcess(JNIEnv* env, jclass, jlong h, jobject bitmap, jint cropX,
                                                       jint cropY, jfloat strength, jfloat sharpen,
                                                       jfloat brightenTarget, jfloat minGain, jfloat maxGain,
                                                       jint refCandidates, jint flip, jfloat localTone,
                                                       jfloat sharpenMid, jfloat sharpenSigma, jfloat sharpenSlack) {
    auto* b = burst(h);
    if (!b) return nullptr;
    AndroidBitmapInfo info{};
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        ALOGE("burstProcess: need an RGBA_8888 bitmap");
        return nullptr;
    }
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) return nullptr;
    xp::MergeParams p;
    p.strength = strength;
    p.sharpen = sharpen;
    p.brightenTarget = brightenTarget;
    p.minGain = minGain;
    p.maxGain = maxGain;
    p.refCandidates = refCandidates;
    p.flip = flip;
    p.localTone = localTone;
    p.sharpenMid = sharpenMid;
    p.sharpenSigma = sharpenSigma;
    p.sharpenSlack = sharpenSlack;
    bool ok = b->process(p, static_cast<uint8_t*>(pixels), int(info.stride), cropX, cropY, int(info.width),
                         int(info.height));
    AndroidBitmap_unlockPixels(env, bitmap);
    if (!ok) return nullptr;
    ALOGI("burst: %s", b->log().c_str());
    return env->NewStringUTF(b->log().c_str());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstDump(JNIEnv* env, jclass, jlong h, jstring dir) {
    auto* b = burst(h);
    if (!b) return JNI_FALSE;
    const char* d = env->GetStringUTFChars(dir, nullptr);
    bool ok = b->dump(d);
    env->ReleaseStringUTFChars(dir, d);
    return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_burstDestroy(JNIEnv*, jclass, jlong h) {
    delete burst(h);
}

// --- super slow motion: frame interpolation ---------------------------------------------------------------

namespace {
xp::Interpolator* interp(jlong h) { return reinterpret_cast<xp::Interpolator*>(h); }
uint8_t* addr(JNIEnv* env, jobject b) { return static_cast<uint8_t*>(env->GetDirectBufferAddress(b)); }
} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpCreate(JNIEnv*, jclass, jint w, jint h, jboolean gpu) {
    if (w <= 0 || h <= 0) return 0;
    auto* ip = new xp::Interpolator(w, h, gpu == JNI_TRUE);
    ALOGI("interpolator %dx%d on the %s", w, h, ip->onGpu() ? "GPU" : "CPU");
    return reinterpret_cast<jlong>(ip);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpPush(JNIEnv* env, jclass, jlong h, jobject y, jint yRow, jobject u,
                                                     jobject v, jint uvRow, jint uvPix) {
    auto* ip = interp(h);
    uint8_t *py = addr(env, y), *pu = addr(env, u), *pv = addr(env, v);
    if (!ip || !py || !pu || !pv) return JNI_FALSE;
    ip->push(py, yRow, pu, pv, uvRow, uvPix, size_t(env->GetDirectBufferCapacity(y)), size_t(env->GetDirectBufferCapacity(u)),
             size_t(env->GetDirectBufferCapacity(v)));
    return ip->ready() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpWrite(JNIEnv* env, jclass, jlong h, jfloat t, jobject y, jint yRow,
                                                      jobject u, jobject v, jint uvRow, jint uvPix) {
    auto* ip = interp(h);
    uint8_t *py = addr(env, y), *pu = addr(env, u), *pv = addr(env, v);
    if (!ip || !py || !pu || !pv) return JNI_FALSE;
    // t >= 1: the last pushed frame itself
    if (t >= 1.f) ip->current(py, yRow, pu, pv, uvRow, uvPix);
    else ip->interpolate(t, py, yRow, pu, pv, uvRow, uvPix);
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpPrepare(JNIEnv*, jclass, jlong h, jint factor) {
    if (factor < 2 || factor > 16) return;
    float ts[16];
    for (int k = 1; k < factor; ++k) ts[k - 1] = float(k) / float(factor);
    if (auto* ip = interp(h)) ip->prepare(ts, factor - 1);
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpSetNeuralMode(JNIEnv*, jclass, jlong h, jboolean on) {
    if (auto* ip = interp(h)) ip->setNeuralMode(on == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpPackRgba(JNIEnv* env, jclass, jlong h, jint which, jobject out,
                                                         jint ow, jint oh) {
    auto* ip = interp(h);
    auto* dst = addr(env, out);
    if (!ip || !dst || ow <= 0 || oh <= 0 || env->GetDirectBufferCapacity(out) < jlong(ow) * oh * 4) return JNI_FALSE;
    return ip->packRgba(which, dst, ow, oh) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpSetFlowMask(JNIEnv* env, jclass, jlong h, jobject flowMask,
                                                            jint fw, jint fh) {
    auto* ip = interp(h);
    const auto* fm = static_cast<const float*>(env->GetDirectBufferAddress(flowMask));
    if (!ip || !fm || fw <= 0 || fh <= 0 || env->GetDirectBufferCapacity(flowMask) < jlong(5) * fw * fh * 4)
        return JNI_FALSE;
    return ip->setNeuralFlow(fm, fw, fh) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpClearFlowMask(JNIEnv*, jclass, jlong h) {
    if (auto* ip = interp(h)) ip->clearNeuralFlow();
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_interpDestroy(JNIEnv*, jclass, jlong h) {
    if (auto* ip = interp(h)) {
        const auto& s = ip->stats();
        ALOGI("interpolator stages: levels %.0f, flow %.0f, motion %.0f, warp %.0f, copy %.0f ms (%s at the end)", s.levels,
              s.flow, s.motion, s.warp, s.copy, ip->onGpu() ? "GPU" : "CPU");
    }
    delete interp(h);
}

// --- pipelined slow-motion frame pool + direct YUV copy -----------------------------------------------------

namespace {
struct YuvPool {
    int w = 0, h = 0;
    std::vector<xp::Yuv420> slots;
    // Consumer-owned filtered 6-plane flow+mask+occ buffer (prepared once per pair, reused for t = 0.25/0.50/0.75)
    int fw = 0, fh = 0;
    std::vector<float> filteredFlow;
};
YuvPool* yuvPool(jlong h) { return reinterpret_cast<YuvPool*>(h); }
} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolCreate(JNIEnv*, jclass, jint w, jint h, jint count) {
    if (w <= 0 || h <= 0 || count <= 0 || count > 16) return 0;
    auto* p = new YuvPool();
    p->w = w & ~1;
    p->h = h & ~1;
    p->slots.resize(size_t(count));
    for (auto& s : p->slots) s.resize(p->w, p->h);
    return reinterpret_cast<jlong>(p);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolPush(JNIEnv* env, jclass, jlong h, jint slot, jobject y, jint yRow,
                                                      jobject u, jobject v, jint uvRow, jint uvPix) {
    auto* p = yuvPool(h);
    uint8_t *py = addr(env, y), *pu = addr(env, u), *pv = addr(env, v);
    if (!p || slot < 0 || size_t(slot) >= p->slots.size() || !py || !pu || !pv) return JNI_FALSE;
    xp::Interpolator::copyFromImage(p->slots[size_t(slot)], py, yRow, pu, pv, uvRow, uvPix,
                                    size_t(env->GetDirectBufferCapacity(y)), size_t(env->GetDirectBufferCapacity(u)),
                                    size_t(env->GetDirectBufferCapacity(v)));
    return JNI_TRUE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolPackRgba(JNIEnv* env, jclass, jlong h, jint slot, jobject out,
                                                          jint ow, jint oh) {
    auto* p = yuvPool(h);
    auto* dst = addr(env, out);
    if (!p || slot < 0 || size_t(slot) >= p->slots.size() || !dst || ow <= 0 || oh <= 0 ||
        env->GetDirectBufferCapacity(out) < jlong(ow) * oh * 4)
        return JNI_FALSE;
    xp::Interpolator::packRgbaFromYuv(p->slots[size_t(slot)], dst, ow, oh);
    return JNI_TRUE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolWrite(JNIEnv* env, jclass, jlong h, jint slot, jobject y, jint yRow,
                                                       jobject u, jobject v, jint uvRow, jint uvPix) {
    auto* p = yuvPool(h);
    uint8_t *py = addr(env, y), *pu = addr(env, u), *pv = addr(env, v);
    if (!p || slot < 0 || size_t(slot) >= p->slots.size() || !py || !pu || !pv) return JNI_FALSE;
    xp::Interpolator::writeYuvOut(p->slots[size_t(slot)], py, yRow, pu, pv, uvRow, uvPix);
    return JNI_TRUE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolPrepareFlow(JNIEnv* env, jclass, jlong h, jobject flowMask, jint fw,
                                                             jint fh) {
    auto* p = yuvPool(h);
    const auto* fm = static_cast<const float*>(env->GetDirectBufferAddress(flowMask));
    if (!p || !fm || fw <= 0 || fh <= 0 || env->GetDirectBufferCapacity(flowMask) < jlong(5) * fw * fh * 4)
        return JNI_FALSE;
    p->fw = fw;
    p->fh = fh;
    xp::Interpolator::filterNeuralFlow(fm, fw, fh, p->w, p->h, p->filteredFlow);
    return JNI_TRUE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolWarpNeural(JNIEnv* env, jclass, jlong h, jint slot0, jint slot1,
                                                            jfloat t, jobject y, jint yRow, jobject u, jobject v,
                                                            jint uvRow, jint uvPix) {
    auto* p = yuvPool(h);
    uint8_t *py = addr(env, y), *pu = addr(env, u), *pv = addr(env, v);
    if (!p || slot0 < 0 || slot1 < 0 || size_t(slot0) >= p->slots.size() || size_t(slot1) >= p->slots.size() ||
        p->fw <= 0 || p->fh <= 0 || p->filteredFlow.empty() || !py || !pu || !pv)
        return JNI_FALSE;
    xp::Interpolator::warpNeuralDirect(p->slots[size_t(slot0)], p->slots[size_t(slot1)], p->filteredFlow.data(), p->fw,
                                       p->fh, t, py, yRow, pu, pv, uvRow, uvPix);
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_yuvPoolDestroy(JNIEnv*, jclass, jlong h) {
    delete yuvPool(h);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_copyYuvDirect(JNIEnv* env, jclass, jint w, jint h, jobject sy, jint syRow,
                                                        jobject su, jobject sv, jint suvRow, jint suvPix, jobject dy,
                                                        jint dyRow, jobject du, jobject dv, jint duvRow, jint duvPix) {
    uint8_t *psy = addr(env, sy), *psu = addr(env, su), *psv = addr(env, sv);
    uint8_t *pdy = addr(env, dy), *pdu = addr(env, du), *pdv = addr(env, dv);
    if (w <= 0 || h <= 0 || !psy || !psu || !psv || !pdy || !pdu || !pdv) return JNI_FALSE;
    xp::Interpolator::copyYuvDirect(w & ~1, h & ~1, psy, syRow, psu, psv, suvRow, suvPix,
                                    size_t(env->GetDirectBufferCapacity(sy)), size_t(env->GetDirectBufferCapacity(su)),
                                    size_t(env->GetDirectBufferCapacity(sv)), pdy, dyRow, pdu, pdv, duvRow, duvPix);
    return JNI_TRUE;
}

// --- portrait: depth model input and the blur ---------------------------------------------------------------

namespace {
// Locks an RGBA_8888 bitmap; null (logged) otherwise.
uint8_t* lockRgba(JNIEnv* env, jobject bitmap, AndroidBitmapInfo& info, const char* who) {
    void* pixels = nullptr;
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 ||
        AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) {
        ALOGE("%s: need an RGBA_8888 bitmap", who);
        return nullptr;
    }
    return static_cast<uint8_t*>(pixels);
}
} // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_portraitInput(JNIEnv* env, jclass, jobject bitmap, jint rotation, jobject out,
                                                        jint ow, jint oh) {
    auto* o = static_cast<uint8_t*>(env->GetDirectBufferAddress(out));
    if (!o || ow <= 0 || oh <= 0 || env->GetDirectBufferCapacity(out) < jlong(ow) * oh * 4) {
        ALOGE("portraitInput: the output buffer is not a direct buffer of %dx%d RGBA", ow, oh);
        return JNI_FALSE;
    }
    AndroidBitmapInfo info{};
    uint8_t* px = lockRgba(env, bitmap, info, "portraitInput");
    if (!px) return JNI_FALSE;
    xp::portrait::modelInput(px, int(info.width), int(info.height), int(info.stride), rotation, o, ow, oh);
    AndroidBitmap_unlockPixels(env, bitmap);
    return JNI_TRUE;
}

// faces: 4 floats (left, top, right, bottom; normalized) per face. tune: behind, front, range, highlights, edge
// colour sigma, minimum span (NaN = default). dumpDir: intermediate maps and the inputs (picture, depth) for tools/portrait_host.
extern "C" JNIEXPORT jstring JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_portraitRender(JNIEnv* env, jclass, jobject bitmap, jobject depth, jint dw,
                                                         jint dh, jint rotation, jfloat blur, jfloat focusX,
                                                         jfloat focusY, jfloatArray faces, jfloatArray tune,
                                                         jstring dumpDir) {
    const auto* d = static_cast<const float*>(env->GetDirectBufferAddress(depth));
    if (!d || dw <= 1 || dh <= 1 || env->GetDirectBufferCapacity(depth) < jlong(dw) * dh * 4) {
        ALOGE("portraitRender: the depth is not a direct buffer of %dx%d floats", dw, dh);
        return nullptr;
    }
    xp::portrait::Params p;
    p.blur = blur;
    p.focusX = focusX;
    p.focusY = focusY;
    if (faces) {
        const jsize n = env->GetArrayLength(faces) / 4;
        std::vector<float> f(size_t(n) * 4);
        env->GetFloatArrayRegion(faces, 0, n * 4, f.data());
        for (jsize i = 0; i < n; ++i) p.faces.push_back({f[i * 4], f[i * 4 + 1], f[i * 4 + 2], f[i * 4 + 3]});
    }
    if (tune) {
        float t[6];
        const jsize n = std::min<jsize>(6, env->GetArrayLength(tune));
        env->GetFloatArrayRegion(tune, 0, n, t);
        float* dst[6] = {&p.behind, &p.front, &p.range, &p.highlights, &p.colorSigma, &p.minSpan};
        for (jsize i = 0; i < n; ++i) {
            if (!std::isnan(t[i])) *dst[i] = t[i];
        }
    }
    if (dumpDir) {
        const char* s = env->GetStringUTFChars(dumpDir, nullptr);
        p.dumpDir = s;
        env->ReleaseStringUTFChars(dumpDir, s);
    }
    AndroidBitmapInfo info{};
    uint8_t* px = lockRgba(env, bitmap, info, "portraitRender");
    if (!px) return nullptr;
    if (!p.dumpDir.empty()) {
        // the inputs, for tools/portrait_host: picture.rgba (tightly packed), depth.f32, meta.txt
        const std::string dir = p.dumpDir;
        if (FILE* f = std::fopen((dir + "/picture.rgba").c_str(), "wb")) {
            for (uint32_t y = 0; y < info.height; ++y) std::fwrite(px + size_t(y) * info.stride, 1, size_t(info.width) * 4, f);
            std::fclose(f);
        }
        if (FILE* f = std::fopen((dir + "/depth.f32").c_str(), "wb")) {
            std::fwrite(d, sizeof(float), size_t(dw) * dh, f);
            std::fclose(f);
        }
        if (FILE* f = std::fopen((dir + "/meta.txt").c_str(), "w")) {
            std::fprintf(f, "%u %u %d %d %d\n%g %g %g\n", info.width, info.height, dw, dh, rotation, blur, focusX, focusY);
            for (const auto& r : p.faces) std::fprintf(f, "face %g %g %g %g\n", r.l, r.t, r.r, r.b);
            std::fclose(f);
        }
    }
    const std::string log = xp::portrait::render(px, int(info.width), int(info.height), int(info.stride), d, dw, dh,
                                                 rotation, p);
    AndroidBitmap_unlockPixels(env, bitmap);
    ALOGI("%s", log.c_str());
    return env->NewStringUTF(log.c_str());
}

// --- AI denoise (cpp/denoise.cpp): the NPU service denoises a downscaled copy, the correction comes back here --------

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_denoiseDown(JNIEnv* env, jclass, jobject bitmap, jint s, jobject out, jint ow,
                                                      jint oh) {
    auto* o = static_cast<uint8_t*>(env->GetDirectBufferAddress(out));
    AndroidBitmapInfo info{};
    uint8_t* px = lockRgba(env, bitmap, info, "denoiseDown");
    if (!px) return JNI_FALSE;
    const bool ok = o && s >= 1 && ow == int(info.width) / s && oh == int(info.height) / s && ow > 0 && oh > 0 &&
                    env->GetDirectBufferCapacity(out) >= jlong(ow) * oh * 4;
    if (ok) xp::denoise::downscale(px, int(info.width), int(info.height), int(info.stride), s, o);
    else ALOGE("denoiseDown: the output is not a direct buffer of %dx%d RGBA (picture %ux%u / %d)", ow, oh, info.width, info.height, s);
    AndroidBitmap_unlockPixels(env, bitmap);
    return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_denoiseApply(JNIEnv* env, jclass, jobject bitmap, jint s, jobject low,
                                                       jobject den, jint lw, jint lh, jfloat strength) {
    const auto* l = static_cast<const uint8_t*>(env->GetDirectBufferAddress(low));
    const auto* d = static_cast<const uint8_t*>(env->GetDirectBufferAddress(den));
    const jlong need = jlong(lw) * lh * 4;
    if (!l || !d || lw < 1 || lh < 1 || env->GetDirectBufferCapacity(low) < need || env->GetDirectBufferCapacity(den) < need) {
        ALOGE("denoiseApply: low and den must be direct buffers of %dx%d RGBA", lw, lh);
        return JNI_FALSE;
    }
    AndroidBitmapInfo info{};
    uint8_t* px = lockRgba(env, bitmap, info, "denoiseApply");
    if (!px) return JNI_FALSE;
    xp::denoise::addCorrection(px, int(info.width), int(info.height), int(info.stride), s, l, d, lw, lh, strength);
    AndroidBitmap_unlockPixels(env, bitmap);
    return JNI_TRUE;
}
