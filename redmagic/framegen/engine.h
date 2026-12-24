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

class Engine {
  public:
    ~Engine();
    bool init();
    // Sizes of the game's pictures and of the pictures to show, and their gralloc formats (NV12, plain or compressed)
    bool configure(Size in, Size out, int inFormat, int outFormat);
    // The display expects limited range pictures; the default writes them as they come
    void limitRange(bool on);
    // Where the input's colours were taken in each 2x2 pixels: at the first pixel, or (default) averaged over all
    void coloursAtFirstPixel(bool on) { coloursAtFirstPixel_ = on; }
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
    // Starts the work and waits for it; false: the GPU did not finish in time
    bool finish(int timeoutMs = 200);

    // Mean luma difference of the last two pictures with and without motion, for tests
    void error(float* moved, float* still, float* rough);

    static constexpr int kLevels = 4;

  private:
    struct Tex { GLuint id = 0; Size size; };
    Tex makeTex(Size size, GLenum format, GLenum filter);
    void freeTex(Tex& tex);
    void drawTo(GLuint fbo, Size size);
    void pyramid(Picture* picture, Tex (&levels)[kLevels]);
    void upscale(Picture* out);
    GLuint program(const char* vertex, const char* fragment, const char* compute);

    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;
    Size in_, out_;
    AHardwareBuffer* layout_[2] = {};              // input, output
    GLuint vao_ = 0, stats_ = 0;
    GLuint luma_ = 0, half_ = 0, search_ = 0, vote_ = 0, dense_ = 0, warpYuv_ = 0, warpTex_ = 0, copyYuv_ = 0, copyTex_ = 0, sgsr_ = 0;
    Tex pyr_[2][kLevels], motion_[kLevels], voted_[2], denseMv_, scaled_;
    std::vector<std::pair<GLuint, GLuint>> fbos_;  // texture -> framebuffer
    GLuint fboFor(GLuint texture);
    Picture* newest_ = nullptr;                    // the picture pyr_[newestIdx_] belongs to
    int newestIdx_ = 0, votedIdx_ = 0;
    bool haveLast_ = false, coloursAtFirstPixel_ = false;
};

}  // namespace framegen
