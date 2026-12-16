// GPU (OpenCL) path of the interpolator: luma pyramid, block-matching flow and warp. The vendor's libOpenCL.so is
// loaded at run time (a public vendor library; the app declares it with <uses-native-library>), so devices without
// it fall back to the CPU. The flow is identical to the CPU's; the warp uses the texture unit's bilinear filter and
// stays within one level of the CPU's fixed-point result.
#pragma once

#include <cstdint>
#include <memory>

namespace xp {

class ClWarp {
public:
    // Null when OpenCL or a GPU device is unavailable or the kernel does not build.
    static std::unique_ptr<ClWarp> create(int width, int height, int blocksW, int blocksH);
    ~ClWarp();

    // Uploads a frame (planar Y, U, V at half resolution) into slot 0 or 1. When buildPyramid is true, also builds
    // its luma pyramid for block-matching flow (skipped when NPU optical flow is used).
    bool upload(int slot, const uint8_t* y, const uint8_t* u, const uint8_t* v, bool buildPyramid = true);
    bool waitUpload(int slot);
    // Block-matching flow both ways between slot prevSlot and the other one (same rules as the CPU's).
    bool flow(int prevSlot);
    static constexpr int kOutputs = 4; // output buffers, so several warps can be queued ahead
    // Queues the frame at time ta/256 between slot prevSlot and the other one into output buffer buf.
    bool enqueueWarp(int prevSlot, int ta, int buf);
    // Uploads NPU dense bidirectional flow + occlusion mask (5 x fw x fh float32 planes: f0x, f0y, f1x, f1y, mask).
    bool uploadNeuralFlow(const float* flowMask, int fw, int fh);
    // Queues a full-res warp at fractional time t (0..1) using the uploaded neural flow + occlusion mask.
    bool enqueueNeuralWarp(int prevSlot, float t, int buf);
    // Waits for buffer buf and maps its planar result for reading until release() (or the next map()).
    bool map(int buf, const uint8_t** y, const uint8_t** u, const uint8_t** v);
    void release();

private:
    struct Impl;
    explicit ClWarp(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> d_;
};

} // namespace xp
