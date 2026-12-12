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
    if (!gpu_) {
        const auto t0 = std::chrono::steady_clock::now();
        buildLevels(cur_, curLv_);
        stats_.levels += msSince(t0);
        curLvOk_ = true;
    }
    ++frames_;
    flowValid_ = false;
    motionReady_ = false;
    prepN_ = 0;
    curSlot_ ^= 1;
    if (gpu_) {
        const auto tu = std::chrono::steady_clock::now();
        if (!gpu_->upload(curSlot_, cur_.y.data(), cur_.u.data(), cur_.v.data())) gpu_.reset();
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
    const auto t0 = std::chrono::steady_clock::now();
    if (gpu_->flow(curSlot_ ^ 1))
        flowValid_ = true;
    else
        gpu_.reset();
    stats_.flow += msSince(t0);
    return flowValid_;
}

void Interpolator::prepare(const float* ts, int n) {
    if (!ready() || !gpu_ || !ensureGpuFlow()) return;
    gpu_->release();
    prepN_ = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 0; k < n && k < ClWarp::kOutputs - 1; ++k) {
        const int ta = int(std::lround(ts[k] * 256.f));
        if (!gpu_->enqueueWarp(curSlot_ ^ 1, ta, k)) {
            gpu_.reset();
            prepN_ = 0;
            return;
        }
        prepTa_[prepN_++] = ta;
    }
    stats_.warp += msSince(t0);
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

} // namespace xp
