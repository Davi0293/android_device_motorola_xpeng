#include "interp.h"
#include "par.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

namespace xp {
namespace {

inline double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

constexpr int kBlock = 8;   // block size at every pyramid level
constexpr int kLevels = 3;  // 1/2, 1/4, 1/8

} // namespace

Interpolator::Interpolator(int width, int height, bool useGpu) : w_(width & ~1), h_(height & ~1) {
    prev_.resize(w_, h_);
    cur_.resize(w_, h_);
    bw_ = (w_ + 15) / 16;
    bh_ = (h_ + 15) / 16;
    if (useGpu) gpu_ = ClWarp::create(w_, h_, bw_, bh_);
}

void Interpolator::push(const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v, int uvRowStride,
                        int uvPixelStride, size_t yCap, size_t uCap, size_t vCap) {
    std::swap(prev_, cur_);
    std::swap(prevLv_, curLv_);
    // cur_'s planes were uploaded (asynchronously) into the next slot two pushes ago
    if (gpu_ && !gpu_->waitUpload(curSlot_ ^ 1)) gpu_.reset();
    // rows beyond what the buffers hold repeat the last complete one
    int lastY = -1;
    for (int r = 0; r < h_; ++r) {
        const size_t off = size_t(r) * yRowStride;
        uint8_t* dst = cur_.y.data() + size_t(r) * w_;
        if (off + size_t(w_) <= yCap) {
            std::memcpy(dst, y + off, w_);
            lastY = r;
        } else if (lastY >= 0) {
            std::memcpy(dst, cur_.y.data() + size_t(lastY) * w_, w_);
        }
    }
    const int cw = w_ / 2, ch = h_ / 2;
    const size_t span = size_t(cw - 1) * uvPixelStride + 1;
    for (int r = 0; r < ch; ++r) {
        const size_t off = size_t(r) * uvRowStride;
        uint8_t* du = cur_.u.data() + size_t(r) * cw;
        uint8_t* dv = cur_.v.data() + size_t(r) * cw;
        if (off + span <= uCap && off + span <= vCap) {
            const uint8_t* su = u + off;
            const uint8_t* sv = v + off;
            for (int x = 0; x < cw; ++x) {
                du[x] = su[x * uvPixelStride];
                dv[x] = sv[x * uvPixelStride];
            }
        } else if (r > 0) {
            std::memcpy(du, du - cw, cw);
            std::memcpy(dv, dv - cw, cw);
        }
    }
    std::swap(prevLvOk_, curLvOk_);
    curLvOk_ = false;
    // Defer CPU pyramid build until CPU block-matching flow actually runs (avoids wasted work for NPU / HFR).
    ++frames_;
    flowValid_ = false;
    motionReady_ = false;
    hasNeuralFlow_ = false;
    prepN_ = 0;
    curSlot_ ^= 1;
    prevGpuPyr_ = curGpuPyr_;
    curGpuPyr_ = false;
    if (gpu_) {
        const auto tu = std::chrono::steady_clock::now();
        const bool buildPyr = !neuralMode_;
        if (!gpu_->upload(curSlot_, cur_.y.data(), cur_.u.data(), cur_.v.data(), buildPyr)) gpu_.reset();
        else curGpuPyr_ = buildPyr;
        stats_.upload += msSince(tu);
    }
}

void Interpolator::buildLevels(const Yuv420& f, std::vector<Level>& out) const {
    out.resize(kLevels);
    const uint8_t* src = f.y.data();
    int sw = f.w, sh = f.h;
    for (int l = 0; l < kLevels; ++l) {
        Level& d = out[l];
        d.w = sw / 2;
        d.h = sh / 2;
        d.px.resize(size_t(d.w) * d.h);
        const uint8_t* s = (l == 0) ? src : out[l - 1].px.data();
        const int stride = (l == 0) ? f.w : out[l - 1].w;
        parallelFor(d.h, [&](int y) {
            const uint8_t* a = s + size_t(2 * y) * stride;
            const uint8_t* b = a + stride;
            for (int x = 0; x < d.w; ++x) d.px[size_t(y) * d.w + x] = uint8_t((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
        });
        sw = d.w;
        sh = d.h;
    }
}

// Block-matching flow from a to b, coarse to fine; one vector per 16x16 full-resolution block (8x8 at 1/2).
void Interpolator::flow(const std::vector<Level>& a, const std::vector<Level>& b, std::vector<Vec2>& out) const {
    struct IV {
        int x = 0, y = 0;
    };
    std::vector<IV> coarse, cur;
    int gw = 0, gh = 0;
    for (int l = kLevels - 1; l >= 0; --l) {
        const Level& A = a[l];
        const Level& B = b[l];
        const int nw = (A.w + kBlock - 1) / kBlock, nh = (A.h + kBlock - 1) / kBlock;
        cur.assign(size_t(nw) * nh, IV{});
        const int R = (l == kLevels - 1) ? 4 : 1;
        auto sad = [&](int bx, int by, int dx, int dy, int limit) {
            int s = 0;
            for (int j = 0; j < kBlock; ++j) {
                const int ya = std::min(by + j, A.h - 1), yb = std::clamp(by + j + dy, 0, B.h - 1);
                const uint8_t* ra = A.px.data() + size_t(ya) * A.w;
                const uint8_t* rb = B.px.data() + size_t(yb) * B.w;
                for (int i = 0; i < kBlock; ++i) {
                    const int xa = std::min(bx + i, A.w - 1), xb = std::clamp(bx + i + dx, 0, B.w - 1);
                    s += std::abs(int(ra[xa]) - int(rb[xb]));
                }
                if (s >= limit) return s;
            }
            return s;
        };
        parallelFor(nh, [&](int j) {
            for (int i = 0; i < nw; ++i) {
                const int bx = i * kBlock, by = j * kBlock;
                IV pred{};
                if (!coarse.empty()) {
                    const IV& c = coarse[size_t(std::min(j / 2, gh - 1)) * gw + std::min(i / 2, gw - 1)];
                    pred = IV{2 * c.x, 2 * c.y};
                }
                int best = sad(bx, by, pred.x, pred.y, 1 << 30);
                // texture-aware: flat blocks keep the prediction unless a candidate is clearly better
                int self = sad(bx, by, 1, 0, 1 << 30) + sad(bx, by, 0, 1, 1 << 30);
                const float frac = std::clamp(0.33f * float(best + 1) / float(self / 2 + 1), 0.05f, 0.33f);
                const int penalty = std::max(kBlock * kBlock / 4, int(float(best) * frac));
                IV bv = pred;
                int score = best;
                for (int dy = -R; dy <= R; ++dy)
                    for (int dx = -R; dx <= R; ++dx) {
                        if (!dx && !dy) continue;
                        const int pen = penalty * std::max(std::abs(dx), std::abs(dy));
                        int s = sad(bx, by, pred.x + dx, pred.y + dy, score - pen);
                        if (s + pen < score) {
                            score = s + pen;
                            bv = IV{pred.x + dx, pred.y + dy};
                        }
                    }
                cur[size_t(j) * nw + i] = bv;
            }
        });
        coarse.swap(cur);
        gw = nw;
        gh = nh;
    }
    // 3x3 median per component, to full-resolution pixels (level 0 is 1/2)
    out.assign(size_t(bw_) * bh_, Vec2{});
    for (int j = 0; j < bh_; ++j)
        for (int i = 0; i < bw_; ++i) {
            int xs[9], ys[9], n = 0;
            for (int dj = -1; dj <= 1; ++dj)
                for (int di = -1; di <= 1; ++di) {
                    const int ii = std::clamp(i + di, 0, gw - 1), jj = std::clamp(j + dj, 0, gh - 1);
                    xs[n] = coarse[size_t(jj) * gw + ii].x;
                    ys[n++] = coarse[size_t(jj) * gw + ii].y;
                }
            std::nth_element(xs, xs + 4, xs + 9);
            std::nth_element(ys, ys + 4, ys + 9);
            out[size_t(j) * bw_ + i] = Vec2{2.f * float(xs[4]), 2.f * float(ys[4])};
        }
}

Interpolator::Vec2 Interpolator::flowAt(const std::vector<Vec2>& f, float x, float y) const {
    // bilinear between block centres
    const float fx = std::clamp(x / 16.f - 0.5f, 0.f, float(bw_ - 1)), fy = std::clamp(y / 16.f - 0.5f, 0.f, float(bh_ - 1));
    const int x0 = int(fx), y0 = int(fy), x1 = std::min(x0 + 1, bw_ - 1), y1 = std::min(y0 + 1, bh_ - 1);
    const float tx = fx - float(x0), ty = fy - float(y0);
    const Vec2 a = f[size_t(y0) * bw_ + x0], b = f[size_t(y0) * bw_ + x1], c = f[size_t(y1) * bw_ + x0],
               d = f[size_t(y1) * bw_ + x1];
    return Vec2{(1 - ty) * ((1 - tx) * a.x + tx * b.x) + ty * ((1 - tx) * c.x + tx * d.x),
                (1 - ty) * ((1 - tx) * a.y + tx * b.y) + ty * ((1 - tx) * c.y + tx * d.y)};
}

// Motion through each 2x2 block of the in-between frame: the average of the forward flow and the negated
// backward flow; where the two disagree by more than 2 px the area is occluded in one of the frames.
void Interpolator::prepareMotion() {
    const int hw = w_ / 2, hh = h_ / 2;
    mx_.resize(size_t(hw) * hh);
    my_.resize(size_t(hw) * hh);
    occ_.resize(size_t(hw) * hh);
    parallelFor(hh, [&](int y) {
        for (int x = 0; x < hw; ++x) {
            const Vec2 f = flowAt(fwd_, float(2 * x + 1), float(2 * y + 1)), b = flowAt(bwd_, float(2 * x + 1), float(2 * y + 1));
            const size_t i = size_t(y) * hw + x;
            mx_[i] = int16_t(std::lround(0.5f * (f.x - b.x) * 16.f));
            my_[i] = int16_t(std::lround(0.5f * (f.y - b.y) * 16.f));
            const float ex = f.x + b.x, ey = f.y + b.y;
            occ_[i] = ex * ex + ey * ey > 4.f;
        }
    });
}

namespace {
// bilinear sample at (x, y) in 1/16 px units, fixed point
inline int sample16(const uint8_t* p, int w, int h, int x16, int y16) {
    x16 = std::clamp(x16, 0, (w - 1) * 16);
    y16 = std::clamp(y16, 0, (h - 1) * 16);
    const int x0 = x16 >> 4, y0 = y16 >> 4, fx = x16 & 15, fy = y16 & 15;
    const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    const uint8_t* r0 = p + size_t(y0) * w;
    const uint8_t* r1 = p + size_t(y1) * w;
    const int top = r0[x0] * (16 - fx) + r0[x1] * fx, bot = r1[x0] * (16 - fx) + r1[x1] * fx;
    return (top * (16 - fy) + bot * fy + 128) >> 8;
}
} // namespace

void Interpolator::interpolate(float t, uint8_t* yOut, int yOutStride, uint8_t* uOut, uint8_t* vOut, int uvOutStride,
                               int uvOutPixelStride) {
    if (!ready()) return;
    const int ta = int(std::lround(t * 256.f));
    if (hasNeuralFlow_) {
        if (gpu_) {
            const auto tw = std::chrono::steady_clock::now();
            int buf = -1;
            for (int k = 0; k < prepN_; ++k)
                if (prepTa_[k] == ta) buf = k;
            if (buf < 0) {
                buf = ClWarp::kOutputs - 1;
                if (!gpu_->enqueueNeuralWarp(curSlot_ ^ 1, t, buf)) buf = -1;
            }
            const uint8_t *gy = nullptr, *gu = nullptr, *gv = nullptr;
            if (buf >= 0 && gpu_->map(buf, &gy, &gu, &gv)) {
                stats_.warp += msSince(tw);
                const auto tc = std::chrono::steady_clock::now();
                writeOut(gy, gu, gv, yOut, yOutStride, uOut, vOut, uvOutStride, uvOutPixelStride);
                gpu_->release();
                stats_.copy += msSince(tc);
                return;
            }
            gpu_.reset();
        }
        const auto tw = std::chrono::steady_clock::now();
        std::vector<float> fm6;
        filterNeuralFlow(neuralFlow_.data(), nfW_, nfH_, w_, h_, fm6);
        warpNeuralDirect(prev_, cur_, fm6.data(), nfW_, nfH_, t, yOut, yOutStride, uOut, vOut, uvOutStride,
                         uvOutPixelStride);
        stats_.warp += msSince(tw);
        return;
    }
    if (gpu_ && ensureGpuFlow()) {
        const auto tw = std::chrono::steady_clock::now();
        int buf = -1;
        for (int k = 0; k < prepN_; ++k)
            if (prepTa_[k] == ta) buf = k;
        if (buf < 0) {
            buf = ClWarp::kOutputs - 1; // not prepared: render now into the spare buffer
            if (!gpu_->enqueueWarp(curSlot_ ^ 1, ta, buf)) buf = -1;
        }
        const uint8_t *gy = nullptr, *gu = nullptr, *gv = nullptr;
        if (buf >= 0 && gpu_->map(buf, &gy, &gu, &gv)) {
            stats_.warp += msSince(tw);
            const auto tc = std::chrono::steady_clock::now();
            writeOut(gy, gu, gv, yOut, yOutStride, uOut, vOut, uvOutStride, uvOutPixelStride);
            gpu_->release();
            stats_.copy += msSince(tc);
            return;
        }
        gpu_.reset(); // the CPU takes over for good
        flowValid_ = false;
    }
    if (!flowValid_) {
        auto t0 = std::chrono::steady_clock::now();
        if (!prevLvOk_) buildLevels(prev_, prevLv_);
        if (!curLvOk_) buildLevels(cur_, curLv_);
        prevLvOk_ = curLvOk_ = true;
        stats_.levels += msSince(t0);
        t0 = std::chrono::steady_clock::now();
        flow(prevLv_, curLv_, fwd_);
        flow(curLv_, prevLv_, bwd_);
        stats_.flow += msSince(t0);
        flowValid_ = true;
        motionReady_ = false;
    }
    if (!motionReady_) {
        const auto t0 = std::chrono::steady_clock::now();
        prepareMotion();
        stats_.motion += msSince(t0);
        motionReady_ = true;
    }
    const auto tw = std::chrono::steady_clock::now();
    warpCpu(ta);
    stats_.warp += msSince(tw);
    const auto tc = std::chrono::steady_clock::now();
    writeOut(scratch_.y.data(), scratch_.u.data(), scratch_.v.data(), yOut, yOutStride, uOut, vOut, uvOutStride,
             uvOutPixelStride);
    stats_.copy += msSince(tc);
}

bool Interpolator::ensureGpuFlow() {
    if (flowValid_) return true;
    if (!prevGpuPyr_ || !curGpuPyr_) return false;
    const auto t0 = std::chrono::steady_clock::now();
    if (gpu_->flow(curSlot_ ^ 1))
        flowValid_ = true;
    else
        gpu_.reset();
    stats_.flow += msSince(t0);
    return flowValid_;
}

void Interpolator::prepare(const float* ts, int n) {
    if (!ready() || !gpu_) return;
    if (!hasNeuralFlow_ && !ensureGpuFlow()) return;
    gpu_->release();
    prepN_ = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 0; k < n && k < ClWarp::kOutputs - 1; ++k) {
        const int ta = int(std::lround(ts[k] * 256.f));
        const bool ok = hasNeuralFlow_ ? gpu_->enqueueNeuralWarp(curSlot_ ^ 1, ts[k], k)
                                       : gpu_->enqueueWarp(curSlot_ ^ 1, ta, k);
        if (!ok) {
            gpu_.reset();
            prepN_ = 0;
            return;
        }
        prepTa_[prepN_++] = ta;
    }
    stats_.warp += msSince(t0);
}

bool Interpolator::packRgba(int which, uint8_t* outRgba, int ow, int oh) const {
    if (!outRgba || ow <= 0 || oh <= 0) return false;
    if (which == 0 && frames_ < 2) return false;
    if (which != 0 && frames_ < 1) return false;
    const Yuv420& src = (which == 0) ? prev_ : cur_;
    const int sw = src.w, sh = src.h, cw = sw / 2, ch = sh / 2;
    const float sx = float(sw) / float(ow);
    const float sy = float(sh) / float(oh);
    parallelFor(oh, [&](int y) {
        uint8_t* dst = outRgba + size_t(y) * ow * 4;
        const int y0 = std::clamp(int((y + 0.25f) * sy), 0, sh - 1);
        const int y1 = std::clamp(int((y + 0.75f) * sy), 0, sh - 1);
        const int cy0 = std::min(y0 / 2, ch - 1);
        const int cy1 = std::min(y1 / 2, ch - 1);
        const uint8_t* ry0 = src.y.data() + size_t(y0) * sw;
        const uint8_t* ry1 = src.y.data() + size_t(y1) * sw;
        const uint8_t* ru0 = src.u.data() + size_t(cy0) * cw;
        const uint8_t* ru1 = src.u.data() + size_t(cy1) * cw;
        const uint8_t* rv0 = src.v.data() + size_t(cy0) * cw;
        const uint8_t* rv1 = src.v.data() + size_t(cy1) * cw;
        for (int x = 0; x < ow; ++x) {
            const int x0 = std::clamp(int((x + 0.25f) * sx), 0, sw - 1);
            const int x1 = std::clamp(int((x + 0.75f) * sx), 0, sw - 1);
            const int cx0 = std::min(x0 / 2, cw - 1);
            const int cx1 = std::min(x1 / 2, cw - 1);
            const float yv = 0.25f * float(ry0[x0] + ry0[x1] + ry1[x0] + ry1[x1]);
            const float uv = 0.25f * float(ru0[cx0] + ru0[cx1] + ru1[cx0] + ru1[cx1]);
            const float vv = 0.25f * float(rv0[cx0] + rv0[cx1] + rv1[cx0] + rv1[cx1]);
            // BT.709 limited-range YUV -> sRGB
            const float c = (yv - 16.f) * 1.164383f;
            const float d = uv - 128.f;
            const float e = vv - 128.f;
            const int r = int(std::lround(c + 1.792741f * e));
            const int g = int(std::lround(c - 0.213249f * d - 0.532909f * e));
            const int b = int(std::lround(c + 2.112402f * d));
            dst[x * 4 + 0] = uint8_t(std::clamp(r, 0, 255));
            dst[x * 4 + 1] = uint8_t(std::clamp(g, 0, 255));
            dst[x * 4 + 2] = uint8_t(std::clamp(b, 0, 255));
            dst[x * 4 + 3] = 255;
        }
    });
    return true;
}

bool Interpolator::setNeuralFlow(const float* flowMask, int fw, int fh) {
    if (!flowMask || fw <= 0 || fh <= 0) return false;
    const size_t count = size_t(5) * fw * fh;
    neuralFlow_.assign(flowMask, flowMask + count);
    nfW_ = fw;
    nfH_ = fh;
    hasNeuralFlow_ = true;
    prepN_ = 0;
    if (gpu_ && !gpu_->uploadNeuralFlow(flowMask, fw, fh)) gpu_.reset();
    return true;
}

void Interpolator::clearNeuralFlow() {
    hasNeuralFlow_ = false;
    prepN_ = 0;
}

bool Interpolator::warpNeuralCpu(float t) {
    if (!hasNeuralFlow_ || nfW_ <= 0 || nfH_ <= 0) return false;
    if (scratch_.w != w_) scratch_.resize(w_, h_);
    uint8_t* yOut = scratch_.y.data();
    uint8_t* uOut = scratch_.u.data();
    uint8_t* vOut = scratch_.v.data();
    const int hw = w_ / 2, hh = h_ / 2;
    const size_t plane = size_t(nfW_) * nfH_;
    const float* fm = neuralFlow_.data();
    const float sx = float(w_) / float(nfW_), sy = float(h_) / float(nfH_);
    const float s0 = 2.f * t, s1 = 2.f * (1.f - t);
    auto sampleF = [&](const float* p, float fx, float fy) {
        const int x0 = int(fx), y0 = int(fy);
        const int x1 = std::min(x0 + 1, nfW_ - 1), y1 = std::min(y0 + 1, nfH_ - 1);
        const float tx = fx - float(x0), ty = fy - float(y0);
        const float a = p[size_t(y0) * nfW_ + x0], b = p[size_t(y0) * nfW_ + x1];
        const float c = p[size_t(y1) * nfW_ + x0], d = p[size_t(y1) * nfW_ + x1];
        return (1.f - ty) * ((1.f - tx) * a + tx * b) + ty * ((1.f - tx) * c + tx * d);
    };
    parallelFor(hh, [&](int by) {
        const float fy = std::clamp(float(2 * by + 1) / sy - 0.5f, 0.f, float(nfH_ - 1));
        for (int bx = 0; bx < hw; ++bx) {
            const float fx = std::clamp(float(2 * bx + 1) / sx - 0.5f, 0.f, float(nfW_ - 1));
            const float f0x = sampleF(fm, fx, fy);
            const float f0y = sampleF(fm + plane, fx, fy);
            const float f1x = sampleF(fm + 2 * plane, fx, fy);
            const float f1y = sampleF(fm + 3 * plane, fx, fy);
            const float m = std::clamp(sampleF(fm + 4 * plane, fx, fy), 0.f, 1.f);
            const int dx0 = int(std::lround(s0 * f0x * sx * 16.f));
            const int dy0 = int(std::lround(s0 * f0y * sy * 16.f));
            const int dx1 = int(std::lround(s1 * f1x * sx * 16.f));
            const int dy1 = int(std::lround(s1 * f1y * sy * 16.f));
            const float num = (1.f - t) * m;
            const int w0 = int(std::lround(std::clamp(num / (num + t * (1.f - m) + 1e-5f), 0.f, 1.f) * 256.f));
            const int w1 = 256 - w0;
            for (int j = 0; j < 2; ++j)
                for (int i = 0; i < 2; ++i) {
                    const int x = 2 * bx + i, y = 2 * by + j;
                    const int a = sample16(prev_.y.data(), w_, h_, x * 16 + dx0, y * 16 + dy0);
                    const int c = sample16(cur_.y.data(), w_, h_, x * 16 + dx1, y * 16 + dy1);
                    yOut[size_t(y) * w_ + x] = uint8_t((a * w0 + c * w1 + 128) >> 8);
                }
            const int cdx0 = dx0 / 2, cdy0 = dy0 / 2, cdx1 = dx1 / 2, cdy1 = dy1 / 2;
            const int au = sample16(prev_.u.data(), hw, hh, bx * 16 + cdx0, by * 16 + cdy0);
            const int cu = sample16(cur_.u.data(), hw, hh, bx * 16 + cdx1, by * 16 + cdy1);
            const int av = sample16(prev_.v.data(), hw, hh, bx * 16 + cdx0, by * 16 + cdy0);
            const int cv = sample16(cur_.v.data(), hw, hh, bx * 16 + cdx1, by * 16 + cdy1);
            uOut[size_t(by) * hw + bx] = uint8_t((au * w0 + cu * w1 + 128) >> 8);
            vOut[size_t(by) * hw + bx] = uint8_t((av * w0 + cv * w1 + 128) >> 8);
        }
    });
    return true;
}

// CPU warp into scratch_ (planar).
bool Interpolator::warpCpu(int ta) {
    if (scratch_.w != w_) scratch_.resize(w_, h_);
    uint8_t* y = scratch_.y.data();
    uint8_t* u = scratch_.u.data();
    uint8_t* v = scratch_.v.data();
    const int yRowStride = w_, uvRowStride = w_ / 2, uvPixelStride = 1;
    const int hw = w_ / 2, hh = h_ / 2;
    const int tb = 256 - ta; // weights: ta for cur, tb for prev
    const bool nearPrev = ta < 128;
    parallelFor(h_, [&](int yy) {
        uint8_t* row = y + size_t(yy) * yRowStride;
        const size_t mrow = size_t(std::min(yy / 2, hh - 1)) * hw;
        for (int xx = 0; xx < w_; ++xx) {
            const size_t mi = mrow + std::min(xx / 2, hw - 1);
            const int mx = mx_[mi], my = my_[mi];
            const int ax = xx * 16 - (ta * mx >> 8), ay = yy * 16 - (ta * my >> 8);
            const int cx = xx * 16 + (tb * mx >> 8), cy = yy * 16 + (tb * my >> 8);
            if (occ_[mi]) {
                row[xx] = uint8_t(nearPrev ? sample16(prev_.y.data(), w_, h_, ax, ay) : sample16(cur_.y.data(), w_, h_, cx, cy));
            } else {
                const int a = sample16(prev_.y.data(), w_, h_, ax, ay), c = sample16(cur_.y.data(), w_, h_, cx, cy);
                row[xx] = uint8_t((a * tb + c * ta + 128) >> 8);
            }
        }
    });
    const int cw = w_ / 2, ch = h_ / 2;
    parallelFor(ch, [&](int yy) {
        uint8_t* ru = u + size_t(yy) * uvRowStride;
        uint8_t* rv = v + size_t(yy) * uvRowStride;
        for (int xx = 0; xx < cw; ++xx) {
            const size_t mi = size_t(std::min(yy, hh - 1)) * hw + std::min(xx, hw - 1);
            // chroma is half resolution: half the motion
            const int mx = mx_[mi] / 2, my = my_[mi] / 2;
            const int ax = xx * 16 - (ta * mx >> 8), ay = yy * 16 - (ta * my >> 8);
            const int cx = xx * 16 + (tb * mx >> 8), cy = yy * 16 + (tb * my >> 8);
            int ou, ov;
            if (occ_[mi]) {
                ou = nearPrev ? sample16(prev_.u.data(), cw, ch, ax, ay) : sample16(cur_.u.data(), cw, ch, cx, cy);
                ov = nearPrev ? sample16(prev_.v.data(), cw, ch, ax, ay) : sample16(cur_.v.data(), cw, ch, cx, cy);
            } else {
                ou = (sample16(prev_.u.data(), cw, ch, ax, ay) * tb + sample16(cur_.u.data(), cw, ch, cx, cy) * ta + 128) >> 8;
                ov = (sample16(prev_.v.data(), cw, ch, ax, ay) * tb + sample16(cur_.v.data(), cw, ch, cx, cy) * ta + 128) >> 8;
            }
            ru[xx * uvPixelStride] = uint8_t(ou);
            rv[xx * uvPixelStride] = uint8_t(ov);
        }
    });
    return true;
}

// Sequential copy to the encoder's buffer: whole luma rows, and for interleaved chroma (NV12/NV21) both planes in
// one pass, so write-combined memory sees streaming writes.
void Interpolator::writeOut(const uint8_t* sy, const uint8_t* su, const uint8_t* sv, uint8_t* y, int yRowStride, uint8_t* u,
                            uint8_t* v, int uvRowStride, int uvPixelStride) const {
    parallelFor((h_ + 15) / 16, [&](int blk) {
        for (int r = blk * 16; r < std::min(h_, blk * 16 + 16); ++r)
            std::memcpy(y + size_t(r) * yRowStride, sy + size_t(r) * w_, w_);
    });
    const int cw = w_ / 2, ch = h_ / 2;
    const bool nv12 = uvPixelStride == 2 && v == u + 1, nv21 = uvPixelStride == 2 && u == v + 1;
    parallelFor((ch + 7) / 8, [&](int blk) {
        for (int r = blk * 8; r < std::min(ch, blk * 8 + 8); ++r) {
            const uint8_t* ru = su + size_t(r) * cw;
            const uint8_t* rv = sv + size_t(r) * cw;
            if ((nv12 || nv21) && 2 * cw <= 4096) {
                uint8_t* d = (nv12 ? u : v) + size_t(r) * uvRowStride;
                const uint8_t* first = nv12 ? ru : rv;
                const uint8_t* second = nv12 ? rv : ru;
                uint8_t row[4096];
                for (int x = 0; x < cw; ++x) {
                    row[2 * x] = first[x];
                    row[2 * x + 1] = second[x];
                }
                std::memcpy(d, row, size_t(2 * cw));
            } else {
                uint8_t* du = u + size_t(r) * uvRowStride;
                uint8_t* dv = v + size_t(r) * uvRowStride;
                for (int x = 0; x < cw; ++x) {
                    du[x * uvPixelStride] = ru[x];
                    dv[x * uvPixelStride] = rv[x];
                }
            }
        }
    });
}

void Interpolator::current(uint8_t* y, int yRowStride, uint8_t* u, uint8_t* v, int uvRowStride,
                           int uvPixelStride) const {
    writeOut(cur_.y.data(), cur_.u.data(), cur_.v.data(), y, yRowStride, u, v, uvRowStride, uvPixelStride);
}

void Interpolator::copyFromImage(Yuv420& dst, const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v,
                                 int uvRowStride, int uvPixelStride, size_t yCap, size_t uCap, size_t vCap) {
    const int w = dst.w, h = dst.h, cw = w / 2, ch = h / 2;
    parallelFor((h + 15) / 16, [&](int blk) {
        for (int r = blk * 16; r < std::min(h, blk * 16 + 16); ++r) {
            const size_t off = size_t(r) * yRowStride;
            uint8_t* d = dst.y.data() + size_t(r) * w;
            if (off + size_t(w) <= yCap) std::memcpy(d, y + off, w);
        }
    });
    const size_t span = size_t(cw - 1) * uvPixelStride + 1;
    parallelFor((ch + 7) / 8, [&](int blk) {
        for (int r = blk * 8; r < std::min(ch, blk * 8 + 8); ++r) {
            const size_t off = size_t(r) * uvRowStride;
            uint8_t* du = dst.u.data() + size_t(r) * cw;
            uint8_t* dv = dst.v.data() + size_t(r) * cw;
            if (off + span <= uCap && off + span <= vCap) {
                const uint8_t* su = u + off;
                const uint8_t* sv = v + off;
                if (uvPixelStride == 2 && sv == su + 1) {
                    for (int x = 0; x < cw; ++x) {
                        du[x] = su[2 * x];
                        dv[x] = su[2 * x + 1];
                    }
                } else if (uvPixelStride == 2 && su == sv + 1) {
                    for (int x = 0; x < cw; ++x) {
                        dv[x] = sv[2 * x];
                        du[x] = sv[2 * x + 1];
                    }
                } else {
                    for (int x = 0; x < cw; ++x) {
                        du[x] = su[x * uvPixelStride];
                        dv[x] = sv[x * uvPixelStride];
                    }
                }
            }
        }
    });
}

void Interpolator::packRgbaFromYuv(const Yuv420& src, uint8_t* outRgba, int ow, int oh) {
    const int sw = src.w, sh = src.h, cw = sw / 2, ch = sh / 2;
    const float sx = float(sw) / float(ow);
    const float sy = float(sh) / float(oh);
    // Antialiased box-average downsample so fine textures (hair/fabric) do not alias before RIFE optical flow.
    parallelFor(oh, [&](int y) {
        uint8_t* dst = outRgba + size_t(y) * ow * 4;
        const int yStart = std::clamp(int(y * sy), 0, sh - 1);
        const int yEnd = std::clamp(int((y + 1) * sy), yStart + 1, sh);
        const int cyStart = std::clamp(yStart / 2, 0, ch - 1);
        const int cyEnd = std::clamp((yEnd + 1) / 2, cyStart + 1, ch);
        for (int x = 0; x < ow; ++x) {
            const int xStart = std::clamp(int(x * sx), 0, sw - 1);
            const int xEnd = std::clamp(int((x + 1) * sx), xStart + 1, sw);
            int sySum = 0;
            for (int yy = yStart; yy < yEnd; ++yy) {
                const uint8_t* ry = src.y.data() + size_t(yy) * sw;
                for (int xx = xStart; xx < xEnd; ++xx) sySum += ry[xx];
            }
            const int yCnt = (yEnd - yStart) * (xEnd - xStart);
            const int yv = (sySum + (yCnt >> 1)) / yCnt;

            const int cxStart = std::clamp(xStart / 2, 0, cw - 1);
            const int cxEnd = std::clamp((xEnd + 1) / 2, cxStart + 1, cw);
            int suSum = 0, svSum = 0;
            for (int yy = cyStart; yy < cyEnd; ++yy) {
                const uint8_t* ru = src.u.data() + size_t(yy) * cw;
                const uint8_t* rv = src.v.data() + size_t(yy) * cw;
                for (int xx = cxStart; xx < cxEnd; ++xx) {
                    suSum += ru[xx];
                    svSum += rv[xx];
                }
            }
            const int cCnt = (cyEnd - cyStart) * (cxEnd - cxStart);
            const int uv = (suSum + (cCnt >> 1)) / cCnt;
            const int vv = (svSum + (cCnt >> 1)) / cCnt;

            // BT.709 limited-range YUV -> sRGB (fixed-point, zero libm calls)
            const int c = (yv - 16) * 298;
            const int d = uv - 128;
            const int e = vv - 128;
            const int r = (c + 459 * e + 128) >> 8;
            const int g = (c - 55 * d - 136 * e + 128) >> 8;
            const int b = (c + 541 * d + 128) >> 8;
            dst[x * 4 + 0] = uint8_t(r < 0 ? 0 : (r > 255 ? 255 : r));
            dst[x * 4 + 1] = uint8_t(g < 0 ? 0 : (g > 255 ? 255 : g));
            dst[x * 4 + 2] = uint8_t(b < 0 ? 0 : (b > 255 ? 255 : b));
            dst[x * 4 + 3] = 255;
        }
    });
}

void Interpolator::writeYuvOut(const Yuv420& src, uint8_t* y, int yRowStride, uint8_t* u, uint8_t* v, int uvRowStride,
                               int uvPixelStride) {
    const int w = src.w, h = src.h, cw = w / 2, ch = h / 2;
    parallelFor((h + 15) / 16, [&](int blk) {
        for (int r = blk * 16; r < std::min(h, blk * 16 + 16); ++r)
            std::memcpy(y + size_t(r) * yRowStride, src.y.data() + size_t(r) * w, w);
    });
    const bool nv12 = uvPixelStride == 2 && v == u + 1, nv21 = uvPixelStride == 2 && u == v + 1;
    parallelFor((ch + 7) / 8, [&](int blk) {
        uint8_t row[4096];
        for (int r = blk * 8; r < std::min(ch, blk * 8 + 8); ++r) {
            const uint8_t* ru = src.u.data() + size_t(r) * cw;
            const uint8_t* rv = src.v.data() + size_t(r) * cw;
            if ((nv12 || nv21) && 2 * cw <= 4096) {
                uint8_t* d = (nv12 ? u : v) + size_t(r) * uvRowStride;
                const uint8_t* first = nv12 ? ru : rv;
                const uint8_t* second = nv12 ? rv : ru;
                for (int x = 0; x < cw; ++x) {
                    row[2 * x] = first[x];
                    row[2 * x + 1] = second[x];
                }
                std::memcpy(d, row, size_t(2 * cw));
            } else {
                uint8_t* du = u + size_t(r) * uvRowStride;
                uint8_t* dv = v + size_t(r) * uvRowStride;
                for (int x = 0; x < cw; ++x) {
                    du[x * uvPixelStride] = ru[x];
                    dv[x * uvPixelStride] = rv[x];
                }
            }
        }
    });
}

void Interpolator::copyYuvDirect(int w, int h, const uint8_t* sy, int syStride, const uint8_t* su, const uint8_t* sv,
                                 int suvStride, int suvPix, size_t syCap, size_t suCap, size_t svCap,
                                 uint8_t* dy, int dyStride, uint8_t* du, uint8_t* dv, int duvStride, int duvPix) {
    const int cw = w / 2, ch = h / 2;
    parallelFor((h + 15) / 16, [&](int blk) {
        for (int r = blk * 16; r < std::min(h, blk * 16 + 16); ++r) {
            const size_t off = size_t(r) * syStride;
            if (off + size_t(w) <= syCap) std::memcpy(dy + size_t(r) * dyStride, sy + off, w);
        }
    });
    const size_t span = size_t(cw - 1) * suvPix + 1;
    const bool sNv12 = suvPix == 2 && sv == su + 1, sNv21 = suvPix == 2 && su == sv + 1;
    const bool dNv12 = duvPix == 2 && dv == du + 1, dNv21 = duvPix == 2 && du == dv + 1;
    parallelFor((ch + 7) / 8, [&](int blk) {
        uint8_t row[4096];
        for (int r = blk * 8; r < std::min(ch, blk * 8 + 8); ++r) {
            const size_t soff = size_t(r) * suvStride;
            if (soff + span > suCap || soff + span > svCap) continue;
            if ((sNv12 && dNv12) || (sNv21 && dNv21)) {
                std::memcpy((dNv12 ? du : dv) + size_t(r) * duvStride, (sNv12 ? su : sv) + soff, size_t(2 * cw));
            } else if ((dNv12 || dNv21) && 2 * cw <= 4096) {
                const uint8_t* rsu = su + soff;
                const uint8_t* rsv = sv + soff;
                for (int x = 0; x < cw; ++x) {
                    const uint8_t uval = rsu[x * suvPix], vval = rsv[x * suvPix];
                    row[2 * x] = dNv12 ? uval : vval;
                    row[2 * x + 1] = dNv12 ? vval : uval;
                }
                std::memcpy((dNv12 ? du : dv) + size_t(r) * duvStride, row, size_t(2 * cw));
            } else {
                const uint8_t* rsu = su + soff;
                const uint8_t* rsv = sv + soff;
                uint8_t* rdu = du + size_t(r) * duvStride;
                uint8_t* rdv = dv + size_t(r) * duvStride;
                for (int x = 0; x < cw; ++x) {
                    rdu[x * duvPix] = rsu[x * suvPix];
                    rdv[x * duvPix] = rsv[x * suvPix];
                }
            }
        }
    });
}

namespace {
// O(1)-per-pixel separable box blur (two passes approximate a Gaussian filter cleanly with zero ringing).
void boxBlurPlane(const float* src, float* dst, float* tmp, int w, int h, int radius) {
    const float inv = 1.f / float(2 * radius + 1);
    // Horizontal pass: src -> tmp
    for (int y = 0; y < h; ++y) {
        const float* s = src + size_t(y) * w;
        float* t = tmp + size_t(y) * w;
        float acc = s[0] * float(radius + 1);
        for (int x = 1; x <= radius; ++x) acc += s[std::min(x, w - 1)];
        for (int x = 0; x < w; ++x) {
            t[x] = acc * inv;
            const int xRem = std::max(x - radius, 0);
            const int xAdd = std::min(x + radius + 1, w - 1);
            acc += s[xAdd] - s[xRem];
        }
    }
    // Vertical pass: tmp -> dst
    for (int x = 0; x < w; ++x) {
        float acc = tmp[x] * float(radius + 1);
        for (int y = 1; y <= radius; ++y) acc += tmp[size_t(std::min(y, h - 1)) * w + x];
        for (int y = 0; y < h; ++y) {
            dst[size_t(y) * w + x] = acc * inv;
            const int yRem = std::max(y - radius, 0);
            const int yAdd = std::min(y + radius + 1, h - 1);
            acc += tmp[size_t(yAdd) * w + x] - tmp[size_t(yRem) * w + x];
        }
    }
}
} // namespace

void Interpolator::filterNeuralFlow(const float* rawFm, int fw, int fh, int vidW, int vidH, std::vector<float>& out6) {
    const size_t plane = size_t(fw) * fh;
    out6.resize(6 * plane);
    const float* rF0x = rawFm;
    const float* rF0y = rawFm + plane;
    const float* rF1x = rawFm + 2 * plane;
    const float* rF1y = rawFm + 3 * plane;
    const float* rM = rawFm + 4 * plane;
    const float sx = float(vidW) / float(fw), sy = float(vidH) / float(fh);

    // 1. Extract symmetric midpoint velocity v = 0.5*(f1 - f0) and forward/backward inconsistency (occlusion map).
    std::vector<float> vx(plane), vy(plane), occ(plane), tmp(plane), smoothA(plane);
    for (size_t i = 0; i < plane; ++i) {
        vx[i] = 0.5f * (rF1x[i] - rF0x[i]);
        vy[i] = 0.5f * (rF1y[i] - rF0y[i]);
        const float ex = (rF0x[i] + rF1x[i]) * sx;
        const float ey = (rF0y[i] + rF1y[i]) * sy;
        const float incons = std::sqrt(ex * ex + ey * ey);
        occ[i] = std::clamp((incons - 0.75f) / 2.25f, 0.f, 1.f);
    }

    // 2. Two-pass Gaussian-equivalent spatial smoothing on symmetric flow eliminates local surface wiggling/ripples.
    const int flowRadius = std::max(3, fw / 80); // ~5 px on 448x256 (~2.4% of frame width)
    boxBlurPlane(vx.data(), smoothA.data(), tmp.data(), fw, fh, flowRadius);
    boxBlurPlane(smoothA.data(), vx.data(), tmp.data(), fw, fh, flowRadius);
    boxBlurPlane(vy.data(), smoothA.data(), tmp.data(), fw, fh, flowRadius);
    boxBlurPlane(smoothA.data(), vy.data(), tmp.data(), fw, fh, flowRadius);

    // Smooth occlusion and mask lightly so occlusion boundaries feather cleanly with zero hard tears.
    const int maskRadius = std::max(2, fw / 140);
    float* outM = out6.data() + 4 * plane;
    float* outOcc = out6.data() + 5 * plane;
    boxBlurPlane(rM, outM, tmp.data(), fw, fh, maskRadius);
    boxBlurPlane(occ.data(), outOcc, tmp.data(), fw, fh, maskRadius);

    // 3. Reconstruct final 6-plane buffer: symmetric damped flow where consistent, blending to asymmetric at occlusions.
    float* oF0x = out6.data();
    float* oF0y = out6.data() + plane;
    float* oF1x = out6.data() + 2 * plane;
    float* oF1y = out6.data() + 3 * plane;
    for (size_t i = 0; i < plane; ++i) {
        // Gentle sub-pixel deadzone keeps static backgrounds rock-solid motionless without micro-jitter.
        const float fullMag = std::sqrt((2.f * vx[i] * sx) * (2.f * vx[i] * sx) + (2.f * vy[i] * sy) * (2.f * vy[i] * sy));
        float damp = 1.f;
        if (fullMag < 0.35f) {
            const float u = std::clamp((fullMag - 0.08f) / 0.27f, 0.f, 1.f);
            damp = u * u * (3.f - 2.f * u);
        }
        const float svx = vx[i] * damp, svy = vy[i] * damp;
        const float o = std::clamp(outOcc[i], 0.f, 1.f);
        const float omo = 1.f - o;
        oF0x[i] = omo * (-svx) + o * rF0x[i];
        oF0y[i] = omo * (-svy) + o * rF0y[i];
        oF1x[i] = omo * svx + o * rF1x[i];
        oF1y[i] = omo * svy + o * rF1y[i];
        outM[i] = std::clamp(outM[i], 0.f, 1.f);
        outOcc[i] = o;
    }
}

// Fast fused neural warp: bilinearly upsamples the filtered 6-plane flow+mask+occ once per 2x2 block (sharing weights
// across all planes, zero libm calls) and streams warped YUV directly into the encoder's aligned output buffer.
void Interpolator::warpNeuralDirect(const Yuv420& prev, const Yuv420& cur, const float* fm, int fw, int fh, float t,
                                    uint8_t* yOut, int yOutStride, uint8_t* uOut, uint8_t* vOut, int uvOutStride,
                                    int uvOutPixelStride) {
    const int w = cur.w, h = cur.h, hw = w / 2, hh = h / 2;
    const size_t plane = size_t(fw) * fh;
    const float* pF0x = fm;
    const float* pF0y = fm + plane;
    const float* pF1x = fm + 2 * plane;
    const float* pF1y = fm + 3 * plane;
    const float* pM = fm + 4 * plane;
    const float* pOcc = fm + 5 * plane;
    const float sx = float(w) / float(fw), sy = float(h) / float(fh);
    const float invSx = 1.f / sx, invSy = 1.f / sy;
    const float k0x = 2.f * t * sx * 16.f, k0y = 2.f * t * sy * 16.f;
    const float k1x = 2.f * (1.f - t) * sx * 16.f, k1y = 2.f * (1.f - t) * sy * 16.f;
    const float omt = 1.f - t;
    const int maxX16 = (w - 1) * 16, maxY16 = (h - 1) * 16;
    const int maxCX16 = (hw - 1) * 16, maxCY16 = (hh - 1) * 16;
    const uint8_t* py0 = prev.y.data();
    const uint8_t* py1 = cur.y.data();
    const uint8_t* pu0 = prev.u.data();
    const uint8_t* pu1 = cur.u.data();
    const uint8_t* pv0 = prev.v.data();
    const uint8_t* pv1 = cur.v.data();
    const bool nv12 = uvOutPixelStride == 2 && vOut == uOut + 1;
    const bool nv21 = uvOutPixelStride == 2 && uOut == vOut + 1;

    auto fastSample = [](const uint8_t* p, int pw, int maxX, int maxY, int x16, int y16) -> int {
        if (x16 < 0) x16 = 0; else if (x16 > maxX) x16 = maxX;
        if (y16 < 0) y16 = 0; else if (y16 > maxY) y16 = maxY;
        const int x0 = x16 >> 4, y0 = y16 >> 4, fx = x16 & 15, fy = y16 & 15;
        const int x1 = x0 + (x0 < (maxX >> 4) ? 1 : 0);
        const int y1 = y0 + (y0 < (maxY >> 4) ? 1 : 0);
        const uint8_t* r0 = p + size_t(y0) * pw;
        const uint8_t* r1 = p + size_t(y1) * pw;
        const int top = r0[x0] * (16 - fx) + r0[x1] * fx;
        const int bot = r1[x0] * (16 - fx) + r1[x1] * fx;
        return (top * (16 - fy) + bot * fy + 128) >> 8;
    };

    // Precompute x-axis flow sampling indices & weights once (shared across every row!)
    std::vector<int> ix0(hw), ix1(hw);
    std::vector<float> itx(hw);
    for (int bx = 0; bx < hw; ++bx) {
        float fx = float(2 * bx + 1) * invSx - 0.5f;
        if (fx < 0.f) fx = 0.f; else if (fx > float(fw - 1)) fx = float(fw - 1);
        const int x0 = int(fx);
        ix0[bx] = x0;
        ix1[bx] = (x0 + 1 < fw) ? x0 + 1 : x0;
        itx[bx] = fx - float(x0);
    }

    parallelFor((hh + 7) / 8, [&](int blk) {
        uint8_t yRow0[4096], yRow1[4096], uvRow[4096];
        const bool buffered = w <= 4096;
        const int byEnd = std::min(hh, blk * 8 + 8);
        for (int by = blk * 8; by < byEnd; ++by) {
            float fy = float(2 * by + 1) * invSy - 0.5f;
            if (fy < 0.f) fy = 0.f; else if (fy > float(fh - 1)) fy = float(fh - 1);
            const int y0 = int(fy);
            const int y1 = (y0 + 1 < fh) ? y0 + 1 : y0;
            const float ty = fy - float(y0);
            const float omty = 1.f - ty;
            const size_t rowA = size_t(y0) * fw, rowB = size_t(y1) * fw;
            uint8_t* outY0 = buffered ? yRow0 : (yOut + size_t(2 * by) * yOutStride);
            uint8_t* outY1 = buffered ? yRow1 : (yOut + size_t(2 * by + 1) * yOutStride);
            uint8_t* outU = uOut + size_t(by) * uvOutStride;
            uint8_t* outV = vOut + size_t(by) * uvOutStride;

            for (int bx = 0; bx < hw; ++bx) {
                const int x0 = ix0[bx], x1 = ix1[bx];
                const float tx = itx[bx], omtx = 1.f - tx;
                const float w00 = omty * omtx, w01 = omty * tx, w10 = ty * omtx, w11 = ty * tx;
                const size_t a0 = rowA + x0, a1 = rowA + x1, b0 = rowB + x0, b1 = rowB + x1;
                const float f0x = w00 * pF0x[a0] + w01 * pF0x[a1] + w10 * pF0x[b0] + w11 * pF0x[b1];
                const float f0y = w00 * pF0y[a0] + w01 * pF0y[a1] + w10 * pF0y[b0] + w11 * pF0y[b1];
                const float f1x = w00 * pF1x[a0] + w01 * pF1x[a1] + w10 * pF1x[b0] + w11 * pF1x[b1];
                const float f1y = w00 * pF1y[a0] + w01 * pF1y[a1] + w10 * pF1y[b0] + w11 * pF1y[b1];
                float m = w00 * pM[a0] + w01 * pM[a1] + w10 * pM[b0] + w11 * pM[b1];
                if (m < 0.f) m = 0.f; else if (m > 1.f) m = 1.f;
                float occ = w00 * pOcc[a0] + w01 * pOcc[a1] + w10 * pOcc[b0] + w11 * pOcc[b1];
                if (occ < 0.f) occ = 0.f; else if (occ > 1.f) occ = 1.f;
                const int dx0 = int(f0x * k0x + (f0x >= 0.f ? 0.5f : -0.5f));
                const int dy0 = int(f0y * k0y + (f0y >= 0.f ? 0.5f : -0.5f));
                const int dx1 = int(f1x * k1x + (f1x >= 0.f ? 0.5f : -0.5f));
                const int dy1 = int(f1y * k1y + (f1y >= 0.f ? 0.5f : -0.5f));
                // Non-occluded pixels blend linearly by (1-t) -> zero 4-frame mask snapping/wiggling!
                // True occlusion edges transition smoothly to RIFE's learned mask m_t -> zero ghosting.
                const float num = omt * m;
                const float m_t = num / (num + t * (1.f - m) + 1e-5f);
                const float w0f = (1.f - occ) * omt + occ * m_t;
                int w0 = int(w0f * 256.f + 0.5f);
                if (w0 < 0) w0 = 0; else if (w0 > 256) w0 = 256;
                const int w1 = 256 - w0;

                const int xL = 2 * bx, yT = 2 * by;
                const int axL = xL * 16 + dx0, cxL = xL * 16 + dx1;
                const int ayT = yT * 16 + dy0, cyT = yT * 16 + dy1;
                outY0[xL]     = uint8_t((fastSample(py0, w, maxX16, maxY16, axL,      ayT)      * w0 + fastSample(py1, w, maxX16, maxY16, cxL,      cyT)      * w1 + 128) >> 8);
                outY0[xL + 1] = uint8_t((fastSample(py0, w, maxX16, maxY16, axL + 16, ayT)      * w0 + fastSample(py1, w, maxX16, maxY16, cxL + 16, cyT)      * w1 + 128) >> 8);
                outY1[xL]     = uint8_t((fastSample(py0, w, maxX16, maxY16, axL,      ayT + 16) * w0 + fastSample(py1, w, maxX16, maxY16, cxL,      cyT + 16) * w1 + 128) >> 8);
                outY1[xL + 1] = uint8_t((fastSample(py0, w, maxX16, maxY16, axL + 16, ayT + 16) * w0 + fastSample(py1, w, maxX16, maxY16, cxL + 16, cyT + 16) * w1 + 128) >> 8);

                const int acx = bx * 16 + (dx0 >> 1), acy = by * 16 + (dy0 >> 1);
                const int ccx = bx * 16 + (dx1 >> 1), ccy = by * 16 + (dy1 >> 1);
                const uint8_t uval = uint8_t((fastSample(pu0, hw, maxCX16, maxCY16, acx, acy) * w0 + fastSample(pu1, hw, maxCX16, maxCY16, ccx, ccy) * w1 + 128) >> 8);
                const uint8_t vval = uint8_t((fastSample(pv0, hw, maxCX16, maxCY16, acx, acy) * w0 + fastSample(pv1, hw, maxCX16, maxCY16, ccx, ccy) * w1 + 128) >> 8);
                if ((nv12 || nv21) && buffered) {
                    uvRow[2 * bx]     = nv12 ? uval : vval;
                    uvRow[2 * bx + 1] = nv12 ? vval : uval;
                } else {
                    outU[bx * uvOutPixelStride] = uval;
                    outV[bx * uvOutPixelStride] = vval;
                }
            }
            if (buffered) {
                std::memcpy(yOut + size_t(2 * by) * yOutStride, yRow0, size_t(w));
                std::memcpy(yOut + size_t(2 * by + 1) * yOutStride, yRow1, size_t(w));
                if (nv12 || nv21) {
                    std::memcpy((nv12 ? uOut : vOut) + size_t(by) * uvOutStride, uvRow, size_t(w));
                }
            }
        }
    });
}

} // namespace xp
