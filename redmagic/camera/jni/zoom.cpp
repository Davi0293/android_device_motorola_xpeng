// libxpzoom.so: sharpens zoomed photos. The driver enlarges the middle of the sensor's picture; a small network on the phone's NPU does that
// better, but also makes things up. So its picture has to agree with the photo: made small again both must look the same. What differs by more
// than noise is put right, and where much differs, small print mostly, the photo stays as it was.
// The network (npu/zoom_ctx.onnx, see redmagic/camera/zoom) turns 256 x 256 pixels in RGB into the brightness of 1024 x 1024. ONNX Runtime and
// Qualcomm's NPU libraries lie in npu/ next to this library, because the app has others of the same names.
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int SIZE = 256, GROW = 4, EDGE = 12, STEP = SIZE - 2 * EDGE;     // EDGE: pixels of a tile that lack surroundings
constexpr float NOISE = 1.5f, LEAST = 2, MOST = 8;      // brightness steps the network may differ from the photo: NOISE times the usual difference
constexpr float TRUST = 4, DOUBT = 10;      // mean difference around a pixel: up to here the network's picture, from here on the photo
constexpr float ROUNDING = 2.5f / 255;       // most that the network's layers are off for being whole numbers
constexpr int AROUND = 6, THREADS = 4;
constexpr int AS_TAKEN = 6, OTHER = 16;     // brightness steps a stored photo may differ from the one taken, and from where on it is something else
constexpr float FOUND = .6f;                // share of a photo that has to be as taken

struct Plane {
    int w, h;
    std::vector<float> v;
    Plane(int w, int h) : w(w), h(h), v((size_t)w * h) {}
    float *row(int y) { return v.data() + (size_t)w * y; }
    const float *row(int y) const { return v.data() + (size_t)w * y; }
};

template <class F> void rows(int h, F f) {          // f(from, to) in parallel
    std::vector<std::thread> t;
    for (int i = 0; i < THREADS; i++) t.emplace_back(f, h * i / THREADS, h * (i + 1) / THREADS);
    for (auto &one : t) one.join();
}

// For every one of `to` places the share of up to N of the `from` it covers
template <int N> struct Cover {
    std::vector<int> first;
    std::vector<float> share;
    Cover(int from, int to) : first(to), share((size_t)to * N) {
        double r = (double)from / to;
        for (int i = 0; i < to; i++) {
            double a = i * r, b = a + r;
            int s = std::min((int)a, std::max(0, from - N));
            first[i] = s;
            for (int k = 0; k < N; k++) share[(size_t)i * N + k] = (float)(std::max(0., std::min(b, s + k + 1.) - std::max(a, (double)(s + k))) / r);
        }
    }
};

// The mean brightness of the pixels every place of the small picture covers; step: distance of the values
Plane shrink(const uint8_t *p, int step, int w, int h, int sw, int sh) {
    constexpr int N = 6;                    // for up to GROW times smaller
    Cover<N> x(w, sw), y(h, sh);
    Plane out(sw, sh);
    int n = std::min(N, h), m = std::min(N, w);
    rows(sh, [&](int from, int to) {
        for (int j = from; j < to; j++) {
            float *o = out.row(j);
            for (int k = 0; k < n; k++) {
                float part = y.share[(size_t)j * N + k];
                if (part <= 0) continue;
                const uint8_t *in = p + (size_t)(y.first[j] + k) * w * step;
                for (int i = 0; i < sw; i++) {
                    const uint8_t *q = in + (size_t)x.first[i] * step;
                    const float *s = &x.share[(size_t)i * N];
                    float sum = 0;
                    for (int l = 0; l < m; l++) sum += s[l] * q[l * step];
                    o[i] += part * sum;
                }
            }
        }
    });
    return out;
}

// Mean of the values up to AROUND away
Plane around(const Plane &a) {
    Plane t(a.w, a.h), out(a.w, a.h);
    constexpr float n = 2 * AROUND + 1;
    for (int y = 0; y < a.h; y++) {
        const float *p = a.row(y);
        float *o = t.row(y), sum = 0;
        for (int k = -AROUND; k <= AROUND; k++) sum += p[std::clamp(k, 0, a.w - 1)];
        for (int x = 0; x < a.w; x++) {
            o[x] = sum / n;
            sum += p[std::min(x + AROUND + 1, a.w - 1)] - p[std::max(x - AROUND, 0)];
        }
    }
    std::vector<float> sum(a.w);
    for (int k = -AROUND; k <= AROUND; k++) for (int x = 0; x < a.w; x++) sum[x] += t.row(std::clamp(k, 0, a.h - 1))[x];
    for (int y = 0; y < a.h; y++) {
        const float *in = t.row(std::min(y + AROUND + 1, a.h - 1)), *gone = t.row(std::max(y - AROUND, 0));
        float *o = out.row(y);
        for (int x = 0; x < a.w; x++) {
            o[x] = sum[x] / n;
            sum[x] += in[x] - gone[x];
        }
    }
    return out;
}

// What to add to the network's picture so that made small it shows the photo, but for noise. wrong: photo - network.
Plane correction(const Plane &wrong, float noise) {
    Plane d(wrong.w, wrong.h), next = d;
    for (int round = 0; round < 3; round++) {
        rows(d.h, [&](int from, int to) {
            for (int y = from; y < to; y++) {
                const float *a = d.row(std::max(y - 1, 0)), *b = d.row(y), *c = d.row(std::min(y + 1, d.h - 1)), *r = wrong.row(y);
                float *o = next.row(y);
                auto down = [&](int x) { return .125f * (a[x] + c[x]) + .75f * b[x]; };      // enlarged between the points, then made small
                for (int x = 0; x < d.w; x++) {
                    float left = r[x] - (.125f * (down(std::max(x - 1, 0)) + down(std::min(x + 1, d.w - 1))) + .75f * down(x));
                    o[x] = b[x] + (left > noise ? left - noise : left < -noise ? left + noise : 0);
                }
            }
        });
        std::swap(d, next);
    }
    return d;
}

// The NPU calculates in whole numbers, which moves each of the layers a little, and that would show as a pattern of 4 x 4 pixels in smooth
// places. So what a layer differs by all around a pixel, from the smooth picture through all of them, is taken off.
void level(std::vector<float> &bright) {
    constexpr int LAYERS = GROW * GROW;
    Plane mean(SIZE, SIZE), off(SIZE, SIZE);
    for (int k = 0; k < LAYERS; k++) for (size_t i = 0; i < mean.v.size(); i++) mean.v[i] += bright[k * mean.v.size() + i] / LAYERS;
    for (int k = 0; k < LAYERS; k++) {
        float *layer = bright.data() + k * mean.v.size(), dy = (k / GROW + .5f) / GROW - .5f, dx = (k % GROW + .5f) / GROW - .5f;
        int sy = dy < 0 ? -1 : 1, sx = dx < 0 ? -1 : 1;
        dy = std::fabs(dy);
        dx = std::fabs(dx);
        for (int y = 0; y < SIZE; y++) {
            const float *a = mean.row(y), *b = mean.row(std::clamp(y + sy, 0, SIZE - 1)), *in = layer + y * SIZE;
            float *o = off.row(y);
            for (int x = 0; x < SIZE; x++) {
                int n = std::clamp(x + sx, 0, SIZE - 1);
                o[x] = in[x] - ((a[x] * (1 - dx) + a[n] * dx) * (1 - dy) + (b[x] * (1 - dx) + b[n] * dx) * dy);
            }
        }
        Plane by = around(off);
        for (size_t i = 0; i < by.v.size(); i++) layer[i] -= std::clamp(by.v[i], -ROUNDING, ROUNDING);
    }
}

class Network {
    static const OrtApi *api(const std::string &dir) {
        // The NPU's own part is found by this variable, the others by name once they are loaded
        const char *had = getenv("ADSP_LIBRARY_PATH");
        std::string path = dir + ";/vendor/dsp/cdsp" + (had && *had ? std::string(";") + had : "");
        if (!had || std::string(had).find(dir) == std::string::npos) setenv("ADSP_LIBRARY_PATH", path.c_str(), 1);
        void *lib = nullptr;
        for (const char *name : {"libcdsprpc.so", "libQnnHtpV68Stub.so", "libonnxruntime.so"}) {
            lib = dlopen((dir + "/" + name).c_str(), RTLD_NOW);
            if (!lib) throw std::runtime_error(dlerror());
        }
        auto base = (const OrtApiBase *(*)())dlsym(lib, "OrtGetApiBase");
        return base ? base()->GetApi(ORT_API_VERSION) : nullptr;
    }

    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> session;
    std::string in, out;

  public:
    explicit Network(const std::string &dir) {
        static const OrtApi *a = api(dir);
        if (!a) throw std::runtime_error("another ONNX Runtime");
        Ort::InitApi(a);
        env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_ERROR, "zoom");
        Ort::SessionOptions so;
        so.SetIntraOpNumThreads(2);
        so.AddConfigEntry("session.intra_op.allow_spinning", "0");
        so.AppendExecutionProvider("QNN", {{"backend_path", dir + "/libQnnHtp.so"}, {"htp_performance_mode", "burst"}});
        session = std::make_unique<Ort::Session>(*env, (dir + "/zoom_ctx.onnx").c_str(), so);
        Ort::AllocatorWithDefaultOptions memory;
        in = session->GetInputNameAllocated(0, memory).get();
        out = session->GetOutputNameAllocated(0, memory).get();
    }

    void run(std::vector<float> &image, std::vector<float> &bright) {
        const int64_t is[] = {1, 3, SIZE, SIZE}, os[] = {1, GROW * GROW, SIZE, SIZE};
        auto cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value i = Ort::Value::CreateTensor<float>(cpu, image.data(), image.size(), is, 4), o = Ort::Value::CreateTensor<float>(cpu, bright.data(), bright.size(), os, 4);
        const char *in_[] = {in.c_str()}, *out_[] = {out.c_str()};
        session->Run(Ort::RunOptions{nullptr}, in_, &i, 1, out_, &o, 1);
    }
};

struct Tiles {      // along one side
    int size, count;
    explicit Tiles(int size) : size(size), count(std::max(1, (size - 2 * EDGE + STEP - 1) / STEP)) {}
    int start(int i) const { return std::min(i * STEP, size - SIZE); }
    int from(int i) const { return i ? i * STEP + EDGE : 0; }       // the part of the picture taken from this tile
    int to(int i) const { return i == count - 1 ? size : (i + 1) * STEP + EDGE; }
};

/** The photo's brightness, sharpened. factor: how much it was enlarged. Returns the number of tiles. */
int sharpen(uint8_t *nv21, int w, int h, float factor, const std::string &dir) {
    factor = std::min(factor, (float)GROW);
    int sw = (int)lroundf(w / factor), sh = (int)lroundf(h / factor);
    if (sw < SIZE || sh < SIZE || sw >= w) return 0;
    const uint8_t *vu = nv21 + (size_t)w * h;
    Plane y = shrink(nv21, 1, w, h, sw, sh), v = shrink(vu, 2, w / 2, h / 2, sw, sh), u = shrink(vu + 1, 2, w / 2, h / 2, sw, sh);
    Network network(dir);

    std::vector<uint8_t> sharp((size_t)w * h);
    constexpr int N = 4;
    Cover<N> cx(sw * GROW, w), cy(sh * GROW, h);
    Tiles tx(sw), ty(sh);
    // Tile (i, j) of the network, from its pixels to the photo's
    auto place = [&](std::vector<float> &bright, int i, int j) {
        level(bright);
        int left = tx.start(i) * GROW, top = ty.start(j) * GROW;
        auto first = [](int place, int all, int small) { return (int)std::ceil((double)place * all / small - .5); };
        int x0 = first(tx.from(i), w, sw), x1 = first(tx.to(i), w, sw), y0 = first(ty.from(j), h, sh), y1 = first(ty.to(j), h, sh);
        std::vector<float> line(SIZE * GROW);
        for (int b = y0; b < y1; b++) {
            std::fill(line.begin(), line.end(), 0.f);
            for (int k = 0; k < N; k++) {
                float part = cy.share[(size_t)b * N + k] * 255;
                int r = cy.first[b] + k - top;
                if (part <= 0 || r < 0 || r >= SIZE * GROW) continue;
                for (int c = 0; c < GROW; c++) {
                    const float *p = bright.data() + ((size_t)(r % GROW * GROW + c) * SIZE + r / GROW) * SIZE;
                    for (int q = 0; q < SIZE; q++) line[q * GROW + c] += part * p[q];
                }
            }
            uint8_t *o = sharp.data() + (size_t)w * b;
            for (int a = x0; a < x1; a++) {
                float sum = .5f;
                const float *share = &cx.share[(size_t)a * N];
                for (int k = 0, c = cx.first[a] - left; k < N; k++, c++) if (share[k] > 0 && c >= 0 && c < SIZE * GROW) sum += share[k] * line[c];
                o[a] = (uint8_t)std::clamp(sum, 0.f, 255.f);
            }
        }
    };
    std::vector<float> image(3 * SIZE * SIZE), bright[2] = {std::vector<float>(GROW * GROW * SIZE * SIZE), std::vector<float>(GROW * GROW * SIZE * SIZE)};
    std::future<void> placing;          // while the NPU does the next
    int turn = 0;
    for (int j = 0; j < ty.count; j++) for (int i = 0; i < tx.count; i++, turn ^= 1) {
        for (int b = 0; b < SIZE; b++) {
            const float *yy = y.row(ty.start(j) + b) + tx.start(i), *uu = u.row(ty.start(j) + b) + tx.start(i), *vv = v.row(ty.start(j) + b) + tx.start(i);
            float *red = image.data() + b * SIZE, *green = red + SIZE * SIZE, *blue = green + SIZE * SIZE;
            for (int a = 0; a < SIZE; a++) {
                float cb = uu[a] - 128, cr = vv[a] - 128;
                red[a] = std::clamp(yy[a] + 1.402f * cr, 0.f, 255.f) / 255;
                green[a] = std::clamp(yy[a] - .344136f * cb - .714136f * cr, 0.f, 255.f) / 255;
                blue[a] = std::clamp(yy[a] + 1.772f * cb, 0.f, 255.f) / 255;
            }
        }
        network.run(image, bright[turn]);
        if (placing.valid()) placing.get();
        placing = std::async(std::launch::async, place, std::ref(bright[turn]), i, j);
    }
    placing.get();

    Plane wrong = shrink(sharp.data(), 1, w, h, sw, sh), differs(sw, sh);
    for (size_t i = 0; i < wrong.v.size(); i++) differs.v[i] = std::fabs(wrong.v[i] = y.v[i] - wrong.v[i]);
    Plane trust = around(differs);
    auto middle = differs.v.begin() + differs.v.size() / 2;
    std::nth_element(differs.v.begin(), middle, differs.v.end());
    Plane add = correction(wrong, std::clamp(NOISE * *middle, LEAST, MOST));
    for (float &t : trust.v) t = std::clamp((DOUBT - t) / (DOUBT - TRUST), 0.f, 1.f);

    rows(h, [&](int from, int to) {
        std::vector<float> a(sw), t(sw);
        for (int b = from; b < to; b++) {
            float at = std::clamp((b + .5f) * sh / h - .5f, 0.f, sh - 1.f);
            int r = std::min((int)at, sh - 2);
            at -= r;
            const float *a0 = add.row(r), *a1 = add.row(r + 1), *t0 = trust.row(r), *t1 = trust.row(r + 1);
            for (int x = 0; x < sw; x++) {
                a[x] = a0[x] + (a1[x] - a0[x]) * at;
                t[x] = t0[x] + (t1[x] - t0[x]) * at;
            }
            uint8_t *p = nv21 + (size_t)w * b;
            const uint8_t *s = sharp.data() + (size_t)w * b;
            for (int x = 0; x < w; x++) {
                float where = std::clamp((x + .5f) * sw / w - .5f, 0.f, sw - 1.f);
                int c = std::min((int)where, sw - 2);
                where -= c;
                float extra = a[c] + (a[c + 1] - a[c]) * where, share = t[c] + (t[c + 1] - t[c]) * where;
                p[x] = (uint8_t)std::clamp(p[x] + share * (s[x] + extra - p[x]) + .5f, 0.f, 255.f);
            }
        }
    });
    return tx.count * ty.count;
}

// The photo in the picture the app made of it: at one of the edges or in the middle, for a frame
struct Found { int x, y; float same; };
template <class F> Found find(const uint8_t *picture, int W, int H, int w, int h, F photo) {
    Found best{0, 0, 0};
    for (int y : {0, H - h, (H - h) / 2}) for (int x : {0, W - w, (W - w) / 2}) {
        int same = 0, all = 0;
        for (int b = 8; b < h; b += 16) for (int a = 8; a < w; a += 16, all++) same += std::abs(picture[(size_t)W * (y + b) + x + a] - photo(a, b)) <= AS_TAKEN;
        if (all && (float)same / all > best.same) best = {x, y, (float)same / all};
    }
    return best;
}

/** Returns the unchanged part of the photo in percent, 0 if it is not there */
int add(uint8_t *picture, int W, int H, const uint8_t *before, const uint8_t *after, int pw, int ph, int turned) {
    bool side = turned % 180;
    int w = side ? ph : pw, h = side ? pw : ph;
    if (w > W || h > H) return 0;
    // Where a pixel of the turned photo is in the photo as taken
    ptrdiff_t first = turned == 90 ? (ptrdiff_t)(ph - 1) * pw : turned == 180 ? (ptrdiff_t)pw * ph - 1 : turned == 270 ? pw - 1 : 0;
    ptrdiff_t right = turned == 90 ? -pw : turned == 180 ? -1 : turned == 270 ? pw : 1, down = turned == 90 ? 1 : turned == 180 ? -pw : turned == 270 ? -1 : pw;
    Found at = find(picture, W, H, w, h, [&](int x, int y) { return before[first + x * right + y * down]; });
    if (at.same < FOUND) return 0;
    rows(h, [&](int from, int to) {
        for (int y = from; y < to; y++) {
            uint8_t *p = picture + (size_t)W * (at.y + y) + at.x;
            ptrdiff_t i = first + y * down;
            for (int x = 0; x < w; x++, i += right) {
                int other = std::abs(p[x] - before[i]);         // text on the photo stays as it is
                if (other < OTHER) p[x] = (uint8_t)std::clamp(p[x] + (after[i] - before[i]) * std::min(OTHER - other, OTHER - AS_TAKEN) / (OTHER - AS_TAKEN), 0, 255);
            }
        }
    });
    return std::max(1, (int)(at.same * 100));
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL Java_com_xpeng_camera_Zoom_add(JNIEnv *env, jclass, jbyteArray picture, jint w, jint h, jbyteArray before, jbyteArray after,
                                                                 jint pw, jint ph, jint turned) {
    if (env->GetArrayLength(picture) < w * h || env->GetArrayLength(before) < pw * ph || env->GetArrayLength(after) < pw * ph) return 0;
    jbyte *p = env->GetByteArrayElements(picture, nullptr), *b = env->GetByteArrayElements(before, nullptr), *a = env->GetByteArrayElements(after, nullptr);
    int same = p && b && a ? add((uint8_t *)p, w, h, (const uint8_t *)b, (const uint8_t *)a, pw, ph, turned) : 0;
    if (a) env->ReleaseByteArrayElements(after, a, JNI_ABORT);
    if (b) env->ReleaseByteArrayElements(before, b, JNI_ABORT);
    if (p) env->ReleaseByteArrayElements(picture, p, same > 0 ? 0 : JNI_ABORT);
    return same;
}

extern "C" JNIEXPORT jint JNICALL Java_com_xpeng_camera_Zoom_sharpen(JNIEnv *env, jclass, jbyteArray nv21, jint w, jint h, jfloat factor) {
    Dl_info me;
    if (!dladdr((void *)&Java_com_xpeng_camera_Zoom_sharpen, &me) || env->GetArrayLength(nv21) < w * h / 2 * 3) return -1;
    std::string dir = me.dli_fname;
    dir = dir.substr(0, dir.rfind('/')) + "/npu";
    jbyte *p = env->GetByteArrayElements(nv21, nullptr);
    if (!p) return -1;
    int tiles = -1;
    try {
        tiles = sharpen((uint8_t *)p, w, h, factor, dir);
    } catch (const std::exception &e) {
        __android_log_print(ANDROID_LOG_WARN, "XpengCamera", "zoom: %s", e.what());
    }
    env->ReleaseByteArrayElements(nv21, p, tiles > 0 ? 0 : JNI_ABORT);
    return tiles;
}
