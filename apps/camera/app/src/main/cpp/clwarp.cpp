#include "clwarp.h"

#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>

#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#define CLW_LOG(...) __android_log_print(ANDROID_LOG_INFO, "xpcam-clwarp", __VA_ARGS__)
#else
#define CLW_LOG(...) (std::fprintf(stderr, __VA_ARGS__), std::fputc('\n', stderr))
#endif

namespace xp {
namespace {

// Planes live in linear buffers (rows padded to the image pitch alignment) and kernels read them through 2D image
// views (cl_khr_image2d_from_buffer): image reads go through the texture cache, plain buffer reads do not. The
// sampler's clamp-to-edge is exactly the edge clamping of the CPU code.
const char* kSource = R"CLC(
__constant sampler_t smp = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;

inline int px(read_only image2d_t im, int x, int y) { return (int)read_imageui(im, smp, (int2)(x, y)).x; }

// 2x2 box down-sampling (one pyramid level)
__kernel void down2(read_only image2d_t src, __global uchar* dst, int pitch, int dw, int dh) {
    const int x = get_global_id(0), y = get_global_id(1);
    if (x >= dw || y >= dh) return;
    const int s = px(src, 2 * x, 2 * y) + px(src, 2 * x + 1, 2 * y) + px(src, 2 * x, 2 * y + 1) + px(src, 2 * x + 1, 2 * y + 1);
    dst[y * pitch + x] = (uchar)((s + 2) >> 2);
}

inline int sad8(read_only image2d_t A, read_only image2d_t B, int bx, int by, int dx, int dy) {
    int s = 0;
    for (int j = 0; j < 8; ++j)
        for (int i = 0; i < 8; ++i) s += abs(px(A, bx + i, by + j) - px(B, bx + i + dx, by + j + dy));
    return s;
}

// Block matching at one pyramid level, same rules as Interpolator::flow (prediction from the coarser grid,
// texture-aware penalty, radius R around it). Local (ncp, bpg) items handle bpg blocks, one candidate per item:
// 0 the prediction, 1-2 the texture probes, then the offsets in the CPU's order; item 0 picks like the CPU loop.
__kernel void match(read_only image2d_t A, read_only image2d_t B, __global const int2* coarse, int gw, int gh,
                    __global int2* out, int nw, int nh, int R, __local int* sads) {
    const int c = get_local_id(0), ncp = get_local_size(0);
    const int blk = get_global_id(1);
    const int i = blk % nw, j = blk / nw;
    const int span = 2 * R + 1, nc = 3 + span * span - 1;
    const bool valid = j < nh;
    int2 pred = (int2)(0, 0);
    if (valid && gw > 0) pred = 2 * coarse[min(j / 2, gh - 1) * gw + min(i / 2, gw - 1)];
    __local int* mine = sads + get_local_id(1) * ncp;
    if (valid && c < nc) {
        int dx = pred.x, dy = pred.y;
        if (c == 1) {
            dx = 1;
            dy = 0;
        } else if (c == 2) {
            dx = 0;
            dy = 1;
        } else if (c >= 3) {
            int n = c - 3;
            if (n >= (span * span - 1) / 2) ++n; // skip (0, 0)
            dx = pred.x + n % span - R;
            dy = pred.y + n / span - R;
        }
        mine[c] = sad8(A, B, i * 8, j * 8, dx, dy);
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    if (!valid || c != 0) return;
    const int best = mine[0];
    const int self = mine[1] + mine[2];
    const float frac = clamp(0.33f * (float)(best + 1) / (float)(self / 2 + 1), 0.05f, 0.33f);
    const int penalty = max(16, (int)((float)best * frac));
    int2 bv = pred;
    int score = best;
    for (int k = 3; k < nc; ++k) {
        int n = k - 3;
        if (n >= (span * span - 1) / 2) ++n;
        const int ox = n % span - R, oy = n / span - R;
        const int pen = penalty * max(abs(ox), abs(oy));
        if (mine[k] + pen < score) {
            score = mine[k] + pen;
            bv = (int2)(pred.x + ox, pred.y + oy);
        }
    }
    out[j * nw + i] = bv;
}

inline int med9(int* v) {
    for (int a = 0; a < 5; ++a)
        for (int b = a + 1; b < 9; ++b)
            if (v[b] < v[a]) {
                const int t = v[a];
                v[a] = v[b];
                v[b] = t;
            }
    return v[4];
}

// 3x3 median per component, scaled to full-resolution pixels (level 0 is 1/2)
__kernel void median(__global const int2* g, int gw, int gh, __global float2* out, int bw, int bh) {
    const int i = get_global_id(0), j = get_global_id(1);
    if (i >= bw || j >= bh) return;
    int xs[9], ys[9], n = 0;
    for (int dj = -1; dj <= 1; ++dj)
        for (int di = -1; di <= 1; ++di) {
            const int2 v = g[clamp(j + dj, 0, gh - 1) * gw + clamp(i + di, 0, gw - 1)];
            xs[n] = v.x;
            ys[n++] = v.y;
        }
    out[j * bw + i] = (float2)(2.f * (float)med9(xs), 2.f * (float)med9(ys));
}

__constant sampler_t lin = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_LINEAR;

// Bilinear sample at (x, y) in 1/16 px units with the texture unit's filter (one fetch instead of four); its edge
// clamping equals the CPU's coordinate clamp. Result in [0, 1].
inline float bil(read_only image2d_t im, int x16, int y16) {
    return read_imagef(im, lin, (float2)((float)x16 * 0.0625f + 0.5f, (float)y16 * 0.0625f + 0.5f)).x;
}

inline float2 flowAt(__global const float2* f, int bw, int bh, float x, float y) {
    const float fx = clamp(x / 16.f - 0.5f, 0.f, (float)(bw - 1)), fy = clamp(y / 16.f - 0.5f, 0.f, (float)(bh - 1));
    const int x0 = (int)fx, y0 = (int)fy, x1 = min(x0 + 1, bw - 1), y1 = min(y0 + 1, bh - 1);
    const float tx = fx - (float)x0, ty = fy - (float)y0;
    const float2 a = f[y0 * bw + x0], b = f[y0 * bw + x1], c = f[y1 * bw + x0], d = f[y1 * bw + x1];
    return (1.f - ty) * ((1.f - tx) * a + tx * b) + ty * ((1.f - tx) * c + tx * d);
}

inline uchar sampleAt(read_only image2d_t pa, read_only image2d_t pc, int x, int y, int mx, int my, int ta, int tb,
                      int occ, int nearPrev) {
    const int ax = x * 16 - ((ta * mx) >> 8), ay = y * 16 - ((ta * my) >> 8);
    const int cx = x * 16 + ((tb * mx) >> 8), cy = y * 16 + ((tb * my) >> 8);
    float v;
    if (occ)
        v = nearPrev ? bil(pa, ax, ay) : bil(pc, cx, cy);
    else
        v = (bil(pa, ax, ay) * (float)tb + bil(pc, cx, cy) * (float)ta) * (1.f / 256.f);
    return convert_uchar_sat_rte(v * 255.f);
}

// Interpolator::warpCpu's motion and blending, with filtered fetches (within 1 level of the CPU's fixed point):
// one work item per 2x2 luma block and its chroma pixel.
__kernel void warp(read_only image2d_t aY, read_only image2d_t aU, read_only image2d_t aV, read_only image2d_t cY,
                   read_only image2d_t cU, read_only image2d_t cV, __global const float2* fwd, __global const float2* bwd,
                   __global uchar* out, int w, int h, int bw, int bh, int ta) {
    const int bx = get_global_id(0), by = get_global_id(1);
    const int hw = w / 2, hh = h / 2;
    if (bx >= hw || by >= hh) return;
    __global uchar* oY = out;
    __global uchar* oU = out + w * h;
    __global uchar* oV = oU + hw * hh;
    const float2 f = flowAt(fwd, bw, bh, (float)(2 * bx + 1), (float)(2 * by + 1));
    const float2 b = flowAt(bwd, bw, bh, (float)(2 * bx + 1), (float)(2 * by + 1));
    const int mx = (int)round(0.5f * (f.x - b.x) * 16.f), my = (int)round(0.5f * (f.y - b.y) * 16.f);
    const float ex = f.x + b.x, ey = f.y + b.y;
    const int occ = ex * ex + ey * ey > 4.f;
    const int tb = 256 - ta, nearPrev = ta < 128;
    for (int j = 0; j < 2; ++j)
        for (int i = 0; i < 2; ++i) {
            const int x = 2 * bx + i, y = 2 * by + j;
            oY[y * w + x] = sampleAt(aY, cY, x, y, mx, my, ta, tb, occ, nearPrev);
        }
    const int cmx = mx / 2, cmy = my / 2;
    oU[by * hw + bx] = sampleAt(aU, cU, bx, by, cmx, cmy, ta, tb, occ, nearPrev);
    oV[by * hw + bx] = sampleAt(aV, cV, bx, by, cmx, cmy, ta, tb, occ, nearPrev);
}

inline float samplePlane(__global const float* p, int fw, int fh, float fx, float fy) {
    const int x0 = (int)fx, y0 = (int)fy;
    const int x1 = min(x0 + 1, fw - 1), y1 = min(y0 + 1, fh - 1);
    const float tx = fx - (float)x0, ty = fy - (float)y0;
    const float a = p[y0 * fw + x0], b = p[y0 * fw + x1];
    const float c = p[y1 * fw + x0], d = p[y1 * fw + x1];
    return (1.f - ty) * ((1.f - tx) * a + tx * b) + ty * ((1.f - tx) * c + tx * d);
}

inline uchar sampleNeural(read_only image2d_t pa, read_only image2d_t pc, float x, float y,
                          float dx0, float dy0, float dx1, float dy1, float w0, float w1) {
    const float v0 = read_imagef(pa, lin, (float2)(x + dx0 + 0.5f, y + dy0 + 0.5f)).x;
    const float v1 = read_imagef(pc, lin, (float2)(x + dx1 + 0.5f, y + dy1 + 0.5f)).x;
    return convert_uchar_sat_rte((w0 * v0 + w1 * v1) * 255.f);
}

// Neural optical-flow + soft-mask warp (RIFE v4.25-lite output from Hexagon V68 NPU -> full-res YUV420).
__kernel void warpNeural(read_only image2d_t aY, read_only image2d_t aU, read_only image2d_t aV,
                         read_only image2d_t cY, read_only image2d_t cU, read_only image2d_t cV,
                         __global const float* fm, __global uchar* out,
                         int w, int h, int fw, int fh, float t) {
    const int bx = get_global_id(0), by = get_global_id(1);
    const int hw = w / 2, hh = h / 2;
    if (bx >= hw || by >= hh) return;
    __global uchar* oY = out;
    __global uchar* oU = out + w * h;
    __global uchar* oV = oU + hw * hh;
    const int plane = fw * fh;
    const float sx = (float)w / (float)fw;
    const float sy = (float)h / (float)fh;
    const float fx = clamp((float)(2 * bx + 1) / sx - 0.5f, 0.f, (float)(fw - 1));
    const float fy = clamp((float)(2 * by + 1) / sy - 0.5f, 0.f, (float)(fh - 1));
    const float f0x = samplePlane(fm, fw, fh, fx, fy);
    const float f0y = samplePlane(fm + plane, fw, fh, fx, fy);
    const float f1x = samplePlane(fm + 2 * plane, fw, fh, fx, fy);
    const float f1y = samplePlane(fm + 3 * plane, fw, fh, fx, fy);
    const float m = clamp(samplePlane(fm + 4 * plane, fw, fh, fx, fy), 0.f, 1.f);
    const float s0 = 2.f * t, s1 = 2.f * (1.f - t);
    const float dx0 = s0 * f0x * sx, dy0 = s0 * f0y * sy;
    const float dx1 = s1 * f1x * sx, dy1 = s1 * f1y * sy;
    const float num = (1.f - t) * m;
    const float w0 = clamp(num / (num + t * (1.f - m) + 1e-5f), 0.f, 1.f);
    const float w1 = 1.f - w0;
    for (int j = 0; j < 2; ++j)
        for (int i = 0; i < 2; ++i) {
            const int x = 2 * bx + i, y = 2 * by + j;
            oY[y * w + x] = sampleNeural(aY, cY, (float)x, (float)y, dx0, dy0, dx1, dy1, w0, w1);
        }
    oU[by * hw + bx] = sampleNeural(aU, cU, (float)bx, (float)by, dx0 * 0.5f, dy0 * 0.5f, dx1 * 0.5f, dy1 * 0.5f, w0, w1);
    oV[by * hw + bx] = sampleNeural(aV, cV, (float)bx, (float)by, dx0 * 0.5f, dy0 * 0.5f, dx1 * 0.5f, dy1 * 0.5f, w0, w1);
}
)CLC";

#define CLW_FUNCS(X)                                                                                                    \
    X(clGetPlatformIDs) X(clGetDeviceIDs) X(clGetDeviceInfo) X(clCreateContext) X(clCreateCommandQueue)                  \
    X(clCreateBuffer) X(clCreateImage) X(clCreateProgramWithSource) X(clBuildProgram) X(clGetProgramBuildInfo)          \
    X(clCreateKernel) X(clSetKernelArg) X(clEnqueueNDRangeKernel) X(clEnqueueWriteBuffer) X(clEnqueueWriteBufferRect)   \
    X(clEnqueueMapBuffer) X(clEnqueueUnmapMemObject) X(clFinish) X(clReleaseMemObject) X(clReleaseKernel)               \
    X(clReleaseProgram) X(clReleaseCommandQueue) X(clReleaseContext) X(clGetEventProfilingInfo) X(clReleaseEvent)           \
    X(clWaitForEvents)

struct Api {
    void* lib = nullptr;
#define CLW_DECL(f) decltype(&::f) f = nullptr;
    CLW_FUNCS(CLW_DECL)
#undef CLW_DECL

    bool load() {
        for (const char* name : {"libOpenCL.so", "/vendor/lib64/libOpenCL.so"}) {
            lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
            if (lib) break;
        }
        if (!lib) return false;
#define CLW_SYM(f)                                                                                                      \
    f = reinterpret_cast<decltype(f)>(dlsym(lib, #f));                                                                  \
    if (!f) return false;
        CLW_FUNCS(CLW_SYM)
#undef CLW_SYM
        return true;
    }
};

// A single-channel 8-bit plane: linear buffer with padded rows, and an image view of it.
struct Plane {
    int w = 0, h = 0, pitch = 0;
    cl_mem buf = nullptr, img = nullptr, imgF = nullptr; // integer view, and normalized (filterable) view
};

} // namespace

struct ClWarp::Impl {
    Api cl;
    int w = 0, h = 0, bw = 0, bh = 0;
    cl_context ctx = nullptr;
    cl_command_queue q = nullptr;
    cl_program prog = nullptr;
    cl_kernel kWarp = nullptr, kWarpNeural = nullptr, kDown = nullptr, kMatch = nullptr, kMedian = nullptr;
    static constexpr int kLevels = 3; // 1/2, 1/4, 1/8 (as on the CPU)
    Plane frame[2][3];                // per slot: Y, U, V
    Plane level[2][kLevels];          // per slot: luma pyramid
    int gw[kLevels] = {}, gh[kLevels] = {};
    cl_mem grid[kLevels] = {};
    cl_mem fwd = nullptr, bwd = nullptr;
    cl_mem neuralFlow = nullptr;
    int nfW = 0, nfH = 0;
    static constexpr int kOut = ClWarp::kOutputs;
    cl_mem out[kOut] = {}; // each: Y, then U, then V
    void* mapped = nullptr;
    int mappedBuf = -1;
    cl_uint pitchAlign = 64;
    cl_event uploaded[2] = {}; // last upload per slot (its host planes are in use until it completes)

    // XP_CLPROF=1 (test tool): per-stage GPU times from profiling events
    bool prof = false;
    struct Ev {
        int stage;
        cl_event e;
    };
    std::vector<Ev> evs;
    double stageMs[5] = {};
    int stageN[5] = {};
    cl_event* ev(int stage) {
        if (!prof) return nullptr;
        evs.push_back({stage, nullptr});
        return &evs.back().e;
    }
    void collect() {
        for (auto& e : evs) {
            cl_ulong a = 0, b = 0;
            if (e.e && cl.clGetEventProfilingInfo(e.e, CL_PROFILING_COMMAND_START, sizeof(a), &a, nullptr) == CL_SUCCESS &&
                cl.clGetEventProfilingInfo(e.e, CL_PROFILING_COMMAND_END, sizeof(b), &b, nullptr) == CL_SUCCESS) {
                stageMs[e.stage] += double(b - a) / 1e6;
                stageN[e.stage]++;
            }
            if (e.e) cl.clReleaseEvent(e.e);
        }
        evs.clear();
    }

    // 2D dispatch over (gx, gy) items in 16x8 groups
    bool run(cl_kernel k, int gx, int gy, int stage) {
        const size_t local[2] = {16, 8};
        const size_t global[2] = {(size_t(gx) + 15) / 16 * 16, (size_t(gy) + 7) / 8 * 8};
        return cl.clEnqueueNDRangeKernel(q, k, 2, nullptr, global, local, 0, nullptr, ev(stage)) == CL_SUCCESS;
    }
    // match: candidates padded to a power of two along dim 0, blocks along dim 1, ~64 items per group
    bool runMatch(int R, int blocks) {
        const int nc = 3 + (2 * R + 1) * (2 * R + 1) - 1;
        size_t ncp = 1;
        while (ncp < size_t(nc)) ncp *= 2;
        const size_t bpg = ncp >= 64 ? 1 : 64 / ncp;
        if (cl.clSetKernelArg(kMatch, 9, ncp * bpg * sizeof(int), nullptr) != CL_SUCCESS) return false;
        const size_t local[2] = {ncp, bpg};
        const size_t global[2] = {ncp, (size_t(blocks) + bpg - 1) / bpg * bpg};
        return cl.clEnqueueNDRangeKernel(q, kMatch, 2, nullptr, global, local, 0, nullptr, ev(2)) == CL_SUCCESS;
    }
    template <typename... T> bool args(cl_kernel k, const T&... v) {
        int i = 0;
        bool ok = true;
        ((ok = ok && cl.clSetKernelArg(k, i++, sizeof(T), &v) == CL_SUCCESS), ...);
        return ok;
    }

    size_t ySize() const { return size_t(w) * h; }
    size_t cSize() const { return size_t(w / 2) * (h / 2); }

    bool makePlane(Plane& p, int pw, int ph) {
        p.w = pw;
        p.h = ph;
        p.pitch = int((pw + pitchAlign - 1) / pitchAlign * pitchAlign);
        cl_int err = 0;
        p.buf = cl.clCreateBuffer(ctx, CL_MEM_READ_WRITE, size_t(p.pitch) * ph, nullptr, &err);
        if (!p.buf) return false;
        const cl_image_format fmt{CL_R, CL_UNSIGNED_INT8};
        cl_image_desc desc{};
        desc.image_type = CL_MEM_OBJECT_IMAGE2D;
        desc.image_width = size_t(pw);
        desc.image_height = size_t(ph);
        desc.image_row_pitch = size_t(p.pitch);
        desc.buffer = p.buf;
        p.img = cl.clCreateImage(ctx, CL_MEM_READ_ONLY, &fmt, &desc, nullptr, &err);
        const cl_image_format fmtF{CL_R, CL_UNORM_INT8};
        p.imgF = cl.clCreateImage(ctx, CL_MEM_READ_ONLY, &fmtF, &desc, nullptr, &err);
        return p.img != nullptr && p.imgF != nullptr;
    }
    // host plane with rows of p.w bytes (non-blocking: src must stay valid until the write completes)
    bool write(Plane& p, const uint8_t* src, cl_event* done = nullptr) {
        cl_event* e = done ? done : ev(0);
        if (p.pitch == p.w)
            return cl.clEnqueueWriteBuffer(q, p.buf, CL_FALSE, 0, size_t(p.w) * p.h, src, 0, nullptr, e) == CL_SUCCESS;
        const size_t origin[3] = {0, 0, 0}, region[3] = {size_t(p.w), size_t(p.h), 1};
        return cl.clEnqueueWriteBufferRect(q, p.buf, CL_FALSE, origin, origin, region, size_t(p.pitch), 0, size_t(p.w), 0,
                                           src, 0, nullptr, e) == CL_SUCCESS;
    }
    bool waitUpload(int slot) {
        cl_event& e = uploaded[slot & 1];
        if (!e) return true;
        const bool ok = cl.clWaitForEvents(1, &e) == CL_SUCCESS;
        cl.clReleaseEvent(e);
        e = nullptr;
        return ok;
    }

    ~Impl() {
        if (mapped) cl.clEnqueueUnmapMemObject(q, out[mappedBuf], mapped, 0, nullptr, nullptr);
        if (q) cl.clFinish(q);
        for (cl_event& e : uploaded)
            if (e) cl.clReleaseEvent(e);
        if (prof) {
            collect();
            static const char* names[5] = {"write", "down2", "match", "median", "warp"};
            for (int i = 0; i < 5; ++i)
                CLW_LOG("gpu %s: %.0f ms over %d", names[i], stageMs[i], stageN[i]);
        }
        auto drop = [&](cl_mem m) {
            if (m) cl.clReleaseMemObject(m);
        };
        for (auto& s : frame)
            for (Plane& p : s) {
                drop(p.img);
                drop(p.imgF);
                drop(p.buf);
            }
        for (auto& s : level)
            for (Plane& p : s) {
                drop(p.img);
                drop(p.imgF);
                drop(p.buf);
            }
        for (cl_mem m : grid) drop(m);
        for (cl_mem m : out) drop(m);
        drop(fwd);
        drop(bwd);
        drop(neuralFlow);
        for (cl_kernel k : {kWarp, kWarpNeural, kDown, kMatch, kMedian})
            if (k) cl.clReleaseKernel(k);
        if (prog) cl.clReleaseProgram(prog);
        if (q) cl.clReleaseCommandQueue(q);
        if (ctx) cl.clReleaseContext(ctx);
        if (cl.lib) dlclose(cl.lib);
    }

    bool init() {
        if (!cl.load()) {
            CLW_LOG("OpenCL not available");
            return false;
        }
        cl_platform_id plat = nullptr;
        cl_uint n = 0;
        if (cl.clGetPlatformIDs(1, &plat, &n) != CL_SUCCESS || !n) return false;
        cl_device_id dev = nullptr;
        if (cl.clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 1, &dev, &n) != CL_SUCCESS || !n) return false;
        char name[128] = {};
        cl.clGetDeviceInfo(dev, CL_DEVICE_NAME, sizeof(name) - 1, name, nullptr);
        std::string ext(4096, '\0');
        cl.clGetDeviceInfo(dev, CL_DEVICE_EXTENSIONS, ext.size() - 1, ext.data(), nullptr);
        if (ext.find("cl_khr_image2d_from_buffer") == std::string::npos) {
            CLW_LOG("%s lacks cl_khr_image2d_from_buffer", name);
            return false;
        }
        cl_uint align = 0;
        if (cl.clGetDeviceInfo(dev, 0x104A /* CL_DEVICE_IMAGE_PITCH_ALIGNMENT */, sizeof(align), &align, nullptr) ==
                CL_SUCCESS &&
            align > 0)
            pitchAlign = align;
        cl_int err = 0;
        ctx = cl.clCreateContext(nullptr, 1, &dev, nullptr, nullptr, &err);
        if (!ctx) return false;
        prof = getenv("XP_CLPROF") != nullptr;
        q = cl.clCreateCommandQueue(ctx, dev, prof ? CL_QUEUE_PROFILING_ENABLE : 0, &err);
        if (!q) return false;
        prog = cl.clCreateProgramWithSource(ctx, 1, &kSource, nullptr, &err);
        if (!prog) return false;
        if (cl.clBuildProgram(prog, 1, &dev, "", nullptr, nullptr) != CL_SUCCESS) {
            char log[2048] = {};
            cl.clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log) - 1, log, nullptr);
            CLW_LOG("kernel build failed: %s", log);
            return false;
        }
        kWarp = cl.clCreateKernel(prog, "warp", &err);
        kWarpNeural = cl.clCreateKernel(prog, "warpNeural", &err);
        kDown = cl.clCreateKernel(prog, "down2", &err);
        kMatch = cl.clCreateKernel(prog, "match", &err);
        kMedian = cl.clCreateKernel(prog, "median", &err);
        if (!kWarp || !kWarpNeural || !kDown || !kMatch || !kMedian) return false;
        for (auto& s : frame)
            if (!makePlane(s[0], w, h) || !makePlane(s[1], w / 2, h / 2) || !makePlane(s[2], w / 2, h / 2)) return false;
        int sw = w, sh = h;
        for (int l = 0; l < kLevels; ++l) {
            sw /= 2;
            sh /= 2;
            for (auto& s : level)
                if (!makePlane(s[l], sw, sh)) return false;
            gw[l] = (sw + 7) / 8;
            gh[l] = (sh + 7) / 8;
            if (!(grid[l] = cl.clCreateBuffer(ctx, CL_MEM_READ_WRITE, size_t(gw[l]) * gh[l] * 2 * sizeof(int), nullptr, &err)))
                return false;
        }
        const size_t flowBytes = size_t(bw) * bh * 2 * sizeof(float);
        fwd = cl.clCreateBuffer(ctx, CL_MEM_READ_WRITE, flowBytes, nullptr, &err);
        bwd = cl.clCreateBuffer(ctx, CL_MEM_READ_WRITE, flowBytes, nullptr, &err);
        if (!fwd || !bwd) return false;
        for (cl_mem& o : out)
            if (!(o = cl.clCreateBuffer(ctx, CL_MEM_WRITE_ONLY | CL_MEM_ALLOC_HOST_PTR, ySize() + 2 * cSize(), nullptr, &err)))
                return false;
        CLW_LOG("OpenCL interpolation on %s", name);
        return true;
    }
};

ClWarp::ClWarp(std::unique_ptr<Impl> impl) : d_(std::move(impl)) {}
ClWarp::~ClWarp() = default;

std::unique_ptr<ClWarp> ClWarp::create(int width, int height, int blocksW, int blocksH) {
    auto impl = std::make_unique<Impl>();
    impl->w = width;
    impl->h = height;
    impl->bw = blocksW;
    impl->bh = blocksH;
    if (!impl->init()) return nullptr;
    return std::unique_ptr<ClWarp>(new ClWarp(std::move(impl)));
}

bool ClWarp::upload(int slot, const uint8_t* y, const uint8_t* u, const uint8_t* v, bool buildPyramid) {
    Impl& d = *d_;
    Plane* f = d.frame[slot & 1];
    if (!d.waitUpload(slot)) return false;
    // in-order queue: the last write completing means all three did
    if (!d.write(f[0], y) || !d.write(f[1], u) || !d.write(f[2], v, &d.uploaded[slot & 1])) return false;
    if (!buildPyramid) return true;
    // luma pyramid for block-matching flow
    Plane* lv = d.level[slot & 1];
    for (int l = 0; l < Impl::kLevels; ++l) {
        const Plane& src = l == 0 ? f[0] : lv[l - 1];
        if (!d.args(d.kDown, src.img, lv[l].buf, lv[l].pitch, lv[l].w, lv[l].h) || !d.run(d.kDown, lv[l].w, lv[l].h, 1))
            return false;
    }
    return true;
}

bool ClWarp::waitUpload(int slot) { return d_->waitUpload(slot); }

bool ClWarp::flow(int prevSlot) {
    Impl& d = *d_;
    Plane* a = d.level[prevSlot & 1];
    Plane* b = d.level[(prevSlot + 1) & 1];
    for (int dir = 0; dir < 2; ++dir) {
        Plane* A = dir == 0 ? a : b;
        Plane* B = dir == 0 ? b : a;
        for (int l = Impl::kLevels - 1; l >= 0; --l) {
            const bool top = l == Impl::kLevels - 1;
            const cl_mem coarse = top ? d.grid[l] : d.grid[l + 1]; // unused at the top (gw 0)
            const int cgw = top ? 0 : d.gw[l + 1], cgh = top ? 0 : d.gh[l + 1];
            const int R = top ? 4 : 1;
            if (!d.args(d.kMatch, A[l].img, B[l].img, coarse, cgw, cgh, d.grid[l], d.gw[l], d.gh[l], R) ||
                !d.runMatch(R, d.gw[l] * d.gh[l]))
                return false;
        }
        const cl_mem dst = dir == 0 ? d.fwd : d.bwd;
        if (!d.args(d.kMedian, d.grid[0], d.gw[0], d.gh[0], dst, d.bw, d.bh) || !d.run(d.kMedian, d.bw, d.bh, 3))
            return false;
    }
    return true;
}

bool ClWarp::enqueueWarp(int prevSlot, int ta, int buf) {
    Impl& d = *d_;
    if (buf < 0 || buf >= kOutputs || buf == d.mappedBuf) return false;
    Plane* a = d.frame[prevSlot & 1];
    Plane* b = d.frame[(prevSlot + 1) & 1];
    if (!d.args(d.kWarp, a[0].imgF, a[1].imgF, a[2].imgF, b[0].imgF, b[1].imgF, b[2].imgF, d.fwd, d.bwd, d.out[buf], d.w, d.h,
                d.bw, d.bh, ta))
        return false;
    const size_t local[2] = {32, 8};
    const size_t global[2] = {(size_t(d.w / 2) + 31) / 32 * 32, (size_t(d.h / 2) + 7) / 8 * 8};
    return d.cl.clEnqueueNDRangeKernel(d.q, d.kWarp, 2, nullptr, global, local, 0, nullptr, d.ev(4)) == CL_SUCCESS;
}

bool ClWarp::uploadNeuralFlow(const float* flowMask, int fw, int fh) {
    Impl& d = *d_;
    if (!flowMask || fw <= 0 || fh <= 0) return false;
    const size_t bytes = size_t(5) * fw * fh * sizeof(float);
    if (!d.neuralFlow || d.nfW != fw || d.nfH != fh) {
        if (d.neuralFlow) d.cl.clReleaseMemObject(d.neuralFlow);
        cl_int err = 0;
        d.neuralFlow = d.cl.clCreateBuffer(d.ctx, CL_MEM_READ_ONLY, bytes, nullptr, &err);
        if (!d.neuralFlow || err != CL_SUCCESS) {
            d.neuralFlow = nullptr;
            d.nfW = d.nfH = 0;
            return false;
        }
        d.nfW = fw;
        d.nfH = fh;
    }
    return d.cl.clEnqueueWriteBuffer(d.q, d.neuralFlow, CL_TRUE, 0, bytes, flowMask, 0, nullptr, d.ev(0)) == CL_SUCCESS;
}

bool ClWarp::enqueueNeuralWarp(int prevSlot, float t, int buf) {
    Impl& d = *d_;
    if (buf < 0 || buf >= kOutputs || buf == d.mappedBuf || !d.neuralFlow) return false;
    Plane* a = d.frame[prevSlot & 1];
    Plane* b = d.frame[(prevSlot + 1) & 1];
    if (!d.args(d.kWarpNeural, a[0].imgF, a[1].imgF, a[2].imgF, b[0].imgF, b[1].imgF, b[2].imgF,
                d.neuralFlow, d.out[buf], d.w, d.h, d.nfW, d.nfH, t))
        return false;
    const size_t local[2] = {32, 8};
    const size_t global[2] = {(size_t(d.w / 2) + 31) / 32 * 32, (size_t(d.h / 2) + 7) / 8 * 8};
    return d.cl.clEnqueueNDRangeKernel(d.q, d.kWarpNeural, 2, nullptr, global, local, 0, nullptr, d.ev(4)) == CL_SUCCESS;
}

bool ClWarp::map(int buf, const uint8_t** y, const uint8_t** u, const uint8_t** v) {
    Impl& d = *d_;
    release();
    if (buf < 0 || buf >= kOutputs) return false;
    cl_int err = 0;
    d.mapped = d.cl.clEnqueueMapBuffer(d.q, d.out[buf], CL_TRUE, CL_MAP_READ, 0, d.ySize() + 2 * d.cSize(), 0, nullptr,
                                       nullptr, &err);
    if (!d.mapped || err != CL_SUCCESS) {
        d.mapped = nullptr;
        return false;
    }
    d.mappedBuf = buf;
    const uint8_t* base = static_cast<const uint8_t*>(d.mapped);
    *y = base;
    *u = base + d.ySize();
    *v = *u + d.cSize();
    return true;
}

void ClWarp::release() {
    if (d_->mapped) {
        d_->cl.clEnqueueUnmapMemObject(d_->q, d_->out[d_->mappedBuf], d_->mapped, 0, nullptr, nullptr);
        d_->mapped = nullptr;
        d_->mappedBuf = -1;
    }
}

} // namespace xp
