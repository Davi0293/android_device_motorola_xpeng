// AI denoise of a merged picture, the parts that run here: the NPU service (org.xpeng.parts, NAFNet-SIDD on the
// Hexagon NPU) denoises a box-downscaled copy of the picture; this measures how noisy the picture is, makes the copy
// and adds the correction (denoised - copy) back to the full-resolution picture, upsampled. Working at 1/4 (then 1/2)
// resolution removes the blotchy low-frequency noise a burst merge leaves (which a full-resolution pass, 4x4 times the
// cost, does not see) and keeps the picture's fine detail. Kotlin side: camera/Denoise.kt.
#pragma once

#include <cstdint>

namespace xp::denoise {

struct Noise {
    float luma = 0;    // standard deviation of the noise, 8-bit codes, at half resolution (2x2 means)
    float chroma = 0;  // the same for R - G and B - G (their mean)
    int blocks = 0;    // blocks it was measured on
};

// Noise of an RGBA8888 picture: Immerkaer's Laplacian-difference estimate per 16x16 block of the half-resolution
// picture, the 25th percentile of the blocks that are not near black (texture raises a block's value, so the
// flattest blocks tell the noise).
Noise measure(const uint8_t* rgba, int w, int h, int stride);

// Box downscale by s: dst = (w / s) x (h / s) RGBA8888, rows (w / s) * 4 bytes (alpha 255).
void downscale(const uint8_t* rgba, int w, int h, int stride, int s, uint8_t* dst);

// Adds strength * (den - low), upsampled bilinearly from lw x lh (the downscale by s of the picture), to the picture.
// The correction fades out towards black (the model's output is least reliable there: faint stripes).
void addCorrection(uint8_t* rgba, int w, int h, int stride, int s, const uint8_t* low, const uint8_t* den, int lw,
                   int lh, float strength);

} // namespace xp::denoise
