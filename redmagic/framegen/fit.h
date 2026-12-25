// SPDX-License-Identifier: Apache-2.0
// Which pictures go out for one of the game's, so that the screen gets a new one at every refresh and motion stays even.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace framegen {

constexpr int kMaxPictures = 5;     // for one of the game's, itself included: 30 fps on 144 Hz needs 4.8

// When the screen takes its pictures; ms, period 0: unknown
struct Beat { double at = 0, period = 0; };

// The moments to show between the last picture (0) and the new one (1). Exactly 1: the game's own picture
struct Plan {
    int count = 0;
    float at[kMaxPictures] = {};
};

// Two ways, by the number of refreshes per picture of the game:
//
// - (Almost) a whole number, like 60 fps on 120 Hz or 48 on 144: that many pictures, the last one is the game's own. A game never
//   runs at exactly half the screen's rate: at 59.7 fps on 119.8 Hz the pictures come later against the screen each time, and
//   every 2.3 s one is missing. Then one more is generated for that gap (steps of a third instead of a half), before anything
//   is missing. Too many waiting ones only cost time: one less.
//
// - Anything else, like 45 or 90 fps on 120 or 144 Hz: every refresh gets the picture of its own moment. At 90 on 144 that is 8
//   for 5 of the game's, 0.625 of a step apart. The game's own picture goes out where it is (almost) the right one. The steps are
//   made a little longer or shorter to keep the same time in hand.
class Fit {
  public:
    // now: work starts; interval: between two of the game's pictures; most: buffers there are
    Plan plan(double now, double interval, const Beat& beat, int most) {
        most = std::clamp(most, 1, kMaxPictures);
        if (beat.period <= 0) return even(1);
        beat_ = beat;
        advance(now);
        // Later than expected? Then keep more time in hand, for some seconds
        const double sent = now + cost_;
        if (expected_ > 0 && sent - expected_ < 50) margin_ = std::max(margin_, std::min(sent - expected_, beat.period * 0.8) + 1);
        margin_ += (kMargin - margin_) / 512;
        expected_ = sent + interval;
        int waiting = waiting_;
        double next = next_;
        for (; next <= sent; next += beat.period) waiting -= waiting > 0;

        const double refreshes = std::max(interval / beat.period, 1.0), whole = std::round(refreshes);
        const bool fits = std::abs(refreshes - whole) < (whole_ ? 0.10 : 0.06) || refreshes > kMaxPictures;
        if (fits != whole_) at_ = 1 / refreshes;
        whole_ = fits;
        // From the arrival of the next picture until the screen needs something of it, if n go out now
        const auto spare = [&](int n) { return next + (waiting + n) * beat.period - expected_; };
        if (fits) {
            const int n = std::min(int(whole), most);
            const double s = spare(n);
            if (s < margin_ && n < most) return more_++, even(n + 1);
            if (s > margin_ + beat.period * 1.6 && n > 1) return less_++, even(n - 1);
            return even(n);
        }
        Plan p;
        double step = (1 + correction_) / refreshes;
        for (; at_ <= 1 + kNear && p.count < most; at_ += step) p.at[p.count++] = std::abs(at_ - 1) <= kNear ? 1 : at_;
        at_ = std::max(at_ - 1, 0.0);
        // The same for every picture: the time in hand if the next one started right at its beginning
        const double error = spare(p.count) - at_ * interval - margin_;
        if (error > beat.period * 1.5) at_ += step, less_++;
        correction_ = std::clamp(error / interval * 0.1, -0.05, 0.05);
        return p;
    }
    // The game's picture alone goes out
    Plan alone() { expected_ = 0; at_ = 1; return even(1); }
    // Each picture when it is on its way. took: since the work for all of them started. Only the first one has to be there in time,
    // the screen needs the others a refresh later each
    void sent(double now, double took, bool first) {
        if (beat_.period <= 0) return;
        advance(now);
        waiting_++;
        if (first) cost_ += (took - cost_) / 16;
    }
    std::string report() {
        char s[160];
        snprintf(s, sizeof(s), "%d more, %d less, %d missed, margin %.1f ms, screen %.3f ms at %.2f", more_, less_, missed_, margin_, beat_.period, beat_.at);
        more_ = less_ = missed_ = 0;
        return s;
    }

    static Plan even(int count) {
        Plan p;
        for (p.count = count; count > 0; count--) p.at[count - 1] = float(count) / float(p.count);
        return p;
    }

  private:
    static constexpr double kMargin = 1.5;
    // SurfaceFlinger takes a picture 1 ms after a refresh; ours need half of one to get there
    static constexpr double kTakes = 0.5;
    static constexpr double kNear = 0.06;               // of the way to the next picture: under a millisecond at 60 fps
    void advance(double now) {
        if (std::abs(next_ - now) > 1000) next_ = now, waiting_ = 0;
        // the refresh nearest to the one we were at, by the newest timing
        next_ = beat_.at + kTakes + std::round((next_ - beat_.at - kTakes) / beat_.period) * beat_.period;
        for (; next_ <= now; next_ += beat_.period) waiting_ > 0 ? waiting_-- : missed_++;
    }

    Beat beat_;
    double next_ = 0, cost_ = 5, expected_ = 0, margin_ = kMargin;
    double at_ = 1, correction_ = 0;                    // second way: moment of the next picture, change of the steps
    int waiting_ = 0, more_ = 0, less_ = 0, missed_ = 0;
    bool whole_ = true;
};

}  // namespace framegen
