// Frame interpolation for super slow motion (240 -> 960 fps): block-matching optical flow on a luma pyramid
// (both directions, texture-aware so noise does not drag vectors), then frames at fractional times by warping
// both neighbours along the flow and blending them, with an occlusion fallback to the nearer frame.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "clwarp.h"

namespace xp {

struct Yuv420 {
    int w = 0, h = 0;
    std::vector<uint8_t> y, u, v; // planar, chroma at half resolution

    void resize(int width, int height) {
        w = width;
        h = height;
        y.assign(size_t(w) * h, 0);
        u.assign(size_t(w / 2) * (h / 2), 128);
        v.assign(size_t(w / 2) * (h / 2), 128);
    }
};

class Interpolator {
public:
    // useGpu: warp with OpenCL when available (falls back to the CPU on any error)
    Interpolator(int width, int height, bool useGpu = true);

    // Copies the next decoded frame (any chroma pixel stride). The previous one is kept as the other end.
    // Capacities (bytes) bound the reads: decoder buffers can be shorter than rows x stride.
    void push(const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v, int uvRowStride, int uvPixelStride,
              size_t yCap = SIZE_MAX, size_t uCap = SIZE_MAX, size_t vCap = SIZE_MAX);
    bool ready() const { return frames_ >= 2; }

    // Hint: the next interpolate() calls for this pair will use these times; the GPU queues them all at once so it
    // renders ahead while the CPU copies results out (at most ClWarp::kOutputs - 1).
    void prepare(const float* ts, int n);
    // Frame at time t (0..1) between the previous and the last pushed frame, written with the given layout.
    void interpolate(float t, uint8_t* y, int yRowStride, uint8_t* u, uint8_t* v, int uvRowStride, int uvPixelStride);
    // The last pushed frame itself, written with the given layout.
    void current(uint8_t* y, int yRowStride, uint8_t* u, uint8_t* v, int uvRowStride, int uvPixelStride) const;

    // accumulated stage times (ms), for logs
    struct Stats {
        double levels = 0, flow = 0, motion = 0, warp = 0, copy = 0, upload = 0;
    };
    const Stats& stats() const { return stats_; }

    bool onGpu() const { return gpu_ != nullptr; }
    int width() const { return w_; }
    int height() const { return h_; }

private:
    struct Level {
        int w = 0, h = 0;
        std::vector<uint8_t> px;
    };
    struct Vec2 {
        float x = 0, y = 0;
    };

    void buildLevels(const Yuv420& f, std::vector<Level>& out) const;
    void flow(const std::vector<Level>& a, const std::vector<Level>& b, std::vector<Vec2>& out) const;
    Vec2 flowAt(const std::vector<Vec2>& f, float x, float y) const;

    int w_, h_;
    int frames_ = 0;
    Yuv420 prev_, cur_;
    std::vector<Level> prevLv_, curLv_;
    int bw_ = 0, bh_ = 0;                  // flow grid (one vector per 16x16 full-resolution block)
    std::vector<Vec2> fwd_, bwd_;          // prev -> cur, cur -> prev (full-resolution pixels)
    // per pair, at half resolution: motion through the in-between frame (1/16 px units) and occlusion
    std::vector<int16_t> mx_, my_;
    std::vector<uint8_t> occ_;
    bool flowValid_ = false;
    void prepareMotion();
    // cached scratch frame: warps render here, then one sequential copy goes to the (often uncached) encoder buffer
    Yuv420 scratch_;
    Stats stats_;
    std::unique_ptr<ClWarp> gpu_;
    int curSlot_ = 0;          // GPU slot holding cur_ (the other holds prev_)
    bool motionReady_ = false; // CPU motion map (mx_, my_, occ_) is current
    int prepTa_[ClWarp::kOutputs] = {};
    int prepN_ = 0;
    bool ensureGpuFlow();
    bool prevLvOk_ = false, curLvOk_ = false; // CPU pyramids are built (skipped while the GPU does the flow)
    bool warpCpu(int ta);
    void writeOut(const uint8_t* sy, const uint8_t* su, const uint8_t* sv, uint8_t* y, int yRowStride, uint8_t* u, uint8_t* v,
                  int uvRowStride, int uvPixelStride) const;
};

} // namespace xp
