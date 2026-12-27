// SPDX-License-Identifier: Apache-2.0
// Ultra-low-latency SurfaceFlinger nanosecond timestamp pacer + Game Space Pace & Care controllers.
#pragma once

#include <android/log.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "nx819j_gui.h"

namespace xpeng_fg {

inline int64_t nowNs() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return int64_t(t.tv_sec) * 1'000'000'000LL + int64_t(t.tv_nsec);
}

inline double nowMs() { return double(nowNs()) * 1e-6; }

inline int getPropInt(const char* key, int def = 0) {
  char v[PROP_VALUE_MAX] = "";
  if (__system_property_get(key, v) <= 0) return def;
  return atoi(v);
}

inline float getPropFloat(const char* key, float def = 0.0f) {
  char v[PROP_VALUE_MAX] = "";
  if (__system_property_get(key, v) <= 0) return def;
  return strtof(v, nullptr);
}

inline std::string getPropStr(const char* key) {
  char v[PROP_VALUE_MAX] = "";
  __system_property_get(key, v);
  return v;
}

static constexpr int kMaxOutPerGame = 5;  // up to 30 fps -> 144 Hz (4.8 refreshes)

struct PresentPlan {
  int count = 0;
  float phase[kMaxOutPerGame]{};       // (0, 1) generated; 1.0 real frame B
  int64_t presentNs[kMaxOutPerGame]{}; // CLOCK_MONOTONIC desiredPresentTime for SurfaceFlinger
};

// Low-latency vsync-locked timestamp pacer:
// - Schedules each generated frame and real frame on exact SurfaceFlinger vsync slots using CLOCK_MONOTONIC nanoseconds.
// - Caps queue depth strictly to ~1 game frame (max 1-2 buffers in SF for 60->120, 2-4 for 30->120) so latency never ratchets up.
// - Supports both exact integer ratios (60->120, 30->120, 48->144, 72->144) and fractional ratios (30->144, 45->120, 90->144).
class LowLatencyPacer {
 public:
  void reset() {
    lastQueuedNs_ = 0;
    lastArrivedNs_ = 0;
    intervalNs_ = 16'666'667.0;
    fracPhase_ = 1.0;
    whole_ = true;
    genCostNs_ = 4'500'000.0;
    steady30Count_ = 0;
    true30_ = false;
    dropped_ = 0;
    more_ = 0;
    less_ = 0;
  }

  void recordGenCost(int64_t firstReadyNs) {
    if (firstReadyNs > 1'000'000LL && firstReadyNs < 30'000'000LL) {
      double clamped = std::clamp(double(firstReadyNs), 1'500'000.0, 25'000'000.0);
      // Fast attack when GPU cost rises (e.g. lower clock / heavier scene) so vsyncs are not missed.
      double alpha = (clamped > genCostNs_) ? 0.30 : 0.08;
      genCostNs_ += (clamped - genCostNs_) * alpha;
    }
  }

  double intervalMs() const { return intervalNs_ * 1e-6; }

  PresentPlan plan(int64_t arrivedNs, const VsyncClock& clk, int maxGenLevel, bool allowGen, int offFlags, int chosenFps = 0) {
    PresentPlan out{};
    if (lastArrivedNs_ > 0) {
      int64_t gap = arrivedNs - lastArrivedNs_;
      if (gap > 3'000'000LL && gap < 120'000'000LL) {
        // Fast attack on sudden FPS drops, smooth settle otherwise
        double alpha = std::abs(double(gap) - intervalNs_) > intervalNs_ * 0.25 ? 0.25 : 0.08;
        intervalNs_ += (double(gap) - intervalNs_) * alpha;
        // Detect a true locked-30 fps game (~33.3 ms steady) vs a heavy 60 fps game temporarily dipping.
        if (gap < 25'000'000LL) {
          steady30Count_ = 0;
          true30_ = false;
        } else if (gap >= 29'000'000LL && gap <= 38'000'000LL) {
          if (++steady30Count_ >= 75) true30_ = true;
        } else if (gap > 38'000'000LL) {
          steady30Count_ = std::max(0, steady30Count_ - 2);
        }
      } else if (gap >= 120'000'000LL) {
        // Loading pause: forget old schedule and emit Real immediately
        lastQueuedNs_ = 0;
        fracPhase_ = 1.0;
        steady30Count_ = 0;
        true30_ = false;
      }
    }
    if (genCostNs_ > 8'500'000.0) {
      steady30Count_ = 0;
      true30_ = false;
    }
    lastArrivedNs_ = arrivedNs;

    // Fallback or passthrough (real frame B alone, zero added latency)
    if (!allowGen || maxGenLevel <= 0) {
      out.count = 1;
      out.phase[0] = 1.0f;
      out.presentNs[0] = arrivedNs;
      lastQueuedNs_ = arrivedNs;
      return out;
    }

    int64_t period = clk.valid ? clk.periodNs : 8'333'333LL;
    if (period < 5'000'000LL) period = 6'944'444LL;

    // SurfaceFlinger's early compose deadline on Moto g200 (measured via dumpsys SurfaceFlinger):
    //   120 Hz (8.35 ms period): GL early SF duration = 10.33 ms, early SF duration = 12.33 ms
    //    90 Hz (11.14 ms period): GL early SF duration = 13.11 ms, early SF duration = 15.11 ms
    // Using period + 4.5 ms beats SF's commit deadline across 60/90/120/144 Hz so S_1 never misses its target vsync
    // and collides with R_B on the next vsync (which caused SF to drop S_1 and display 79-80 fps instead of locked 120).
    const int64_t sfMarginNs = period + 4'500'000LL;
    if (offFlags & 1) {
      int n = std::clamp(maxGenLevel + 1, 1, kMaxOutPerGame);
      int64_t base = nextVsyncAfter(arrivedNs + int64_t(genCostNs_) + sfMarginNs, clk, period);
      if (lastQueuedNs_ > 0 && base < lastQueuedNs_ + period) base = lastQueuedNs_ + period;
      out.count = n;
      for (int i = 0; i < n; ++i) {
        out.phase[i] = float(i + 1) / float(n);
        out.presentNs[i] = base + int64_t(i) * period;
      }
      lastQueuedNs_ = out.presentNs[n - 1];
      return out;
    }

    // Earliest vsync where S_1 will be GPU-ready before SF's commit deadline (sfMarginNs)
    int cushion = getPropInt("debug.framegen.cushion", 0);
    int64_t readyEst = arrivedNs + int64_t(genCostNs_) + sfMarginNs + int64_t(cushion) * period;
    int64_t firstV = nextVsyncAfter(readyEst, clk, period);

    // Keep strictly monotonic vsync slots relative to previous queued batch
    if (lastQueuedNs_ > 0) {
      int64_t minNext = lastQueuedNs_ + period;
      // Snap minNext to vsync grid
      minNext = nearestVsync(minNext, clk, period);
      if (firstV < minNext) firstV = minNext;
    }

    // STRICT LATENCY CAP: never let SF queue grow past ~1 game interval + SF commit pipeline + 1 vsync
    int64_t maxAhead = std::max(int64_t(intervalNs_), 2 * period) + sfMarginNs + period + int64_t(cushion) * period;
    if (firstV - arrivedNs > maxAhead) {
      // We fell behind (GPU spike / thermal drop): emit Real B immediately and re-anchor!
      dropped_++;
      out.count = 1;
      out.phase[0] = 1.0f;
      out.presentNs[0] = nextVsyncAfter(arrivedNs + 2'000'000LL, clk, period);
      lastQueuedNs_ = out.presentNs[0];
      fracPhase_ = 1.0;
      return out;
    }

    double refreshes = std::max(intervalNs_ / double(period), 1.0);
    // Cap total outputs per game frame so a heavy 60 fps game dipping to 35-45 fps never spirals to 3x/4x
    // (tripling GPU/DRAM/IPC load and thermal-throttling the device).
    // Explicit 30 fps selection or a proven steady 30 fps game (true30_) still gets full 30->120 / 30->144!
    int limitTotal;
    if (chosenFps > 0 && chosenFps <= 35) {
      limitTotal = kMaxOutPerGame;
    } else if (chosenFps > 35 && chosenFps <= 50) {
      limitTotal = 3;
    } else if (chosenFps > 50) {
      limitTotal = (maxGenLevel >= 2) ? 3 : 2;
    } else {
      limitTotal = true30_ ? kMaxOutPerGame : ((maxGenLevel >= 2) ? 3 : 2);
    }
    int maxTotal = std::clamp(int(std::ceil(refreshes + 0.5)), 1, limitTotal);
    double whole = std::round(refreshes);
    bool isWhole = std::abs(refreshes - whole) < (whole_ ? 0.10 : 0.06) || refreshes >= limitTotal || limitTotal <= 2;
    if (isWhole != whole_) fracPhase_ = 1.0 / refreshes;
    whole_ = isWhole;

    // Expected arrival of NEXT game frame + its first-frame readiness
    int64_t nextExpectedReady = arrivedNs + int64_t(intervalNs_) + int64_t(genCostNs_) + sfMarginNs + int64_t(cushion) * period;

    if (isWhole) {
      int n = std::clamp(int(whole), 1, maxTotal);
      // Check lead/lag relative to next game frame: keep ~0.5..1.5 vsyncs spare (NOT 5-8 buffers!)
      int64_t endAfterN = firstV + int64_t(n) * period;
      int64_t spare = endAfterN - nextExpectedReady;
      if (spare < -period / 3 && n < limitTotal) {
        n++;
        more_++;
      } else if (spare > (period * 4) / 3 && n > 1) {
        n--;
        less_++;
      }
      out.count = n;
      for (int i = 0; i < n; ++i) {
        out.phase[i] = float(i + 1) / float(n);
        out.presentNs[i] = firstV + int64_t(i) * period;
      }
    } else {
      // Fractional cadence (e.g. 30->144 = 4.8, 45->120 = 2.67, 60->144 = 2.4, 90->144 = 1.6)
      double step = 1.0 / refreshes;
      int64_t curV = firstV;
      constexpr double kNearReal = 0.08;
      while (fracPhase_ <= 1.0 + kNearReal && out.count < limitTotal) {
        out.phase[out.count] = std::abs(fracPhase_ - 1.0) <= kNearReal ? 1.0f : float(std::clamp(fracPhase_, 0.05, 0.95));
        out.presentNs[out.count] = curV;
        out.count++;
        curV += period;
        fracPhase_ += step;
      }
      if (out.count == 0) {
        out.count = 1;
        out.phase[0] = 1.0f;
        out.presentNs[0] = firstV;
      }
      fracPhase_ = std::max(fracPhase_ - 1.0, 0.0);
      // Gentle phase nudge so queue never drifts
      int64_t spare = firstV + int64_t(out.count) * period - nextExpectedReady - int64_t(fracPhase_ * intervalNs_);
      if (spare > (period * 3) / 2) {
        fracPhase_ += step;
        less_++;
      }
    }

    lastQueuedNs_ = out.presentNs[out.count - 1];
    // Android SurfaceFlinger latches a buffer when desiredPresentTime <= expectedPresentTime + period/2.
    // Subtracting period/4 centers the target right inside SF's latch window for that exact vsync (never 1 vsync late!).
    for (int i = 0; i < out.count; ++i) {
      out.presentNs[i] -= period / 4;
    }
    return out;
  }

  std::string report(const VsyncClock& clk) {
    char s[160];
    snprintf(s, sizeof(s), "gen=%.1fms more=%d less=%d drop=%d vsync=%.2fms",
             genCostNs_ * 1e-6, more_, less_, dropped_, clk.periodNs * 1e-6);
    more_ = less_ = dropped_ = 0;
    return s;
  }

 private:
  static int64_t nextVsyncAfter(int64_t targetNs, const VsyncClock& clk, int64_t period) {
    if (!clk.valid || clk.lastNs <= 0) return targetNs;
    int64_t diff = targetNs - clk.lastNs;
    int64_t k = (diff >= 0) ? ((diff + period - 1) / period) : (diff / period);
    return clk.lastNs + k * period;
  }

  static int64_t nearestVsync(int64_t targetNs, const VsyncClock& clk, int64_t period) {
    if (!clk.valid || clk.lastNs <= 0) return targetNs;
    double k = std::round(double(targetNs - clk.lastNs) / double(period));
    return clk.lastNs + int64_t(k) * period;
  }

  int64_t lastQueuedNs_ = 0;
  int64_t lastArrivedNs_ = 0;
  double intervalNs_ = 16'666'667.0;
  double genCostNs_ = 4'500'000.0;
  double fracPhase_ = 1.0;
  bool whole_ = true;
  int steady30Count_ = 0;
  bool true30_ = false;
  int dropped_ = 0, more_ = 0, less_ = 0;
};

// Game FPS limiter bridge (drives init.xpeng.redmagic.rc -> framegen-mode.sh cap).
// Avoids imposing RedMagic's Surface::queueBufferImpl usleep() cap on games already running <=60 fps
// (which blocks Vulkan vkQueuePresentKHR while holding the game's queue lock), and actively clears stale caps!
class Pace {
 public:
  static constexpr int kFast = 72, kSlow = 48, kHigh = 60;

  void setPackage(const std::string& pkg) {
    pkg_.clear();
    for (char c : pkg) {
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_') {
        pkg_.push_back(c);
      }
    }
    if (pkg_.size() > 64) pkg_.clear();
  }

  void reset() {
    cap_ = 0;
    clearStage_ = 0;
    wasGen_ = false;
    hiCount_ = 0;
    first_ = second_ = since_ = retry_ = lastClearMs_ = 0;
    count_ = off_ = 0;
    wait_ = 60e3;
  }

  void picture(double now, bool genEnabled, bool ultra, int chosen) {
    if (genEnabled != wasGen_) {
      wasGen_ = genEnabled;
      clearStage_ = 0;
      hiCount_ = 0;
    }
    if (!genEnabled) {
      if (clearStage_ == 0) {
        clearStage_ = 1;
        lastClearMs_ = now;
        ask(0);  // Clear any stale RedMagic fpsControl cap in GSR-only mode
      }
      return stop();
    }
    if (!first_) first_ = second_ = now;
    count_++;
    if (now - second_ < 1000.0) return;
    const double fps = (count_ - 1) * 1000.0 / (now - second_);
    second_ = now;
    count_ = 1;
    if (chosen) {
      hiCount_ = 0;
      if (chosen != cap_) return set(chosen, now);
      off_ = fps > chosen + 4 ? off_ + 1 : 0;
      if (off_ >= 2 && now - since_ > 1500.0) set(chosen, now);
      return;
    }
    if (!ultra) {
      // 120 Hz High (Auto): only cap uncapped >65 fps games (for 3 consecutive seconds so loading spikes
      // never slap a 60 fps usleep() cap on a native 60 fps Vulkan game!).
      // Actively clear RedMagic's startup / thermal software fpsControl caps so vkQueuePresentKHR never stalls.
      if (fps > 65.0) {
        if (++hiCount_ >= 3 && cap_ != kHigh) return set(kHigh, now);
      } else {
        hiCount_ = 0;
      }
      if (cap_ == kHigh) {
        if (fps > kHigh + 4 && now - since_ > 1500.0) ask(kHigh);
        return;
      }
      if (clearStage_ == 0) {
        clearStage_ = 1;
        lastClearMs_ = now;
        ask(0);
      } else if (clearStage_ == 1 && now - lastClearMs_ > 3500.0) {
        // Re-clear once after RedMagic Game Space finishes applying per-game startup policies.
        clearStage_ = 2;
        lastClearMs_ = now;
        ask(0);
      } else if (fps < 52.0 && now - lastClearMs_ > 15000.0) {
        // Guard against RedMagic ZtePowerControllerService re-imposing a 30 fps usleep() mid-game.
        lastClearMs_ = now;
        ask(0);
      }
      return;
    }
    if (!cap_ || (cap_ != kFast && cap_ != kSlow)) return set(kFast, now);
    if (now - since_ < 1500.0) return;
    const bool own = cap_ == kFast && (std::abs(fps - 60.0) < 0.8 || std::abs(fps - 45.0) < 0.6 || std::abs(fps - 30.0) < 0.4);
    const bool off = cap_ == kSlow ? fps > kSlow + 4 : fps < kFast - 3 && !own;
    off_ = off ? off_ + 1 : 0;
    if (cap_ == kFast && !off && !own && now - since_ > 30e3) wait_ = 60e3;
    if (cap_ == kSlow && now > retry_) {
      set(kFast, now);
    } else if (cap_ == kFast && off_ >= 5) {
      __android_log_print(ANDROID_LOG_INFO, "xpeng-gamecore", "game reaches %.0f fps: cap %d instead of %d", fps, kSlow, kFast);
      set(kSlow, now);
      retry_ = now + wait_;
      wait_ = std::min(wait_ * 2.0, 960e3);
    } else if (off_ == 2) {
      ask(cap_);
    }
  }

  void idle(double now) {
    if (cap_ && now - second_ > 1500.0) stop();
  }
  bool active() const { return cap_ != 0; }
  void stop() {
    if (cap_) set(0, 0);
    first_ = second_ = 0;
    count_ = 0;
  }

  void ask(int cap) const {
    static uint32_t nonce = 0;
    char val[PROP_VALUE_MAX];
    const uint32_t seq = ++nonce;
    if (!pkg_.empty()) {
      if (cap) snprintf(val, sizeof(val), "%d,%s,%u", cap, pkg_.c_str(), seq);
      else snprintf(val, sizeof(val), "off,%s,%u", pkg_.c_str(), seq);
    } else {
      if (cap) snprintf(val, sizeof(val), "%d,,%u", cap, seq);
      else snprintf(val, sizeof(val), "off,,%u", seq);
    }
    __system_property_set("vendor.xpeng.framegen.cap", val);
  }

 private:
  void set(int cap, double now) {
    cap_ = cap;
    since_ = now;
    off_ = 0;
    ask(cap_);
  }

  std::string pkg_;
  int cap_ = 0, count_ = 0, off_ = 0, clearStage_ = 0, hiCount_ = 0;
  bool wasGen_ = false;
  double first_ = 0, second_ = 0, since_ = 0, retry_ = 0, lastClearMs_ = 0, wait_ = 60e3;
};

// Quality & GPU telemetry controller:
// Defaults to flowMax=420 (720p Moto g200 720x1640 -> 180x410 scale=4; 1080p -> 135x308 scale=8),
// avoiding mid-game 480ms Vulkan pipeline rebuild stalls while supporting debug.framegen.quality=2 (620 Fine).
class Care {
 public:
  uint32_t chooseFlowMax(double /*tookMs*/, double /*intervalMs*/) {
    Gpu gpu = readGpu();
    clockFrac_ = std::clamp(gpu.clock, 0.35f, 1.0f);
    int overrideQ = getPropInt("debug.framegen.quality", 0);  // 0/1 = 420 (default), 2 = 620 (fine)
    if (overrideQ == 2) return 620u;
    return 420u;
  }

  float gpuClockFrac() const { return clockFrac_; }

 private:
  struct Gpu { float load = 0.5f, clock = 0.7f; };
  static float readSysfs(const char* path) {
    char buf[32] = "";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1.0f;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n > 0 ? strtof(buf, nullptr) : -1.0f;
  }
  static Gpu readGpu() {
    float busy = readSysfs("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage");
    float clk = readSysfs("/sys/class/kgsl/kgsl-3d0/gpuclk");
    float max = readSysfs("/sys/class/kgsl/kgsl-3d0/max_gpuclk");
    if (busy < 0 || clk <= 0 || max <= 0) return {};
    return {busy / 100.0f * clk / max, clk / max};
  }

  float clockFrac_ = 0.7f;
};

}  // namespace xpeng_fg
