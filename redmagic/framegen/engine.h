// SPDX-License-Identifier: Apache-2.0
// Frame generation and upscaling on the GPU for NV12 pictures. One thread only: the one that called init().
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>

#include <vector>

struct native_handle;

namespace framegen {

struct Size {
    int w = 0, h = 0;
    bool operator==(const Size& o) const { return w == o.w && h == o.h; }
};

// A picture the GPU can read and render to
struct Picture {
    AHardwareBuffer* buffer = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0, target = 0;
    Size size;
};

// kFine looks for motion at twice the detail: thin things and small print are better, for not quite twice the GPU time
enum class Quality { kNormal, kFine };

class Engine {
  public:
    ~Engine();
    bool init();
    // Sizes of the game's pictures and of the pictures to show, and their gralloc formats (NV12, plain or compressed)
    bool configure(Size in, Size out, int inFormat, int outFormat);
    // Any time; the next picture starts without the last one's motion
    void setQuality(Quality quality);
    // Between two of the game's pictures. In between a slow game's, more is generated and stays longer: poor ones give way to the
    // game's own sooner, and text is held harder
    void setInterval(double ms);
    // The display expects limited range pictures; the default writes them as they come
    void limitRange(bool on);
    // Where the input's colours were taken in each 2x2 pixels: at the first pixel, or (default) averaged over all
    void coloursAtFirstPixel(bool on) { coloursAtFirstPixel_ = on; if (in_.w) setConstants(); }
    // buffer: takes a reference
    Picture* import(AHardwareBuffer* buffer);
    // For callers that only have the memory: layout and metadata come from a buffer we allocate with the same size
    Picture* importFd(int fd, bool output);
    void release(Picture* picture);

    // Finds the motion between two pictures; interpolate() then draws the picture at time t (0 = a, 1 = b)
    void analyse(Picture* a, Picture* b);
    void interpolate(Picture* a, Picture* b, float t, Picture* out);
    void show(Picture* in, Picture* out);          // copies, or upscales when the sizes differ
    void forgetMotion() { haveLast_ = false; }
    // mark() after one or several pictures, finish() starts all work so far and waits up to that mark; false: the GPU did
    // not get there in time
    GLsync mark();
    bool finish(GLsync mark, int timeoutMs);
    bool finish(int timeoutMs = 200) { return finish(mark(), timeoutMs); }

    // Mean luma difference of the last two pictures with and without motion, for tests
    void error(float* moved, float* still, float* rough);

    static constexpr int kMaxLevels = 5;

  private:
    struct Tex { GLuint id = 0; Size size; };
    Tex makeTex(Size size, GLenum format, GLenum filter, int levels = 1);
    Tex view(const Tex& of, int level);
    void freeTex(Tex& tex);
    void makeLevels();
    void setConstants();
    float smoothness(int level) const;
    float limit() const;
    void drawTo(GLuint fbo, Size size);
    void pyramid(Picture* picture, Tex (&levels)[kMaxLevels]);
    void upscale(Picture* out);
    GLuint program(const char* vertex, const char* fragment, const char* compute);

    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;
    Size in_, out_;
    AHardwareBuffer* layout_[2] = {};              // input, output
    GLuint vao_ = 0, stats_ = 0, camera_ = 0;
    GLuint hud_ = 0, fill_ = 0, hold_ = 0, luma_ = 0, aim_ = 0, first_ = 0, search_[2] = {}, vote_ = 0, dense_ = 0;
    GLuint warpYuv_ = 0, warpTex_ = 0, copyYuv_ = 0, copyTex_ = 0, sgsr_ = 0;
    int useLastHud_ = -1, useLastFill_ = -1, grow_ = -1, useLastFirst_ = -1, step_ = -1, timeDense_ = -1, timeYuv_ = -1, timeTex_ = -1;     // uniforms
    Quality quality_ = Quality::kNormal;
    int levels_ = 0;
    Tex pyr_[2][kMaxLevels], motion_[kMaxLevels], voted_[2], denseMv_, scaled_;
    std::vector<std::pair<GLuint, GLuint>> fbos_;  // texture -> framebuffer
    GLuint fboFor(GLuint texture);
    Picture* newest_ = nullptr;                    // the picture pyr_[newestIdx_] belongs to
    struct { int useLast, finest, taps, smoothness, around; } searchAt_[2] = {};
    Tex held_;
    Tex hudMap_[4];                                // what is known about each place, grown, the result, before growing
    int newestIdx_ = 0, votedIdx_ = 0;
    bool haveLast_ = false, coloursAtFirstPixel_ = false, slow_ = false;
};

}  // namespace framegen
