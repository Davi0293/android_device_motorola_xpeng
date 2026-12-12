// Gyro video stabilization: the math (no Android dependencies; tools/stab_calib runs it on a StabDump).
//
// The camera's orientation comes from the gyroscope (GyroTrack). For each frame a virtual camera orientation is
// chosen (a Gaussian-weighted straight line through the real orientations around the frame's time: 0.9 s of past
// and a short future, so the frame only waits 250 ms; a straight line follows a steady pan without lag, where a
// mean would trail it), softly limited so the warped picture stays inside the input frame. The warp maps each
// output pixel to a ray of the virtual camera, rotates it into the real camera at the time its row was read out
// (rolling shutter: one rotation per band of rows) and projects it into the input; it is evaluated on a coarse grid
// and drawn as a mesh (stab_runtime.cpp).
//
// Axes: device = the gyroscope's (x right, y up, z out of the screen, natural orientation); camera = the input
// picture's (x right, y down, z forward). camFromDevice maps the first into the second (for a back camera with
// sensor orientation 90: x_cam = -y_dev, y_cam = -x_dev, z_cam = -z_dev, measured by tools/stab_calib).
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace xp::stab {

using Mat3 = std::array<std::array<double, 3>, 3>;

struct Quat {
    double w = 1, x = 0, y = 0, z = 0;
    Quat operator*(const Quat& b) const;
    Quat conj() const { return {w, -x, -y, -z}; }
    void normalize();
    static Quat fromRotVec(double rx, double ry, double rz);
    std::array<double, 3> toRotVec() const;
    Mat3 matrix() const;
};

/** The gyroscope integrated into orientations (world <- device), a ring of the recent samples. */
class GyroTrack {
public:
    explicit GyroTrack(size_t capacity = 8192);
    /** A sample: time (ns, the frames' clock), angular velocity (rad/s, device axes). */
    void add(int64_t t, double wx, double wy, double wz);
    bool empty() const { return n_ == 0; }
    int64_t first() const;
    int64_t last() const;
    /** Orientation at t (held at the ends of the covered range). */
    Quat at(int64_t t) const;
    size_t size() const { return n_; }

private:
    size_t idx(size_t i) const { return (start_ + i) % t_.size(); }
    std::vector<int64_t> t_;
    std::vector<Quat> q_;
    size_t start_ = 0, n_ = 0;
    int64_t lastT_ = 0;
    double lw_[3] = {0, 0, 0};
    Quat cur_;
};

struct Config {
    int inW = 0, inH = 0;    // input frames (the camera's stream)
    int outW = 0, outH = 0;  // output frames (the encoder)
    /** Share of the input's width and height the output shows while the camera is still (the rest is margin). */
    double visible = 0.9;
    double sigma = 0.6;    // s, smoothing
    double past = 0.9;     // s of the path before the frame used by the smoothing
    double future = 0.25;  // s after it (the frame waits for these gyro samples)
    double step = 1.0 / 120;
    /** Share of the margin used without restraint; beyond it the correction is compressed softly into the rest. */
    double knee = 0.6;
    Mat3 camFromDevice{{{0, -1, 0}, {-1, 0, 0}, {0, 0, -1}}};
    int64_t gyroOffset = 0;  // ns: gyro time = frame time + gyroOffset
    int gridX = 32, gridY = 18;
    int bands = 12;
    /** 0: stabilize; 1: fixed central crop, no correction (calibration clips). */
    int mode = 0;
};

/** A frame's timing (the capture result's) and its geometry in input pixels. */
struct FrameGeom {
    int64_t ts = 0;        // start of exposure of the first row (sensor timestamp)
    int64_t skew = 0;      // rolling shutter: first to last row
    int64_t exposure = 0;
    double f = 1000;       // focal length, input pixels
    double cx = 0, cy = 0; // principal point, input pixels
};

struct Warp {
    /** (gridX + 1) x (gridY + 1) input positions of the output grid's vertices, normalized (0..1), x then y. */
    std::vector<float> tex;
    double gain = 1;     // share of the smoothing's correction applied (soft limit)
    double wanted = 0;   // margin the full correction needed (share of the margin; > 1: beyond the frame)
    double used = 0;     // margin used
    double angleDeg = 0; // the applied correction at the frame's middle row
};

/** The gyro time the frame needs before it can be warped (its last row and the smoothing's future). */
int64_t readyTime(const Config& c, const FrameGeom& g);

void computeWarp(const Config& c, const GyroTrack& track, const FrameGeom& g, Warp& w);

}  // namespace xp::stab
