// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "framegen-xpeng"

#include "engine.h"

#include <android/log.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

#include "sgsr1.h"
#include "shaders.h"

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// <cutils/native_handle.h> and <vndk/hardware_buffer.h>, declared here so the test program builds with the NDK too
struct native_handle {
    int version, numFds, numInts, data[];
};
extern "C" {
const native_handle* AHardwareBuffer_getNativeHandle(const AHardwareBuffer* buffer);
int AHardwareBuffer_createFromHandle(const AHardwareBuffer_Desc* desc, const native_handle* handle, int32_t method,
                                     AHardwareBuffer** outBuffer);
}

namespace framegen {
namespace {

constexpr int kCloneHandle = 3;  // AHARDWAREBUFFER_CREATE_FROM_HANDLE_METHOD_CLONE
constexpr float kSmoothness = 0.002f;
// The camera's turn for the shaders. Lens: distance of the picture plane in picture heights, 55 degrees from top to bottom. A landscape
// game comes turned by 90 degrees, so the height is the shorter side
constexpr struct { float turn[4], lens, share; unsigned best[2], done; float poor; unsigned unused[2]; } kNoTurn = {{}, 0.96f, 0, {~0u, ~0u}, 0, 0, {}};

EGLImageKHR (*createImage)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint*);
EGLBoolean (*destroyImage)(EGLDisplay, EGLImageKHR);
EGLClientBuffer (*clientBuffer)(const AHardwareBuffer*);
void (*imageTexture)(GLenum, GLeglImageOES);
PFNGLTEXTUREVIEWOESPROC textureView;

GLuint compile(GLenum type, const char* source) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &source, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        LOGE("shader: %s", log);
    }
    return s;
}

void bind(int unit, GLuint texture, GLenum target = GL_TEXTURE_2D) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(target, texture);
}

int at(GLuint program, const char* name) { return glGetUniformLocation(program, name); }

// Motion is searched at a quarter of 2460x1080 at most, or at half of it with kFine
Size levelSize(Size s, int level, bool fine) {
    const float by = std::max(4.f, std::max(s.w, s.h) / 615.f) / (fine ? 2 : 1);
    return {std::max(8, int(s.w / by) >> level), std::max(8, int(s.h / by) >> level)};
}
Size cells(Size s) { return {(s.w + 3) / 4, (s.h + 3) / 4}; }

}  // namespace

GLuint Engine::program(const char* vertex, const char* fragment, const char* compute) {
    GLuint p = glCreateProgram(), s[2] = {};
    if (compute) {
        glAttachShader(p, s[0] = compile(GL_COMPUTE_SHADER, compute));
    } else {
        glAttachShader(p, s[0] = compile(GL_VERTEX_SHADER, vertex));
        glAttachShader(p, s[1] = compile(GL_FRAGMENT_SHADER, fragment));
    }
    glLinkProgram(p);
    for (GLuint o : s) if (o) glDeleteShader(o);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        LOGE("program: %s", log);
        glDeleteProgram(p);
        return 0;
    }
    glUseProgram(p);
    int unit = 0;
    for (const char* name : {"A", "B", "P", "T", "V", "src"}) {
        if (int l = at(p, name); l >= 0) glUniform1i(l, unit);
        unit = strcmp(name, "V") ? unit + 1 : 0;   // A 0, B 1, P 2, T 3, V 4, src 0
    }
    if (int l = at(p, "H"); l >= 0) glUniform1i(l, 5);
    return p;
}

bool Engine::init() {
    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(display_, nullptr, nullptr)) return false;
    const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    // The game keeps the GPU busy; our work is short and has a deadline
    const EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_PRIORITY_LEVEL_IMG, EGL_CONTEXT_PRIORITY_HIGH_IMG, EGL_NONE};
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLConfig config;
    EGLint n = 0;
    if (!eglChooseConfig(display_, want, &config, 1, &n) || n < 1) return false;
    context_ = eglCreateContext(display_, config, EGL_NO_CONTEXT, ctx);
    surface_ = eglCreatePbufferSurface(display_, config, pb);
    if (!eglMakeCurrent(display_, surface_, surface_, context_)) {
        LOGE("no GL context: %x", eglGetError());
        return false;
    }
    auto proc = [](const char* name) { return eglGetProcAddress(name); };
    createImage = reinterpret_cast<decltype(createImage)>(proc("eglCreateImageKHR"));
    destroyImage = reinterpret_cast<decltype(destroyImage)>(proc("eglDestroyImageKHR"));
    clientBuffer = reinterpret_cast<decltype(clientBuffer)>(proc("eglGetNativeClientBufferANDROID"));
    imageTexture = reinterpret_cast<decltype(imageTexture)>(proc("glEGLImageTargetTexture2DOES"));
    textureView = reinterpret_cast<decltype(textureView)>(proc("glTextureViewOES"));
    if (!createImage || !destroyImage || !clientBuffer || !imageTexture || !textureView) return false;

    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
    glDisable(GL_DITHER);
    glGenBuffers(1, &stats_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, stats_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 20, nullptr, GL_DYNAMIC_COPY);
    glGenBuffers(1, &camera_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, camera_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof kNoTurn, &kNoTurn, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, stats_);
    luma_ = program(kVert, kLuma, nullptr);
    search_[0] = program(nullptr, nullptr, kSearch);
    search_[1] = program(nullptr, nullptr, kSearchHud);
    first_ = program(nullptr, nullptr, kFirst);
    vote_ = program(nullptr, nullptr, kVote);
    aim_ = program(nullptr, nullptr, kAim);
    hud_ = program(nullptr, nullptr, kHud);
    fill_ = program(nullptr, nullptr, kFill);
    hold_ = program(nullptr, nullptr, kHold);
    dense_ = program(kDenseVert, kDense, nullptr);
    warpYuv_ = program(kWarpVert, kWarpYuv, nullptr);
    warpTex_ = program(kWarpVert, kWarpTex, nullptr);
    copyYuv_ = program(kVert, kCopyYuv, nullptr);
    copyTex_ = program(kVert, kCopyTex, nullptr);
    sgsr_ = program(kVert, kSgsrYuv, nullptr);
    limitRange(false);
    return luma_ && hud_ && fill_ && hold_ && search_[0] && search_[1] && first_ && aim_ && vote_ && dense_ && warpYuv_ && warpTex_ && copyYuv_ && copyTex_ && sgsr_;
}

void Engine::limitRange(bool on) {
    for (GLuint p : {warpYuv_, copyYuv_, sgsr_}) {
        glUseProgram(p);
        if (on) glUniform4f(at(p, "range"), 219.f / 255, 224.f / 255, 16.f / 255, 128.f / 255 * (31.f / 255));
        else glUniform4f(at(p, "range"), 1, 1, 0, 0);
    }
}

namespace {
void sampling(GLenum filter) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
}  // namespace

Engine::Tex Engine::makeTex(Size size, GLenum format, GLenum filter, int levels) {
    Tex t{0, size};
    glGenTextures(1, &t.id);
    bind(0, t.id);
    glTexStorage2D(GL_TEXTURE_2D, levels, format, size.w, size.h);
    sampling(filter);
    return t;
}

Engine::Tex Engine::view(const Tex& of, int level) {
    Tex t{0, {of.size.w >> level, of.size.h >> level}};
    glGenTextures(1, &t.id);
    textureView(t.id, GL_TEXTURE_2D, of.id, GL_R8, level, 1, 0, 1);
    bind(0, t.id);
    sampling(GL_LINEAR);
    return t;
}

void Engine::freeTex(Tex& t) {
    if (!t.id) return;
    std::erase_if(fbos_, [&](auto& f) {
        if (f.first != t.id) return false;
        glDeleteFramebuffers(1, &f.second);
        return true;
    });
    glDeleteTextures(1, &t.id);
    t = {};
}

GLuint Engine::fboFor(GLuint texture) {
    for (auto& f : fbos_) if (f.first == texture) return f.second;
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    fbos_.emplace_back(texture, fbo);
    return fbo;
}

bool Engine::configure(Size in, Size out, int inFormat, int outFormat) {
    freeTex(scaled_);
    for (auto& b : layout_) {
        if (b) AHardwareBuffer_release(b);
        b = nullptr;
    }
    in_ = in; out_ = out;
    if (!(in == out)) scaled_ = makeTex(in, GL_RGBA8, GL_LINEAR);
    for (int i = 0; i < 2; i++) {
        Size s = i ? out : in;
        AHardwareBuffer_Desc d = {};
        d.width = s.w; d.height = s.h; d.layers = 1; d.format = i ? outFormat : inFormat;
        d.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
        if (int e = AHardwareBuffer_allocate(&d, &layout_[i])) {
            LOGE("no %dx%d buffer of format %x: %d", s.w, s.h, d.format, e);
            return false;
        }
    }
    makeLevels();
    return glGetError() == GL_NO_ERROR;
}

void Engine::setQuality(Quality quality) {
    if (quality == quality_) return;
    quality_ = quality;
    if (in_.w) makeLevels();
}

// The cost of a vector that differs from its neighbours, per pixel of the level. On kFine's additional level the same per pixel
// of the picture as on the next one
float Engine::smoothness(int level) const { return quality_ == Quality::kFine && !level ? kSmoothness / 2 : kSmoothness; }

// How poor pictures in between may get. Measured (normal / fine): the camera whipped around at 60 fps up to 0.05 / 0.04, there they
// are still 4 dB closer to the truth than a repeated picture and only one refresh long. At 30 to 48 fps that is 2 dB, a quarter
// of the picture is wrong and stays for up to four refreshes: better the game's own. Cuts: from 0.103 / 0.074.
float Engine::limit() const {
    const bool fine = quality_ == Quality::kFine;
    return slow_ ? (fine ? 0.026f : 0.032f) : fine ? 0.066f : 0.085f;
}

void Engine::setInterval(double ms) {
    const bool slow = ms > (slow_ ? 18.5 : 19.5);
    if (slow == slow_) return;
    slow_ = slow;
    for (GLuint p : {warpYuv_, warpTex_, search_[0], search_[1], first_}) {
        glUseProgram(p);
        glUniform1f(at(p, "limit"), limit());
        glUniform1f(at(p, "slow"), slow_);
    }
}

void Engine::makeLevels() {
    for (auto& p : pyr_) for (Tex& t : p) freeTex(t);
    for (Tex& t : motion_) freeTex(t);
    for (Tex& t : voted_) freeTex(t);
    freeTex(denseMv_);
    freeTex(held_);
    for (Tex& t : hudMap_) freeTex(t);
    newest_ = nullptr;
    haveLast_ = false;
    const bool fine = quality_ == Quality::kFine;
    levels_ = fine ? kMaxLevels : kMaxLevels - 1;
    for (int l = 0; l < levels_; l++) {
        const Size s = levelSize(in_, l, fine);
        // Mipmaps of one texture: the driver makes them in one call. Every level is used through a texture of its own
        for (auto& p : pyr_) p[l] = l ? view(p[0], l) : makeTex(s, GL_R8, GL_LINEAR, levels_);
        motion_[l] = makeTex(cells(s), GL_RGBA16F, GL_NEAREST);
    }
    for (Tex& t : voted_) t = makeTex(cells(levelSize(in_, 0, fine)), GL_RGBA16F, GL_NEAREST);
    held_ = makeTex(motion_[0].size, GL_RGBA16F, GL_NEAREST);
    denseMv_ = makeTex(levelSize(in_, 0, false), GL_RGBA16F, GL_LINEAR);
    const Size map = {(denseMv_.size.w + 1) / 2, (denseMv_.size.h + 1) / 2};
    hudMap_[0] = makeTex(map, GL_R32UI, GL_NEAREST);
    hudMap_[1] = makeTex(map, GL_RGBA8, GL_NEAREST);
    hudMap_[3] = makeTex(map, GL_RGBA8, GL_NEAREST);
    hudMap_[2] = makeTex(map, GL_RGBA8, GL_LINEAR, 6);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    setConstants();
}

// What only depends on the sizes. Set once: the driver's work for every pass is most of what we cost the CPU
void Engine::setConstants() {
    for (GLuint p : {search_[0], search_[1], hold_, first_, aim_, vote_, dense_, warpYuv_, warpTex_, copyYuv_}) {
        glUseProgram(p);
        glUniform2f(at(p, "full"), in_.w, in_.h);
        glUniform1f(at(p, "smoothness"), smoothness(p == vote_ ? 0 : levels_ - 1));
        glUniform1f(at(p, "limit"), limit());         // a program without one of these ignores it
        glUniform1f(at(p, "slow"), slow_);
    }
    auto camera = kNoTurn;
    camera.lens *= float(std::min(in_.w, in_.h)) / in_.h;       // the shaders count in heights of the buffer
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, camera_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof camera, &camera, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, stats_);             // error() reads the bound one
    const Size level = pyr_[0][0].size;
    glUseProgram(luma_);
    glUniform2f(at(luma_, "px"), 0.25f / level.w, 0.25f / level.h);
    for (int i = 0; i < 2; i++) searchAt_[i] = {at(search_[i], "useLast"), at(search_[i], "finest"), at(search_[i], "taps"), at(search_[i], "smoothness"), at(search_[i], "around")};
    useLastHud_ = at(hud_, "useLast");
    grow_ = at(fill_, "grow");
    useLastFill_ = at(fill_, "useLast");
    // Mipmap of the HUD map whose pixels are as large as the area of all taps, 10 pixels of the level
    const auto around = [&](int l) { return std::log2(1.25f * in_.w / pyr_[0][l].size.w); };
    glUseProgram(first_);
    glUniform1f(at(first_, "around"), around(levels_ - 1));
    glUseProgram(vote_);
    glUniform1f(at(vote_, "around"), around(0));
    useLastFirst_ = at(first_, "useLast");
    step_ = at(aim_, "step_");
    timeDense_ = at(dense_, "t");
    timeYuv_ = at(warpYuv_, "t");
    timeTex_ = at(warpTex_, "t");
    glUseProgram(sgsr_);
    glUniform4f(at(sgsr_, "view"), 1.f / in_.w, 1.f / in_.h, in_.w, in_.h);
    // The GPU writes the colour of 2x2 pixels from the first one, but it is shown in their middle: read it half a pixel
    // further. The same again if the input was written that way
    const float input = coloursAtFirstPixel_ ? 0.5f : 0;
    glUniform2f(at(sgsr_, "colour"), 0.5f / out_.w + input / in_.w, 0.5f / out_.h + input / in_.h);
}

Picture* Engine::import(AHardwareBuffer* buffer) {
    AHardwareBuffer_Desc d;
    AHardwareBuffer_describe(buffer, &d);
    const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = createImage(display_, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer(buffer), attr);
    if (image == EGL_NO_IMAGE_KHR) {
        LOGE("cannot use %ux%u format %x as image: %x", d.width, d.height, d.format, eglGetError());
        return nullptr;
    }
    auto* p = new Picture{buffer, image, 0, 0, {int(d.width), int(d.height)}};
    AHardwareBuffer_acquire(buffer);
    glGenTextures(1, &p->texture);
    bind(0, p->texture, GL_TEXTURE_EXTERNAL_OES);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    imageTexture(GL_TEXTURE_EXTERNAL_OES, image);
    glGenFramebuffers(1, &p->target);
    glBindFramebuffer(GL_FRAMEBUFFER, p->target);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_EXTERNAL_OES, p->texture, 0);
    if (GLenum e = glGetError()) {
        LOGE("import: GL error %x", e);
        release(p);
        return nullptr;
    }
    return p;
}

Picture* Engine::importFd(int fd, bool output) {
    AHardwareBuffer* like = layout_[output];
    if (!like) return nullptr;
    const native_handle* from = AHardwareBuffer_getNativeHandle(like);
    std::vector<int> copy(3 + from->numFds + from->numInts);
    memcpy(copy.data(), from, copy.size() * sizeof(int));
    copy[3] = fd;                                   // gralloc: first the pixels, then the metadata
    AHardwareBuffer_Desc d;
    AHardwareBuffer_describe(like, &d);
    AHardwareBuffer* buffer = nullptr;
    if (int e = AHardwareBuffer_createFromHandle(&d, reinterpret_cast<const native_handle*>(copy.data()), kCloneHandle, &buffer)) {
        LOGE("cannot import a %ux%u buffer: %d", d.width, d.height, e);
        return nullptr;
    }
    Picture* p = import(buffer);
    AHardwareBuffer_release(buffer);
    return p;
}

void Engine::release(Picture* p) {
    if (!p) return;
    if (newest_ == p) newest_ = nullptr;
    glDeleteFramebuffers(1, &p->target);
    glDeleteTextures(1, &p->texture);
    destroyImage(display_, p->image);
    AHardwareBuffer_release(p->buffer);
    delete p;
}

void Engine::drawTo(GLuint fbo, Size size) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, size.w, size.h);
    const GLenum all = GL_COLOR_ATTACHMENT0;
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &all);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void Engine::pyramid(Picture* picture, Tex (&levels)[kMaxLevels]) {
    glUseProgram(luma_);
    bind(0, picture->texture, GL_TEXTURE_EXTERNAL_OES);
    drawTo(fboFor(levels[0].id), levels[0].size);
    bind(0, levels[0].id);
    glGenerateMipmap(GL_TEXTURE_2D);
}

void Engine::analyse(Picture* a, Picture* b) {
    if (newest_ != a) {
        pyramid(a, pyr_[newestIdx_]);
        haveLast_ = false;
    }
    Tex(&older)[kMaxLevels] = pyr_[newestIdx_];
    newestIdx_ ^= 1;
    Tex(&newer)[kMaxLevels] = pyr_[newestIdx_];
    pyramid(b, newer);
    newest_ = b;
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);

    const auto pictures = [&](int l) {
        bind(0, older[l].id);
        bind(1, newer[l].id);
    };
    glUseProgram(aim_);
    for (int i = 0; i < 2; i++) {
        glUniform1i(step_, i);
        pictures(levels_ - 1 - i);
        glDispatchCompute(i ? 64 : 377, 1, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }

    // The HUD, by the level with a quarter of the pictures' size
    const auto result = [](const Tex& t, GLenum way = GL_WRITE_ONLY, GLenum format = GL_RGBA16F) { glBindImageTexture(0, t.id, 0, GL_FALSE, 0, way, format); };
    const Size map = hudMap_[0].size;
    pictures(quality_ == Quality::kFine ? 1 : 0);
    glUseProgram(hud_);
    glUniform1i(useLastHud_, haveLast_);
    result(hudMap_[0], GL_READ_WRITE, GL_R32UI);
    glBindImageTexture(1, hudMap_[3].id, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glDispatchCompute((map.w + 7) / 8, (map.h + 7) / 8, 1);
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    glUseProgram(fill_);
    glUniform1i(useLastFill_, haveLast_);
    bind(4, hudMap_[3].id);
    bind(3, voted_[votedIdx_].id);
    for (int i = 0; i < 2; i++) {
        glUniform1i(grow_, !i);
        bind(2, hudMap_[i ? 1 : 3].id);
        result(hudMap_[i + 1], GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute((map.w + 7) / 8, (map.h + 7) / 8, 1);
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);
    }
    bind(5, hudMap_[2].id);
    glGenerateMipmap(GL_TEXTURE_2D);

    const Tex& last = voted_[votedIdx_];
    votedIdx_ ^= 1;
    const Tex& voted = voted_[votedIdx_];
    glUseProgram(first_);
    pictures(levels_ - 1);
    result(motion_[levels_ - 1]);
    bind(3, last.id);
    glUniform1i(useLastFirst_, haveLast_);
    glDispatchCompute(motion_[levels_ - 1].size.w, motion_[levels_ - 1].size.h, 1);
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    // Twice, one program for the cells near the HUD and one for the others: the HUD's rules cost too much everywhere
    for (int l = levels_ - 2; l >= 0; l--) {
        pictures(l);
        bind(2, motion_[l + 1].id);
        result(motion_[l]);
        for (int i = 0; i < 2; i++) {
            glUseProgram(search_[i]);
            glUniform1i(searchAt_[i].useLast, haveLast_);
            glUniform1f(searchAt_[i].finest, l ? 0.25f : 0.0625f);
            glUniform1i(searchAt_[i].taps, l ? 16 : 8);
            glUniform1f(searchAt_[i].smoothness, smoothness(l));
            glUniform1f(searchAt_[i].around, std::log2(1.25f * in_.w / pyr_[0][l].size.w));
            glDispatchCompute((motion_[l].size.w + 7) / 8, (motion_[l].size.h + 7) / 8, 1);
        }
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
    }
    glUseProgram(hold_);
    bind(2, motion_[0].id);
    bind(3, motion_[1].id);
    result(held_);
    glDispatchCompute((held_.size.w + 7) / 8, (held_.size.h + 7) / 8, 1);
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
    glUseProgram(vote_);
    bind(2, held_.id);
    result(voted);
    glDispatchCompute((voted.size.w + 7) / 8, (voted.size.h + 7) / 8, 1);
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    haveLast_ = true;
}

void Engine::interpolate(Picture* a, Picture* b, float t, Picture* out) {
    glUseProgram(dense_);
    glUniform1f(timeDense_, t);
    bind(0, pyr_[newestIdx_ ^ 1][0].id);
    bind(1, pyr_[newestIdx_][0].id);
    bind(2, voted_[votedIdx_].id);
    drawTo(fboFor(denseMv_.id), denseMv_.size);

    const bool same = in_ == out_;
    GLuint p = same ? warpYuv_ : warpTex_;
    glUseProgram(p);
    glUniform1f(same ? timeYuv_ : timeTex_, t);
    bind(0, a->texture, GL_TEXTURE_EXTERNAL_OES);
    bind(1, b->texture, GL_TEXTURE_EXTERNAL_OES);
    bind(4, denseMv_.id);
    drawTo(same ? out->target : fboFor(scaled_.id), in_);
    if (!same) upscale(out);
}

void Engine::show(Picture* in, Picture* out) {
    const bool same = in_ == out_;
    glUseProgram(same ? copyYuv_ : copyTex_);
    bind(0, in->texture, GL_TEXTURE_EXTERNAL_OES);
    drawTo(same ? out->target : fboFor(scaled_.id), in_);
    if (!same) upscale(out);
}

void Engine::upscale(Picture* out) {
    glUseProgram(sgsr_);
    bind(0, scaled_.id);
    drawTo(out->target, out_);
}

void Engine::error(float* moved, float* still, float* rough) {
    const auto* s = static_cast<const GLuint*>(glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 16, GL_MAP_READ_BIT));
    *moved = s ? s[0] / 4096.f / std::max(s[2], 1u) : 0;
    *still = s ? s[1] / 4096.f / std::max(s[2], 1u) : 0;
    *rough = s ? s[3] / 256.f / std::max(s[2], 1u) : 0;
    glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
}

GLsync Engine::mark() { return glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); }

bool Engine::finish(GLsync s, int timeoutMs) {
    GLenum r = glClientWaitSync(s, GL_SYNC_FLUSH_COMMANDS_BIT, uint64_t(timeoutMs) * 1000000);
    glDeleteSync(s);
    return r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED;
}

Engine::~Engine() {
    if (context_ != EGL_NO_CONTEXT) {
        for (auto& b : layout_) if (b) AHardwareBuffer_release(b);
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display_, context_);     // takes its textures, buffers and programs along
        eglDestroySurface(display_, surface_);
    }
}

}  // namespace framegen
