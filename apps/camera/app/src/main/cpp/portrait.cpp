// Portrait mode rendering (portrait.h). Steps:
//
// 1. Working image: the picture box-averaged by s (long side about 1000 px), in linear light, clipped highlights
//    made brighter (they turn into bright bokeh discs, as real highlights do), and its gamma colours for the edges.
// 2. Depth: the model's map (upright, stretched to the model's square) turned back to the picture's orientation,
//    normalized by its 1st/99th percentiles (0 = far, 1 = near) and brought to the working resolution by joint
//    bilateral upsampling: each pixel averages the depth samples around it whose colour (the picture averaged over
//    the sample's cell) is like its own, so depth edges land on colour edges without copying texture into the depth.
// 3. Subject: the tapped point, else the largest face, else what the camera focused on: the median inverse depth
//    weighted by local sharpness (the lens' own focus) and nearness to the centre.
// 4. Circle of confusion (CoC) per pixel from the inverse depth difference to the focus, relative to the span from
//    the focus to the far end (thin lens: CoC ~ |1 - z_focus / z| at a given subject distance; the depth model's
//    inverse depth is z^-1 up to scale and offset, and the far end stands for infinity): zero in a band around the
//    subject, then linear up to the largest radius. Relative to that span, a very near object (which takes most of
//    the normalized range) does not flatten what lies behind the subject. On the subject's own surface (reached from
//    it without crossing a depth step) the band widens to the depth range of its sharp pixels: the depth model sees
//    partly through glass, and the lens already shows that surface sharp.
//    The sharp/blurred matte: a colour guided filter of the CoC's matte, so it follows the picture's edges (the
//    depth's edges are rounded at corners and stepped by the model's grid). Blurred pixels next to the subject take
//    their colour from the pure background around them before blurring (or the subject's light would glow).
// 5. Blur: scatter-as-gather with a disc per source pixel. A sample spreads over its own CoC (soft edge, weight
//    1/area: energy kept); samples behind the pixel are clipped to the pixel's own CoC, so the sharp subject keeps its
//    edges and does not bleed into the background, while a blurred foreground spreads over what is behind it.
// 6. Full resolution: the guided filter's linear model evaluated with each pixel's own colour gives the matte at full
//    resolution (fast guided filter); it mixes the sharp picture with the blurred background, which is carried a few
//    pixels in behind the subject's outline (the soft edge mixes with what is behind it, not with the subject).
#include "portrait.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "par.h"

namespace xp::portrait {
namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// largest blur radius at blur = 1, of the picture's long side
constexpr float kMaxRadius = 0.025f;
// a sample counts as behind the pixel when its normalized inverse depth is lower by more than this
constexpr float kBehindEps = 0.01f;
// on the subject's own surface the sharp band widens to its depth range, up to kMaxBand (relative to the
// subject-to-far span); that surface is followed up to kSurface, where the blur meets the rest of the picture's
constexpr float kMaxBand = 0.15f, kSurface = 0.2f;
// largest inverse depth step between neighbouring working pixels on one surface (outlines step far more)
constexpr float kDepthStep = 0.02f;

template <class F>
void parallelRows(int n, F&& fn) {
    constexpr int chunk = 8;
    parallelFor((n + chunk - 1) / chunk, [&](int t) {
        const int a = t * chunk;
        fn(a, std::min(n, a + chunk));
    });
}

inline float smoothstep(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

inline float sq(float x) { return x * x; }

// picture (as stored) <-> upright, normalized coordinates; rot = degrees clockwise that turn the picture upright
inline void toUpright(int rot, float px, float py, float& ux, float& uy) {
    switch (rot) {
        case 90: ux = 1.f - py; uy = px; break;
        case 180: ux = 1.f - px; uy = 1.f - py; break;
        case 270: ux = py; uy = 1.f - px; break;
        default: ux = px; uy = py;
    }
}

// separable tent resampling (half-pixel centres), radius max(1, src / dst): an area filter when shrinking
struct Taps {
    int maxN = 0;
    std::vector<int> first, count;
    std::vector<float> w;
};

Taps makeTaps(int src, int dst) {
    const double scale = double(src) / dst, radius = std::max(1.0, scale);
    Taps t;
    t.maxN = int(std::ceil(2 * radius)) + 2;
    t.first.resize(dst);
    t.count.resize(dst);
    t.w.assign(size_t(dst) * t.maxN, 0.f);
    for (int i = 0; i < dst; ++i) {
        const double c = (i + 0.5) * scale - 0.5;
        const int a = std::max(0, int(std::floor(c - radius)) + 1), b = std::min(src - 1, int(std::ceil(c + radius)) - 1);
        double sum = 0;
        int n = 0;
        for (int x = a; x <= b && n < t.maxN; ++x, ++n) {
            const double wt = 1.0 - std::abs(x - c) / radius;
            t.w[size_t(i) * t.maxN + n] = float(wt);
            sum += wt;
        }
        if (n == 0) {  // cannot happen for src >= 1; keep the nearest pixel anyway
            t.w[size_t(i) * t.maxN] = 1.f;
            n = 1;
            sum = 1;
        }
        for (int k = 0; k < n; ++k) t.w[size_t(i) * t.maxN + k] = float(t.w[size_t(i) * t.maxN + k] / sum);
        t.first[i] = n == 1 && a > b ? std::clamp(int(std::lround(c)), 0, src - 1) : a;
        t.count[i] = n;
    }
    return t;
}

// exp(-x) for x >= 0 from a table (weights only: 1/64 steps up to 16)
struct ExpTable {
    float v[1025];
    ExpTable() {
        for (int i = 0; i <= 1024; ++i) v[i] = std::exp(-i / 64.f);
    }
    float operator()(float x) const { return x >= 16.f ? 0.f : v[int(x * 64.f + 0.5f)]; }
};
const ExpTable expNeg;

void writePgm(const std::string& path, const float* v, int W, int H, float scale) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P5\n%d %d\n255\n", W, H);
    std::vector<uint8_t> row(W);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) row[x] = uint8_t(std::clamp(v[size_t(y) * W + x] * scale + 0.5f, 0.f, 255.f));
        std::fwrite(row.data(), 1, W, f);
    }
    std::fclose(f);
}

void writePpm(const std::string& path, const float* r, const float* g, const float* b, int W, int H) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", W, H);
    std::vector<uint8_t> row(size_t(W) * 3);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            row[x * 3] = uint8_t(std::clamp(r[i] + 0.5f, 0.f, 255.f));
            row[x * 3 + 1] = uint8_t(std::clamp(g[i] + 0.5f, 0.f, 255.f));
            row[x * 3 + 2] = uint8_t(std::clamp(b[i] + 0.5f, 0.f, 255.f));
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

// Disc blur with a per-pixel CoC (step 5). coc: radius in working pixels; dn: normalized inverse depth. rgb is
// replaced by the blurred picture; fg receives the colour of the blurred foreground over each pixel (the samples in
// front of it) and kappa how much of the pixel it covers (0..1: a full disc of weight 1/area sums to pi), which
// draws a defocused foreground over sharp pixels too. Returns the number of taps of the largest disc.
int gatherBlur(int W, int H, float rmax, const std::vector<float>& coc, const std::vector<float>& dn,
               std::vector<float>* rgb, std::vector<float>* fg, std::vector<float>& kappa) {
    const int P = int(std::ceil(rmax)) + 2;
    const int Wp = W + 2 * P, Hp = H + 2 * P;
    // padded planes (edges repeated): no bounds checks in the inner loop
    auto pad = [&](auto&& value, std::vector<float>& dst) {
        dst.resize(size_t(Wp) * Hp);
        parallelRows(Hp, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const size_t sy = size_t(std::clamp(y - P, 0, H - 1)) * W;
                float* d = dst.data() + size_t(y) * Wp;
                for (int x = 0; x < Wp; ++x) d[x] = value(sy + std::clamp(x - P, 0, W - 1));
            }
        });
    };
    std::vector<float> R, D, IA, C[3];
    pad([&](size_t i) { return coc[i]; }, R);
    pad([&](size_t i) { return dn[i]; }, D);
    pad([&](size_t i) { return 1.f / sq(std::max(coc[i], 0.5f)); }, IA);
    // outside the picture: no weight (repeated edge pixels would spread the border's highlights as streaks)
    for (int y = 0; y < Hp; ++y) {
        for (int x = 0; x < Wp; ++x) {
            if (y < P || y >= P + H || x < P || x >= P + W) IA[size_t(y) * Wp + x] = 0.f;
        }
    }
    for (int c = 0; c < 3; ++c) pad([&](size_t i) { return rgb[c][i]; }, C[c]);

    // taps: the disc of radius reach + 0.5 (a sample at distance d reaches the pixel when its CoC > d - 0.5), visited
    // row by row so that each source row stays in the L1 cache
    const int rc = int(std::ceil(rmax)) + 1;
    int taps = 0;
    for (int dy = -rc; dy <= rc; ++dy) {
        for (int dx = -rc; dx <= rc; ++dx) taps += dx * dx + dy * dy <= sq(rmax + 0.5f);
    }

    // per tile: the largest CoC that can reach it, so sharp regions far from any blur use few taps
    constexpr int TW = 64, TH = 8;
    const int nx = (W + TW - 1) / TW, ny = (H + TH - 1) / TH;
    std::vector<float> tmax(size_t(nx) * ny, 0.f);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float& m = tmax[size_t(y / TH) * nx + x / TW];
            m = std::max(m, coc[size_t(y) * W + x]);
        }
    }
    const int kx = (rc + TW - 1) / TW, ky = (rc + TH - 1) / TH;
    std::vector<float> treach(size_t(nx) * ny);
    for (int ty = 0; ty < ny; ++ty) {
        for (int tx = 0; tx < nx; ++tx) {
            float reach = 0.f;
            for (int j = std::max(0, ty - ky); j <= std::min(ny - 1, ty + ky); ++j) {
                for (int i = std::max(0, tx - kx); i <= std::min(nx - 1, tx + kx); ++i) reach = std::max(reach, tmax[size_t(j) * nx + i]);
            }
            treach[size_t(ty) * nx + tx] = reach + 0.5f;
        }
    }

    std::vector<float> out[3];
    for (auto& o : out) o.resize(size_t(W) * H);
    for (int c = 0; c < 3; ++c) fg[c].assign(size_t(W) * H, 0.f);
    kappa.assign(size_t(W) * H, 0.f);
    parallelFor(nx * ny, [&](int t) {
        const int tx = t % nx, ty = t / nx;
        const int x0 = tx * TW, n = std::min(W, x0 + TW) - x0;
        const int y0 = ty * TH, y1 = std::min(H, y0 + TH);
        const float lim = treach[t], lim2 = lim * lim;
        const int ry = std::min(rc, int(lim));
        alignas(16) float ar[TW], ag[TW], ab[TW], aw[TW], rp[TW], dp[TW], df[TW], ip[TW];
        alignas(16) float fr[TW], fgr[TW], fb[TW], fw[TW];
        for (int y = y0; y < y1; ++y) {
            const size_t base = size_t(y + P) * Wp + size_t(x0 + P);
            for (int i = 0; i < n; ++i) {
                rp[i] = R[base + i];
                dp[i] = D[base + i] - kBehindEps;
                df[i] = D[base + i] + kBehindEps;
                ip[i] = IA[base + i];
                ar[i] = ag[i] = ab[i] = aw[i] = 0.f;
                fr[i] = fgr[i] = fb[i] = fw[i] = 0.f;
            }
            for (int dy = -ry; dy <= ry; ++dy) {
              const int rx = std::min(rc, int(std::sqrt(std::max(0.f, lim2 - float(dy * dy)))));
              for (int dx = -rx; dx <= rx; ++dx) {
                const ptrdiff_t o = ptrdiff_t(base) + ptrdiff_t(dy) * Wp + dx;
                const float dist = std::sqrt(float(dx * dx + dy * dy));
                const float* __restrict sr = R.data() + o;
                const float* __restrict sd = D.data() + o;
                const float* __restrict si = IA.data() + o;
                const float* __restrict s0 = C[0].data() + o;
                const float* __restrict s1 = C[1].data() + o;
                const float* __restrict s2 = C[2].data() + o;
                // every load unconditional and no short-circuit: the loop vectorizes (NEON, 4 pixels at a time)
#ifdef __clang__
#pragma clang loop vectorize(enable) interleave(enable)
#endif
                for (int i = 0; i < n; ++i) {
                    const float rs = sr[i], ds = sd[i], is = si[i], rpi = rp[i], ipi = ip[i];
                    const float c0 = s0[i], c1 = s1[i], c2 = s2[i];
                    // behind the pixel: spreads no further than the pixel's own CoC
                    const bool clip = (ds < dp[i]) & (rpi < rs);
                    const float reff = clip ? rpi : rs;
                    const float cov = std::min(1.f, std::max(0.f, reff - dist + 0.5f));
                    const float wgt = cov * (clip ? ipi : is);  // is = 0 outside the picture
                    ar[i] += wgt * c0;
                    ag[i] += wgt * c1;
                    ab[i] += wgt * c2;
                    aw[i] += wgt;
                    // in front of the pixel
                    const float wf = ds > df[i] ? wgt : 0.f;
                    fr[i] += wf * c0;
                    fgr[i] += wf * c1;
                    fb[i] += wf * c2;
                    fw[i] += wf;
                }
              }
            }
            const size_t row = size_t(y) * W + x0;
            for (int i = 0; i < n; ++i) {
                // the pixel's own sample always has cov >= 0.5
                const float inv = 1.f / aw[i];
                out[0][row + i] = ar[i] * inv;
                out[1][row + i] = ag[i] * inv;
                out[2][row + i] = ab[i] * inv;
                if (fw[i] > 0.f) {
                    const float invf = 1.f / fw[i];
                    fg[0][row + i] = fr[i] * invf;
                    fg[1][row + i] = fgr[i] * invf;
                    fg[2][row + i] = fb[i] * invf;
                    kappa[row + i] = std::min(1.f, fw[i] * float(1.0 / M_PI));
                }
            }
        }
    });
    for (int c = 0; c < 3; ++c) rgb[c].swap(out[c]);
    return taps;
}

// Mean over the (2r+1)^2 box around each pixel (clipped at the borders), in float: the column sums slide down a row
// at a time but are summed afresh every 32 rows (no error builds up), the row sums are direct (2r+1 vectorized passes
// over a row in the L1 cache).
// tmp: scratch (W x H; reused, as fresh pages cost more than the filter).
void boxMean(const float* src, float* dst, int W, int H, int r, std::vector<float>& tmp) {
    tmp.resize(size_t(W) * H);
    parallelRows(H, [&](int y0, int y1) {
        std::vector<float> acc(static_cast<size_t>(W));
        float* __restrict c = acc.data();
        int lo = 0, hi = -1;  // rows in acc
        for (int y = y0; y < y1; ++y) {
            const int nlo = std::max(0, y - r), nhi = std::min(H - 1, y + r);
            if ((y - y0) % 32 == 0) {
                std::copy_n(src + size_t(nlo) * W, W, c);
                for (int j = nlo + 1; j <= nhi; ++j) {
                    const float* __restrict sr = src + size_t(j) * W;
                    for (int x = 0; x < W; ++x) c[x] += sr[x];
                }
            } else {
                for (int j = hi + 1; j <= nhi; ++j) {
                    const float* __restrict sr = src + size_t(j) * W;
                    for (int x = 0; x < W; ++x) c[x] += sr[x];
                }
                for (int j = lo; j < nlo; ++j) {
                    const float* __restrict sr = src + size_t(j) * W;
                    for (int x = 0; x < W; ++x) c[x] -= sr[x];
                }
            }
            lo = nlo;
            hi = nhi;
            const float inv = 1.f / float(hi - lo + 1);
            float* __restrict t = tmp.data() + size_t(y) * W;
            for (int x = 0; x < W; ++x) t[x] = c[x] * inv;
        }
    });
    parallelRows(H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const float* __restrict t = tmp.data() + size_t(y) * W;
            float* __restrict d = dst + size_t(y) * W;
            const int a = std::min(r, W), b = std::max(a, W - r);  // [a, b): the whole window inside the row
            std::fill(d + a, d + b, 0.f);
            for (int k = -r; k <= r; ++k) {
                const float* __restrict tk = t + k;
                for (int x = a; x < b; ++x) d[x] += tk[x];
            }
            const float inv = 1.f / float(2 * r + 1);
            for (int x = a; x < b; ++x) d[x] *= inv;
            for (int x = 0; x < W; ++x) {
                if (x == a) x = b;
                if (x >= W) break;
                const int lo = std::max(0, x - r), hi = std::min(W - 1, x + r);
                float v = 0;
                for (int k = lo; k <= hi; ++k) v += t[k];
                d[x] = v / float(hi - lo + 1);
            }
        }
    });
}

// Colour guided filter (He, Sun, Tang) of the matte p, guided by the gamma colours I, at the working resolution. It
// returns the window-averaged linear model q = A . I + B, which step 6 evaluates with the full-resolution colours (the
// "fast guided filter"): where the matte is flat over the window A = 0 and B = the matte (no texture is copied);
// across an edge the matte follows the colour edge (rounded or stepped depth edges are squared back onto it), and
// where the colours do not tell the sides apart it stays soft.
void guidedMatte(const std::vector<float>* I, const std::vector<float>& p, int W, int H, int r, float eps,
                 std::vector<float>* A, std::vector<float>& B) {
    const size_t N = size_t(W) * H;
    // means of I (3), p, I*I (6), I*p (3), p*p
    constexpr int K = 14;
    std::vector<float> m[K];
    for (auto& v : m) v.resize(N);
    std::vector<float> tmp, prod(N);
    {
        int k = 0;
        auto mean = [&](auto&& f) {
            parallelRows(H, [&](int y0, int y1) {
                for (size_t i = size_t(y0) * W; i < size_t(y1) * W; ++i) prod[i] = f(i);
            });
            boxMean(prod.data(), m[k++].data(), W, H, r, tmp);
        };
        for (int c = 0; c < 3; ++c) mean([&](size_t i) { return I[c][i]; });
        mean([&](size_t i) { return p[i]; });
        for (int c = 0; c < 3; ++c) {
            for (int d = c; d < 3; ++d) mean([&](size_t i) { return I[c][i] * I[d][i]; });
        }
        for (int c = 0; c < 3; ++c) mean([&](size_t i) { return I[c][i] * p[i]; });
        mean([&](size_t i) { return p[i] * p[i]; });
    }
    for (int c = 0; c < 3; ++c) A[c].resize(N);
    B.resize(N);
    parallelRows(H, [&](int y0, int y1) {
        for (size_t i = size_t(y0) * W; i < size_t(y1) * W; ++i) {
            const float mr = m[0][i], mg = m[1][i], mb = m[2][i], mp = m[3][i];
            if (m[13][i] - mp * mp < 1e-5f) {  // flat matte over the window
                A[0][i] = A[1][i] = A[2][i] = 0.f;
                B[i] = mp;
                continue;
            }
            // covariance of I (+ eps) and of I with p
            const float srr = m[4][i] - mr * mr + eps, srg = m[5][i] - mr * mg, srb = m[6][i] - mr * mb;
            const float sgg = m[7][i] - mg * mg + eps, sgb = m[8][i] - mg * mb, sbb = m[9][i] - mb * mb + eps;
            const float cr = m[10][i] - mr * mp, cg = m[11][i] - mg * mp, cb = m[12][i] - mb * mp;
            // a = Sigma^-1 c (symmetric 3x3, by cofactors)
            const float irr = sgg * sbb - sgb * sgb, irg = sgb * srb - srg * sbb, irb = srg * sgb - sgg * srb;
            const float igg = srr * sbb - srb * srb, igb = srb * srg - srr * sgb, ibb = srr * sgg - srg * srg;
            const float inv = 1.f / (srr * irr + srg * irg + srb * irb);
            const float ar = (irr * cr + irg * cg + irb * cb) * inv;
            const float ag = (irg * cr + igg * cg + igb * cb) * inv;
            const float ab = (irb * cr + igb * cg + ibb * cb) * inv;
            A[0][i] = ar;
            A[1][i] = ag;
            A[2][i] = ab;
            B[i] = mp - ar * mr - ag * mg - ab * mb;
        }
    });
    std::vector<float>& t = prod;
    for (int c = 0; c < 3; ++c) {
        boxMean(A[c].data(), t.data(), W, H, r, tmp);
        A[c].swap(t);
    }
    boxMean(B.data(), t.data(), W, H, r, tmp);
    B.swap(t);
}

// Box average of the nv planes v weighted by wt (radius r) into out; where no weight is near, v itself.
void fillFrom(const std::vector<float>* v, int nv, const std::vector<float>& wt, int W, int H, int r,
              std::vector<float>* out) {
    const size_t N = size_t(W) * H;
    std::vector<float> mw(N), prod(N), tmp(N);
    boxMean(wt.data(), mw.data(), W, H, r, tmp);
    for (int c = 0; c < nv; ++c) {
        for (size_t i = 0; i < N; ++i) prod[i] = v[c][i] * wt[i];
        out[c].resize(N);
        boxMean(prod.data(), out[c].data(), W, H, r, tmp);
        for (size_t i = 0; i < N; ++i) out[c][i] = mw[i] > 1e-4f ? out[c][i] / mw[i] : v[c][i];
    }
}

} // namespace

void modelInput(const uint8_t* rgba, int w, int h, int stride, int rotation, uint8_t* out, int ow, int oh) {
    const bool swap = rotation == 90 || rotation == 270;
    const int pw = swap ? oh : ow, ph = swap ? ow : oh;  // the small picture, as stored
    const Taps tx = makeTaps(w, pw), ty = makeTaps(h, ph);
    std::vector<float> rows(size_t(h) * pw * 3);
    parallelRows(h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* src = rgba + size_t(y) * stride;
            float* d = rows.data() + size_t(y) * pw * 3;
            for (int x = 0; x < pw; ++x) {
                const float* wt = tx.w.data() + size_t(x) * tx.maxN;
                const uint8_t* s = src + size_t(tx.first[x]) * 4;
                float r = 0, g = 0, b = 0;
                for (int k = 0; k < tx.count[x]; ++k, s += 4) {
                    r += wt[k] * s[0];
                    g += wt[k] * s[1];
                    b += wt[k] * s[2];
                }
                d[x * 3] = r;
                d[x * 3 + 1] = g;
                d[x * 3 + 2] = b;
            }
        }
    });
    parallelRows(ph, [&](int y0, int y1) {
        for (int sy = y0; sy < y1; ++sy) {
            const float* wt = ty.w.data() + size_t(sy) * ty.maxN;
            for (int sx = 0; sx < pw; ++sx) {
                float v[3] = {0, 0, 0};
                for (int k = 0; k < ty.count[sy]; ++k) {
                    const float* s = rows.data() + (size_t(ty.first[sy] + k) * pw + sx) * 3;
                    for (int c = 0; c < 3; ++c) v[c] += wt[k] * s[c];
                }
                int ux, uy;  // this pixel in the upright ow x oh input
                switch (rotation) {
                    case 90: ux = ph - 1 - sy; uy = sx; break;
                    case 180: ux = pw - 1 - sx; uy = ph - 1 - sy; break;
                    case 270: ux = sy; uy = pw - 1 - sx; break;
                    default: ux = sx; uy = sy;
                }
                uint8_t* o = out + (size_t(uy) * ow + ux) * 4;
                for (int c = 0; c < 3; ++c) o[c] = uint8_t(std::clamp(v[c] + 0.5f, 0.f, 255.f));
                o[3] = 255;
            }
        }
    });
}

std::string render(uint8_t* rgba, int w, int h, int stride, const float* depth, int dw, int dh, int rotation,
                   const Params& p) {
    const auto t0 = Clock::now();
    const int s = std::max(1, int(std::lround(std::max(w, h) / 1000.0)));
    const int W = (w + s - 1) / s, H = (h + s - 1) / s;
    const size_t N = size_t(W) * H;
    const float rmax = std::clamp(p.blur, 0.f, 1.f) * kMaxRadius * float(std::max(w, h)) / float(s);
    if (rmax < 0.5f || w < 16 || h < 16 || dw < 2 || dh < 2) return "portrait: no blur";
    const bool dump = !p.dumpDir.empty();

    // 1. working image: linear light, clipped highlights boosted; gamma luma as the guide
    float lin[256], boost[256];
    const float k = 3.f * std::max(0.f, p.highlights);
    for (int v = 0; v < 256; ++v) {
        const float c = v / 255.f;
        lin[v] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        boost[v] = 1.f + k * sq(smoothstep(0.94f, 1.f, c));
    }
    std::vector<float> rgb[3], col[3];  // linear (boosted) for the blur; gamma 0..1 for colour likeness
    for (int c = 0; c < 3; ++c) {
        rgb[c].resize(N);
        col[c].resize(N);
    }
    std::vector<float> sharp(N);  // mean luma gradient at full resolution: where the lens focused
    parallelRows(H, [&](int y0, int y1) {
        for (int Y = y0; Y < y1; ++Y) {
            const int ya = Y * s, yb = std::min(h, ya + s);
            for (int X = 0; X < W; ++X) {
                const int xa = X * s, xb = std::min(w, xa + s);
                float r = 0, g = 0, b = 0;
                int gr = 0, gg = 0, gb = 0, grad = 0;
                for (int y = ya; y < yb; ++y) {
                    const uint8_t* px = rgba + size_t(y) * stride + size_t(xa) * 4;
                    const ptrdiff_t down = y + 1 < h ? ptrdiff_t(stride) : 0;
                    for (int x = xa; x < xb; ++x, px += 4) {
                        const int right = x + 1 < w ? 4 : 0;
                        const int l0 = 2 * px[0] + 5 * px[1] + px[2];
                        const int lx = 2 * px[right] + 5 * px[right + 1] + px[right + 2];
                        const int ly = 2 * px[down] + 5 * px[down + 1] + px[down + 2];
                        grad += std::abs(lx - l0) + std::abs(ly - l0);
                        const float f = boost[std::max(px[0], std::max(px[1], px[2]))];
                        r += lin[px[0]] * f;
                        g += lin[px[1]] * f;
                        b += lin[px[2]] * f;
                        gr += px[0];
                        gg += px[1];
                        gb += px[2];
                    }
                }
                const float inv = 1.f / float((yb - ya) * (xb - xa));
                const size_t i = size_t(Y) * W + X;
                rgb[0][i] = r * inv;
                rgb[1][i] = g * inv;
                rgb[2][i] = b * inv;
                col[0][i] = float(gr) * inv / 255.f;
                col[1][i] = float(gg) * inv / 255.f;
                col[2][i] = float(gb) * inv / 255.f;
                sharp[i] = float(grad) * inv / 8.f;
            }
        }
    });
    const double tPrep = msSince(t0);

    // 2. depth: back to the picture's orientation, normalized, joint bilateral upsampling to the working resolution
    const auto t1 = Clock::now();
    const bool swap = rotation == 90 || rotation == 270;
    const int gw = swap ? dh : dw, gh = swap ? dw : dh;
    std::vector<float> grid(size_t(gw) * gh);
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            int ux, uy;  // as modelInput placed this cell
            switch (rotation) {
                case 90: ux = gh - 1 - gy; uy = gx; break;
                case 180: ux = gw - 1 - gx; uy = gh - 1 - gy; break;
                case 270: ux = gy; uy = gw - 1 - gx; break;
                default: ux = gx; uy = gy;
            }
            grid[size_t(gy) * gw + gx] = depth[size_t(uy) * dw + ux];
        }
    }
    float lo, hi;
    {
        std::vector<float> sorted(grid);
        auto at = [&](double q) {
            auto it = sorted.begin() + std::ptrdiff_t(q * double(sorted.size() - 1));
            std::nth_element(sorted.begin(), it, sorted.end());
            return *it;
        };
        lo = at(0.01);
        hi = at(0.99);
    }
    if (!(hi - lo > 1e-6f)) return "portrait: flat depth map";
    for (auto& v : grid) v = std::clamp((v - lo) / (hi - lo), 0.f, 1.f);
    // each cell's colour: the working picture averaged over the cell
    std::vector<float> gcol[3];
    {
        const Taps tx = makeTaps(W, gw), ty = makeTaps(H, gh);
        std::vector<float> rows(size_t(H) * gw * 3);
        for (int Y = 0; Y < H; ++Y) {
            for (int x = 0; x < gw; ++x) {
                const float* wt = tx.w.data() + size_t(x) * tx.maxN;
                for (int c = 0; c < 3; ++c) {
                    const float* src = col[c].data() + size_t(Y) * W + tx.first[x];
                    float v = 0;
                    for (int k = 0; k < tx.count[x]; ++k) v += wt[k] * src[k];
                    rows[(size_t(Y) * gw + x) * 3 + c] = v;
                }
            }
        }
        for (auto& g : gcol) g.resize(size_t(gw) * gh);
        for (int gy = 0; gy < gh; ++gy) {
            const float* wt = ty.w.data() + size_t(gy) * ty.maxN;
            for (int gx = 0; gx < gw; ++gx) {
                for (int c = 0; c < 3; ++c) {
                    float v = 0;
                    for (int k = 0; k < ty.count[gy]; ++k) v += wt[k] * rows[(size_t(ty.first[gy] + k) * gw + gx) * 3 + c];
                    gcol[c][size_t(gy) * gw + gx] = v;
                }
            }
        }
    }
    std::vector<float> dn(N);
    const float invC = 1.f / (2.f * sq(std::max(0.01f, p.colorSigma)));
    parallelRows(H, [&](int y0, int y1) {
        for (int Y = y0; Y < y1; ++Y) {
            const float gyf = (Y + 0.5f) * gh / H - 0.5f;
            const int cy = int(std::lround(gyf));
            for (int X = 0; X < W; ++X) {
                const float gxf = (X + 0.5f) * gw / W - 0.5f;
                const int cx = int(std::lround(gxf));
                const size_t i = size_t(Y) * W + X;
                const float c0 = col[0][i], c1 = col[1][i], c2 = col[2][i];
                float sw = 0, sd = 0, bw = 0, bd = 0;
                for (int j = std::max(0, cy - 2); j <= std::min(gh - 1, cy + 2); ++j) {
                    for (int k = std::max(0, cx - 2); k <= std::min(gw - 1, cx + 2); ++k) {
                        const size_t g = size_t(j) * gw + k;
                        const float ws = expNeg(0.5f * (sq(k - gxf) + sq(j - gyf)));
                        const float d2 = sq(gcol[0][g] - c0) + sq(gcol[1][g] - c1) + sq(gcol[2][g] - c2);
                        const float wgt = ws * expNeg(d2 * invC);
                        sw += wgt;
                        sd += wgt * grid[g];
                        bw += ws;
                        bd += ws * grid[g];
                    }
                }
                // no cell of a like colour around: plain spatial interpolation
                dn[i] = sw > 1e-3f * bw ? sd / sw : bd / bw;
            }
        }
    });
    if (dump) writePgm(p.dumpDir + "/depth.pgm", dn.data(), W, H, 255.f);
    const double tDepth = msSince(t1);

    // 3. the subject's inverse depth
    auto medianIn = [&](float l, float t, float r, float b) {
        const int xa = std::clamp(int(l * W), 0, W - 1), xb = std::clamp(int(std::ceil(r * W)), xa + 1, W);
        const int ya = std::clamp(int(t * H), 0, H - 1), yb = std::clamp(int(std::ceil(b * H)), ya + 1, H);
        std::vector<float> v;
        v.reserve(size_t(xb - xa) * (yb - ya));
        for (int y = ya; y < yb; ++y) {
            for (int x = xa; x < xb; ++x) v.push_back(dn[size_t(y) * W + x]);
        }
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
        return v[v.size() / 2];
    };
    float focus;
    const char* how;
    float fx = -1, fy = -1;
    auto centreWeight = [&](int X, int Y) {
        float ux, uy;
        toUpright(rotation, (X + 0.5f) / W, (Y + 0.5f) / H, ux, uy);
        return std::exp(-0.5 * (sq((ux - 0.5f) / 0.25f) + sq((uy - 0.45f) / 0.3f))) * sq(sharp[size_t(Y) * W + X]);
    };
    if (p.focusX >= 0 && p.focusY >= 0) {
        fx = std::clamp(p.focusX, 0.f, 1.f);
        fy = std::clamp(p.focusY, 0.f, 1.f);
        const float rx = 0.015f, ry = 0.015f * W / H;
        focus = medianIn(fx - rx, fy - ry, fx + rx, fy + ry);
        how = "tap";
    } else if (!p.faces.empty()) {
        const RectF* best = &p.faces[0];
        for (const auto& f : p.faces) {
            if ((f.r - f.l) * (f.b - f.t) > (best->r - best->l) * (best->b - best->t)) best = &f;
        }
        // the face's middle (no hair or background at its corners)
        const float iw = (best->r - best->l) * 0.25f, ih = (best->b - best->t) * 0.25f;
        focus = medianIn(best->l + iw, best->t + ih, best->r - iw, best->b - ih);
        fx = (best->l + best->r) / 2;
        fy = (best->t + best->b) / 2;
        how = "face";
    } else {
        // what the camera focused on: a histogram of the inverse depth weighted by sharpness (squared: the sharpest
        // parts decide) and nearness to the centre (upright: a little above the middle); its weighted median
        constexpr int B = 256;
        std::vector<double> hist(B, 0.0);
        double total = 0;
        for (int Y = 0; Y < H; ++Y) {
            for (int X = 0; X < W; ++X) {
                const double g = centreWeight(X, Y);
                hist[std::min(B - 1, int(dn[size_t(Y) * W + X] * B))] += g;
                total += g;
            }
        }
        int bin = B / 2;
        if (total > 0) {
            double acc = 0;
            for (int i = 0; i < B; ++i) {
                acc += hist[i];
                if (acc >= total / 2) {
                    bin = i;
                    break;
                }
            }
        }
        focus = (bin + 0.5f) / B;
        how = "sharpness";
    }

    // from the subject to the far end (normalized: 0); at least minSpan, or the depth model's errors would be
    // magnified (a desk around an in-focus keyboard blurred like a cut-out)
    const float span = std::clamp(focus, std::clamp(p.minSpan, 0.05f, 1.f), 1.f);

    // the sharp band widened on the subject's own surface: the pixels reached from the subject without crossing a
    // depth step (not the background behind its outline) keep the depth range of their sharp parts sharp, up to
    // kMaxBand. The lens already shows them sharp, while the model's depth on them can be off: it sees partly
    // through glass, and a glass's body came out deeper than its rim and was blurred. Elsewhere the band is as set.
    const float behind = std::max(0.f, p.behind), front = std::max(0.f, p.front);
    float sBehind = behind, sFront = front;
    std::vector<uint8_t> seen(N, 0);  // the subject's surface
    {
        int sx, sy;
        if (fx >= 0) {
            // the tap or face, snapped to the nearest pixel at the subject's depth
            const int cx = std::clamp(int(fx * W), 0, W - 1), cy = std::clamp(int(fy * H), 0, H - 1);
            sx = cx;
            sy = cy;
            float best = 1e9f;
            for (int y = std::max(0, cy - 4); y <= std::min(H - 1, cy + 4); ++y) {
                for (int x = std::max(0, cx - 4); x <= std::min(W - 1, cx + 4); ++x) {
                    const float e = std::fabs(dn[size_t(y) * W + x] - focus);
                    if (e < best) best = e, sx = x, sy = y;
                }
            }
        } else {
            // the pixel that weighed most in the choice, at the subject's depth
            sx = W / 2;
            sy = H / 2;
            double best = -1;
            for (int Y = 0; Y < H; ++Y) {
                for (int X = 0; X < W; ++X) {
                    if (std::fabs(dn[size_t(Y) * W + X] - focus) > 1.f / 256) continue;
                    const double g = centreWeight(X, Y);
                    if (g > best) best = g, sx = X, sy = Y;
                }
            }
        }
        // flood fill over small depth steps, up to kSurface
        const float lo = focus - kSurface * span, hi = focus + kSurface * span;
        std::vector<int> queue;
        queue.reserve(N / 4);
        queue.push_back(sy * W + sx);
        seen[size_t(sy) * W + sx] = 1;
        constexpr int B = 256;
        std::vector<double> hist(B, 0.0);
        double total = 0;
        for (size_t qi = 0; qi < queue.size(); ++qi) {
            const int i = queue[qi], X = i % W, Y = i / W;
            const float d = dn[size_t(i)];
            const double g = sq(sharp[size_t(i)]);
            hist[std::min(B - 1, int(d * B))] += g;
            total += g;
            auto visit = [&](int j) {
                const float e = dn[size_t(j)];
                if (seen[size_t(j)] || e < lo || e > hi || std::fabs(e - d) > kDepthStep) return;
                seen[size_t(j)] = 1;
                queue.push_back(j);
            };
            if (X > 0) visit(i - 1);
            if (X + 1 < W) visit(i + 1);
            if (Y > 0) visit(i - W);
            if (Y + 1 < H) visit(i + W);
        }
        if (dump) {
            std::vector<float> m(N);
            for (size_t i = 0; i < N; ++i) m[i] = seen[i] ? 0.25f + 0.75f * std::min(1.f, sharp[i] / 40.f) : 0.f;
            writePgm(p.dumpDir + "/subject.pgm", m.data(), W, H, 255.f);
        }
        if (total > 0) {
            // the 10th and 90th percentiles of the sharpness-weighted depth
            double acc = 0;
            int b10 = -1, b90 = -1;
            for (int b = 0; b < B; ++b) {
                acc += hist[b];
                if (b10 < 0 && acc >= 0.1 * total) b10 = b;
                if (b90 < 0 && acc >= 0.9 * total) b90 = b;
            }
            sBehind = std::clamp((focus - b10 / float(B)) / span, behind, std::max(behind, kMaxBand));
            sFront = std::clamp(((b90 + 1) / float(B) - focus) / span, front, std::max(front, kMaxBand));
        }
    }

    // 4. CoC (working pixels) and the sharp/blurred matte
    std::vector<float> coc(N), alpha(N);
    const float range = std::max(0.02f, p.range);
    // on the subject's surface the blur starts later and rises faster, to meet the rest at kSurface (no seam where
    // the surface leaves the subject's depth)
    auto ramp = [&](float d, float band, float sBand, bool surface) {
        if (!surface || sBand <= band) return d > band ? (d - band) / range : 0.f;
        return d > sBand ? (d - sBand) / (kSurface - sBand) * (kSurface - band) / range : 0.f;
    };
    for (size_t i = 0; i < N; ++i) {
        const float d = (focus - dn[i]) / span;  // > 0: behind the subject
        const float c = d >= 0 ? ramp(d, behind, sBehind, seen[i]) : ramp(-d, front, sFront, seen[i]);
        coc[i] = std::min(1.f, c) * rmax;
        alpha[i] = smoothstep(0.25f, 1.25f, coc[i]);
    }
    if (dump) {
        writePgm(p.dumpDir + "/coc.pgm", coc.data(), W, H, 255.f / rmax);
        if (FILE* f = std::fopen((p.dumpDir + "/portrait.txt").c_str(), "w")) {
            std::fprintf(f, "%d %d %d %.4f %s %.4f %.4f %.3f\n", W, H, s, focus, how, fx, fy, rmax);
            std::fclose(f);
        }
    }

    // the matte at full resolution follows the picture's edges: a colour guided filter of the depth's matte
    const auto t2 = Clock::now();
    const int mr = std::clamp(p.matteRadius, 1, 16);
    std::vector<float> mA[3], mB;
    guidedMatte(col, alpha, W, H, mr, std::max(1e-6f, p.matteEps), mA, mB);
    std::vector<float> pure(N);  // 1: the pixel's whole neighbourhood is on the blurred side of the refined matte
    {
        std::vector<float> q(N);
        for (size_t i = 0; i < N; ++i)
            q[i] = std::clamp(mA[0][i] * col[0][i] + mA[1][i] * col[1][i] + mA[2][i] * col[2][i] + mB[i], 0.f, 1.f);
        if (dump) writePgm(p.dumpDir + "/matte.pgm", q.data(), W, H, 255.f);
        parallelRows(H, [&](int y0, int y1) {
            for (int Y = y0; Y < y1; ++Y) {
                for (int X = 0; X < W; ++X) {
                    float m = 1.f;
                    for (int j = std::max(0, Y - 1); j <= std::min(H - 1, Y + 1); ++j) {
                        for (int k = std::max(0, X - 1); k <= std::min(W - 1, X + 1); ++k) m = std::min(m, q[size_t(j) * W + k]);
                    }
                    pure[size_t(Y) * W + X] = smoothstep(0.5f, 1.f, m);
                }
            }
        });
    }
    // blurred pixels at the subject's edge hold some of the subject's light (working pixels average across the edge,
    // and the depth edge is not exactly on it): their colour is taken from the pure blurred pixels around before they
    // spread, or the subject would glow into the background
    {
        std::vector<float> wt(N), fill[3];
        for (size_t i = 0; i < N; ++i) wt[i] = coc[i] > 0.f ? pure[i] : 0.f;
        fillFrom(rgb, 3, wt, W, H, 3, fill);
        for (size_t i = 0; i < N; ++i) {
            if (coc[i] > 0.f && pure[i] < 1.f) {
                for (int c = 0; c < 3; ++c) rgb[c][i] = fill[c][i] + pure[i] * (rgb[c][i] - fill[c][i]);
            }
        }
    }
    const double tMatte = msSince(t2);

    // 5. blur
    const auto t2b = Clock::now();
    std::vector<float> fg[3], kappa;
    const int taps = gatherBlur(W, H, rmax, coc, dn, rgb, fg, kappa);
    // back to 8-bit sRGB values: boosted highlights rolled off smoothly into white
    {
        constexpr int L = 4096;
        std::vector<float> enc(L + 1);
        for (int i = 0; i <= L; ++i) {
            const float v = float(i) / L;
            enc[i] = 255.f * (v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f);
        }
        auto encode = [&](float v) {
            if (v > 0.9f) v = 0.9f + 0.1f * (1.f - std::exp(-(v - 0.9f) / 0.1f));
            const float f = std::clamp(v, 0.f, 1.f) * L;
            const int j = std::min(int(f), L - 1);
            return enc[j] + (enc[j + 1] - enc[j]) * (f - j);
        };
        parallelRows(H, [&](int y0, int y1) {
            for (size_t i = size_t(y0) * W; i < size_t(y1) * W; ++i) {
                for (int c = 0; c < 3; ++c) {
                    rgb[c][i] = encode(rgb[c][i]);
                    // the foreground layer premultiplied by its coverage (for interpolation)
                    fg[c][i] = kappa[i] > 0.f ? encode(fg[c][i]) * kappa[i] : 0.f;
                }
            }
        });
    }
    if (dump) writePpm(p.dumpDir + "/blur.ppm", rgb[0].data(), rgb[1].data(), rgb[2].data(), W, H);
    const double tBlur = msSince(t2b);

    // 6. full resolution: matte from the working matte by colour likeness, blurred image premultiplied by it, the
    //    blurred foreground drawn over sharp pixels by its coverage
    const auto t3 = Clock::now();
    // the blurred background, carried a little way in behind the subject (pixels on the matte's soft edge mix the
    // sharp picture with what is behind the subject, not with the subject's own working pixels)
    {
        std::vector<float> wt(N), fill[3];
        for (size_t i = 0; i < N; ++i) wt[i] = alpha[i] * pure[i];
        fillFrom(rgb, 3, wt, W, H, 2 * mr + 1, fill);
        for (size_t i = 0; i < N; ++i) {
            if (wt[i] < 1.f) {
                for (int c = 0; c < 3; ++c) rgb[c][i] = fill[c][i] + wt[i] * (rgb[c][i] - fill[c][i]);
            }
        }
    }
    std::vector<int> xi(w);
    std::vector<float> xf(w);
    for (int x = 0; x < w; ++x) {
        const float u = std::clamp((x + 0.5f) / s - 0.5f, 0.f, float(W - 1));
        xi[x] = std::min(int(u), std::max(0, W - 2));
        xf[x] = W > 1 ? u - xi[x] : 0.f;
    }
    parallelRows(h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const float v = std::clamp((y + 0.5f) / s - 0.5f, 0.f, float(H - 1));
            const int j0 = std::min(int(v), std::max(0, H - 2)), j1 = std::min(j0 + 1, H - 1);
            const float fy2 = H > 1 ? v - j0 : 0.f;
            uint8_t* row = rgba + size_t(y) * stride;
            for (int x = 0; x < w; ++x) {
                uint8_t* px = row + size_t(x) * 4;
                const int i0 = xi[x], i1 = std::min(i0 + 1, W - 1);
                const float ax = xf[x];
                const size_t a[4] = {size_t(j0) * W + i0, size_t(j0) * W + i1, size_t(j1) * W + i0, size_t(j1) * W + i1};
                const float bil[4] = {(1 - ax) * (1 - fy2), ax * (1 - fy2), (1 - ax) * fy2, ax * fy2};
                const float k = kappa[a[0]] * bil[0] + kappa[a[1]] * bil[1] + kappa[a[2]] * bil[2] + kappa[a[3]] * bil[3];
                // the matte: the guided filter's linear model evaluated with this pixel's colour
                float am = 0, lr = 0, lg = 0, lb = 0;
                for (int n = 0; n < 4; ++n) {
                    am += bil[n] * mB[a[n]];
                    lr += bil[n] * mA[0][a[n]];
                    lg += bil[n] * mA[1][a[n]];
                    lb += bil[n] * mA[2][a[n]];
                }
                if (lr != 0.f || lg != 0.f || lb != 0.f) am += (lr * px[0] + lg * px[1] + lb * px[2]) * (1.f / 255.f);
                am = std::clamp(am, 0.f, 1.f);
                if (am <= 0.002f && k <= 0.002f) continue;
                for (int c = 0; c < 3; ++c) {
                    // sharp, under the blurred foreground's veil
                    const auto& f = fg[c];
                    const float sharpC = px[c] * (1.f - k) + f[a[0]] * bil[0] + f[a[1]] * bil[1] + f[a[2]] * bil[2] + f[a[3]] * bil[3];
                    const auto& pl = rgb[c];
                    const float bl = pl[a[0]] * bil[0] + pl[a[1]] * bil[1] + pl[a[2]] * bil[2] + pl[a[3]] * bil[3];
                    px[c] = uint8_t(std::clamp(sharpC + am * (bl - sharpC) + 0.5f, 0.f, 255.f));
                }
            }
        }
    });
    const double tCompose = msSince(t3);

    char log[320];
    std::snprintf(log, sizeof log,
                  "portrait %dx%d (work %dx%d /%d): subject %.3f (%s, its surface sharp -%.2f +%.2f), blur radius %.1f px (%d taps); prep %.0f, "
                  "depth %.0f, matte %.0f, blur %.0f, compose %.0f ms",
                  w, h, W, H, s, focus, how, sBehind, sFront, rmax * s, taps, tPrep, tDepth, tMatte, tBlur, tCompose);
    return log;
}

} // namespace xp::portrait
