// Burst align-and-merge on YUV 4:2:0 frames (the HAL's processed output), for noise reduction.
//
// Pipeline: reference = sharpest of the first frames; tile alignment on a 4-level luma pyramid
// (coarse-to-fine, neighbour candidates, full-resolution refinement); per-pixel temporal Wiener merge
// against a noise model measured from the burst itself; 50%-overlapping raised-cosine tiles (no seams);
// chroma bilateral denoise and a cored luma sharpen; output RGBA (BT.601 full range), optionally cropped.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace xp {

struct Plane {
    int w = 0, h = 0;
    std::vector<uint8_t> px;

    void resize(int width, int height) {
        w = width;
        h = height;
        px.assign(size_t(width) * height, 0);
    }
    uint8_t* row(int y) { return px.data() + size_t(y) * w; }
    const uint8_t* row(int y) const { return px.data() + size_t(y) * w; }
    // clamped read
    int at(int x, int y) const {
        x = x < 0 ? 0 : (x >= w ? w - 1 : x);
        y = y < 0 ? 0 : (y >= h ? h - 1 : y);
        return px[size_t(y) * w + x];
    }
};

struct Frame {
    Plane y, u, v;          // u, v at half resolution
    std::vector<Plane> pyr; // luma pyramid: 1/2, 1/4, 1/8, 1/16
};

struct MergeParams {
    float strength = 8.f;      // Wiener constant: higher = more averaging, more ghosting risk
    float sharpen = 0.3f;      // unsharp-mask amount on luma after the merge (fine scale: 3x3)
    float sharpenMid = 0.f;    // the same at the medium scale (the 3x3 blur minus a Gaussian of sharpenSigma), for
                               // frames the camera did not sharpen itself (Night: its sharpening makes dark blobs)
    float sharpenSigma = 1.6f;
    float sharpenSlack = 0.1f; // overshoot allowed past the local range, as a share of that range
    float sharpenFloor = 0.85f; // and never below this share of the local minimum (no black dots once lifted)
    float chromaDenoise = 1.f; // 0 = off
    float brightenTarget = 80.f;  // dark pictures (median below 60% of this): lift the median towards it (0 = off)
    float minGain = 1.f;          // gain owed by the capture (ISO capped below what the exposure needed)
    float maxGain = 4.f;          // at most this linear gain (2 EV)
    int refCandidates = 3;        // the reference is the sharpest of the first N frames
    float subpixel = 0.5f;        // misalignment (px) tolerated on edges before a difference counts as motion
    int flip = 0;                 // output mirrored: 1 columns, 2 rows (selfies as previewed)
    float localTone = 0.f;        // shadows lifted locally by up to this linear gain (<= 1 = off)
};

class Burst {
public:
    Burst(int width, int height, int maxFrames);

    // Copies one YUV_420_888 image (any pixel stride for chroma). Returns false when full or on bad input.
    bool addFrame(const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v, int uvRowStride,
                  int uvPixelStride);
    // HDR: an underexposed frame (merged separately, then fused with the normal set).
    bool addShortFrame(const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v, int uvRowStride,
                       int uvPixelStride);
    // Share of clipped highlights in the last frame added.
    float lastClip() const { return lastClip_; }
    int count() const { return int(frames_.size()); }
    int width() const { return w_; }
    int height() const { return h_; }

    // Merges and writes RGBA8888 for the frame region [cx, cx+cw) x [cy, cy+ch) into dst.
    bool process(const MergeParams& p, uint8_t* dst, int dstStride, int cx, int cy, int cw, int ch);

    const std::string& log() const { return log_; }
    // After process(): the merged picture's noise at its median level (3x3-mean standard deviation, 8-bit codes,
    // brightening included): what is left for a denoiser.
    float residualNoise() const { return residual_; }

    // Writes the frames as frame<k>.yuv (planar Y, U, V) plus meta.txt into dir (development aid).
    bool dump(const std::string& dir) const;

private:
    struct Vec { int16_t x = 0, y = 0; };

    void buildPyramid(Frame& f);
    int pickReference(const std::vector<Frame>& fr, int candidates) const;
    bool copyFrame(std::vector<Frame>& set, const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v,
                   int uvRowStride, int uvPixelStride);
    std::string mergeSet(std::vector<Frame>& fr, const MergeParams& p, int refCandidates, std::vector<float>& outY,
                         std::vector<float>& outU, std::vector<float>& outV);
    std::string localTone(std::vector<float>& Y, std::vector<float>& U, std::vector<float>& V, float maxGain);
    std::string fuseShort(std::vector<float>& nY, std::vector<float>& nU, std::vector<float>& nV,
                          std::vector<float>& sY, std::vector<float>& sU, std::vector<float>& sV);
    Vec globalShift(const Frame& ref, const Frame& alt) const;
    void align(const Frame& ref, const Frame& alt, std::vector<Vec>& out) const;
    void estimateNoise(const Frame& ref, const Frame& alt, const std::vector<Vec>& disp);

    int w_, h_, maxFrames_;
    int gx_ = 0, gy_ = 0; // tile grid (full resolution, tile 32, step 16, starting at -16)
    std::vector<Frame> frames_;
    std::vector<Frame> short_;
    float hdrScale_ = 1.f; // HDR: how much the picture was brought down to fit its highlights (gamma-space factor)
    float lastClip_ = 0.f;
    float lumaVar_[16] = {};  // noise variance of one frame per luma bin (16 levels each)
    float boxVar_[16] = {};   // variance of the 3x3-mean difference of two frames per luma bin (the HAL's
                              // noise is spatially correlated, so this is measured, not derived)
    float chromaVar_ = 1.f;
    float residual_ = 0.f;
    std::string log_;
    std::atomic<long> mergeCount_{0};
};

} // namespace xp
