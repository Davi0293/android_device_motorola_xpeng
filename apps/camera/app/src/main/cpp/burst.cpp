#include "burst.h"
#include "par.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace xp {
namespace {

constexpr int kTile = 32;  // full-resolution merge/alignment tile
constexpr int kStep = 16;  // 50% overlap
constexpr int kLevels = 4; // pyramid levels below full resolution (1/2 .. 1/16)
constexpr float kPi = 3.14159265358979f;

double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void downsample2(const Plane& src, Plane& dst) {
    dst.resize(std::max(1, src.w / 2), std::max(1, src.h / 2));
    parallelFor(dst.h, [&](int y) {
        const uint8_t* a = src.row(std::min(2 * y, src.h - 1));
        const uint8_t* b = src.row(std::min(2 * y + 1, src.h - 1));
        uint8_t* d = dst.row(y);
        for (int x = 0; x < dst.w; ++x) {
            int x0 = 2 * x, x1 = std::min(2 * x + 1, src.w - 1);
            d[x] = uint8_t((a[x0] + a[x1] + b[x0] + b[x1] + 2) >> 2);
        }
    });
}

// Sum of absolute differences of a W x W window of `a` at (ax, ay) against `b` shifted by (dx, dy).
// W is 8, 16 or 32 (NEON: 16-bit lanes hold up to 32 rows x 4 loads x 255).
int sad(const Plane& a, const Plane& b, int ax, int ay, int W, int dx, int dy, int limit) {
    int s = 0;
    const bool inside = ax >= 0 && ay >= 0 && ax + W <= a.w && ay + W <= a.h && ax + dx >= 0 && ay + dy >= 0 &&
                        ax + dx + W <= b.w && ay + dy + W <= b.h;
    if (inside) {
#if defined(__ARM_NEON)
        uint16x8_t acc = vdupq_n_u16(0);
        const uint8_t* ra = a.row(ay) + ax;
        const uint8_t* rb = b.row(ay + dy) + ax + dx;
        for (int j = 0; j < W; ++j, ra += a.w, rb += b.w)
            for (int i = 0; i < W; i += 8) acc = vabal_u8(acc, vld1_u8(ra + i), vld1_u8(rb + i));
        return int(vaddlvq_u16(acc));
#else
        for (int j = 0; j < W; ++j) {
            const uint8_t* ra = a.row(ay + j) + ax;
            const uint8_t* rb = b.row(ay + j + dy) + ax + dx;
            for (int i = 0; i < W; ++i) s += std::abs(int(ra[i]) - int(rb[i]));
            if (s >= limit) return s;
        }
#endif
    } else {
        for (int j = 0; j < W; ++j) {
            for (int i = 0; i < W; ++i) s += std::abs(a.at(ax + i, ay + j) - b.at(ax + i + dx, ay + j + dy));
            if (s >= limit) return s;
        }
    }
    return s;
}

// How much a candidate must beat the predicted vector by, per step. `self` is the reference window's SAD against
// itself shifted by one pixel (structure + noise), `best` the SAD at the prediction (noise if it is right).
// Textured windows (self >> best) move on a 10% win; flat ones, where every candidate's SAD is noise, need 33%.
inline int movePenalty(int W, int best, int self) {
    if (best >= (1 << 29)) return 0;
    const float ratio = float(self) / float(std::max(1, best));
    const float frac = std::clamp(0.33f / std::max(ratio, 1e-3f), 0.10f, 0.33f);
    return std::max(W * W / 4, int(float(best) * frac));
}

// SAD of a window against the same plane shifted by one pixel right and down (averaged).
int selfSad(const Plane& a, int ax, int ay, int W) {
    const int sx = ax + W + 1 <= a.w ? 1 : -1, sy = ay + W + 1 <= a.h ? 1 : -1;
    return (sad(a, a, ax, ay, W, sx, 0, 1 << 30) + sad(a, a, ax, ay, W, 0, sy, 1 << 30)) / 2;
}

inline float window(int i, int size) {
    float s = std::sin(kPi * (float(i) + 0.5f) / float(size));
    return s * s;
}

inline uint8_t clamp8(float v) {
    return uint8_t(v <= 0.f ? 0 : (v >= 255.f ? 255 : int(v + 0.5f)));
}

} // namespace

Burst::Burst(int width, int height, int maxFrames)
    : w_(width & ~1), h_(height & ~1), maxFrames_(maxFrames) {
    gx_ = (w_ + kStep - 1) / kStep + 1;
    gy_ = (h_ + kStep - 1) / kStep + 1;
    frames_.reserve(maxFrames);
}

bool Burst::addFrame(const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v, int uvRowStride,
                     int uvPixelStride) {
    if (int(frames_.size()) >= maxFrames_) return false;
    return copyFrame(frames_, y, yRowStride, u, v, uvRowStride, uvPixelStride);
}

bool Burst::addShortFrame(const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v, int uvRowStride,
                          int uvPixelStride) {
    if (int(short_.size()) >= maxFrames_) return false;
    return copyFrame(short_, y, yRowStride, u, v, uvRowStride, uvPixelStride);
}

bool Burst::copyFrame(std::vector<Frame>& set, const uint8_t* y, int yRowStride, const uint8_t* u, const uint8_t* v,
                      int uvRowStride, int uvPixelStride) {
    if (!y || !u || !v || uvPixelStride < 1) return false;
    Frame f;
    f.y.resize(w_, h_);
    f.u.resize(w_ / 2, h_ / 2);
    f.v.resize(w_ / 2, h_ / 2);
    for (int r = 0; r < h_; ++r) std::memcpy(f.y.row(r), y + size_t(r) * yRowStride, w_);
    for (int r = 0; r < h_ / 2; ++r) {
        const uint8_t* su = u + size_t(r) * uvRowStride;
        const uint8_t* sv = v + size_t(r) * uvRowStride;
        uint8_t* du = f.u.row(r);
        uint8_t* dv = f.v.row(r);
        if (uvPixelStride == 1) {
            std::memcpy(du, su, w_ / 2);
            std::memcpy(dv, sv, w_ / 2);
        } else {
            for (int x = 0; x < w_ / 2; ++x) {
                du[x] = su[x * uvPixelStride];
                dv[x] = sv[x * uvPixelStride];
            }
        }
    }
    buildPyramid(f);
    // share of clipped highlights (on the 1/4 level): decides whether an HDR short set is worth capturing
    {
        const Plane& q = f.pyr[1];
        size_t clipped = 0;
        for (const uint8_t v : q.px) clipped += v >= 250;
        lastClip_ = float(clipped) / float(std::max<size_t>(1, q.px.size()));
    }
    set.push_back(std::move(f));
    return true;
}

void Burst::buildPyramid(Frame& f) {
    f.pyr.resize(kLevels);
    downsample2(f.y, f.pyr[0]);
    for (int l = 1; l < kLevels; ++l) downsample2(f.pyr[l - 1], f.pyr[l]);
}

// Sharpest of the first `candidates` frames (photo: the first three, closest to the shutter press; night: all, as
// long exposures blur some of them).
int Burst::pickReference(const std::vector<Frame>& fr, int candidates) const {
    int best = 0;
    double bestScore = -1;
    for (int k = 0; k < std::min<int>(std::max(1, candidates), int(fr.size())); ++k) {
        const Plane& p = fr[k].pyr[0];
        double score = 0;
        for (int y = p.h / 8; y < p.h * 7 / 8; y += 2) {
            const uint8_t* r = p.row(y);
            const uint8_t* up = p.row(y - 1);
            const uint8_t* dn = p.row(y + 1);
            for (int x = p.w / 8; x < p.w * 7 / 8; ++x)
                score += std::abs(4 * r[x] - r[x - 1] - r[x + 1] - up[x] - dn[x]);
        }
        if (score > bestScore) {
            bestScore = score;
            best = k;
        }
    }
    return best;
}

// Global translation of `alt` against `ref`, in full-resolution pixels: brute force at 1/8, then refined level by
// level. Handheld bursts move mostly as a whole; this is every tile's default vector.
Burst::Vec Burst::globalShift(const Frame& ref, const Frame& alt) const {
    // the 10% inset is wider than any shift searched at each level, so no bounds checks are needed inside
    auto regionSad = [](const Plane& a, const Plane& b, int dx, int dy, int step) {
        const int x0 = a.w / 10, x1 = a.w - a.w / 10, y0 = a.h / 10, y1 = a.h - a.h / 10;
        if (std::abs(dx) >= x0 || std::abs(dy) >= y0) return long(1) << 60;
        long s = 0;
        for (int y = y0; y < y1; y += step) {
            const uint8_t* ra = a.row(y) + x0;
            const uint8_t* rb = b.row(y + dy) + x0 + dx;
            int rs = 0;
            if (step == 1) {
                for (int x = 0; x < x1 - x0; ++x) rs += std::abs(int(ra[x]) - int(rb[x]));
            } else {
                for (int x = 0; x < x1 - x0; x += step) rs += std::abs(int(ra[x]) - int(rb[x]));
            }
            s += rs;
        }
        return s;
    };
    auto search = [&](const Plane& a, const Plane& b, int cx, int cy, int r, int step) {
        long best = -1;
        int bx = cx, by = cy;
        for (int dy = cy - r; dy <= cy + r; ++dy)
            for (int dx = cx - r; dx <= cx + r; ++dx) {
                long s = regionSad(a, b, dx, dy, step);
                if (best < 0 || s < best) {
                    best = s;
                    bx = dx;
                    by = dy;
                }
            }
        return std::pair<int, int>(bx, by);
    };
    auto [x2, y2] = search(ref.pyr[2], alt.pyr[2], 0, 0, 12, 2);
    auto [x1, y1] = search(ref.pyr[1], alt.pyr[1], 2 * x2, 2 * y2, 2, 2);
    auto [x0, y0] = search(ref.pyr[0], alt.pyr[0], 2 * x1, 2 * y1, 2, 3);
    auto [xf, yf] = search(ref.y, alt.y, 2 * x0, 2 * y0, 1, 5);
    return Vec{int16_t(xf), int16_t(yf)};
}

void Burst::align(const Frame& ref, const Frame& alt, std::vector<Vec>& out) const {
    const int n = gx_ * gy_;
    std::vector<Vec> coarse(n), cur(n);
    constexpr int kInf = 1 << 30;
    const Vec global = globalShift(ref, alt);
#ifdef XP_HOST_DEBUG
    std::fprintf(stderr, "  global shift (%d,%d)\n", global.x, global.y);
#endif
    for (int l = kLevels - 1; l >= 0; --l) {
        const int sc = 1 << (l + 1);
        const int W = std::max(8, kTile / sc);
        const int R = (l == kLevels - 1) ? 4 : 2;
        // at coarse levels neighbouring tiles see the same pixels: search once per g x g group of tiles
        const int g = std::max(1, sc / 2);
        const int ggx = (gx_ + g - 1) / g, ggy = (gy_ + g - 1) / g;
        const Plane& a = ref.pyr[l];
        const Plane& b = alt.pyr[l];
        parallelFor(ggy, [&](int gyi) {
            for (int gxi = 0; gxi < ggx; ++gxi) {
                const int tx = gxi * g, ty = gyi * g;
                // window centred on the group, kept inside the image so every SAD takes the fast path
                const int centreX = (tx * kStep - kStep + (g * kStep + kStep) / 2) / sc;
                const int centreY = (ty * kStep - kStep + (g * kStep + kStep) / 2) / sc;
                const int cx = std::clamp(centreX - W / 2, 0, a.w - W);
                const int cy = std::clamp(centreY - W / 2, 0, a.h - W);
                auto cost = [&](int dx, int dy, int limit) {
                    if (cx + dx < 0 || cy + dy < 0 || cx + dx + W > b.w || cy + dy + W > b.h) return kInf;
                    return sad(a, b, cx, cy, W, dx, dy, limit);
                };
                // Stay on the prediction unless something is clearly better: in flat areas every candidate's SAD
                // is noise (all within a few %), real motion drops it by far more. A change must win by 1/4 per
                // window pixel or 10% of the predicted SAD, per step.
                // default: the global motion at this scale
                int bx = int(std::lround(float(global.x) / float(sc)));
                int by = int(std::lround(float(global.y) / float(sc)));
                int best = cost(bx, by, kInf);
                const int penalty = movePenalty(W, best, selfSad(a, cx, cy, W));
                int bestScore = best;
                if (l < kLevels - 1) {
                    // this tile's and its neighbours' vectors from the coarser level (local motion)
                    const int nb[5][2] = {{0, 0}, {-g, 0}, {g, 0}, {0, -g}, {0, g}};
                    for (auto& o : nb) {
                        int ntx = std::clamp(tx + o[0], 0, gx_ - 1), nty = std::clamp(ty + o[1], 0, gy_ - 1);
                        const Vec& c = coarse[nty * gx_ + ntx];
                        if (2 * c.x == bx && 2 * c.y == by) continue;
                        int s = cost(2 * c.x, 2 * c.y, bestScore - penalty);
                        if (s + penalty < bestScore) {
                            bestScore = s + penalty;
                            bx = 2 * c.x;
                            by = 2 * c.y;
                        }
                    }
                }
                const int ox = bx, oy = by;
                for (int dy = -R; dy <= R; ++dy)
                    for (int dx = -R; dx <= R; ++dx) {
                        if (!dx && !dy) continue;
                        const int pen = penalty * std::max(std::abs(dx), std::abs(dy));
                        int s = cost(ox + dx, oy + dy, bestScore - pen);
                        if (s + pen < bestScore) {
                            bestScore = s + pen;
                            bx = ox + dx;
                            by = oy + dy;
                        }
                    }
                const Vec v{int16_t(bx), int16_t(by)};
                for (int j = ty; j < std::min(gy_, ty + g); ++j)
                    for (int i = tx; i < std::min(gx_, tx + g); ++i) cur[j * gx_ + i] = v;
            }
        });
        std::swap(coarse, cur);
#ifdef XP_HOST_DEBUG
        {
            int zero = 0, mx = 0;
            for (const Vec& v : coarse) {
                zero += !v.x && !v.y;
                mx = std::max({mx, std::abs(int(v.x)), std::abs(int(v.y))});
            }
            std::fprintf(stderr, "  level %d (1/%d): zero %.0f%% max %d (global here %ld,%ld)\n", l, sc,
                         100.0 * zero / n, mx, std::lround(float(global.x) / sc), std::lround(float(global.y) / sc));
        }
#endif
    }
    // full-resolution refinement (+-1 around twice the 1/2-level vector)
    out.resize(n);
    parallelFor(gy_, [&](int ty) {
        for (int tx = 0; tx < gx_; ++tx) {
            const int idx = ty * gx_ + tx;
            const int x0 = std::clamp(tx * kStep - kStep, 0, w_ - kTile);
            const int y0 = std::clamp(ty * kStep - kStep, 0, h_ - kTile);
            auto cost = [&](int dx, int dy, int limit) {
                if (x0 + dx < 0 || y0 + dy < 0 || x0 + dx + kTile > w_ || y0 + dy + kTile > h_) return kInf;
                return sad(ref.y, alt.y, x0, y0, kTile, dx, dy, limit);
            };
            // default: the exact global vector; the tile's own (1/2-level) vector +-1 must win clearly
            int bx = global.x, by = global.y;
            int best = cost(bx, by, kInf);
            const int penalty = movePenalty(kTile, best, selfSad(ref.y, x0, y0, kTile));
            const int ox = 2 * coarse[idx].x, oy = 2 * coarse[idx].y;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    if (ox + dx == global.x && oy + dy == global.y) continue;
                    int s = cost(ox + dx, oy + dy, best - penalty);
                    if (s + penalty < best) {
                        best = s + penalty;
                        bx = ox + dx;
                        by = oy + dy;
                    }
                }
            out[idx] = {int16_t(bx), int16_t(by)};
        }
    });
#ifdef XP_HOST_DEBUG
    static int calls = 0;
    if (calls++ == 0) {
        // map of frame 1's vectors relative to the global one: '.' equal, 'o' within 2 px, '#' further
        for (int ty = 0; ty < gy_; ty += 8) {
            for (int tx = 0; tx < gx_; tx += 4) {
                const Vec& v = out[ty * gx_ + tx];
                int m = std::max(std::abs(int(v.x) - global.x), std::abs(int(v.y) - global.y));
                std::fputc(m == 0 ? '.' : (m <= 2 ? 'o' : '#'), stderr);
            }
            std::fputc('\n', stderr);
        }
    }
#endif
}

// Noise of one frame, from aligned frame differences (var(diff) = 2 sigma^2), per luma level. Moving or
// misaligned pixels are excluded by keeping the lowest 80% of |diff| in each level bin.
void Burst::estimateNoise(const Frame& ref, const Frame& alt, const std::vector<Vec>& disp) {
    std::vector<uint32_t> hist(16 * 256, 0), chist(256, 0), bhist(16 * 256, 0);
    for (int y = 8; y < h_ - 8; y += 3) {
        const int ty = y / kStep + 1; // the tile whose first half holds y
        for (int x = 8; x < w_ - 8; x += 3) {
            const int tx = x / kStep + 1;
            const Vec& d = disp[std::min(ty, gy_ - 1) * gx_ + std::min(tx, gx_ - 1)];
            int r = ref.y.at(x, y);
            int a = alt.y.at(x + d.x, y + d.y);
            hist[(r >> 4) * 256 + std::min(255, std::abs(r - a))]++;
            // 3x3 means of both, in quarter steps (|mean diff| * 4)
            int sr = 0, sa = 0;
            for (int b = -1; b <= 1; ++b)
                for (int c = -1; c <= 1; ++c) {
                    sr += ref.y.at(x + c, y + b);
                    sa += alt.y.at(x + d.x + c, y + d.y + b);
                }
            bhist[std::min(15, (sr / 9) >> 4) * 256 + std::min(255, std::abs(sr - sa) * 4 / 9)]++;
            if ((x & 1) == 0 && (y & 1) == 0) {
                int cu = ref.u.at(x / 2, y / 2) - alt.u.at((x + d.x) / 2, (y + d.y) / 2);
                chist[std::min(255, std::abs(cu))]++;
            }
        }
    }
    auto truncatedVar = [](const uint32_t* h, uint64_t total) -> float {
        // mean of d^2 over the lowest 80% of |d|, corrected for the truncation of a normal distribution
        uint64_t keep = uint64_t(total * 0.8), seen = 0;
        double sum = 0;
        for (int d = 0; d < 256 && seen < keep; ++d) {
            uint64_t c = std::min<uint64_t>(h[d], keep - seen);
            sum += double(c) * d * d;
            seen += c;
        }
        double tmean = seen ? sum / double(seen) : 0;
        return float(tmean / 0.4377 / 2.0); // per-frame variance
    };
    float var[16];
    bool ok[16];
    for (int b = 0; b < 16; ++b) {
        uint64_t total = 0;
        for (int d = 0; d < 256; ++d) total += hist[b * 256 + d];
        ok[b] = total >= 400;
        var[b] = ok[b] ? std::max(0.25f, truncatedVar(&hist[b * 256], total)) : 0.f;
    }
    // fill sparse bins from the nearest measured one
    for (int b = 0; b < 16; ++b) {
        if (ok[b]) continue;
        for (int r = 1; r < 16; ++r) {
            if (b - r >= 0 && ok[b - r]) { var[b] = var[b - r]; break; }
            if (b + r < 16 && ok[b + r]) { var[b] = var[b + r]; break; }
        }
        if (var[b] <= 0.f) var[b] = 4.f;
    }
    std::memcpy(lumaVar_, var, sizeof(var));
    // variance of the 3x3-mean difference (both frames' noise), same truncation; histogram is in 1/4 steps
    float bvar[16];
    bool bok[16];
    for (int b = 0; b < 16; ++b) {
        uint64_t total = 0;
        for (int d = 0; d < 256; ++d) total += bhist[b * 256 + d];
        bok[b] = total >= 400;
        // truncatedVar halves its result (per frame); undo that and the 1/4 scale
        bvar[b] = bok[b] ? std::max(0.02f, truncatedVar(&bhist[b * 256], total) * 2.f / 16.f) : 0.f;
    }
    for (int b = 0; b < 16; ++b) {
        if (bok[b]) continue;
        for (int r = 1; r < 16; ++r) {
            if (b - r >= 0 && bok[b - r]) { bvar[b] = bvar[b - r]; break; }
            if (b + r < 16 && bok[b + r]) { bvar[b] = bvar[b + r]; break; }
        }
        if (bvar[b] <= 0.f) bvar[b] = var[b] * 2.f / 9.f;
    }
    std::memcpy(boxVar_, bvar, sizeof(bvar));
    uint64_t ctotal = 0;
    for (auto c : chist) ctotal += c;
    chromaVar_ = ctotal ? std::max(0.25f, truncatedVar(chist.data(), ctotal)) : 4.f;
}

// Aligns and merges one set of frames (same exposure) into float planes. Leaves the set's noise model in
// lumaVar_/boxVar_/chromaVar_. Returns a log fragment.
std::string Burst::mergeSet(std::vector<Frame>& fr, const MergeParams& p, int refCandidates, std::vector<float>& outY,
                            std::vector<float>& outU, std::vector<float>& outV) {
    auto t0 = std::chrono::steady_clock::now();
    const int N = int(fr.size());
    const int refIdx = pickReference(fr, refCandidates);
    if (refIdx != 0) std::swap(fr[0], fr[refIdx]);
    const Frame& ref = fr[0];

    // --- alignment ----------------------------------------------------------------------------------------
    std::vector<std::vector<Vec>> disp(N);
    for (int k = 1; k < N; ++k) align(ref, fr[k], disp[k]);
    double tAlign = msSince(t0);
    std::string vecStats;
    if (N > 1) {
        // displacement statistics of frame 1 (debugging aid)
        int zero = 0, maxMag = 0;
        std::vector<int> hist(65 * 65, 0);
        for (const Vec& v : disp[1]) {
            if (!v.x && !v.y) ++zero;
            maxMag = std::max({maxMag, std::abs(int(v.x)), std::abs(int(v.y))});
            if (std::abs(v.x) <= 32 && std::abs(v.y) <= 32) hist[(v.y + 32) * 65 + v.x + 32]++;
        }
        int mode = int(std::max_element(hist.begin(), hist.end()) - hist.begin());
        char vb[160];
        std::snprintf(vb, sizeof(vb), " vec1: zero=%.0f%% mode=(%d,%d) %.0f%% max=%d", 100.0 * zero / disp[1].size(),
                      mode % 65 - 32, mode / 65 - 32, 100.0 * hist[mode] / disp[1].size(), maxMag);
        vecStats = vb;
    }
    if (N > 1) estimateNoise(ref, fr[1], disp[1]);

    // --- merge: per tile, per pixel temporal Wiener filter, windowed overlap-add ------------------------------
    outY.assign(size_t(w_) * h_, 0.f);
    outU.assign(size_t(w_ / 2) * (h_ / 2), 0.f);
    outV.assign(size_t(w_ / 2) * (h_ / 2), 0.f);
    float win[kTile], winC[kTile / 2];
    for (int i = 0; i < kTile; ++i) win[i] = window(i, kTile);
    for (int i = 0; i < kTile / 2; ++i) winC[i] = window(i, kTile / 2);
    const float c = p.strength;
    const int cwid = w_ / 2, chei = h_ / 2;

    // Merge per non-overlapping 16x16 block. Each block lies in the second half of tile (bx, by) and the first
    // half of its right/lower neighbours; the four tiles' raised-cosine windows sum to 1 there. Blending the
    // per-tile results is the same as merging once per distinct displacement and weighting by the windows of the
    // tiles that share it, which is a single merge in the usual case (all four agree).
    constexpr int BS = kStep;     // luma block
    constexpr int BB = BS + 2;    // with a 1-pixel border for the 3x3 means
    constexpr int CB = BS / 2;    // chroma block
    const int nbx = (w_ + BS - 1) / BS, nby = (h_ + BS - 1) / BS;
    auto loadBlock = [&](const Plane& pl, int bx0, int by0, int* dstBlock) {
        if (bx0 >= 0 && by0 >= 0 && bx0 + BB <= pl.w && by0 + BB <= pl.h) {
            for (int j = 0; j < BB; ++j) {
                const uint8_t* r = pl.row(by0 + j) + bx0;
                for (int i = 0; i < BB; ++i) dstBlock[j * BB + i] = r[i];
            }
        } else {
            for (int j = 0; j < BB; ++j)
                for (int i = 0; i < BB; ++i) dstBlock[j * BB + i] = pl.at(bx0 + i, by0 + j);
        }
    };
    auto box3 = [&](const int* src, int* dstSum) {
        int rows[BB * BS];
        for (int j = 0; j < BB; ++j)
            for (int i = 0; i < BS; ++i) rows[j * BS + i] = src[j * BB + i] + src[j * BB + i + 1] + src[j * BB + i + 2];
        for (int j = 0; j < BS; ++j)
            for (int i = 0; i < BS; ++i)
                dstSum[j * BS + i] = rows[j * BS + i] + rows[(j + 1) * BS + i] + rows[(j + 2) * BS + i];
    };
    // window weight of tile corner q (bit 0: right tile, bit 1: lower tile) for each block pixel; the tile
    // starting 16 px earlier sees the block in its second half
    float tileW[4][BS * BS], tileWC[4][CB * CB];
    for (int q = 0; q < 4; ++q) {
        const int ii = q & 1, jj = q >> 1;
        for (int j = 0; j < BS; ++j)
            for (int i = 0; i < BS; ++i) tileW[q][j * BS + i] = win[i + (ii ? 0 : BS)] * win[j + (jj ? 0 : BS)];
        for (int j = 0; j < CB; ++j)
            for (int i = 0; i < CB; ++i) tileWC[q][j * CB + i] = winC[i + (ii ? 0 : CB)] * winC[j + (jj ? 0 : CB)];
    }

#ifdef XP_HOST_DEBUG
    std::vector<float> dbgWiener(size_t(w_) * h_, 0.f);
#endif
    auto mergeBlock = [&](int bx, int by) {
        const int X0 = bx * BS, Y0 = by * BS;
        int R[BB * BB];
        loadBlock(ref.y, X0 - 1, Y0 - 1, R);
        float sigma2[BS * BS], accY[BS * BS];
        {
            int m[BS * BS];
            box3(R, m);
            // expected difference where nothing moved: the noise, plus what a sub-pixel misalignment does on the
            // local gradient (edges); without the second term every edge keeps only the reference's noise
            const float d2 = p.subpixel * p.subpixel;
            for (int j = 0; j < BS; ++j)
                for (int i = 0; i < BS; ++i) {
                    const int c = (j + 1) * BB + i + 1;
                    const float gx = 0.5f * float(R[c + 1] - R[c - 1]), gy = 0.5f * float(R[c + BB] - R[c - BB]);
                    sigma2[j * BS + i] = boxVar_[std::min(15, (m[j * BS + i] / 9) >> 4)] + d2 * (gx * gx + gy * gy);
                    accY[j * BS + i] = float(R[c]);
                }
        }
        const int CX0 = X0 / 2, CY0 = Y0 / 2;
        int RU[CB * CB], RV[CB * CB];
        float accU[CB * CB], accV[CB * CB];
        for (int j = 0; j < CB; ++j)
            for (int i = 0; i < CB; ++i) {
                RU[j * CB + i] = ref.u.at(CX0 + i, CY0 + j);
                RV[j * CB + i] = ref.v.at(CX0 + i, CY0 + j);
                accU[j * CB + i] = float(RU[j * CB + i]);
                accV[j * CB + i] = float(RV[j * CB + i]);
            }
        int A[BB * BB], D[BB * BB], DS[BS * BS];
        float wk[BS * BS];
        for (int k = 1; k < N; ++k) {
            const Frame& alt = fr[k];
            Vec v[4];
            for (int q = 0; q < 4; ++q) v[q] = disp[k][std::min(gy_ - 1, by + (q >> 1)) * gx_ + std::min(gx_ - 1, bx + (q & 1))];
            bool used[4] = {false, false, false, false};
            for (int q = 0; q < 4; ++q) {
                if (used[q]) continue;
                // tiles sharing this vector
                bool share[4] = {false, false, false, false};
                int nshare = 0;
                for (int r = q; r < 4; ++r)
                    if (!used[r] && v[r].x == v[q].x && v[r].y == v[q].y) {
                        share[r] = used[r] = true;
                        ++nshare;
                    }
                const Vec d = v[q];
                mergeCount_.fetch_add(1, std::memory_order_relaxed);
                float wmap[BS * BS], wmapC[CB * CB];
                if (nshare < 4) {
                    for (int t = 0; t < BS * BS; ++t) wmap[t] = 0.f;
                    for (int t = 0; t < CB * CB; ++t) wmapC[t] = 0.f;
                    for (int r = 0; r < 4; ++r) {
                        if (!share[r]) continue;
                        for (int t = 0; t < BS * BS; ++t) wmap[t] += tileW[r][t];
                        for (int t = 0; t < CB * CB; ++t) wmapC[t] += tileWC[r][t];
                    }
                } else {
                    for (int t = 0; t < BS * BS; ++t) wmap[t] = 1.f;
                    for (int t = 0; t < CB * CB; ++t) wmapC[t] = 1.f;
                }
                loadBlock(alt.y, X0 - 1 + d.x, Y0 - 1 + d.y, A);
                for (int t = 0; t < BB * BB; ++t) D[t] = R[t] - A[t];
                box3(D, DS);
                for (int j = 0; j < BS; ++j)
                    for (int i = 0; i < BS; ++i) {
                        const float wgt = wmap[j * BS + i];
                        float dm = float(DS[j * BS + i]) * (1.f / 9.f);
                        float d2 = dm * dm;
                        float wiener = d2 / (d2 + c * sigma2[j * BS + i]);
                        int rr = R[(j + 1) * BB + i + 1], a = A[(j + 1) * BB + i + 1];
                        // accY holds ref; each alt adds its merged value (a + wiener (r - a)), window-weighted
                        accY[j * BS + i] += wgt * (float(a) + wiener * float(rr - a));
                        wk[j * BS + i] = wiener;
#ifdef XP_HOST_DEBUG
                        if (Y0 + j < h_ && X0 + i < w_) dbgWiener[size_t(Y0 + j) * w_ + X0 + i] += wgt * wiener;
#endif
                    }
                const int dcx = int(std::lround(d.x * 0.5f)), dcy = int(std::lround(d.y * 0.5f));
                for (int j = 0; j < CB; ++j)
                    for (int i = 0; i < CB; ++i) {
                        const float wgt = wmapC[j * CB + i];
                        float wl = 0.25f * (wk[(2 * j) * BS + 2 * i] + wk[(2 * j) * BS + 2 * i + 1] +
                                            wk[(2 * j + 1) * BS + 2 * i] + wk[(2 * j + 1) * BS + 2 * i + 1]);
                        int au = alt.u.at(CX0 + i + dcx, CY0 + j + dcy);
                        int av = alt.v.at(CX0 + i + dcx, CY0 + j + dcy);
                        float du = float(RU[j * CB + i] - au), dv = float(RV[j * CB + i] - av);
                        float dc2 = 0.5f * (du * du + dv * dv);
                        // colour ghosts: chroma may move where luma looks the same
                        float wc = std::max(wl, dc2 / (dc2 + c * 2.f * chromaVar_));
                        accU[j * CB + i] += wgt * (float(au) + wc * du);
                        accV[j * CB + i] += wgt * (float(av) + wc * dv);
                    }
            }
        }
        const float invN = 1.f / float(N);
        for (int j = 0; j < BS; ++j) {
            const int y = Y0 + j;
            if (y >= h_) break;
            for (int i = 0; i < BS; ++i) {
                const int x = X0 + i;
                if (x >= w_) break;
                outY[size_t(y) * w_ + x] = accY[j * BS + i] * invN;
            }
        }
        for (int j = 0; j < CB; ++j) {
            const int y = CY0 + j;
            if (y >= chei) break;
            for (int i = 0; i < CB; ++i) {
                const int x = CX0 + i;
                if (x >= cwid) break;
                outU[size_t(y) * cwid + x] = accU[j * CB + i] * invN;
                outV[size_t(y) * cwid + x] = accV[j * CB + i] * invN;
            }
        }
    };
    parallelFor(nbx * nby, [&](int t) { mergeBlock(t % nbx, t / nbx); });
#ifdef XP_HOST_DEBUG
    {
        // mean robustness weight per pixel (0 = averaged, 255 = reference kept), as a PGM
        FILE* f = std::fopen("/tmp/claude-1000/s/439141451109/scratchpad/wiener.pgm", "wb");
        if (f) {
            std::fprintf(f, "P5 %d %d 255\n", w_, h_);
            for (float v : dbgWiener) std::fputc(int(std::clamp(v / float(std::max(1, N - 1)), 0.f, 1.f) * 255.f), f);
            std::fclose(f);
        }
    }
#endif
    const double mergesPerBlock = double(mergeCount_.exchange(0)) / double(std::max(1, nbx * nby * (N - 1)));
    double tMerge = msSince(t0);
    char buf[256];
    std::snprintf(buf, sizeof(buf), "frames=%d ref=%d align=%.0fms merge=%.0fms (%.2f/block)", N, refIdx, tAlign,
                  tMerge - tAlign, mergesPerBlock);
    return std::string(buf) + vecStats;
}

namespace {

// Pyramid helpers for the exposure fusion (float planes).
struct FPlane {
    int w = 0, h = 0;
    std::vector<float> px;
    float at(int x, int y) const {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return px[size_t(y) * w + x];
    }
};

FPlane down(const FPlane& a) {
    // 5-tap binomial blur, then decimate
    FPlane t{a.w, a.h, std::vector<float>(a.px.size())}, o{std::max(1, (a.w + 1) / 2), std::max(1, (a.h + 1) / 2), {}};
    parallelFor(a.h, [&](int y) {
        for (int x = 0; x < a.w; ++x)
            t.px[size_t(y) * a.w + x] = (a.at(x - 2, y) + 4 * a.at(x - 1, y) + 6 * a.at(x, y) + 4 * a.at(x + 1, y) + a.at(x + 2, y)) / 16.f;
    });
    o.px.resize(size_t(o.w) * o.h);
    parallelFor(o.h, [&](int y) {
        for (int x = 0; x < o.w; ++x) {
            const int sx = 2 * x, sy = 2 * y;
            o.px[size_t(y) * o.w + x] =
                (t.at(sx, sy - 2) + 4 * t.at(sx, sy - 1) + 6 * t.at(sx, sy) + 4 * t.at(sx, sy + 1) + t.at(sx, sy + 2)) / 16.f;
        }
    });
    return o;
}

FPlane up(const FPlane& a, int w, int h) {
    FPlane o{w, h, std::vector<float>(size_t(w) * h)};
    parallelFor(h, [&](int y) {
        const float fy = (float(y) + 0.5f) * 0.5f - 0.5f;
        const int y0 = int(std::floor(fy));
        const float ty = fy - float(y0);
        for (int x = 0; x < w; ++x) {
            const float fx = (float(x) + 0.5f) * 0.5f - 0.5f;
            const int x0 = int(std::floor(fx));
            const float tx = fx - float(x0);
            o.px[size_t(y) * w + x] = (1 - ty) * ((1 - tx) * a.at(x0, y0) + tx * a.at(x0 + 1, y0)) +
                                      ty * ((1 - tx) * a.at(x0, y0 + 1) + tx * a.at(x0 + 1, y0 + 1));
        }
    });
    return o;
}

// Blends a and b with weight wa (for a; 1 - wa for b) through Laplacian pyramids: no seams, no halos from the
// weight map's edges. Result into a.
void pyramidBlend(FPlane& a, const FPlane& b, const FPlane& wa, int levels) {
    std::vector<FPlane> ga{a}, gb{b}, gw{wa};
    for (int l = 1; l < levels; ++l) {
        ga.push_back(down(ga.back()));
        gb.push_back(down(gb.back()));
        gw.push_back(down(gw.back()));
    }
    // top level: blend the Gaussians; then add blended Laplacians on the way down
    FPlane acc = ga.back();
    {
        const FPlane& w = gw.back();
        const FPlane& bb = gb.back();
        for (size_t i = 0; i < acc.px.size(); ++i) acc.px[i] = w.px[i] * acc.px[i] + (1 - w.px[i]) * bb.px[i];
    }
    for (int l = levels - 2; l >= 0; --l) {
        const FPlane ua = up(ga[l + 1], ga[l].w, ga[l].h), ub = up(gb[l + 1], gb[l].w, gb[l].h);
        FPlane next = up(acc, ga[l].w, ga[l].h);
        const FPlane& w = gw[l];
        parallelFor(next.h, [&](int y) {
            for (int x = 0; x < next.w; ++x) {
                const size_t i = size_t(y) * next.w + x;
                const float la = ga[l].px[i] - ua.px[i], lb = gb[l].px[i] - ub.px[i];
                next.px[i] += w.px[i] * la + (1 - w.px[i]) * lb;
            }
        });
        acc = std::move(next);
    }
    a = std::move(acc);
}

} // namespace

// HDR: registers the merged short (underexposed) set to the normal one, brightens it to the normal exposure with
// a map learned from both, and uses it where the normal set clips: everything below the highlights stays exactly
// the normal exposure (an exposure fusion pulled skies to grey and darkened shadows). The highlights, now above
// white, are brought back under it by a soft shoulder.
std::string Burst::fuseShort(std::vector<float>& nY, std::vector<float>& nU, std::vector<float>& nV,
                             std::vector<float>& sY, std::vector<float>& sU, std::vector<float>& sV) {
    auto t0 = std::chrono::steady_clock::now();
    const int cw = w_ / 2, ch = h_ / 2;
    // registration: brightness-match the short luma to the normal one (histogram matching), then global shift
    Frame fn, fs;
    fn.y.resize(w_, h_);
    fs.y.resize(w_, h_);
    {
        uint32_t hn[256] = {}, hs[256] = {};
        for (size_t i = 0; i < nY.size(); i += 7) {
            hn[std::clamp(int(nY[i]), 0, 255)]++;
            hs[std::clamp(int(sY[i]), 0, 255)]++;
        }
        uint8_t lut[256];
        uint64_t cn = 0, cs = 0, tn = 0, ts = 0;
        for (int v = 0; v < 256; ++v) {
            tn += hn[v];
            ts += hs[v];
        }
        int j = 0;
        for (int v = 0; v < 256; ++v) {
            cs += hs[v];
            while (j < 255 && double(cn + hn[j]) / double(tn) < double(cs) / double(ts)) cn += hn[j++];
            lut[v] = uint8_t(j);
        }
        parallelFor(h_, [&](int y) {
            for (int x = 0; x < w_; ++x) {
                const size_t i = size_t(y) * w_ + x;
                fn.y.px[i] = uint8_t(std::clamp(int(nY[i] + 0.5f), 0, 255));
                fs.y.px[i] = lut[std::clamp(int(sY[i] + 0.5f), 0, 255)];
            }
        });
    }
    buildPyramid(fn);
    buildPyramid(fs);
    Vec d = globalShift(fn, fs);
    {
        // trust the shift only if it clearly beats none (dark short frames carry little to align on)
        auto sadAt = [&](int dx, int dy) {
            const Plane& a = fn.pyr[1];
            const Plane& b = fs.pyr[1];
            long acc = 0;
            for (int y = a.h / 8; y < a.h * 7 / 8; y += 2)
                for (int x = a.w / 8; x < a.w * 7 / 8; x += 2) acc += std::abs(a.at(x, y) - b.at(x + dx, y + dy));
            return acc;
        };
        const long s0 = sadAt(0, 0), sd = sadAt(d.x / 4, d.y / 4);
        if (std::max(std::abs(d.x), std::abs(d.y)) > 64 || double(sd) > 0.95 * double(s0)) d = Vec{};
    }

    // Brightness map short -> normal, learned from the picture (the ISP's tone curve is not a power law): per
    // short level, the median normal level where the normal one is neither clipped nor in the noise.
    auto shortAt = [&](const std::vector<float>& P, int pw, int ph, int x, int y, int dx, int dy) {
        return P[size_t(std::clamp(y + dy, 0, ph - 1)) * pw + std::clamp(x + dx, 0, pw - 1)];
    };
    float fmap[257];
    {
        std::vector<uint32_t> joint(256 * 256, 0);
        for (int y = 0; y < h_; y += 3)
            for (int x = 0; x < w_; x += 3) {
                const int n = std::clamp(int(nY[size_t(y) * w_ + x] + 0.5f), 0, 255);
                if (n < 12 || n > 232) continue;
                const int sv = std::clamp(int(shortAt(sY, w_, h_, x, y, d.x, d.y) + 0.5f), 0, 255);
                joint[size_t(sv) * 256 + n]++;
            }
        int lo = -1, hi = -1;
        for (int sv = 0; sv < 256; ++sv) {
            const uint32_t* row = &joint[size_t(sv) * 256];
            uint64_t cnt = 0;
            for (int n = 0; n < 256; ++n) cnt += row[n];
            fmap[sv] = -1.f;
            if (cnt < 40) continue;
            uint64_t acc = 0;
            for (int n = 0; n < 256; ++n) {
                acc += row[n];
                if (acc * 2 >= cnt) {
                    fmap[sv] = float(n);
                    break;
                }
            }
            if (lo < 0) lo = sv;
            hi = sv;
        }
        if (lo < 0 || hi - lo < 16) {
            // nothing to learn from: a power law (gamma 2.2) for the exposure ratio seen in the histograms
            lo = 1;
            hi = 1;
            fmap[1] = std::pow(4.f, 1.f / 2.2f); // the capture's 2 EV
        }
        // monotonic inside, multiplicative outside (gamma-space values scale with the exposure)
        for (int sv = lo + 1; sv <= hi; ++sv) fmap[sv] = std::max(fmap[sv] < 0 ? fmap[sv - 1] : fmap[sv], fmap[sv - 1]);
        for (int sv = 0; sv < lo; ++sv) fmap[sv] = fmap[lo] * float(sv) / float(std::max(lo, 1));
        for (int sv = hi + 1; sv < 257; ++sv) fmap[sv] = fmap[hi] * float(sv) / float(std::max(hi, 1));
    }
    auto fOf = [&](float v) {
        const float c = std::clamp(v, 0.f, 255.f);
        const int i = std::min(255, int(c));
        return fmap[i] + (c - float(i)) * (fmap[i + 1] - fmap[i]);
    };

    // the short set (brightened to the normal exposure) replaces the normal one where it clips; the weight comes
    // from a 3x3 mean of the normal luma, so it does not flip pixel by pixel on textured highlights
    std::vector<float> H(size_t(w_) * h_), wn(size_t(w_) * h_);
    parallelFor(h_, [&](int y) {
        const int ym = std::max(0, y - 1), yp = std::min(h_ - 1, y + 1);
        for (int x = 0; x < w_; ++x) {
            const int xm = std::max(0, x - 1), xp = std::min(w_ - 1, x + 1);
            float m = 0;
            for (int yy : {ym, y, yp})
                for (int xx : {xm, x, xp}) m += nY[size_t(yy) * w_ + xx];
            m *= 1.f / 9.f;
            const float t = std::clamp((m - 222.f) / 26.f, 0.f, 1.f);
            const float wsh = t * t * (3.f - 2.f * t);
            const size_t i = size_t(y) * w_ + x;
            const float fs = fOf(shortAt(sY, w_, h_, x, y, d.x, d.y));
            H[i] = (1.f - wsh) * nY[i] + wsh * std::max(fs, nY[i]);
            wn[i] = 1.f - wsh;
        }
    });
    // chroma: the short set's, scaled like its luma, where it is used
    for (int plane = 0; plane < 2; ++plane) {
        std::vector<float>& n = plane ? nV : nU;
        const std::vector<float>& sp = plane ? sV : sU;
        parallelFor(ch, [&](int y) {
            for (int x = 0; x < cw; ++x) {
                const size_t i0 = size_t(2 * y) * w_ + 2 * x;
                const float w = 0.25f * (wn[i0] + wn[i0 + 1] + wn[i0 + w_] + wn[i0 + w_ + 1]);
                if (w >= 0.999f) continue;
                const float ys = 0.25f * (shortAt(sY, w_, h_, 2 * x, 2 * y, d.x, d.y) + shortAt(sY, w_, h_, 2 * x + 1, 2 * y, d.x, d.y) +
                                          shortAt(sY, w_, h_, 2 * x, 2 * y + 1, d.x, d.y) + shortAt(sY, w_, h_, 2 * x + 1, 2 * y + 1, d.x, d.y));
                const float r = std::min(fOf(ys) / std::max(ys, 4.f), 4.f);
                const float cs = 128.f + (shortAt(sp, cw, ch, x, y, d.x / 2, d.y / 2) - 128.f) * r;
                const size_t c = size_t(y) * cw + x;
                n[c] = w * n[c] + (1.f - w) * cs;
            }
        });
    }

    // Highlights above white: the whole picture comes down until the brightest 0.2 % fit (like a darker exposure,
    // so clouds keep their contrast; at most 1.6 EV), the local tone mapping that follows lifts what is now too
    // dark back. Whatever is still above white goes under a soft shoulder (C1 at the knee, never inverts).
    std::vector<float> samp;
    samp.reserve(H.size() / 37 + 1);
    for (size_t i = 0; i < H.size(); i += 37) samp.push_back(H[i]);
    auto pct = [&](int perMille10k) {
        const size_t q = samp.size() * size_t(perMille10k) / 10000;
        std::nth_element(samp.begin(), samp.begin() + q, samp.end());
        return samp[q];
    };
    const float hfit = std::max(255.f, pct(9980));
    const float scale = std::max(0.6f, 255.f / hfit);
    const float hmax = std::max(256.f, pct(9995) * scale);
    hdrScale_ = scale;
    const float knee = std::clamp(255.f - 1.5f * (hmax - 255.f), 200.f, 240.f);
    const float pw = (hmax - knee) / (255.f - knee);
    auto shoulder = [&](float v) {
        v *= scale;
        if (v <= knee) return v;
        const float t = std::min(1.f, (v - knee) / (hmax - knee));
        return knee + (255.f - knee) * (1.f - std::pow(1.f - t, pw));
    };
    parallelFor(ch, [&](int y) {
        for (int x = 0; x < cw; ++x) {
            float s0 = 0, s1 = 0;
            for (int j = 0; j < 2; ++j)
                for (int i2 = 0; i2 < 2; ++i2) {
                    const size_t i = size_t(2 * y + j) * w_ + 2 * x + i2;
                    s0 += H[i];
                    s1 += shoulder(H[i]);
                }
            const float r = (s1 + 1.f) / (s0 + 1.f);
            const size_t c = size_t(y) * cw + x;
            nU[c] = 128.f + (nU[c] - 128.f) * r;
            nV[c] = 128.f + (nV[c] - 128.f) * r;
        }
    });
    parallelFor(h_, [&](int y) {
        for (int x = 0; x < w_; ++x) {
            const size_t i = size_t(y) * w_ + x;
            nY[i] = shoulder(H[i]);
        }
    });
    double wsum = 0;
    for (size_t i = 0; i < wn.size(); i += 16) wsum += wn[i];
    char buf[160];
    std::snprintf(buf, sizeof(buf), " fused: shift (%d,%d), normal weight %.3f, white at %.0f, scale %.2f, %.0fms", d.x,
                  d.y, wsum / double(wn.size() / 16), hfit, scale, msSince(t0));
    return buf;
}

// Local tone mapping: exposure fusion (well-exposedness only) of the picture with a synthetic exposure g times
// brighter, blended through Laplacian pyramids, so the lift follows regions (a dark foreground under a bright sky)
// and keeps their detail. The picture itself is never darkened: highlights keep the captured exposure.
std::string Burst::localTone(std::vector<float>& Y, std::vector<float>& U, std::vector<float>& V, float maxGain) {
    auto t0 = std::chrono::steady_clock::now();
    auto lin = [](float v) { return std::pow(std::clamp(v, 0.f, 255.f) / 255.f, 2.2f); };
    // gain: bring the darker fifth of the picture towards a target, at most maxGain
    uint32_t hist[256] = {};
    for (size_t i = 0; i < Y.size(); i += 13) hist[std::clamp(int(Y[i]), 0, 255)]++;
    uint64_t total = 0, seen = 0;
    for (auto c : hist) total += c;
    int pDark = -1, pBright = 255;
    for (int v = 0; v < 256; ++v) {
        seen += hist[v];
        if (pDark < 0 && seen * 5 >= total) pDark = v;
        if (seen * 100 >= total * 99) {
            pBright = v;
            break;
        }
    }
    // Only scenes wider than the picture: the AE held the exposure down for bright parts (sky, window) and left
    // the rest dark. A dark object in an even light (a black case by a wall: ~25x between the darker fifth and
    // the brightest 1 %) stays dark; a shaded garden under a bright sky (~140x) gets its foreground lifted.
    const float range = lin(float(pBright)) / std::max(lin(float(pDark)), 1e-4f);
    float g = std::min({lin(75.f) / std::max(lin(float(pDark)), 1e-4f), range / 32.f, maxGain});
#ifdef XP_HOST_DEBUG
    if (const char* e = std::getenv("XP_LTM_G")) g = float(std::atof(e));
#endif
    char buf[128];
    if (g < 1.1f) {
        std::snprintf(buf, sizeof(buf), " ltm: p20=%d p99=%d range=%.0f off", pDark, pBright, range);
        return buf;
    }
    const float k = std::pow(g, 1.f / 2.2f);
    const float sigma = 0.2f;
    const float inv2s2 = 1.f / (2.f * sigma * sigma);
    FPlane a{w_, h_, Y}, b{w_, h_, std::vector<float>(Y.size())}, wa{w_, h_, std::vector<float>(Y.size())};
    parallelFor(h_, [&](int y) {
        for (int x = 0; x < w_; ++x) {
            const size_t i = size_t(y) * w_ + x;
            const float v = std::clamp(Y[i], 0.f, 255.f), vb = std::min(255.f, v * k);
            b.px[i] = vb;
            const float ea = v / 255.f - 0.5f, eb = vb / 255.f - 0.5f;
            const float w1 = std::exp(-ea * ea * inv2s2), w2 = std::exp(-eb * eb * inv2s2) * (vb >= 254.f ? 0.02f : 1.f);
            wa.px[i] = (w1 + 1e-6f) / (w1 + w2 + 2e-6f);
        }
    });
    int levels = 1;
    for (int m = std::min(w_, h_); m > 24 && levels < 9; m /= 2) ++levels;
    pyramidBlend(a, b, wa, levels);
    // Never darker than the capture, and the lift never makes white: lifted values roll off under 254 (near a
    // dark tree the coarse levels lift the bright sky beside it, which clipped it), so a highlight keeps its value.
    // Chroma follows the luma ratio (gamma-space colour differences scale with it).
    auto ceil = [](float l) { return l <= 220.f ? l : 220.f + 34.f * (1.f - std::exp(-(l - 220.f) / 34.f)); };
    parallelFor(h_, [&](int y) {
        for (int x = 0; x < w_; ++x) {
            const size_t i = size_t(y) * w_ + x;
            a.px[i] = std::max(ceil(a.px[i]), Y[i]);
        }
    });
    const int cw = w_ / 2, ch = h_ / 2;
    parallelFor(ch, [&](int y) {
        for (int x = 0; x < cw; ++x) {
            float s0 = 0, s1 = 0;
            for (int j = 0; j < 2; ++j)
                for (int i2 = 0; i2 < 2; ++i2) {
                    const size_t i = size_t(2 * y + j) * w_ + 2 * x + i2;
                    const float o = a.px[i];
                    s0 += Y[i];
                    s1 += o;
                }
            const float r = std::pow((s1 + 4.f) / (s0 + 4.f), 0.9f);
            const size_t c = size_t(y) * cw + x;
            U[c] = 128.f + (U[c] - 128.f) * r;
            V[c] = 128.f + (V[c] - 128.f) * r;
        }
    });
    Y = std::move(a.px);
    std::snprintf(buf, sizeof(buf), " ltm: p20=%d p99=%d range=%.0f gain=%.2f %.0fms", pDark, pBright, range, g,
                  msSince(t0));
    return buf;
}

bool Burst::process(const MergeParams& p, uint8_t* dst, int dstStride, int cx, int cy, int cw, int ch) {
    if (frames_.empty() || !dst || cx < 0 || cy < 0 || cw <= 0 || ch <= 0 || cx + cw > w_ || cy + ch > h_)
        return false;
    char buf[256];
    log_.clear();
    auto t0 = std::chrono::steady_clock::now();
    const int N = int(frames_.size());

    // HDR: the short (underexposed) set first, so the noise model left behind is the normal set's
    std::vector<float> sY, sU, sV;
    std::string hdrLog;
    hdrScale_ = 1.f;
    if (!short_.empty()) hdrLog = " | short: " + mergeSet(short_, p, int(short_.size()), sY, sU, sV);
    std::vector<float> outY, outU, outV;
    const std::string mergeLog = mergeSet(frames_, p, p.refCandidates, outY, outU, outV);
    if (!short_.empty()) hdrLog += fuseShort(outY, outU, outV, sY, sU, sV);
    // an HDR picture brought down to fit its highlights may be lifted back by what that took away
    const float ltmGain = std::max(p.localTone, short_.empty() ? 0.f : std::pow(1.f / hdrScale_, 2.2f));
    if (ltmGain > 1.f) hdrLog += localTone(outY, outU, outV, ltmGain);
    double tMerge = msSince(t0);
    const int cwid = w_ / 2, chei = h_ / 2;

    // --- chroma: bilateral 5x5 ----------------------------------------------------------------------------
    // kept in float: the low-light lift multiplies chroma by up to ~4x, and rounded to 8 bits first, flat dark areas
    // came out in patches of a few discrete colours (pink / orange / olive blotches with hard edges)
    std::vector<float> UF(outU.size()), VF(outV.size());
    {
        const float sr = 3.f * std::sqrt(chromaVar_ / float(N)) + 1.5f;
        const float invR = 1.f / (2.f * sr * sr);
        float gs[5][5];
        for (int b = -2; b <= 2; ++b)
            for (int a = -2; a <= 2; ++a) gs[b + 2][a + 2] = std::exp(-(a * a + b * b) / (2.f * 1.5f * 1.5f));
        const bool on = p.chromaDenoise > 0.f;
        parallelFor(chei, [&](int y) {
            for (int x = 0; x < cwid; ++x) {
                const size_t o = size_t(y) * cwid + x;
                if (!on) {
                    UF[o] = std::clamp(outU[o], 0.f, 255.f);
                    VF[o] = std::clamp(outV[o], 0.f, 255.f);
                    continue;
                }
                float u0 = outU[o], v0 = outV[o], su = 0, sv = 0, sw = 0;
                for (int b = -2; b <= 2; ++b) {
                    int yy = std::clamp(y + b, 0, chei - 1);
                    for (int a = -2; a <= 2; ++a) {
                        int xx = std::clamp(x + a, 0, cwid - 1);
                        size_t q = size_t(yy) * cwid + xx;
                        float du = outU[q] - u0, dv = outV[q] - v0;
                        float wgt = gs[b + 2][a + 2] * std::exp(-(du * du + dv * dv) * invR);
                        su += wgt * outU[q];
                        sv += wgt * outV[q];
                        sw += wgt;
                    }
                }
                UF[o] = std::clamp(su / sw, 0.f, 255.f);
                VF[o] = std::clamp(sv / sw, 0.f, 255.f);
            }
        });
    }

    // --- low light: the merge keeps the viewfinder's exposure; dark pictures get lifted ----------------------
    // Curve in linear light: g x / (1 + (g - 1) x) lifts shadows by g, rolls highlights off, never clips.
    float gain = 1.f;
    int median = 128;
    std::vector<float> lut(1025);
    {
        uint32_t hist[256] = {};
        for (int y = h_ / 8; y < h_ * 7 / 8; y += 4)
            for (int x = w_ / 8; x < w_ * 7 / 8; x += 4) hist[std::clamp(int(outY[size_t(y) * w_ + x]), 0, 255)]++;
        uint64_t total = 0, seen = 0;
        for (auto c : hist) total += c;
        for (int v = 0; v < 256; ++v) {
            seen += hist[v];
            if (seen * 2 >= total) {
                median = v;
                break;
            }
        }
        // The picture's brightness as an exposure meter sees it: the mean, the brightest 2% left out (a lamp in
        // the frame should not hold the rest down). The median misjudged pictures with a large dark subject: a
        // black fan filling the middle of a lit room read 17 (mean 58) and the room came out lifted 4x
        // (2026-12-10); dark scenes have a low mean as well (night shots 10-15).
        float level = 128.f;
        {
            const uint64_t keep = total - total / 50;
            uint64_t n = 0;
            double sum = 0.0;
            for (int v = 0; v < 256 && n < keep; ++v) {
                const uint64_t c = std::min<uint64_t>(hist[v], keep - n);
                n += c;
                sum += double(c) * v;
            }
            if (n > 0) level = float(sum / double(n));
        }
        auto lin = [](float v) { return std::pow(std::max(v, 0.f) / 255.f, 2.2f); };
        if (p.brightenTarget > 0.f && level < p.brightenTarget * 0.6f) {
            const float m = std::max(lin(level), 1e-4f), t = lin(p.brightenTarget);
            // solve g m / (1 + (g - 1) m) = t for g
            gain = t * (1.f - m) / (m * (1.f - t));
        }
        gain = std::clamp(std::max(gain, p.minGain), 1.f, std::max(1.f, p.maxGain));
        for (int i = 0; i <= 1024; ++i) {
            float v = float(i) * (255.f / 1024.f);
            float l = lin(v);
            float o = gain * l / (1.f + (gain - 1.f) * l);
            lut[i] = 255.f * std::pow(o, 1.f / 2.2f);
        }
        std::snprintf(buf, sizeof(buf), " median=%d level=%.0f gain=%.2f", median, level, gain);
    }
    const std::string brightenLog = buf;
    auto tone = [&](float v) {
        float f = std::clamp(v, 0.f, 255.f) * (1024.f / 255.f);
        int i = std::min(1023, int(f));
        float t = f - float(i);
        return lut[i] + t * (lut[i + 1] - lut[i]);
    };

    // --- luma: cored unsharp mask (fine, optionally medium scale), then RGBA -------------------------------
    const float amount = p.sharpen;
    const float amountMid = p.sharpenMid;
    std::vector<float> blurMid;  // the medium scale: a separable Gaussian of the merged luma
    if (amountMid > 0.f) {
        const int mr = std::clamp(int(std::ceil(2.5f * p.sharpenSigma)), 1, 8);
        float k[17];
        float ks = 0.f;
        for (int i = -mr; i <= mr; ++i) ks += k[i + mr] = std::exp(-0.5f * float(i * i) / (p.sharpenSigma * p.sharpenSigma));
        for (int i = 0; i <= 2 * mr; ++i) k[i] /= ks;
        std::vector<float> tmp(size_t(w_) * h_);
        blurMid.resize(size_t(w_) * h_);
        parallelFor(h_, [&](int y) {
            const float* r = &outY[size_t(y) * w_];
            float* t = &tmp[size_t(y) * w_];
            for (int x = 0; x < w_; ++x) {
                float s = 0.f;
                for (int i = -mr; i <= mr; ++i) s += k[i + mr] * r[std::clamp(x + i, 0, w_ - 1)];
                t[x] = s;
            }
        });
        parallelFor(h_, [&](int y) {
            float* b = &blurMid[size_t(y) * w_];
            for (int x = 0; x < w_; ++x) b[x] = 0.f;
            for (int i = -mr; i <= mr; ++i) {
                const float* t = &tmp[size_t(std::clamp(y + i, 0, h_ - 1)) * w_];
                const float kk = k[i + mr];
                for (int x = 0; x < w_; ++x) b[x] += kk * t[x];
            }
        });
    }
    parallelFor(ch, [&](int oy) {
        const int y = cy + oy;
        const int ym = std::max(0, y - 1), yp = std::min(h_ - 1, y + 1);
        const float* r0 = &outY[size_t(ym) * w_];
        const float* r1 = &outY[size_t(y) * w_];
        const float* r2 = &outY[size_t(yp) * w_];
        uint8_t* d = dst + size_t(p.flip == 2 ? ch - 1 - oy : oy) * dstStride;
        for (int ox = 0; ox < cw; ++ox) {
            const int x = cx + ox;
            const int xm = std::max(0, x - 1), xp = std::min(w_ - 1, x + 1);
            float yv = r1[x];
            if (amount > 0.f || amountMid > 0.f) {
                float blur = (r0[xm] + 2 * r0[x] + r0[xp] + 2 * r1[xm] + 4 * r1[x] + 2 * r1[xp] + r2[xm] + 2 * r2[x] +
                              r2[xp]) * (1.f / 16.f);
                float hp = yv - blur;
                // leave what is left of the noise alone
                const int bin = std::min(15, int(yv) >> 4) & 15;
                float core = 2.f * std::sqrt(lumaVar_[bin] / float(N));
                float mag = std::fabs(hp) - core;
                float add = mag > 0.f ? amount * (hp > 0 ? mag : -mag) : 0.f;
                if (amountMid > 0.f) {
                    // medium scale: its noise is the blotchy, correlated part (one frame's 3x3-mean noise,
                    // averaged over the merged frames)
                    const float hm = blur - blurMid[size_t(y) * w_ + x];
                    const float mm = std::fabs(hm) - 2.f * std::sqrt(0.5f * boxVar_[bin] / float(N));
                    if (mm > 0.f) add += amountMid * (hm > 0 ? mm : -mm);
                }
                if (add != 0.f) {
                    yv += add;
                    // Overshoot limit: stay near the local range (3x3; 5x5 with the medium scale, which reaches
                    // further). Below it the bound is relative, because the low-light lift that follows is
                    // multiplicative in the shadows: an undershoot to ~0 next to a lifted dark side would become
                    // a black dot along the edge.
                    float lo = std::min({r0[xm], r0[x], r0[xp], r1[xm], r1[x], r1[xp], r2[xm], r2[x], r2[xp]});
                    float hi = std::max({r0[xm], r0[x], r0[xp], r1[xm], r1[x], r1[xp], r2[xm], r2[x], r2[xp]});
                    if (amountMid > 0.f) {
                        for (int b = -2; b <= 2; ++b) {
                            const float* rr = &outY[size_t(std::clamp(y + b, 0, h_ - 1)) * w_];
                            for (int a = -2; a <= 2; ++a) {
                                const float v = rr[std::clamp(x + a, 0, w_ - 1)];
                                lo = std::min(lo, v);
                                hi = std::max(hi, v);
                            }
                        }
                    }
                    const float slack = p.sharpenSlack * (hi - lo);
                    yv = std::clamp(yv, std::max(p.sharpenFloor * lo, lo - slack), hi + slack);
                }
            }
            const size_t co = size_t(y / 2) * cwid + x / 2;
            float u = UF[co] - 128.f, v = VF[co] - 128.f;
            if (gain > 1.f) {
                // keep colours: chroma follows the luma lift (a bit less, it is the noisier part)
                const float y0 = std::max(yv, 1.f), y1 = tone(yv);
                const float cs = std::min(std::pow(y1 / y0, 0.8f), gain);
                yv = y1;
                u *= cs;
                v *= cs;
            }
            float rr = yv + 1.402f * v;
            float gg = yv - 0.344136f * u - 0.714136f * v;
            float bb = yv + 1.772f * u;
            const int dx = p.flip == 1 ? cw - 1 - ox : ox;
            d[4 * dx + 0] = clamp8(rr);
            d[4 * dx + 1] = clamp8(gg);
            d[4 * dx + 2] = clamp8(bb);
            d[4 * dx + 3] = 255;
        }
    });
    double tTotal = msSince(t0);

    // residual noise at the picture's median level: one frame's 3x3-mean noise there (the correlated, blotchy part),
    // averaged over the merged frames, times the brightening's slope there (AI denoise decides on it)
    {
        const int bin = std::clamp(median >> 4, 0, 15);
        const float m = float(std::clamp(median, 1, 254));
        const float slope = gain > 1.f ? (tone(m + 1.f) - tone(m - 1.f)) * 0.5f : 1.f;
        residual_ = std::sqrt(boxVar_[bin]) * slope / std::sqrt(float(std::max(N, 1)));
    }
    std::snprintf(buf, sizeof(buf), " merged=%.0fms total=%.0fms sigmaY(mid)=%.2f box(mid)=%.2f sigmaC=%.2f residual=%.2f",
                  tMerge, tTotal, std::sqrt(lumaVar_[8]), std::sqrt(boxVar_[8]), std::sqrt(chromaVar_), residual_);
    log_ = mergeLog + buf + hdrLog + brightenLog;
    return true;
}

bool Burst::dump(const std::string& dir) const {
    for (size_t k = 0; k < frames_.size(); ++k) {
        std::string path = dir + "/frame" + std::to_string(k) + ".yuv";
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return false;
        std::fwrite(frames_[k].y.px.data(), 1, frames_[k].y.px.size(), f);
        std::fwrite(frames_[k].u.px.data(), 1, frames_[k].u.px.size(), f);
        std::fwrite(frames_[k].v.px.data(), 1, frames_[k].v.px.size(), f);
        std::fclose(f);
    }
    for (size_t k = 0; k < short_.size(); ++k) {
        FILE* f = std::fopen((dir + "/short" + std::to_string(k) + ".yuv").c_str(), "wb");
        if (!f) return false;
        std::fwrite(short_[k].y.px.data(), 1, short_[k].y.px.size(), f);
        std::fwrite(short_[k].u.px.data(), 1, short_[k].u.px.size(), f);
        std::fwrite(short_[k].v.px.data(), 1, short_[k].v.px.size(), f);
        std::fclose(f);
    }
    FILE* m = std::fopen((dir + "/meta.txt").c_str(), "w");
    if (!m) return false;
    std::fprintf(m, "%d %d %d %d\n", w_, h_, int(frames_.size()), int(short_.size()));
    std::fclose(m);
    return true;
}

} // namespace xp
