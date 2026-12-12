#include "denoise.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "par.h"

namespace xp::denoise {

Noise measure(const uint8_t* rgba, int w, int h, int stride) {
    Noise n;
    const int hw = w / 2, hh = h / 2;
    if (hw < 20 || hh < 20) return n;
    // half resolution: luma (R + 2G + B) / 4 and the colour differences, as floats
    std::vector<float> Y(size_t(hw) * hh), C1(Y.size()), C2(Y.size());
    parallelFor(hh, [&](int y) {
        const uint8_t* r0 = rgba + size_t(2 * y) * stride;
        const uint8_t* r1 = r0 + stride;
        for (int x = 0; x < hw; ++x) {
            const uint8_t* a = r0 + size_t(x) * 8;
            const uint8_t* b = r1 + size_t(x) * 8;
            const float R = (a[0] + a[4] + b[0] + b[4]) * 0.25f, G = (a[1] + a[5] + b[1] + b[5]) * 0.25f,
                        B = (a[2] + a[6] + b[2] + b[6]) * 0.25f;
            const size_t i = size_t(y) * hw + x;
            Y[i] = (R + 2 * G + B) * 0.25f;
            C1[i] = R - G;
            C2[i] = B - G;
        }
    });
    // per 16x16 block: mean |M * I| with M = [1 -2 1; -2 4 -2; 1 -2 1] (sigma = sqrt(pi/2) / 6 * that)
    constexpr int kB = 16;
    const int bx = (hw - 2) / kB, by = (hh - 2) / kB;
    struct Block { float y, c, mean; };
    std::vector<Block> blocks(size_t(bx) * by);
    auto lap = [&](const std::vector<float>& P, size_t i) {
        const float* p = &P[i];
        const float* u = p - hw;
        const float* d = p + hw;
        return std::fabs(u[-1] - 2 * u[0] + u[1] - 2 * (p[-1] - 2 * p[0] + p[1]) + d[-1] - 2 * d[0] + d[1]);
    };
    parallelFor(by, [&](int j) {
        for (int i = 0; i < bx; ++i) {
            double sy = 0, sc = 0, m = 0;
            for (int y = 1 + j * kB; y < 1 + (j + 1) * kB; ++y) {
                for (int x = 1 + i * kB; x < 1 + (i + 1) * kB; ++x) {
                    const size_t k = size_t(y) * hw + x;
                    sy += lap(Y, k);
                    sc += 0.5f * (lap(C1, k) + lap(C2, k));
                    m += Y[k];
                }
            }
            const double inv = 1.0 / (kB * kB);
            blocks[size_t(j) * bx + i] = {float(sy * inv), float(sc * inv), float(m * inv)};
        }
    });
    // near-black blocks are clipped at 0 (noise hidden): leave them out when enough others remain
    std::vector<Block> use;
    for (const Block& b : blocks) {
        if (b.mean >= 8.f) use.push_back(b);
    }
    if (use.size() < blocks.size() / 10) use = blocks;
    if (use.empty()) return n;
    const size_t k = use.size() / 4;
    const float f = std::sqrt(float(M_PI) / 2) / 6;
    std::nth_element(use.begin(), use.begin() + k, use.end(), [](const Block& a, const Block& b) { return a.y < b.y; });
    n.luma = use[k].y * f;
    std::nth_element(use.begin(), use.begin() + k, use.end(), [](const Block& a, const Block& b) { return a.c < b.c; });
    n.chroma = use[k].c * f;
    n.blocks = int(use.size());
    return n;
}

void downscale(const uint8_t* rgba, int w, int h, int stride, int s, uint8_t* dst) {
    const int lw = w / s, lh = h / s;
    const float inv = 1.f / float(s * s);
    parallelFor(lh, [&](int y) {
        uint8_t* o = dst + size_t(y) * lw * 4;
        for (int x = 0; x < lw; ++x, o += 4) {
            int acc[3] = {0, 0, 0};
            for (int j = 0; j < s; ++j) {
                const uint8_t* p = rgba + size_t(y * s + j) * stride + size_t(x * s) * 4;
                for (int i = 0; i < s; ++i, p += 4) {
                    acc[0] += p[0];
                    acc[1] += p[1];
                    acc[2] += p[2];
                }
            }
            for (int c = 0; c < 3; ++c) o[c] = uint8_t(std::lround(float(acc[c]) * inv));
            o[3] = 255;
        }
    });
}

void addCorrection(uint8_t* rgba, int w, int h, int stride, int s, const uint8_t* low, const uint8_t* den, int lw,
                   int lh, float strength) {
    if (lw < 1 || lh < 1) return;
    // the correction and the low-resolution luma (for the fade towards black), planar floats
    std::vector<float> corr(size_t(lw) * lh * 3), lum(size_t(lw) * lh);
    parallelFor(lh, [&](int y) {
        for (int x = 0; x < lw; ++x) {
            const size_t i = size_t(y) * lw + x;
            const uint8_t* a = low + i * 4;
            const uint8_t* b = den + i * 4;
            for (int c = 0; c < 3; ++c) corr[i * 3 + c] = strength * float(int(b[c]) - int(a[c]));
            lum[i] = (a[0] + 2.f * a[1] + a[2]) * 0.25f;
        }
    });
    const float invS = 1.f / float(s);
    parallelFor(h, [&](int y) {
        const float fy = std::clamp((y + 0.5f) * invS - 0.5f, 0.f, float(lh - 1));
        const int y0 = std::min(int(fy), lh - 1), y1 = std::min(y0 + 1, lh - 1);
        const float wy = fy - float(y0);
        uint8_t* row = rgba + size_t(y) * stride;
        for (int x = 0; x < w; ++x) {
            const float fx = std::clamp((x + 0.5f) * invS - 0.5f, 0.f, float(lw - 1));
            const int x0 = std::min(int(fx), lw - 1), x1 = std::min(x0 + 1, lw - 1);
            const float wx = fx - float(x0);
            const size_t i00 = size_t(y0) * lw + x0, i01 = size_t(y0) * lw + x1, i10 = size_t(y1) * lw + x0,
                         i11 = size_t(y1) * lw + x1;
            const float w00 = (1 - wx) * (1 - wy), w01 = wx * (1 - wy), w10 = (1 - wx) * wy, w11 = wx * wy;
            const float l = lum[i00] * w00 + lum[i01] * w01 + lum[i10] * w10 + lum[i11] * w11;
            // fade: none below 1, full from 8 (8-bit codes)
            const float fade = std::clamp((l - 1.f) / 7.f, 0.f, 1.f);
            if (fade <= 0) continue;
            uint8_t* p = row + size_t(x) * 4;
            for (int c = 0; c < 3; ++c) {
                const float v = corr[i00 * 3 + c] * w00 + corr[i01 * 3 + c] * w01 + corr[i10 * 3 + c] * w10 +
                                corr[i11 * 3 + c] * w11;
                p[c] = uint8_t(std::clamp(std::lround(float(p[c]) + fade * v), 0L, 255L));
            }
        }
    });
}

} // namespace xp::denoise
