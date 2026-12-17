// Gyro video stabilizer on the phone (math: stab.cpp). The camera's record stream goes to an AImageReader (PRIVATE,
// sampled by the GPU, no copies); a frame waits there until the gyroscope covers its smoothing window (~130 ms after
// its exposure), then it is drawn with OpenGL ES as a warped mesh into the encoder's input surface, with its camera
// timestamp turned into CLOCK_MONOTONIC (what the recorder's timed suspend/resume expects). The image goes back to
// the camera once the GPU is done with it (native fence).
//
// Threads: the reader's callback queues frames; a sensor thread integrates the gyroscope (ASensorManager at its
// fastest rate); the GL thread owns the EGL context and draws. Timestamps: frames on CLOCK_BOOTTIME (the record
// stream asks for TIMESTAMP_BASE_REALTIME), like the gyroscope's events and the capture results.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
// after gl3.h (it needs its types)
#include <GLES2/gl2ext.h>
#include <android/bitmap.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/sensor.h>
#include <jni.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <dlfcn.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "stab.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "XpStab", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "XpStab", __VA_ARGS__)

namespace {

using namespace xp::stab;

int64_t clockNs(clockid_t id) {
    timespec t{};
    clock_gettime(id, &t);
    return int64_t(t.tv_sec) * 1000000000LL + t.tv_nsec;
}

/**
 * The longest a draw may wait for one of the encoder's buffers. Without a limit, an encoder that died (its codec
 * service crashed, or the system took the video hardware) never hands its buffers back: the draw waited in
 * dequeueBuffer forever, closing the stabilizer joined this thread and the app froze (ANR, 2026-12-17). A live encoder
 * returns a buffer within a frame or two, also at 8K.
 */
constexpr int64_t kDequeueTimeoutNs = 1000000000LL;

/**
 * ANativeWindow_setDequeueTimeout: a system API of libnativewindow (not in the NDK this library builds against), so
 * looked up at run time. False when it is not there or the window refused it.
 */
bool setDequeueTimeout(ANativeWindow* win, int64_t ns) {
    using Fn = int32_t (*)(ANativeWindow*, int64_t);
    static Fn fn = [] {
        void* lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) lib = dlopen("libnativewindow.so", RTLD_NOW);
        return lib ? reinterpret_cast<Fn>(dlsym(lib, "ANativeWindow_setDequeueTimeout")) : nullptr;
    }();
    return fn && fn(win, ns) == 0;
}

/** Where the input's pixels come from on the sensor (the lens' intrinsics in active-array pixels). */
struct Lens {
    double fx = 0, cx = 0, cy = 0;
    double activeW = 0, activeH = 0;
    double fScale = 1;  // tuning
    int fps = 30;
    bool blank = false;
};

struct Result {
    int64_t ts = 0, skew = 0, exposure = 0;
    int cl = 0, ct = 0, cw = 0, ch = 0;
    float zoom = 1;
};

struct Pending {
    AImage* img;
    int64_t ts;
};

struct Ext {
    PFNEGLPRESENTATIONTIMEANDROIDPROC presentationTime = nullptr;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC nativeClientBuffer = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupFence = nullptr;

    bool load() {
        presentationTime = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(eglGetProcAddress("eglPresentationTimeANDROID"));
        nativeClientBuffer =
            reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(eglGetProcAddress("eglGetNativeClientBufferANDROID"));
        createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        imageTargetTexture =
            reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
        destroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
        dupFence = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        return presentationTime && nativeClientBuffer && createImage && destroyImage && imageTargetTexture;
    }
};

const char* kVs = R"(#version 300 es
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 uv;
out highp vec2 vUv;
void main() {
    vUv = uv;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)";

// highp texture coordinates: mediump cannot address an 8K picture's pixels
const char* kFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES tex;
uniform float blank;
in highp vec2 vUv;
out vec4 color;
void main() {
    color = mix(texture(tex, vUv), vec4(0.0, 0.0, 0.0, 1.0), blank);
}
)";

class Stabilizer {
public:
    Stabilizer(const Config& c, const Lens& lens, int maxImages, ANativeWindow* encoder, std::string logDir)
        : cfg_(c), lens_(lens), maxImages_(maxImages), encoder_(encoder), logDir_(std::move(logDir)) {}

    ~Stabilizer() { stop(); }

    bool start() {
        if (!logDir_.empty()) {
            gyroLog_ = std::fopen((logDir_ + "/gyro.txt").c_str(), "w");
            resultLog_ = std::fopen((logDir_ + "/results.txt").c_str(), "w");
            frameLog_ = std::fopen((logDir_ + "/stab.txt").c_str(), "w");
        }
        // GL first: without it nothing can reach the encoder (the caller then records without the stabilizer)
        std::promise<bool> glReady;
        auto glOk = glReady.get_future();
        glThread_ = std::thread([this, &glReady] { glLoop(&glReady); });
        if (!glOk.get()) {
            glThread_.join();
            return false;
        }
        std::promise<ALooper*> gyroReady;
        auto looper = gyroReady.get_future();
        gyroThread_ = std::thread([this, &gyroReady] { gyroLoop(&gyroReady); });
        looper_ = looper.get();
        // VIDEO_ENCODE too: the camera picks its sensor mode by the stream's use (as a GPU-only stream, 8K24 ran on the
        // binned 4000x3000 mode and was scaled up; as a video stream it gets the native 7680x4320 mode).
        // VENDOR_0 (GRALLOC_USAGE_PRIVATE_ALLOC_UBWC on QTI gralloc): matches the encoder surface's UBWCNV12 format so
        // ultrawide's ArcSoft distortion-correction node (com.mot.node.dc_preview) gets matching UBWC input/output
        // instead of failing with MERR_INVALID_PARAM (2) and leaving all-zero green buffers.
        const uint64_t baseUsage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_VIDEO_ENCODE;
        const uint64_t ubwcUsage = baseUsage | AHARDWAREBUFFER_USAGE_VENDOR_0;
        media_status_t st =
            AImageReader_newWithUsage(cfg_.inW, cfg_.inH, AIMAGE_FORMAT_PRIVATE, ubwcUsage, maxImages_, &reader_);
        if (st != AMEDIA_OK || !reader_) {
            LOGW("image reader %dx%d (UBWC): error %d, retrying linear", cfg_.inW, cfg_.inH, st);
            reader_ = nullptr;
            st = AImageReader_newWithUsage(cfg_.inW, cfg_.inH, AIMAGE_FORMAT_PRIVATE, baseUsage, maxImages_, &reader_);
        }
        if (st != AMEDIA_OK || !reader_) {
            LOGW("image reader %dx%d: error %d", cfg_.inW, cfg_.inH, st);
            reader_ = nullptr;
            return false;
        }
        AImageReader_ImageListener l{this, &Stabilizer::onImage};
        AImageReader_setImageListener(reader_, &l);
        if (AImageReader_getWindow(reader_, &readerWindow_) != AMEDIA_OK) return false;
        startNs_ = clockNs(CLOCK_BOOTTIME);
        LOGI("started: %dx%d -> %dx%d, visible %.3f, sigma %.2f s, future %.0f ms, %d images, f %.1f (x%.3f), mode %d", cfg_.inW,
             cfg_.inH, cfg_.outW, cfg_.outH, cfg_.visible, cfg_.sigma, cfg_.future * 1e3, maxImages_, lens_.fx, lens_.fScale,
             cfg_.mode);
        return true;
    }

    ANativeWindow* inputWindow() const { return readerWindow_; }

    void onResult(const Result& r) {
        {
            std::lock_guard<std::mutex> lk(resMu_);
            results_.push_back(r);
            if (results_.size() > 64) results_.pop_front();
        }
        if (resultLog_) {
            std::lock_guard<std::mutex> lk(logMu_);
            std::fprintf(resultLog_, "%lld %lld %lld 0 %d %d %d %d %.4f 0 0\n", (long long)r.ts, (long long)r.exposure,
                         (long long)r.skew, r.cl, r.ct, r.cw, r.ch, r.zoom);
        }
    }

    std::string stats() {
        std::lock_guard<std::mutex> lk(statMu_);
        char b[512];
        const double secs = std::max(1e-3, double(clockNs(CLOCK_BOOTTIME) - startNs_) * 1e-9);
        std::snprintf(b, sizeof b,
                      "stab: %lld frames (%lld early, %lld dropped), queue max %d, draw %.1f ms avg %.1f max "
                      "(warp %.1f, to the encoder %.1f, %d new images), gyro %.0f Hz; "
                      "margin wanted max %.2f used max %.2f, gain min %.2f, correction max %.2f deg",
                      (long long)frames_, (long long)forced_, (long long)dropped_, maxQueue_,
                      frames_ ? drawNs_ / 1e6 / double(frames_) : 0.0, drawMaxNs_ / 1e6,
                      frames_ ? warpNs_ / 1e6 / double(frames_) : 0.0, frames_ ? swapNs_ / 1e6 / double(frames_) : 0.0,
                      newImages_, double(gyroSamples_) / secs,
                      wantedMax_, usedMax_, gainMin_, angleMax_);
        return b;
    }

    /** The next frame drawn is also drawn small and read back (the video's thumbnail: no decoder needed for it). */
    void requestThumbnail() {
        std::lock_guard<std::mutex> lk(thumbMu_);
        thumbReady_ = false;
        thumbWanted_ = true;
    }

    /** The thumbnail (RGBA, thumbW x thumbH) into an RGBA_8888 bitmap of that size; false when there is none. */
    bool thumbnail(JNIEnv* env, jobject bitmap) {
        std::lock_guard<std::mutex> lk(thumbMu_);
        if (!thumbReady_) return false;
        AndroidBitmapInfo info{};
        if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
            info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 || int(info.width) != thumbW_ || int(info.height) != thumbH_) {
            return false;
        }
        void* px = nullptr;
        if (AndroidBitmap_lockPixels(env, bitmap, &px) != ANDROID_BITMAP_RESULT_SUCCESS) return false;
        // GL rows are bottom-up
        for (int y = 0; y < thumbH_; ++y) {
            std::memcpy(static_cast<uint8_t*>(px) + size_t(y) * info.stride, thumb_.data() + size_t(thumbH_ - 1 - y) * thumbW_ * 4,
                        size_t(thumbW_) * 4);
        }
        AndroidBitmap_unlockPixels(env, bitmap);
        return true;
    }

    static constexpr int kThumbW = 320;
    int thumbHeight() const { return std::max(1, kThumbW * cfg_.outH / std::max(1, cfg_.outW)); }

    void resetStats() {
        std::lock_guard<std::mutex> lk(statMu_);
        frames_ = forced_ = dropped_ = 0;
        maxQueue_ = 0;
        drawNs_ = drawMaxNs_ = warpNs_ = swapNs_ = 0;
        newImages_ = 0;
        gyroSamples_ = 0;
        startNs_ = clockNs(CLOCK_BOOTTIME);
        wantedMax_ = usedMax_ = angleMax_ = 0;
        gainMin_ = 1;
    }

private:
    static void onImage(void* ctx, AImageReader*) {
        auto* self = static_cast<Stabilizer*>(ctx);
        {
            std::lock_guard<std::mutex> lk(self->mu_);
            if (self->stopping_) return;
            self->acquireAvailable();
        }
        self->cv_.notify_one();
    }

    /**
     * Takes every frame the reader has (under mu_, so the queue stays in order). Also called by the GL thread: a frame
     * that arrived while all maxImages were held stays in the reader, and its one callback is spent; left there, such
     * frames used up the camera's buffers and the stream stopped for good (8K, 2026-12-10).
     */
    void acquireAvailable() {
        if (!reader_) return;
        for (;;) {
            AImage* img = nullptr;
            if (AImageReader_acquireNextImage(reader_, &img) != AMEDIA_OK || !img) break;
            int64_t ts = 0;
            AImage_getTimestamp(img, &ts);
            pending_.push_back({img, ts});
        }
        const int q = int(pending_.size());
        std::lock_guard<std::mutex> sl(statMu_);
        maxQueue_ = std::max(maxQueue_, q);
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopping_ = true;
        }
        if (reader_) AImageReader_setImageListener(reader_, nullptr);
        stopGl_ = true;
        cv_.notify_all();
        if (glThread_.joinable()) glThread_.join();
        stopGyro_ = true;
        if (looper_) ALooper_wake(looper_);
        if (gyroThread_.joinable()) gyroThread_.join();
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& p : pending_) AImage_delete(p.img);
            pending_.clear();
        }
        if (reader_) {
            AImageReader_delete(reader_);
            reader_ = nullptr;
        }
        if (encoder_) {
            ANativeWindow_release(encoder_);
            encoder_ = nullptr;
        }
        for (FILE* f : {gyroLog_, resultLog_, frameLog_}) {
            if (f) std::fclose(f);
        }
        gyroLog_ = resultLog_ = frameLog_ = nullptr;
    }

    // ---- gyroscope

    void gyroLoop(std::promise<ALooper*>* ready) {
        ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
        ALooper_acquire(looper);
        ASensorManager* sm = ASensorManager_getInstanceForPackage("org.xpeng.camera");
        const ASensor* gyro = sm ? ASensorManager_getDefaultSensor(sm, ASENSOR_TYPE_GYROSCOPE) : nullptr;
        ASensorEventQueue* q = gyro ? ASensorManager_createEventQueue(sm, looper, 1, nullptr, nullptr) : nullptr;
        if (q) {
            const int period = std::max(ASensor_getMinDelay(gyro), 1000);
            if (ASensorEventQueue_registerSensor(q, gyro, period, 0) < 0) LOGW("gyroscope: register failed");
        } else {
            LOGW("no gyroscope");
        }
        ready->set_value(looper);
        ASensorEvent ev[64];
        while (!stopGyro_) {
            const int id = ALooper_pollOnce(200, nullptr, nullptr, nullptr);
            if (id != 1 || !q) continue;
            ssize_t n;
            while ((n = ASensorEventQueue_getEvents(q, ev, 64)) > 0) {
                {
                    std::lock_guard<std::mutex> lk(trackMu_);
                    for (ssize_t i = 0; i < n; ++i) track_.add(ev[i].timestamp, ev[i].data[0], ev[i].data[1], ev[i].data[2]);
                }
                {
                    std::lock_guard<std::mutex> lk(statMu_);
                    gyroSamples_ += n;
                }
                if (gyroLog_) {
                    std::lock_guard<std::mutex> lk(logMu_);
                    for (ssize_t i = 0; i < n; ++i)
                        std::fprintf(gyroLog_, "%lld %.9g %.9g %.9g\n", (long long)ev[i].timestamp, ev[i].data[0], ev[i].data[1],
                                     ev[i].data[2]);
                }
                cv_.notify_one();
            }
        }
        if (q) {
            ASensorEventQueue_disableSensor(q, gyro);
            ASensorManager_destroyEventQueue(sm, q);
        }
        ALooper_release(looper);
    }

    // ---- frames

    FrameGeom geomFor(int64_t ts) {
        Result r;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(resMu_);
            for (auto it = results_.rbegin(); it != results_.rend(); ++it) {
                if (it->ts == ts) {
                    r = *it;
                    have = true;
                    break;
                }
            }
            if (!have && !results_.empty()) {
                r = results_.back();
                have = true;
            }
        }
        FrameGeom g;
        g.ts = ts;
        const int64_t frame = 1000000000LL / std::max(1, lens_.fps);
        g.skew = have && r.skew > 0 ? r.skew : frame / 2;
        g.exposure = have && r.exposure > 0 ? r.exposure : frame / 2;
        // the input shows the crop region (zoom applied about the array's centre), fitted to the input's shape
        const double aw = lens_.activeW, ah = lens_.activeH;
        const double cw = have && r.cw > 0 ? r.cw : aw, ch = have && r.ch > 0 ? r.ch : ah;
        const double z = have && r.zoom > 0 ? r.zoom : 1.0;
        const double ccx = aw / 2 + ((have && r.cw > 0 ? r.cl + cw / 2 : aw / 2) - aw / 2) / z;
        const double ccy = ah / 2 + ((have && r.ch > 0 ? r.ct + ch / 2 : ah / 2) - ah / 2) / z;
        const double s = std::min(cw / z / cfg_.inW, ch / z / cfg_.inH);  // active-array pixels per input pixel
        g.f = lens_.fx / s * lens_.fScale;
        g.cx = cfg_.inW / 2.0 + (lens_.cx - ccx) / s;
        g.cy = cfg_.inH / 2.0 + (lens_.cy - ccy) / s;
        return g;
    }

    void glLoop(std::promise<bool>* ready) {
        const bool ok = glInit();
        ready->set_value(ok);
        if (!ok) {
            glTeardown();
            return;
        }
        std::unique_lock<std::mutex> lk(mu_);
        while (!stopGl_) {
            if (pending_.empty()) {
                cv_.wait_for(lk, std::chrono::milliseconds(50));
                if (!stopping_) acquireAvailable();
                continue;
            }
            const Pending f = pending_.front();
            const FrameGeom g = geomFor(f.ts);
            int64_t gyroLast;
            {
                std::lock_guard<std::mutex> tl(trackMu_);
                gyroLast = track_.empty() ? 0 : track_.last();
            }
            const int64_t need = readyTime(cfg_, g);
            // the reader is nearly out of images (held: the queue, the frame being drawn, frames the GPU is still
            // reading), or the gyroscope stalled: draw it with what there is
            const bool full = int(pending_.size()) + 3 > maxImages_;
            const bool late = clockNs(CLOCK_BOOTTIME) > need + 150000000LL;
            if (gyroLast < need && !full && !late) {
                cv_.wait_for(lk, std::chrono::milliseconds(3));
                continue;
            }
            pending_.pop_front();
            lk.unlock();
            draw(f, g, gyroLast < need);
            lk.lock();
            if (!stopping_) acquireAvailable();
        }
        for (auto& p : pending_) AImage_delete(p.img);
        pending_.clear();
        lk.unlock();
        glTeardown();
    }

    GLuint compile(GLenum type, const char* src) {
        const GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetShaderInfoLog(s, sizeof log, nullptr, log);
            LOGW("shader: %s", log);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    bool glInit() {
        dpy_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy_ == EGL_NO_DISPLAY || !eglInitialize(dpy_, nullptr, nullptr)) {
            LOGW("EGL display");
            return false;
        }
        if (!ext_.load()) {
            LOGW("EGL extensions missing");
            return false;
        }
        EGLConfig cfg;
        EGLint n = 0;
        for (const EGLint alpha : {8, 0}) {
            const EGLint attrs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, alpha,
                                    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                                    EGL_RECORDABLE_ANDROID, 1, EGL_NONE};
            if (eglChooseConfig(dpy_, attrs, &cfg, 1, &n) && n > 0) break;
        }
        if (n < 1) {
            LOGW("EGL config");
            return false;
        }
        const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx_ = eglCreateContext(dpy_, cfg, EGL_NO_CONTEXT, ctxAttrs);
        if (ctx_ == EGL_NO_CONTEXT) {
            LOGW("EGL context: 0x%x", eglGetError());
            return false;
        }
        // a dead encoder must not hold a draw forever (see kDequeueTimeoutNs)
        if (!setDequeueTimeout(encoder_, kDequeueTimeoutNs)) LOGW("no dequeue timeout on the encoder's surface");
        const EGLint surfAttrs[] = {EGL_NONE};
        surf_ = eglCreateWindowSurface(dpy_, cfg, encoder_, surfAttrs);
        if (surf_ == EGL_NO_SURFACE) {
            LOGW("EGL window surface on the encoder: 0x%x", eglGetError());
            return false;
        }
        if (!eglMakeCurrent(dpy_, surf_, surf_, ctx_)) {
            LOGW("eglMakeCurrent: 0x%x", eglGetError());
            return false;
        }
        const GLuint vs = compile(GL_VERTEX_SHADER, kVs), fs = compile(GL_FRAGMENT_SHADER, kFs);
        if (!vs || !fs) return false;
        prog_ = glCreateProgram();
        glAttachShader(prog_, vs);
        glAttachShader(prog_, fs);
        glLinkProgram(prog_);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint linked = 0;
        glGetProgramiv(prog_, GL_LINK_STATUS, &linked);
        if (!linked) {
            LOGW("program link");
            return false;
        }
        glUseProgram(prog_);
        glUniform1i(glGetUniformLocation(prog_, "tex"), 0);
        // development: black frames (the encoder path tested without recording any picture)
        glUniform1f(glGetUniformLocation(prog_, "blank"), lens_.blank ? 1.f : 0.f);
        // the output grid: fixed positions, texture coordinates per frame; NDC y up = the picture's top row
        const int gx = cfg_.gridX, gy = cfg_.gridY;
        std::vector<float> pos;
        pos.reserve(size_t(gx + 1) * size_t(gy + 1) * 2);
        for (int j = 0; j <= gy; ++j) {
            for (int i = 0; i <= gx; ++i) {
                pos.push_back(-1.f + 2.f * float(i) / float(gx));
                pos.push_back(1.f - 2.f * float(j) / float(gy));
            }
        }
        std::vector<uint16_t> idx;
        for (int j = 0; j < gy; ++j) {
            for (int i = 0; i < gx; ++i) {
                const uint16_t a = uint16_t(j * (gx + 1) + i), b = uint16_t(a + 1), c = uint16_t(a + gx + 1), d = uint16_t(c + 1);
                idx.insert(idx.end(), {a, c, b, b, c, d});
            }
        }
        indexCount_ = GLsizei(idx.size());
        glGenVertexArrays(1, &vao_);
        glBindVertexArray(vao_);
        GLuint bufs[3];
        glGenBuffers(3, bufs);
        posVbo_ = bufs[0];
        texVbo_ = bufs[1];
        ibo_ = bufs[2];
        glBindBuffer(GL_ARRAY_BUFFER, posVbo_);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(pos.size() * sizeof(float)), pos.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glBindBuffer(GL_ARRAY_BUFFER, texVbo_);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(pos.size() * sizeof(float)), nullptr, GL_DYNAMIC_DRAW);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo_);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(uint16_t)), idx.data(), GL_STATIC_DRAW);
        glGenTextures(1, &tex_);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex_);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glViewport(0, 0, cfg_.outW, cfg_.outH);
        const GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            LOGW("GL setup: 0x%x", err);
            return false;
        }
        return true;
    }

    // the frame again, small, into an offscreen target, read back (one pipeline stall per recording)
    void drawThumbnail() {
        const int w = kThumbW, h = thumbHeight();
        if (!thumbFbo_) {
            glGenTextures(1, &thumbTex_);
            glBindTexture(GL_TEXTURE_2D, thumbTex_);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
            glGenFramebuffers(1, &thumbFbo_);
            glBindFramebuffer(GL_FRAMEBUFFER, thumbFbo_);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, thumbTex_, 0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex_);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, thumbFbo_);
        glViewport(0, 0, w, h);
        glDrawElements(GL_TRIANGLES, indexCount_, GL_UNSIGNED_SHORT, nullptr);
        std::vector<uint8_t> px(size_t(w) * h * 4);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, cfg_.outW, cfg_.outH);
        std::lock_guard<std::mutex> lk(thumbMu_);
        thumb_ = std::move(px);
        thumbW_ = w;
        thumbH_ = h;
        thumbReady_ = true;
    }

    void glTeardown() {
        if (dpy_ == EGL_NO_DISPLAY) return;
        if (ctx_ != EGL_NO_CONTEXT && eglGetCurrentContext() == ctx_) {
            if (thumbFbo_) glDeleteFramebuffers(1, &thumbFbo_);
            if (thumbTex_) glDeleteTextures(1, &thumbTex_);
            for (auto& [id, im] : images_) ext_.destroyImage(dpy_, im);
            images_.clear();
            if (tex_) glDeleteTextures(1, &tex_);
            if (prog_) glDeleteProgram(prog_);
            GLuint bufs[3] = {posVbo_, texVbo_, ibo_};
            glDeleteBuffers(3, bufs);
            if (vao_) glDeleteVertexArrays(1, &vao_);
        }
        eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        // the encoder's surface is free for another producer (the camera) once this is gone
        if (surf_ != EGL_NO_SURFACE) eglDestroySurface(dpy_, surf_);
        if (ctx_ != EGL_NO_CONTEXT) eglDestroyContext(dpy_, ctx_);
        surf_ = EGL_NO_SURFACE;
        ctx_ = EGL_NO_CONTEXT;
        // no eglTerminate: the display is the process' (the UI renders through it)
        eglReleaseThread();
    }

    void draw(const Pending& f, const FrameGeom& g, bool early) {
        const int64_t t0 = clockNs(CLOCK_MONOTONIC);
        AHardwareBuffer* hb = nullptr;
        if (broken_ || AImage_getHardwareBuffer(f.img, &hb) != AMEDIA_OK || !hb) {
            AImage_delete(f.img);
            std::lock_guard<std::mutex> sl(statMu_);
            ++dropped_;
            return;
        }
        uint64_t id = 0;
        AHardwareBuffer_getId(hb, &id);
        EGLImageKHR im;
        auto it = images_.find(id);
        if (it != images_.end()) {
            im = it->second;
        } else {
            if (images_.size() > 48) {
                for (auto& [k, v] : images_) ext_.destroyImage(dpy_, v);
                images_.clear();
            }
            const EGLint at[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
            im = ext_.createImage(dpy_, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, ext_.nativeClientBuffer(hb), at);
            if (im == EGL_NO_IMAGE_KHR) {
                LOGW("EGL image: 0x%x", eglGetError());
                AImage_delete(f.img);
                std::lock_guard<std::mutex> sl(statMu_);
                ++dropped_;
                return;
            }
            images_[id] = im;
            std::lock_guard<std::mutex> sl(statMu_);
            ++newImages_;
        }
        const int64_t tw = clockNs(CLOCK_MONOTONIC);
        {
            std::lock_guard<std::mutex> tl(trackMu_);
            computeWarp(cfg_, track_, g, warp_);
        }
        const int64_t tw1 = clockNs(CLOCK_MONOTONIC);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex_);
        ext_.imageTargetTexture(GL_TEXTURE_EXTERNAL_OES, static_cast<GLeglImageOES>(im));
        glBindBuffer(GL_ARRAY_BUFFER, texVbo_);
        glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(warp_.tex.size() * sizeof(float)), warp_.tex.data());
        glBindVertexArray(vao_);
        glDrawElements(GL_TRIANGLES, indexCount_, GL_UNSIGNED_SHORT, nullptr);
        if (thumbWanted_.exchange(false)) drawThumbnail();
        // the encoder's clock: the frame's boottime moved to monotonic (they differ by the time spent asleep)
        const int64_t pts = f.ts - (clockNs(CLOCK_BOOTTIME) - clockNs(CLOCK_MONOTONIC));
        ext_.presentationTime(dpy_, surf_, pts);
        EGLSyncKHR sync = ext_.createSync ? ext_.createSync(dpy_, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr) : EGL_NO_SYNC_KHR;
        const int64_t ts0 = clockNs(CLOCK_MONOTONIC);
        if (!eglSwapBuffers(dpy_, surf_)) {
            const EGLint e = eglGetError();
            LOGW("eglSwapBuffers: 0x%x (encoder gone?)", e);
            if (e == EGL_BAD_SURFACE || e == EGL_BAD_NATIVE_WINDOW) broken_ = true;
        }
        const int64_t ts1 = clockNs(CLOCK_MONOTONIC);
        // A draw that waited out the dequeue timeout: the encoder no longer takes frames (the driver may report it
        // as an EGL error or not at all). Later frames are dropped, so stopping never waits on the encoder again.
        if (!broken_ && ts1 - t0 >= kDequeueTimeoutNs * 9 / 10) {
            LOGW("the encoder stopped taking frames (draw took %lld ms): dropping frames", (long long)((ts1 - t0) / 1000000));
            broken_ = true;
        }
        int fd = -1;
        if (sync != EGL_NO_SYNC_KHR) {
            fd = ext_.dupFence ? ext_.dupFence(dpy_, sync) : -1;
            ext_.destroySync(dpy_, sync);
        }
        if (fd >= 0) {
            // back to the camera once the GPU has read it
            AImage_deleteAsync(f.img, fd);
        } else {
            glFinish();
            AImage_delete(f.img);
        }
        const int64_t dt = clockNs(CLOCK_MONOTONIC) - t0;
        {
            std::lock_guard<std::mutex> sl(statMu_);
            ++frames_;
            if (early) ++forced_;
            drawNs_ += double(dt);
            warpNs_ += double(tw1 - tw);
            swapNs_ += double(ts1 - ts0);
            drawMaxNs_ = std::max(drawMaxNs_, double(dt));
            wantedMax_ = std::max(wantedMax_, warp_.wanted);
            usedMax_ = std::max(usedMax_, warp_.used);
            gainMin_ = std::min(gainMin_, warp_.gain);
            angleMax_ = std::max(angleMax_, warp_.angleDeg);
        }
        if (frameLog_) {
            std::lock_guard<std::mutex> lk(logMu_);
            std::fprintf(frameLog_, "%lld %lld %.3f %.3f %.3f %.3f %.1f %d\n", (long long)f.ts, (long long)pts, warp_.gain,
                         warp_.wanted, warp_.used, warp_.angleDeg, g.f, early ? 1 : 0);
        }
    }

    Config cfg_;
    Lens lens_;
    int maxImages_;
    ANativeWindow* encoder_;
    std::string logDir_;

    AImageReader* reader_ = nullptr;
    ANativeWindow* readerWindow_ = nullptr;

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Pending> pending_;
    bool stopping_ = false;
    std::atomic<bool> stopGl_{false}, stopGyro_{false};
    std::thread glThread_, gyroThread_;
    ALooper* looper_ = nullptr;

    std::mutex trackMu_;
    GyroTrack track_{8192};

    std::mutex resMu_;
    std::deque<Result> results_;

    // GL thread only
    Ext ext_;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    EGLSurface surf_ = EGL_NO_SURFACE;
    GLuint prog_ = 0, vao_ = 0, posVbo_ = 0, texVbo_ = 0, ibo_ = 0, tex_ = 0;
    GLsizei indexCount_ = 0;
    std::unordered_map<uint64_t, EGLImageKHR> images_;
    Warp warp_;
    bool broken_ = false;
    GLuint thumbFbo_ = 0, thumbTex_ = 0;

    std::atomic<bool> thumbWanted_{false};
    std::mutex thumbMu_;
    std::vector<uint8_t> thumb_;
    int thumbW_ = 0, thumbH_ = 0;
    bool thumbReady_ = false;

    std::mutex statMu_;
    int64_t frames_ = 0, forced_ = 0, dropped_ = 0, gyroSamples_ = 0, startNs_ = 0;
    int maxQueue_ = 0;
    double warpNs_ = 0, swapNs_ = 0;
    int newImages_ = 0;
    double drawNs_ = 0, drawMaxNs_ = 0, wantedMax_ = 0, usedMax_ = 0, gainMin_ = 1, angleMax_ = 0;

    std::mutex logMu_;
    FILE* gyroLog_ = nullptr;
    FILE* resultLog_ = nullptr;
    FILE* frameLog_ = nullptr;
};

}  // namespace

// params: visible, sigma, future (s), knee, gyro offset (ms), mode, fx, cx, cy (active-array pixels), active width,
// active height, focal scale, fps, then camFromDevice (9, row-major), then (optional) black frames 0/1
extern "C" JNIEXPORT jlong JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabCreate(JNIEnv* env, jclass, jobject encoder, jint inW, jint inH, jint outW,
                                                       jint outH, jint maxImages, jdoubleArray params, jstring logDir) {
    if (!encoder || inW <= 0 || inH <= 0 || outW <= 0 || outH <= 0 || env->GetArrayLength(params) < 22) return 0;
    std::vector<double> p(size_t(env->GetArrayLength(params)));
    env->GetDoubleArrayRegion(params, 0, jsize(p.size()), p.data());
    Config c;
    c.inW = inW;
    c.inH = inH;
    c.outW = outW;
    c.outH = outH;
    c.visible = std::clamp(p[0], 0.5, 1.0);
    c.sigma = std::clamp(p[1], 0.02, 2.0);
    c.past = 3 * c.sigma;
    c.future = std::clamp(p[2], 0.0, 1.0);
    c.knee = std::clamp(p[3], 0.0, 0.95);
    c.gyroOffset = int64_t(p[4] * 1e6);
    c.mode = int(p[5]);
    Lens lens;
    lens.fx = p[6];
    lens.cx = p[7];
    lens.cy = p[8];
    lens.activeW = p[9];
    lens.activeH = p[10];
    lens.fScale = p[11] > 0 ? p[11] : 1;
    lens.fps = std::max(1, int(p[12]));
    lens.blank = p.size() > 22 && p[22] > 0;
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) c.camFromDevice[size_t(r)][size_t(k)] = p[size_t(13 + r * 3 + k)];
    }
    ANativeWindow* win = ANativeWindow_fromSurface(env, encoder);
    if (!win) return 0;
    std::string dir;
    if (logDir) {
        const char* s = env->GetStringUTFChars(logDir, nullptr);
        dir = s;
        env->ReleaseStringUTFChars(logDir, s);
    }
    auto* s = new Stabilizer(c, lens, std::max(4, int(maxImages)), win, dir);
    if (!s->start()) {
        delete s;
        return 0;
    }
    return reinterpret_cast<jlong>(s);
}

extern "C" JNIEXPORT jobject JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabInputSurface(JNIEnv* env, jclass, jlong h) {
    auto* s = reinterpret_cast<Stabilizer*>(h);
    return s && s->inputWindow() ? ANativeWindow_toSurface(env, s->inputWindow()) : nullptr;
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabResult(JNIEnv*, jclass, jlong h, jlong ts, jlong skew, jlong exposure, jint cl,
                                                       jint ct, jint cw, jint ch, jfloat zoom) {
    auto* s = reinterpret_cast<Stabilizer*>(h);
    if (s) s->onResult({ts, skew, exposure, cl, ct, cw, ch, zoom});
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabStats(JNIEnv* env, jclass, jlong h, jboolean reset) {
    auto* s = reinterpret_cast<Stabilizer*>(h);
    if (!s) return env->NewStringUTF("");
    const std::string r = s->stats();
    if (reset) s->resetStats();
    return env->NewStringUTF(r.c_str());
}

// A surface whose consumer is gone ("abandoned") fails every query.
extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_surfaceConnected(JNIEnv* env, jclass, jobject surface) {
    ANativeWindow* w = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    if (!w) return false;
    const int32_t width = ANativeWindow_getWidth(w);
    ANativeWindow_release(w);
    return width > 0;
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabRequestThumbnail(JNIEnv*, jclass, jlong h) {
    auto* s = reinterpret_cast<Stabilizer*>(h);
    if (s) s->requestThumbnail();
}

extern "C" JNIEXPORT jint JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabThumbnailHeight(JNIEnv*, jclass, jlong h) {
    auto* s = reinterpret_cast<Stabilizer*>(h);
    return s ? s->thumbHeight() : 0;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabThumbnail(JNIEnv* env, jclass, jlong h, jobject bitmap) {
    auto* s = reinterpret_cast<Stabilizer*>(h);
    return s && bitmap && s->thumbnail(env, bitmap);
}

extern "C" JNIEXPORT void JNICALL
Java_org_xpeng_camera_nativelib_NativeLib_stabRelease(JNIEnv*, jclass, jlong h) {
    delete reinterpret_cast<Stabilizer*>(h);
}
