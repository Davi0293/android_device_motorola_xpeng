// libxpnn: the native side of org.xpeng.parts' NPU service (nn/NnProvider.kt, process :nn).
//
// ONNX Runtime with the QNN execution provider loads a precompiled QNN context (an EPContext model plus its _qnn.bin,
// for the Hexagon V68 HTP: Depth-Anything-V2 w8a16, NAFNet-SIDD w8a16) and runs it on the cDSP, in an unsigned
// protection domain. ONNX
// Runtime, the QNN runtime and our FastRPC library sit next to this library in /system_ext/priv-app/XpengParts/lib/
// arm64 ROM-side NPU helper.
//
// run: an RGBA8888 image of any size, resampled to the model input (separable tent filter: bilinear when enlarging,
// antialiased when shrinking; the aspect ratio is not kept), scaled to 0..1 and quantised with the model's input
// scale/zero point; the dequantised output (one plane, float32, row major) goes to the caller's buffer.
// tiles: image-to-image models (RGB in, RGB out of the same size): an RGBA8888 image of any size runs through the
// model in overlapping tiles, blended with feathered seams, into an RGBA8888 image of the same size.
// Not thread safe: the Kotlin side serialises the calls.
#include <android/log.h>
#include <jni.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char* kTag = "xpnn";

double nowUs() {
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Separable resampling taps for one axis: output sample i reads src[start[i] .. start[i] + count[i]) with weights
// w[i * stride ...]. Tent filter of radius max(1, src/dst) source pixels around the aligned sample centre.
struct Taps {
    std::vector<int> start, count;
    std::vector<float> w;
    int stride = 0;
};

Taps makeTaps(int src, int dst) {
    Taps t;
    const double scale = double(src) / dst, r = std::max(1.0, scale);
    t.stride = 2 * int(std::ceil(r)) + 1;
    t.start.resize(dst);
    t.count.resize(dst);
    t.w.assign(size_t(dst) * t.stride, 0.f);
    for (int i = 0; i < dst; i++) {
        const double c = (i + 0.5) * scale - 0.5;
        const int a = std::max(int(std::floor(c - r)) + 1, 0), b = std::min(int(std::ceil(c + r)) - 1, src - 1);
        double sum = 0;
        for (int x = a; x <= b; x++) sum += 1 - std::abs(x - c) / r;
        t.start[i] = a;
        t.count[i] = std::max(b - a + 1, 0);
        for (int x = a; x <= b; x++) t.w[size_t(i) * t.stride + (x - a)] = float((1 - std::abs(x - c) / r) / sum);
    }
    return t;
}

size_t elementSize(ONNXTensorElementDataType t) {
    return t == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ? 4
           : t == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16 ? 2
           : t == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8 ? 1
           : 0;
}

struct Net {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, kTag};
    std::unique_ptr<Ort::Session> session;
    std::string inName, outName, outName2;
    std::vector<int64_t> inShape, outShape, outShape2;  // NCHW, N = 1
    ONNXTensorElementDataType inType = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED, outType = inType, outType2 = inType;
    int inC = 3, inW = 0, inH = 0, outW = 0, outH = 0, outC = 1;  // outC 3: image-to-image, 5: VFI flow+mask
    double inScale = 1, inZp = 0, outScale = 1, outZp = 0;
    std::vector<uint8_t> inBuf, outBuf;  // input/output tensors (uint8, uint16, or float32)
    std::vector<float> rows;             // horizontal pass: srcH x inW x 3
};

void throwJava(JNIEnv* env, const std::string& msg) {
    __android_log_print(ANDROID_LOG_ERROR, kTag, "%s", msg.c_str());
    env->ThrowNew(env->FindClass("java/lang/RuntimeException"), msg.c_str());
}

std::string str(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string r = c ? c : "";
    if (c) env->ReleaseStringUTFChars(s, c);
    return r;
}

template <typename Q>
void quantiseDirect(const Net& n, const uint8_t* src, int stride, Q* q, double qmax) {
    // model-sized input (the caller resized it, e.g. on the GPU): no resampling, a lookup table per channel value
    double lut[256];
    for (int v = 0; v < 256; v++) lut[v] = std::clamp(std::nearbyint(v / 255.0 / n.inScale + n.inZp), 0.0, qmax);
    const size_t plane = size_t(n.inW) * n.inH;
    for (int y = 0; y < n.inH; y++) {
        const uint8_t* p = src + size_t(y) * stride;
        for (int x = 0; x < n.inW; x++, p += 4)
            for (int c = 0; c < 3; c++) q[size_t(c) * plane + size_t(y) * n.inW + x] = Q(lut[p[c]]);
    }
}

// RGBA8888 (w x h, stride bytes) -> the model input, quantised
void preprocess(Net& n, const uint8_t* src, int w, int h, int stride) {
    if (w == n.inW && h == n.inH) {
        if (n.inType == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16)
            quantiseDirect(n, src, stride, reinterpret_cast<uint16_t*>(n.inBuf.data()), 65535);
        else
            quantiseDirect(n, src, stride, n.inBuf.data(), 255);
        return;
    }
    const Taps tx = makeTaps(w, n.inW), ty = makeTaps(h, n.inH);
    n.rows.resize(size_t(h) * n.inW * 3);
    for (int y = 0; y < h; y++) {
        const uint8_t* row = src + size_t(y) * stride;
        float* o = &n.rows[size_t(y) * n.inW * 3];
        for (int i = 0; i < n.inW; i++) {
            const float* wt = &tx.w[size_t(i) * tx.stride];
            const uint8_t* p = row + size_t(tx.start[i]) * 4;
            float r = 0, g = 0, b = 0;
            for (int k = 0; k < tx.count[i]; k++, p += 4) {
                r += wt[k] * p[0];
                g += wt[k] * p[1];
                b += wt[k] * p[2];
            }
            o[i * 3] = r;
            o[i * 3 + 1] = g;
            o[i * 3 + 2] = b;
        }
    }
    const size_t plane = size_t(n.inW) * n.inH;
    const double qmax = n.inType == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16 ? 65535 : 255;
    uint16_t* q16 = reinterpret_cast<uint16_t*>(n.inBuf.data());
    uint8_t* q8 = n.inBuf.data();
    for (int j = 0; j < n.inH; j++) {
        const float* wt = &ty.w[size_t(j) * ty.stride];
        for (int i = 0; i < n.inW; i++) {
            float acc[3] = {0, 0, 0};
            for (int k = 0; k < ty.count[j]; k++) {
                const float* p = &n.rows[(size_t(ty.start[j] + k) * n.inW + i) * 3];
                acc[0] += wt[k] * p[0];
                acc[1] += wt[k] * p[1];
                acc[2] += wt[k] * p[2];
            }
            for (int c = 0; c < 3; c++) {
                const double v = std::clamp(std::nearbyint(acc[c] / 255.0 / n.inScale + n.inZp), 0.0, qmax);
                const size_t at = size_t(c) * plane + size_t(j) * n.inW + i;
                if (qmax > 255) q16[at] = uint16_t(v); else q8[at] = uint8_t(v);
            }
        }
    }
}

}  // namespace

extern "C" {

// open(model, libDir, adspPath, perfMode, inScale, inZp, outScale, outZp): the session (a Net*), or throws
JNIEXPORT jlong JNICALL Java_org_xpeng_parts_nn_XpNn_open(JNIEnv* env, jclass, jstring jmodel, jstring jlibDir,
                                                         jstring jadsp, jstring jperf, jfloat inScale, jint inZp,
                                                         jfloat outScale, jint outZp) {
    const std::string model = str(env, jmodel), libDir = str(env, jlibDir), adsp = str(env, jadsp), perf = str(env, jperf);
    try {
        // the DSP loader's search path (FastRPC file listener): our skel first, then the unsigned PD shell and the
        // DSP C++ runtime in /vendor/dsp/cdsp. Not /vendor/lib/rfsa/adsp: it holds the vendor's QNN 1.9 skel.
        setenv("ADSP_LIBRARY_PATH", adsp.c_str(), 1);
        auto n = std::make_unique<Net>();
        Ort::SessionOptions so;
        so.SetIntraOpNumThreads(1);
        so.AddConfigEntry("session.intra_op.allow_spinning", "0");
        so.AddConfigEntry("session.disable_cpu_ep_fallback", "1");  // all of it on the NPU, or fail
        std::unordered_map<std::string, std::string> qnn = {
            {"backend_path", libDir + "/libQnnHtp.so"},
            {"htp_performance_mode", perf},
        };
        so.AppendExecutionProvider("QNN", qnn);
        const double t0 = nowUs();
        n->session = std::make_unique<Ort::Session>(n->env, model.c_str(), so);
        Ort::AllocatorWithDefaultOptions alloc;
        const size_t nIn = n->session->GetInputCount();
        const size_t nOut = n->session->GetOutputCount();
        if (nIn != 1 || (nOut != 1 && nOut != 2))
            throw std::runtime_error("model must have one input and one or two outputs");
        n->inName = n->session->GetInputNameAllocated(0, alloc).get();
        n->outName = n->session->GetOutputNameAllocated(0, alloc).get();
        // the shape infos point into their TypeInfo: keep those alive while reading
        Ort::TypeInfo inTi = n->session->GetInputTypeInfo(0), outTi = n->session->GetOutputTypeInfo(0);
        auto inInfo = inTi.GetTensorTypeAndShapeInfo(), outInfo = outTi.GetTensorTypeAndShapeInfo();
        n->inShape = inInfo.GetShape();
        n->outShape = outInfo.GetShape();
        n->inType = inInfo.GetElementType();
        n->outType = outInfo.GetElementType();
        if (n->inShape.size() != 4 || n->inShape[0] != 1 || (n->inShape[1] != 3 && n->inShape[1] != 6))
            throw std::runtime_error("input must be [1,3,H,W] or [1,6,H,W]");
        if (n->outShape.size() < 2) throw std::runtime_error("output must be at least 2-D");
        if (!elementSize(n->inType) || !elementSize(n->outType))
            throw std::runtime_error("unsupported input or output element type");
        n->inC = int(n->inShape[1]);
        n->inH = int(n->inShape[2]);
        n->inW = int(n->inShape[3]);
        n->outH = int(n->outShape[n->outShape.size() - 2]);
        n->outW = int(n->outShape.back());
        size_t outCount = 1;
        for (int64_t d : n->outShape) outCount *= size_t(d);
        if (nOut == 2) {
            n->outName2 = n->session->GetOutputNameAllocated(1, alloc).get();
            Ort::TypeInfo outTi2 = n->session->GetOutputTypeInfo(1);
            auto outInfo2 = outTi2.GetTensorTypeAndShapeInfo();
            n->outShape2 = outInfo2.GetShape();
            n->outType2 = outInfo2.GetElementType();
            if (n->inC != 6 || n->inType != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                n->outType != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || n->outType2 != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                n->outShape.size() != 4 || n->outShape[1] != 4 || n->outShape2.size() != 4 || n->outShape2[1] != 1 ||
                n->outShape2[2] != n->outH || n->outShape2[3] != n->outW) {
                throw std::runtime_error("two-output model must be VFI float32 [1,6,H,W] -> [1,4,H,W] + [1,1,H,W]");
            }
            n->outC = 5;
        } else if (outCount == size_t(3) * n->outW * n->outH && n->outShape.size() == 4 && n->outShape[1] == 3) {
            if (n->outW != n->inW || n->outH != n->inH) throw std::runtime_error("an RGB output must match the input size");
            n->outC = 3;
        } else if (outCount != size_t(n->outW) * n->outH) {
            throw std::runtime_error("output must be one H x W plane or [1,3,H,W]");
        }
        n->inScale = inScale;
        n->inZp = inZp;
        n->outScale = outScale;
        n->outZp = outZp;
        n->inBuf.resize(size_t(n->inC) * n->inW * n->inH * elementSize(n->inType));
        if (nOut == 1) n->outBuf.resize(outCount * elementSize(n->outType));
        __android_log_print(ANDROID_LOG_INFO, kTag, "loaded %s: %dx%d -> %dx%dx%d in %.0f ms", model.c_str(), n->inW,
                            n->inH, n->outW, n->outH, n->outC, (nowUs() - t0) / 1000);
        return reinterpret_cast<jlong>(n.release());
    } catch (const std::exception& e) {
        throwJava(env, std::string("open ") + model + ": " + e.what());
        return 0;
    }
}

// shape(net): [input width, input height, output width, output height, output channels]
JNIEXPORT jintArray JNICALL Java_org_xpeng_parts_nn_XpNn_shape(JNIEnv* env, jclass, jlong h) {
    const Net& n = *reinterpret_cast<Net*>(h);
    const jint v[5] = {n.inW, n.inH, n.outW, n.outH, n.outC};
    jintArray a = env->NewIntArray(5);
    env->SetIntArrayRegion(a, 0, 5, v);
    return a;
}

// run(net, rgba, width, height, stride, out): out = float32 outW x outH. Returns
// [preprocess us, run us, postprocess us, output min, output max], or throws.
JNIEXPORT jfloatArray JNICALL Java_org_xpeng_parts_nn_XpNn_run(JNIEnv* env, jclass, jlong h, jobject jrgba, jint w,
                                                              jint ht, jint stride, jobject jout) {
    Net& n = *reinterpret_cast<Net*>(h);
    if (n.outC != 1) {
        throwJava(env, "run: an image-to-image model (use tiles)");
        return nullptr;
    }
    const auto* rgba = static_cast<const uint8_t*>(env->GetDirectBufferAddress(jrgba));
    auto* out = static_cast<float*>(env->GetDirectBufferAddress(jout));
    const jlong rgbaCap = env->GetDirectBufferCapacity(jrgba), outCap = env->GetDirectBufferCapacity(jout);
    if (!rgba || !out) {
        throwJava(env, "run: direct buffers expected");
        return nullptr;
    }
    if (w < 1 || ht < 1 || stride < w * 4 || rgbaCap < jlong(stride) * (ht - 1) + jlong(w) * 4 ||
        outCap < jlong(n.outW) * n.outH * 4) {
        throwJava(env, "run: buffer sizes do not match the image / output");
        return nullptr;
    }
    try {
        const double t0 = nowUs();
        preprocess(n, rgba, w, ht, stride);
        const double t1 = nowUs();
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value in = Ort::Value::CreateTensor(mem, n.inBuf.data(), n.inBuf.size(), n.inShape.data(),
                                                 n.inShape.size(), n.inType);
        Ort::Value o = Ort::Value::CreateTensor(mem, n.outBuf.data(), n.outBuf.size(), n.outShape.data(),
                                                n.outShape.size(), n.outType);
        const char* inNames[] = {n.inName.c_str()};
        const char* outNames[] = {n.outName.c_str()};
        n.session->Run(Ort::RunOptions{nullptr}, inNames, &in, 1, outNames, &o, 1);
        const double t2 = nowUs();
        const size_t count = size_t(n.outW) * n.outH;
        float mn = INFINITY, mx = -INFINITY;
        for (size_t i = 0; i < count; i++) {
            const double q = n.outType == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16
                                 ? reinterpret_cast<const uint16_t*>(n.outBuf.data())[i]
                                 : n.outBuf[i];
            const float v = float((q - n.outZp) * n.outScale);
            out[i] = v;
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }
        const double t3 = nowUs();
        const jfloat r[5] = {float(t1 - t0), float(t2 - t1), float(t3 - t2), mn, mx};
        jfloatArray a = env->NewFloatArray(5);
        env->SetFloatArrayRegion(a, 0, 5, r);
        return a;
    } catch (const std::exception& e) {
        throwJava(env, std::string("run: ") + e.what());
        return nullptr;
    }
}

// tiles(net, rgba, width, height, stride, out, outStride, overlap): an image-to-image model over the whole image.
// Tiles of the model's size, [overlap] pixels shared between neighbours (weights ramp across it, so seams blend);
// an image smaller than a tile is mirrored out to the tile. out: RGBA8888, alpha 255. Returns
// [tiles, run us (the NPU), total us], or throws.
JNIEXPORT jfloatArray JNICALL Java_org_xpeng_parts_nn_XpNn_tiles(JNIEnv* env, jclass, jlong h, jobject jrgba, jint w,
                                                                jint ht, jint stride, jobject jout, jint outStride,
                                                                jint overlap) {
    Net& n = *reinterpret_cast<Net*>(h);
    const auto* src = static_cast<const uint8_t*>(env->GetDirectBufferAddress(jrgba));
    auto* dst = static_cast<uint8_t*>(env->GetDirectBufferAddress(jout));
    if (n.outC != 3) {
        throwJava(env, "tiles: not an image-to-image model");
        return nullptr;
    }
    if (!src || !dst) {
        throwJava(env, "tiles: direct buffers expected");
        return nullptr;
    }
    const int T = n.inW;
    if (w < 1 || ht < 1 || stride < w * 4 || outStride < w * 4 || n.inH != T || overlap < 0 || overlap >= T / 2 ||
        env->GetDirectBufferCapacity(jrgba) < jlong(stride) * (ht - 1) + jlong(w) * 4 ||
        env->GetDirectBufferCapacity(jout) < jlong(outStride) * (ht - 1) + jlong(w) * 4) {
        throwJava(env, "tiles: buffer sizes do not match the image (or the model's tiles are not square)");
        return nullptr;
    }
    try {
        const double t0 = nowUs();
        const bool q16 = n.inType == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16;
        const bool o16 = n.outType == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16;
        const double qmax = q16 ? 65535 : 255;
        uint16_t lut[256];
        for (int v = 0; v < 256; v++) lut[v] = uint16_t(std::clamp(std::nearbyint(v / 255.0 / n.inScale + n.inZp), 0.0, qmax));
        // weight of a tile's pixel along one axis: ramps over the overlap, never 0 (picture edges count fully)
        std::vector<float> ramp(static_cast<size_t>(T));
        for (int i = 0; i < T; i++)
            ramp[size_t(i)] = std::min(1.f, (float(std::min(i, T - 1 - i)) + 0.5f) / float(std::max(1, overlap)));
        std::vector<int> xs, ys;
        const int step = T - overlap;
        for (int x = 0;; x += step) {
            xs.push_back(std::min(x, std::max(0, w - T)));
            if (x + T >= w) break;
        }
        for (int y = 0;; y += step) {
            ys.push_back(std::min(y, std::max(0, ht - T)));
            if (y + T >= ht) break;
        }
        std::vector<float> acc(size_t(w) * ht * 3, 0.f), wsum(size_t(w) * ht, 0.f);
        const size_t plane = size_t(T) * T;
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const char* inNames[] = {n.inName.c_str()};
        const char* outNames[] = {n.outName.c_str()};
        double run = 0;
        for (int ty : ys) {
            for (int tx : xs) {
                for (int y = 0; y < T; y++) {
                    int sy = ty + y;
                    if (sy >= ht) sy = std::max(0, 2 * ht - 2 - sy);
                    const uint8_t* row = src + size_t(sy) * stride;
                    for (int x = 0; x < T; x++) {
                        int sx = tx + x;
                        if (sx >= w) sx = std::max(0, 2 * w - 2 - sx);
                        const uint8_t* p = row + size_t(sx) * 4;
                        for (int c = 0; c < 3; c++) {
                            const size_t at = size_t(c) * plane + size_t(y) * T + x;
                            if (q16) reinterpret_cast<uint16_t*>(n.inBuf.data())[at] = lut[p[c]];
                            else n.inBuf[at] = uint8_t(lut[p[c]]);
                        }
                    }
                }
                Ort::Value in = Ort::Value::CreateTensor(mem, n.inBuf.data(), n.inBuf.size(), n.inShape.data(),
                                                         n.inShape.size(), n.inType);
                Ort::Value o = Ort::Value::CreateTensor(mem, n.outBuf.data(), n.outBuf.size(), n.outShape.data(),
                                                        n.outShape.size(), n.outType);
                const double tr = nowUs();
                n.session->Run(Ort::RunOptions{nullptr}, inNames, &in, 1, outNames, &o, 1);
                run += nowUs() - tr;
                const float scale = float(n.outScale * 255.0), zp = float(n.outZp);
                for (int y = 0; y < T && ty + y < ht; y++) {
                    for (int x = 0; x < T && tx + x < w; x++) {
                        const float wt = ramp[size_t(y)] * ramp[size_t(x)];
                        const size_t d = size_t(ty + y) * w + tx + x;
                        for (int c = 0; c < 3; c++) {
                            const size_t at = size_t(c) * plane + size_t(y) * T + x;
                            const float q = o16 ? float(reinterpret_cast<const uint16_t*>(n.outBuf.data())[at]) : float(n.outBuf[at]);
                            acc[d * 3 + c] += wt * (q - zp) * scale;
                        }
                        wsum[d] += wt;
                    }
                }
            }
        }
        for (int y = 0; y < ht; y++) {
            uint8_t* o = dst + size_t(y) * outStride;
            for (int x = 0; x < w; x++, o += 4) {
                const size_t d = size_t(y) * w + x;
                for (int c = 0; c < 3; c++) o[c] = uint8_t(std::clamp(std::lround(acc[d * 3 + c] / wsum[d]), 0L, 255L));
                o[3] = 255;
            }
        }
        const jfloat r[3] = {float(xs.size() * ys.size()), float(run), float(nowUs() - t0)};
        jfloatArray a = env->NewFloatArray(3);
        env->SetFloatArrayRegion(a, 0, 3, r);
        return a;
    } catch (const std::exception& e) {
        throwJava(env, std::string("tiles: ") + e.what());
        return nullptr;
    }
}

// vfi(net, rgba0, rgba1, width, height, stride, out): bidirectional optical flow + mask for a frame pair.
// out receives 5 float32 planes of outW x outH (f0x, f0y, f1x, f1y, mask). Returns [pre us, run us, post us].
JNIEXPORT jfloatArray JNICALL Java_org_xpeng_parts_nn_XpNn_vfi(JNIEnv* env, jclass, jlong h, jobject jrgba0,
                                                               jobject jrgba1, jint w, jint ht, jint stride,
                                                               jobject jout) {
    Net& n = *reinterpret_cast<Net*>(h);
    if (n.inC != 6 || n.outC != 5 || n.inType != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        throwJava(env, "vfi: not a VFI flow+mask model");
        return nullptr;
    }
    const auto* src0 = static_cast<const uint8_t*>(env->GetDirectBufferAddress(jrgba0));
    const auto* src1 = static_cast<const uint8_t*>(env->GetDirectBufferAddress(jrgba1));
    auto* out = static_cast<float*>(env->GetDirectBufferAddress(jout));
    if (!src0 || !src1 || !out) {
        throwJava(env, "vfi: direct buffers expected");
        return nullptr;
    }
    const jlong needIn = jlong(stride) * (ht - 1) + jlong(w) * 4;
    const jlong needOut = jlong(5) * n.outW * n.outH * 4;
    if (w < 1 || ht < 1 || stride < w * 4 || env->GetDirectBufferCapacity(jrgba0) < needIn ||
        env->GetDirectBufferCapacity(jrgba1) < needIn || env->GetDirectBufferCapacity(jout) < needOut) {
        throwJava(env, "vfi: buffer sizes do not match");
        return nullptr;
    }
    try {
        const double t0 = nowUs();
        const size_t plane = size_t(n.inW) * n.inH;
        float* dst = reinterpret_cast<float*>(n.inBuf.data());
        float lut[256];
        for (int v = 0; v < 256; ++v) lut[v] = float(v) * (1.f / 255.f);
        auto packFrame = [&](const uint8_t* src, float* outBase) {
            if (w == n.inW && ht == n.inH) {
                float* r0 = outBase;
                float* g0 = outBase + plane;
                float* b0 = outBase + 2 * plane;
                for (int y = 0; y < n.inH; ++y) {
                    const uint8_t* p = src + size_t(y) * stride;
                    const size_t row = size_t(y) * n.inW;
                    for (int x = 0; x < n.inW; ++x, p += 4) {
                        r0[row + x] = lut[p[0]];
                        g0[row + x] = lut[p[1]];
                        b0[row + x] = lut[p[2]];
                    }
                }
            } else {
                const Taps tx = makeTaps(w, n.inW), ty = makeTaps(ht, n.inH);
                n.rows.resize(size_t(ht) * n.inW * 3);
                for (int y = 0; y < ht; ++y) {
                    const uint8_t* row = src + size_t(y) * stride;
                    float* o = &n.rows[size_t(y) * n.inW * 3];
                    for (int i = 0; i < n.inW; ++i) {
                        const float* wt = &tx.w[size_t(i) * tx.stride];
                        const uint8_t* p = row + size_t(tx.start[i]) * 4;
                        float r = 0, g = 0, b = 0;
                        for (int k = 0; k < tx.count[i]; ++k, p += 4) {
                            r += wt[k] * p[0];
                            g += wt[k] * p[1];
                            b += wt[k] * p[2];
                        }
                        o[i * 3] = r;
                        o[i * 3 + 1] = g;
                        o[i * 3 + 2] = b;
                    }
                }
                for (int j = 0; j < n.inH; ++j) {
                    const float* wt = &ty.w[size_t(j) * ty.stride];
                    for (int i = 0; i < n.inW; ++i) {
                        float acc[3] = {0, 0, 0};
                        for (int k = 0; k < ty.count[j]; ++k) {
                            const float* p = &n.rows[(size_t(ty.start[j] + k) * n.inW + i) * 3];
                            acc[0] += wt[k] * p[0];
                            acc[1] += wt[k] * p[1];
                            acc[2] += wt[k] * p[2];
                        }
                        for (int c = 0; c < 3; ++c)
                            outBase[size_t(c) * plane + size_t(j) * n.inW + i] = std::clamp(acc[c] * (1.f / 255.f), 0.f, 1.f);
                    }
                }
            }
        };
        packFrame(src0, dst);
        packFrame(src1, dst + 3 * plane);
        const double t1 = nowUs();
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value in = Ort::Value::CreateTensor<float>(mem, dst, size_t(6) * plane, n.inShape.data(), n.inShape.size());
        const size_t outPlane = size_t(n.outW) * n.outH;
        Ort::Value outs[2] = {
            Ort::Value::CreateTensor<float>(mem, out, 4 * outPlane, n.outShape.data(), n.outShape.size()),
            Ort::Value::CreateTensor<float>(mem, out + 4 * outPlane, outPlane, n.outShape2.data(), n.outShape2.size()),
        };
        const char* inNames[] = {n.inName.c_str()};
        const char* outNames[] = {n.outName.c_str(), n.outName2.c_str()};
        n.session->Run(Ort::RunOptions{nullptr}, inNames, &in, 1, outNames, outs, 2);
        const double t2 = nowUs();
        const jfloat r[3] = {float(t1 - t0), float(t2 - t1), 0.f};
        jfloatArray a = env->NewFloatArray(3);
        env->SetFloatArrayRegion(a, 0, 3, r);
        return a;
    } catch (const std::exception& e) {
        throwJava(env, std::string("vfi: ") + e.what());
        return nullptr;
    }
}

JNIEXPORT void JNICALL Java_org_xpeng_parts_nn_XpNn_close(JNIEnv*, jclass, jlong h) {
    delete reinterpret_cast<Net*>(h);
}

}  // extern "C"
