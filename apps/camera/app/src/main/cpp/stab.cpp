#include "stab.h"

#include <algorithm>
#include <cmath>

namespace xp::stab {

Quat Quat::operator*(const Quat& b) const {
    return {w * b.w - x * b.x - y * b.y - z * b.z, w * b.x + x * b.w + y * b.z - z * b.y,
            w * b.y - x * b.z + y * b.w + z * b.x, w * b.z + x * b.y - y * b.x + z * b.w};
}

void Quat::normalize() {
    const double n = std::sqrt(w * w + x * x + y * y + z * z);
    w /= n;
    x /= n;
    y /= n;
    z /= n;
}

Quat Quat::fromRotVec(double rx, double ry, double rz) {
    const double a = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (a < 1e-12) return {1, rx / 2, ry / 2, rz / 2};
    const double s = std::sin(a / 2) / a;
    return {std::cos(a / 2), rx * s, ry * s, rz * s};
}

std::array<double, 3> Quat::toRotVec() const {
    // the shorter way round (q and -q are the same rotation)
    const double sg = w < 0 ? -1.0 : 1.0;
    const double s = std::sqrt(x * x + y * y + z * z);
    if (s < 1e-12) return {2 * x * sg, 2 * y * sg, 2 * z * sg};
    const double a = 2 * std::atan2(s, w * sg);
    return {x * sg / s * a, y * sg / s * a, z * sg / s * a};
}

Mat3 Quat::matrix() const {
    return {{{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
             {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
             {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}}};
}

GyroTrack::GyroTrack(size_t capacity) : t_(capacity), q_(capacity) {}

void GyroTrack::add(int64_t t, double wx, double wy, double wz) {
    if (n_ > 0) {
        if (t <= lastT_) return;
        const double dt = double(t - lastT_) * 1e-9;
        // a gap (the sensor paused): no rotation assumed across it
        if (dt < 0.1) {
            // trapezoid of the angular velocity
            cur_ = cur_ * Quat::fromRotVec(0.5 * (wx + lw_[0]) * dt, 0.5 * (wy + lw_[1]) * dt, 0.5 * (wz + lw_[2]) * dt);
            cur_.normalize();
        }
    }
    size_t i;
    if (n_ < t_.size()) {
        i = idx(n_);
        ++n_;
    } else {
        i = start_;
        start_ = (start_ + 1) % t_.size();
    }
    t_[i] = t;
    q_[i] = cur_;
    lastT_ = t;
    lw_[0] = wx;
    lw_[1] = wy;
    lw_[2] = wz;
}

int64_t GyroTrack::first() const { return n_ ? t_[start_] : 0; }

int64_t GyroTrack::last() const { return n_ ? t_[idx(n_ - 1)] : 0; }

Quat GyroTrack::at(int64_t t) const {
    if (n_ == 0) return {};
    if (t <= t_[start_]) return q_[start_];
    if (t >= t_[idx(n_ - 1)]) return q_[idx(n_ - 1)];
    // the last sample at or before t
    size_t lo = 0, hi = n_ - 1;
    while (hi - lo > 1) {
        const size_t m = (lo + hi) / 2;
        if (t_[idx(m)] <= t) {
            lo = m;
        } else {
            hi = m;
        }
    }
    const size_t a = idx(lo), b = idx(lo + 1);
    const double f = double(t - t_[a]) / double(t_[b] - t_[a]);
    // small steps: the rotation vector between the samples, scaled
    const auto rv = (q_[a].conj() * q_[b]).toRotVec();
    return q_[a] * Quat::fromRotVec(rv[0] * f, rv[1] * f, rv[2] * f);
}

int64_t readyTime(const Config& c, const FrameGeom& g) {
    const int64_t mid = g.ts + g.skew / 2 + g.exposure / 2 + c.gyroOffset;
    return std::max(mid + int64_t(c.future * 1e9), g.ts + g.skew + g.exposure / 2 + c.gyroOffset);
}

namespace {

// rotations (camera axes, real <- virtual) at the row bands' readout times
struct Bands {
    int n = 0;
    std::vector<Mat3> R;
};

void bandsFor(const Config& c, const GyroTrack& tr, const FrameGeom& g, const Quat& qv, Bands& b) {
    b.n = c.bands;
    b.R.resize(size_t(c.bands) + 1);
    const Mat3& M = c.camFromDevice;
    for (int i = 0; i <= c.bands; ++i) {
        Mat3 Rc{};
        if (c.mode == 1) {
            Rc = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        } else {
            const int64_t t = g.ts + int64_t(double(g.skew) * i / c.bands) + g.exposure / 2 + c.gyroOffset;
            // real <- virtual in device axes, then into camera axes: M Rd M^T
            const Mat3 Rd = (tr.at(t).conj() * qv).matrix();
            Mat3 T{};
            for (int a = 0; a < 3; ++a) {
                for (int k = 0; k < 3; ++k) {
                    for (int j = 0; j < 3; ++j) T[a][k] += Rd[a][j] * M[k][j];
                }
            }
            for (int a = 0; a < 3; ++a) {
                for (int k = 0; k < 3; ++k) {
                    for (int j = 0; j < 3; ++j) Rc[a][k] += M[a][j] * T[j][k];
                }
            }
        }
        b.R[size_t(i)] = Rc;
    }
}

// output pixel (u, v) -> input position (x, y); the input row (its readout time) found by two refinements
inline void mapPoint(const Config& c, const FrameGeom& g, const Bands& b, double u, double v, double& x, double& y) {
    const double xs = c.inW * 0.5 + (u - c.outW * 0.5) * (c.visible * c.inW / c.outW);
    const double ys = c.inH * 0.5 + (v - c.outH * 0.5) * (c.visible * c.inH / c.outH);
    const double rx = (xs - g.cx) / g.f, ry = (ys - g.cy) / g.f;
    x = xs;
    y = ys;
    for (int it = 0; it < 2; ++it) {
        const double row = std::clamp(y / c.inH, 0.0, 1.0) * b.n;
        const int b0 = std::min(b.n - 1, int(row));
        const double fb = row - b0;
        const Mat3& A = b.R[size_t(b0)];
        const Mat3& B = b.R[size_t(b0) + 1];
        double r[3];
        for (int a = 0; a < 3; ++a) {
            r[a] = (A[a][0] + (B[a][0] - A[a][0]) * fb) * rx + (A[a][1] + (B[a][1] - A[a][1]) * fb) * ry +
                   (A[a][2] + (B[a][2] - A[a][2]) * fb);
        }
        const double z = std::max(r[2], 1e-3);
        x = g.cx + g.f * r[0] / z;
        y = g.cy + g.f * r[1] / z;
    }
}

// how far the output's border reaches into the input: max of |x - centre| / half width and the same for y (1 = edge)
double reach(const Config& c, const FrameGeom& g, const Bands& b) {
    constexpr int kPerEdge = 8;
    double n = 0;
    for (int i = 0; i <= kPerEdge; ++i) {
        const double s = double(i) / kPerEdge;
        const double pts[4][2] = {{s * c.outW, 0}, {s * c.outW, double(c.outH)}, {0, s * c.outH}, {double(c.outW), s * c.outH}};
        for (const auto& p : pts) {
            double x, y;
            mapPoint(c, g, b, p[0], p[1], x, y);
            n = std::max({n, std::fabs(x - c.inW * 0.5) / (c.inW * 0.5), std::fabs(y - c.inH * 0.5) / (c.inH * 0.5)});
        }
    }
    return n;
}

}  // namespace

void computeWarp(const Config& c, const GyroTrack& tr, const FrameGeom& g, Warp& w) {
    const int64_t mid = g.ts + g.skew / 2 + g.exposure / 2 + c.gyroOffset;
    const Quat qr = tr.at(mid);
    // smoothing: rotation vectors of the path relative to the frame's orientation, a weighted straight line through
    // them evaluated at the frame
    double corr[3] = {0, 0, 0};
    if (c.mode == 0 && !tr.empty()) {
        double s0 = 0, s1 = 0, s2 = 0, a[3] = {0, 0, 0}, bt[3] = {0, 0, 0};
        const int kp = int(std::lround(c.past / c.step)), kf = int(std::lround(c.future / c.step));
        const int64_t first = tr.first(), last = tr.last();
        for (int k = -kp; k <= kf; ++k) {
            const double dt = k * c.step;
            const int64_t t = mid + int64_t(std::llround(dt * 1e9));
            if (t < first || t > last) continue;
            const double wt = std::exp(-0.5 * dt * dt / (c.sigma * c.sigma));
            const auto rv = (qr.conj() * tr.at(t)).toRotVec();
            s0 += wt;
            s1 += wt * dt;
            s2 += wt * dt * dt;
            for (int i = 0; i < 3; ++i) {
                a[i] += wt * rv[size_t(i)];
                bt[i] += wt * dt * rv[size_t(i)];
            }
        }
        if (s0 > 0) {
            const double den = s0 * s2 - s1 * s1;
            const bool line = den > 1e-6 * s0 * s2;
            for (int i = 0; i < 3; ++i) corr[i] = line ? (s2 * a[i] - s1 * bt[i]) / den : a[i] / s0;
        }
    }
    Bands b;
    auto eval = [&](double gain) {
        const Quat qv = qr * Quat::fromRotVec(gain * corr[0], gain * corr[1], gain * corr[2]);
        bandsFor(c, tr, g, qv, b);
        return reach(c, g, b);
    };
    // soft limit: up to the knee the correction is applied in full, beyond it compressed into the rest of the margin
    const double knee = c.visible + c.knee * (1 - c.visible);
    const double lim = 1.0 - 3.0 / std::min(c.inW, c.inH);
    double gain = 1;
    const double n1 = eval(1);
    double n = n1;
    if (n1 > knee && lim > knee) {
        const double target = knee + (lim - knee) * std::tanh((n1 - knee) / (lim - knee));
        if (eval(0) >= target) {
            gain = 0;
        } else {
            double lo = 0, hi = 1;
            for (int it = 0; it < 10; ++it) {
                const double m = 0.5 * (lo + hi);
                if (eval(m) > target) {
                    hi = m;
                } else {
                    lo = m;
                }
            }
            gain = lo;
        }
        n = eval(gain);
    }
    const double margin = std::max(1e-6, 1 - c.visible);
    w.gain = gain;
    w.wanted = (n1 - c.visible) / margin;
    w.used = (n - c.visible) / margin;
    w.angleDeg = gain * std::sqrt(corr[0] * corr[0] + corr[1] * corr[1] + corr[2] * corr[2]) * 180 / M_PI;
    // the mesh
    w.tex.resize(size_t(c.gridX + 1) * size_t(c.gridY + 1) * 2);
    size_t k = 0;
    for (int j = 0; j <= c.gridY; ++j) {
        for (int i = 0; i <= c.gridX; ++i) {
            double x, y;
            mapPoint(c, g, b, double(c.outW) * i / c.gridX, double(c.outH) * j / c.gridY, x, y);
            w.tex[k++] = float(x / c.inW);
            w.tex[k++] = float(y / c.inH);
        }
    }
}

}  // namespace xp::stab
