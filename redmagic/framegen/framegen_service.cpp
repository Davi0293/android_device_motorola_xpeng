// SPDX-License-Identifier: Apache-2.0
//
// Frame generation and upscaling for Game Space, on the GPU.
//
// On NX819J, Game Space -> gppservice -> libgppvppgfrcplussession hands every frame of the game to the chip's video
// processor (vendor.qti.hardware.vpp, AIDL). The Snapdragon 888's one stops at 33 fps and AOSPA only has its HIDL
// interface, so this service answers in its place. RedMagic's side, including the frame pacing, is unchanged.
//
// Port 0 brings the game's pictures, port 1 empty buffers. For every picture we return the generated ones between it and
// the picture before (kGenerated: may be dropped when late), then the picture itself, upscaled if the ports differ.

#define LOG_TAG "framegen-xpeng"

#include <aidl/vendor/qti/hardware/vpp/BnVpp.h>
#include <aidl/vendor/qti/hardware/vpp/BnVppService.h>
#include <android/binder_ibinder_platform.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>
#include <dirent.h>
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <atomic>
#include <string>
#include <thread>

#include "engine.h"

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace vpp = aidl::vendor::qti::hardware::vpp;
using framegen::Engine;
using framegen::Picture;
using framegen::Size;
using ndk::ScopedAStatus;

namespace {

constexpr int kOk = 0, kError = 1;
constexpr int kInput = 0, kOutput = 1;
constexpr int kGenerated = 0x80;
constexpr int kMaxGenerated = 3;
constexpr double kMaxShown = 150;       // pictures per second; the screen does 144
constexpr double kMaxGapMs = 120;       // longer pause between two pictures: a loading screen, nothing to fill in
constexpr int kFormatUbwc = 3;          // VppPortParam.format: compressed NV12, else plain NV12
constexpr int kGrallocUbwc = 0x7fa30c06, kGrallocLinear = 0x7fa30c04;

double nowMs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// For tests: debug.framegen.off = 1 does not fit the pictures to the screen, 2 leaves the threads at normal priority, 3 both
int testOff() {
    char value[PROP_VALUE_MAX] = "";
    __system_property_get("debug.framegen.off", value);
    return atoi(value);
}

// The threads that carry a game's pictures work in short bursts and have a few milliseconds for it. At normal priority a game
// that fills all cores keeps them waiting for up to 7. SurfaceFlinger's threads have the same class for the same reason.
void urgent(pid_t thread) {
    const sched_param p = {.sched_priority = 1};
    if (sched_setscheduler(thread, SCHED_FIFO | SCHED_RESET_ON_FORK, &p)) LOGE("priority of %d: %s", thread, strerror(errno));
}
// Those of gppservice: one per game takes its pictures and passes them to us, one passes ours to SurfaceFlinger
void urgentClient(pid_t client) {
    const std::string tasks = "/proc/" + std::to_string(client) + "/task/";
    DIR* dir = opendir(tasks.c_str());
    if (!dir) {
        LOGE("%s: %s", tasks.c_str(), strerror(errno));
        return;
    }
    while (dirent* e = readdir(dir)) {
        char name[32] = "";
        const int fd = open((tasks + e->d_name + "/comm").c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        if (read(fd, name, sizeof(name) - 1) > 0 && (!strncmp(name, "GPPWorker", 9) || !strncmp(name, "VPPOBDWorker", 12)))
            urgent(atoi(e->d_name));
        close(fd);
    }
    closedir(dir);
}

// When the screen takes its pictures. The kernel tells it, for a tenth of a second at a time; in between it is calculated.
class Screen : public std::enable_shared_from_this<Screen> {
  public:
    void start() {
        std::thread([self = shared_from_this()] { self->run(); }).detach();
    }
    void stop() { running_ = false; }
    struct Beat { double at = 0, period = 0; };         // ms; period 0: unknown
    Beat beat() {
        std::lock_guard l(lock_);
        return beat_;
    }

  private:
    // Waits for `count` more refreshes; false: this one is not on
    static bool wait(int fd, int pipe, int count, unsigned* number, double* at) {
        drm_wait_vblank v;
        int e;
        do {
            v = {};
            v.request.type = drm_vblank_seq_type(_DRM_VBLANK_RELATIVE | (pipe << _DRM_VBLANK_HIGH_CRTC_SHIFT));
            v.request.sequence = count;
            e = ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &v);
        } while (e && errno == EINTR);
        *number = v.reply.sequence;
        *at = v.reply.tval_sec * 1e3 + v.reply.tval_usec / 1e3;
        return !e;
    }
    void run() {
        pthread_setname_np(pthread_self(), "screen");
        ndk::ScopedFileDescriptor fd(open("/dev/dri/card0", O_RDWR | O_CLOEXEC));
        if (fd.get() < 0) {
            LOGE("/dev/dri/card0: %s", strerror(errno));
            return;
        }
        ioctl(fd.get(), DRM_IOCTL_DROP_MASTER, 0);      // only the composer may own the display, even if we were the first here
        int pipe = 0, failed = 0;
        while (running_) {
            unsigned n0, n1;
            double t0, t1;
            if (wait(fd.get(), pipe, 1, &n0, &t0) && wait(fd.get(), pipe, 12, &n1, &t1) && n1 > n0) {
                const double period = (t1 - t0) / (n1 - n0);
                std::lock_guard l(lock_);
                const bool same = std::abs(period - beat_.period) < beat_.period * 0.01;
                beat_ = {t1, same ? beat_.period + (period - beat_.period) / 4 : period};
                failed = 0;
            } else {
                pipe = (pipe + 1) % 6;
                if (++failed == 6) LOGE("no screen timing: %s", strerror(errno));
                if (failed >= 6) std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    std::mutex lock_;
    Beat beat_;
    std::atomic<bool> running_ = true;
};

// How many pictures go out for one of the game's. A game never runs at exactly half the screen's rate: at 59.7 fps on 119.8 Hz
// the pictures come later against the screen each time, and every 2.3 s one is missing. Then one more is generated for that
// gap (steps of a third instead of a half), before anything is missing. Too many waiting ones only cost time: one less.
class Fit {
  public:
    // base: what the level asks for; now: work starts; interval: between two of the game's pictures
    int count(int base, double now, double interval, const Screen::Beat& beat) {
        if (beat.period <= 0 || base < 2) return base;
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
        const double spare = next + (waiting + base) * beat.period - expected_;   // from the next ones' arrival until they are needed
        // Only small gaps: filling them for a game far below the level's rate made it slower still (43.7 -> 38.4 fps)
        const double lacking = interval / beat.period - base;   // pictures per one of the game's
        fill_ = lacking < (fill_ ? 0.45 : 0.35);
        if (spare < margin_ && fill_) return more_++, base + 1;
        if (spare > margin_ + beat.period * 2.25) return less_++, base - 1;
        return base;
    }
    void sent(int count, double now, double took) {
        if (beat_.period <= 0) return;
        advance(now);
        waiting_ += count;
        cost_ += (took - cost_) / 16;
    }
    void forget() { expected_ = 0; }                    // a pause
    std::string report() {
        char s[160];
        snprintf(s, sizeof(s), "%d more, %d less, %d missed, margin %.1f ms, screen %.3f ms at %.2f", more_, less_, missed_, margin_, beat_.period, beat_.at);
        more_ = less_ = missed_ = 0;
        return s;
    }

  private:
    static constexpr double kMargin = 1.5;
    // SurfaceFlinger takes a picture 1 ms after a refresh; ours need half of one to get there
    static constexpr double kTakes = 0.5;
    void advance(double now) {
        if (std::abs(next_ - now) > 1000) next_ = now, waiting_ = 0;
        // the refresh nearest to the one we were at, by the newest timing
        next_ = beat_.at + kTakes + std::round((next_ - beat_.at - kTakes) / beat_.period) * beat_.period;
        for (; next_ <= now; next_ += beat_.period) waiting_ > 0 ? waiting_-- : missed_++;
    }

    Screen::Beat beat_;
    double next_ = 0, cost_ = 5, expected_ = 0, margin_ = kMargin;
    int waiting_ = 0, more_ = 0, less_ = 0, missed_ = 0;
    bool fill_ = true;
};

struct Buffer {
    vpp::VppBuffer info;                // without the handle
    ndk::ScopedFileDescriptor fd;
    ino_t id = 0;
    double arrived = 0;
};

// How fast the game may run. While pictures are generated, RedMagic holds a game at half or a third of the screen's rate, but
// on chips it does not know always at 60. "High" (one generated) runs the screen at 120 Hz, which fits; "Ultra" (two) at
// 144 Hz, which 60 does not fill evenly. So with "Ultra" we ask for 72 (every second picture is real), and for 48 when the
// game does not get there. init passes the property on to SurfaceFlinger (init.xpeng.redmagic.rc); the last one to ask
// wins there. RedMagic does not ask again when the player goes back to "High" in the game, so then we ask for its 60.
class Pace {
  public:
    static constexpr int kFast = 72, kSlow = 48, kHigh = 60;

    void picture(double now, bool ultra) {
        if (!ultra) {
            if (cap_) ask(kHigh);
            cap_ = 0;
            return stop();
        }
        if (!first_) first_ = second_ = now;
        count_++;
        if (now - second_ < 1000) return;
        const double fps = (count_ - 1) * 1000 / (now - second_);
        second_ = now;
        count_ = 1;
        if (!cap_) return set(kFast, now);              // a second after the start: RedMagic has set its own
        if (now - since_ < 1500) return;                // the game follows within a few pictures
        const bool off = cap_ == kFast ? fps < kFast - 3 : fps > kSlow + 4;
        off_ = off ? off_ + 1 : 0;
        if (cap_ == kFast && !off && now - since_ > 30e3) wait_ = 60e3;
        if (cap_ == kSlow && now > retry_) {
            set(kFast, now);
        } else if (cap_ == kFast && off_ >= 5) {
            LOGI("the game reaches %.0f fps: %d instead of %d", fps, kSlow, kFast);
            set(kSlow, now);
            retry_ = now + wait_;
            wait_ = std::min(wait_ * 2, 960e3);
        } else if (off_ == 2) {
            ask();
        }
    }
    void idle(double now) {
        if (cap_ && now - second_ > 1500) stop();       // the game is in the background
    }
    bool active() const { return cap_; }
    void stop() {
        if (cap_) set(0, 0);
        first_ = second_ = 0;
        count_ = 0;
    }
    static void ask(int cap) { __system_property_set("vendor.xpeng.framegen.cap", std::to_string(cap).c_str()); }

  private:
    void set(int cap, double now) {
        cap_ = cap;
        since_ = now;
        off_ = 0;
        ask();
    }
    void ask() { ask(cap_); }

    int cap_ = 0, count_ = 0, off_ = 0;
    double first_ = 0, second_ = 0, since_ = 0, retry_ = 0, wait_ = 60e3;
};

// Everything a session owns. The worker thread keeps it alive, so a hanging client cannot take it away under the GPU.
class Core : public std::enable_shared_from_this<Core> {
  public:
    Core(std::shared_ptr<vpp::IVppCallbacks> callbacks, pid_t client) : callbacks_(std::move(callbacks)), client_(client) {}

    void start() {
        std::thread([self = shared_from_this()] {
            pthread_setname_np(pthread_self(), "framegen");
            if (!(testOff() & 2)) urgent(0);
            self->run();
        }).detach();
    }

    bool configure(const vpp::VppPortParam& in, const vpp::VppPortParam& out) {
        bool ok = false;
        return call([this, in, out, &ok] { ok = setSizes(in, out); }) && ok;
    }
    void stop() {
        call([this] { giveBack(kInput); giveBack(kOutput); running_ = false; });
    }
    void drain() {
        post([this] {
            while (!inputs_.empty() && !outputs_.empty()) process();
            giveBack(kInput);
            callbacks_->eventDrainDone(&ignored_);
        });
    }
    void flush(int port) {
        post([this, port] {
            if (port != kOutput) giveBack(kInput);
            if (port != kInput) giveBack(kOutput);
            vpp::FlushDone done;
            done.port = port;
            callbacks_->eventFlushDone(done, &ignored_);
        });
    }
    void reconfigure(const vpp::VppPortParam& in, const vpp::VppPortParam& out) {
        post([this, in, out] {
            vpp::ReconfigDone done;
            done.error = setSizes(in, out) ? kOk : kError;
            callbacks_->eventReconfigDone(done, &ignored_);
        });
    }
    void setGenerated(int count) {
        std::lock_guard l(lock_);
        wanted_ = std::clamp(count, 0, kMaxGenerated);
        if (wanted_) level_ = wanted_;
    }
    void queue(int port, Buffer buffer) {
        std::lock_guard l(lock_);
        (port == kInput ? newInputs_ : newOutputs_).push_back(std::move(buffer));
        wake_.notify_all();
    }

  private:
    void post(std::function<void()> task) {
        std::lock_guard l(lock_);
        tasks_.push_back(std::move(task));
        wake_.notify_all();
    }
    // Runs the task on the worker and waits. The client may hold a lock our callbacks need: give up after a second.
    bool call(std::function<void()> task) {
        struct Wait { std::mutex m; std::condition_variable c; bool done = false; };
        auto w = std::make_shared<Wait>();
        std::unique_lock l(w->m);   // the task writes into our caller's frame only while we wait
        auto alive = std::make_shared<bool>(true);
        {
            std::lock_guard g(lock_);
            if (gone_) return false;
        }
        post([w, alive, task = std::move(task)] {
            std::lock_guard g(w->m);
            if (*alive) task();
            w->done = true;
            w->c.notify_all();
        });
        bool ok = w->c.wait_for(l, std::chrono::seconds(2), [&] { return w->done; });
        *alive = false;
        if (!ok) LOGE("the worker does not answer");
        return ok;
    }

    void run() {
        const double t = nowMs();
        ready_ = engine_.init();
        if (ready_) engine_.limitRange(true);
        engine_.coloursAtFirstPixel(true);      // that is how the session library converts them
        LOGI("engine %s in %.0f ms", ready_ ? "ready" : "FAILED", nowMs() - t);
        screen_->start();
        while (running_) {
            std::deque<std::function<void()>> tasks;
            {
                std::unique_lock l(lock_);
                const auto work = [this] {
                    return !tasks_.empty() || !newInputs_.empty() || !newOutputs_.empty() || canProcess();
                };
                if (pace_.active()) wake_.wait_for(l, std::chrono::milliseconds(500), work);
                else wake_.wait(l, work);
                tasks.swap(tasks_);
                std::move(newInputs_.begin(), newInputs_.end(), std::back_inserter(inputs_));
                std::move(newOutputs_.begin(), newOutputs_.end(), std::back_inserter(outputs_));
                newInputs_.clear();
                newOutputs_.clear();
                generate_ = wanted_ ? level_.load() : 0;
            }
            for (auto& task : tasks) task();
            pace_.idle(nowMs());
            if (running_ && canProcess()) process();
        }
        pace_.stop();
        screen_->stop();
        dropPictures();
        LOGI("session closed");
        std::lock_guard l(lock_);
        gone_ = true;
    }

    // A picture and the generated ones before it need a buffer each. When the game is ahead of us, the picture alone goes out.
    bool canProcess() const {
        if (inputs_.empty() || outputs_.empty()) return false;
        return inputs_.size() > 1 || outputs_.size() > size_t(toGenerate());
    }
    int toGenerate() const {
        if (!generate_ || !havePrevious_ || inputs_.empty()) return 0;
        return inputs_.front().arrived - previous_.arrived > kMaxGapMs ? 0 : std::min(generate_, fits_);
    }

    // The level Game Space asks for. After a change in the running game the session library still tells us the old one.
    void readLevel(double now) {
        char value[PROP_VALUE_MAX] = "";
        __system_property_get("vendor.gpp.gfrc.interp.rate", value);
        const int level = atoi(value);
        if (level > 0) level_ = std::min(level, kMaxGenerated);
        levelRead_ = now;
        test_ = testOff();
    }

    // How many generated pictures per real one still reach the screen: a game that runs at 120 by itself needs none
    void measure(double arrived) {
        const double gap = arrived - arrived_;
        arrived_ = arrived;
        if (gap > kMaxGapMs) return;
        interval_ += (gap - interval_) / 16;
        const double fps = 1000 / std::max(interval_, 1.0);
        while (fits_ > 0 && (fits_ + 1) * fps > kMaxShown * 1.07) fits_--;
        while (fits_ < kMaxGenerated && (fits_ + 2) * fps <= kMaxShown) fits_++;
    }

    bool setSizes(const vpp::VppPortParam& in, const vpp::VppPortParam& out) {
        giveBack(kInput);
        giveBack(kOutput);
        dropPictures();
        LOGI("%dx%d -> %dx%d, format %d/%d, stride %d/%d, %d generated", in.width, in.height, out.width, out.height, in.format,
             out.format, in.stride, out.stride, wanted_);
        if (!ready_ || in.width < 64 || in.height < 64 || out.width < 64 || out.height < 64) return false;
        return engine_.configure({in.width, in.height}, {out.width, out.height},
                                 in.format == kFormatUbwc ? kGrallocUbwc : kGrallocLinear,
                                 out.format == kFormatUbwc ? kGrallocUbwc : kGrallocLinear);
    }

    Picture* picture(const Buffer& b, bool output) {
        auto& known = pictures_[output];
        if (auto it = known.find(b.id); it != known.end()) {
            it->second.used = in_;
            return it->second.picture;
        }
        Picture* p = engine_.importFd(b.fd.get(), output);
        if (p) known[b.id] = {p, in_};
        return p;
    }
    // Forgets buffers that did not come back for 300 of the game's pictures: the queue has new ones. There can be more than
    // 24 at a time ("Ultra"), and importing one costs as much CPU time as a whole picture.
    void dropOldPictures() {
        for (auto& known : pictures_) {
            for (auto it = known.begin(); it != known.end();) {
                if (in_ - it->second.used < 300) { ++it; continue; }
                engine_.release(it->second.picture);
                it = known.erase(it);
            }
        }
    }
    void dropPictures() {
        for (auto& known : pictures_) {
            for (auto& [id, k] : known) engine_.release(k.picture);
            known.clear();
        }
    }

    void done(int port, Buffer& b) {
        b.fd.set(-1);
        ScopedAStatus st = port == kInput ? callbacks_->inputBufferDone(b.info, &ignored_)
                                          : callbacks_->outputBufferDone(b.info, &ignored_);
        if (!st.isOk()) running_ = false;               // the client is gone
    }
    void send(const vpp::VppBuffer& from, int64_t timestamp, int flags, bool good) {
        Buffer out = std::move(outputs_.front());
        outputs_.pop_front();
        out.info.timestamp = timestamp;
        out.info.flags = flags;
        out.info.cookieInToOut = from.cookieInToOut;
        out.info.pixel.filledLen = good ? std::max(out.info.pixel.allocLen, 1) : 0;
        out.info.pixel.validDataLen = out.info.pixel.filledLen;
        done(kOutput, out);
    }
    void giveBack(int port) {
        if (port == kInput && havePrevious_) {
            done(kInput, previous_);
            havePrevious_ = false;
            engine_.forgetMotion();
        }
        auto& all = port == kInput ? inputs_ : outputs_;
        for (Buffer& b : all) {
            if (port == kOutput) b.info.pixel.filledLen = 0;
            done(port, b);
        }
        all.clear();
    }

    void process() {
        const double t = nowMs();
        int n = std::min<int>(toGenerate(), int(outputs_.size()) - 1);
        Buffer in = std::move(inputs_.front());
        inputs_.pop_front();
        if (++in_ % 64 == 0) dropOldPictures();
        measure(in.arrived);
        if (in.arrived - levelRead_ > 500) readLevel(in.arrived);
        pace_.picture(in.arrived, generate_ > 1);
        if (in_ == 8 && !(test_ & 2)) urgentClient(client_);
        if (n > 0 && !(test_ & 1)) n = std::min({fit_.count(n + 1, t, interval_, screen_->beat()) - 1, kMaxGenerated, int(outputs_.size()) - 1});
        else fit_.forget();
        Picture* b = picture(in, false);
        Picture* a = n > 0 ? picture(previous_, false) : nullptr;
        // All pictures go to the GPU together, but each is sent as soon as it is ready
        const int made = a && b ? n : 0;
        GLsync ready[kMaxGenerated + 1] = {};
        if (made) engine_.analyse(a, b);
        for (int i = 0; i <= made; i++) {
            Picture* out = picture(outputs_[i], true);
            if (!b || !out) continue;
            if (i < made) engine_.interpolate(a, b, float(i + 1) / float(made + 1), out);
            else engine_.show(b, out);
            ready[i] = engine_.mark();
        }
        for (int i = 0; i <= made; i++) {
            const bool good = ready[i] && engine_.finish(ready[i], 200);
            const int64_t from = previous_.info.timestamp, to = in.info.timestamp;
            if (i < made) send(in.info, from + (to - from) * (i + 1) / (made + 1), in.info.flags | kGenerated, good);
            else send(in.info, to, in.info.flags, good);
            made_ += good && i < made;
        }

        fit_.sent(made + 1, nowMs(), nowMs() - t);

        if (havePrevious_) done(kInput, previous_);
        havePrevious_ = false;
        if (generate_ && b) {
            previous_ = std::move(in);                  // needed for the pictures up to the next one
            havePrevious_ = true;
        } else {
            done(kInput, in);
        }
        const double took = nowMs() - t;
        shown_++;
        spent_ += took;
        longest_ = std::max(longest_, took);
        if (t - reported_ > 10000) {
            if (reported_ > 0)
                LOGI("%.1f fps from the game, %.1f generated, %.1f ms per picture (longest %.1f); %s",
                     shown_ * 1e3 / (t - reported_), made_ * 1e3 / (t - reported_), spent_ / shown_, longest_, fit_.report().c_str());
            reported_ = t;
            shown_ = made_ = 0;
            spent_ = longest_ = 0;
        }
    }

    const std::shared_ptr<vpp::IVppCallbacks> callbacks_;
    const pid_t client_;
    const std::shared_ptr<Screen> screen_ = std::make_shared<Screen>();
    Fit fit_;
    int test_ = 0;
    std::mutex lock_;                                   // guards the six below; the rest belongs to the worker
    std::condition_variable wake_;
    std::deque<std::function<void()>> tasks_;
    std::deque<Buffer> newInputs_, newOutputs_;
    int wanted_ = 0;
    std::atomic<int> level_ = 1;
    bool gone_ = false;

    Engine engine_;
    bool ready_ = false, running_ = true, havePrevious_ = false;
    int generate_ = 0, ignored_ = 0;
    std::deque<Buffer> inputs_, outputs_;
    Buffer previous_;
    struct Known { Picture* picture; int64_t used; };
    std::map<ino_t, Known> pictures_[2];                // input, output
    int64_t in_ = 0;                                    // pictures from the game so far
    Pace pace_;
    double levelRead_ = 0;
    int fits_ = kMaxGenerated;
    double arrived_ = 0, interval_ = 1000 / 60.0;       // of the game's pictures, ms
    int shown_ = 0, made_ = 0;
    double reported_ = 0, spent_ = 0, longest_ = 0;
};

class Session : public vpp::BnVpp {
  public:
    ~Session() override { close(); }

    ScopedAStatus initSession(int, const std::shared_ptr<vpp::IVppCallbacks>& callbacks, int* r) override {
        std::lock_guard l(lock_);
        *r = kError;
        if (!callbacks || core_) return ScopedAStatus::ok();
        core_ = std::make_shared<Core>(callbacks, AIBinder_getCallingPid());
        core_->start();
        *r = kOk;
        return ScopedAStatus::ok();
    }
    ScopedAStatus setParameter(int port, const vpp::VppPortParam& p, int* r) override {
        std::lock_guard l(lock_);
        *r = port == kInput || port == kOutput ? kOk : kError;
        if (*r == kOk) ports_[port] = p;
        return ScopedAStatus::ok();
    }
    ScopedAStatus openSession(int* r) override {
        auto c = core();
        *r = c && c->configure(ports_[kInput], ports_[kOutput]) ? kOk : kError;
        open_ = *r == kOk;
        return ScopedAStatus::ok();
    }
    ScopedAStatus closeSession(int* r) override {
        close();
        *r = kOk;
        return ScopedAStatus::ok();
    }
    ScopedAStatus termSession() override {
        close();
        return ScopedAStatus::ok();
    }
    ScopedAStatus reconfigure(const vpp::VppPortParam& in, const vpp::VppPortParam& out, int* r) override {
        return with(r, [&](Core& c) { c.reconfigure(in, out); });
    }
    ScopedAStatus drain(int* r) override { return with(r, [](Core& c) { c.drain(); }); }
    ScopedAStatus flush(int port, int* r) override { return with(r, [&](Core& c) { c.flush(port); }); }
    ScopedAStatus queueBuf(int port, const vpp::VppBuffer& buffer, int* r) override {
        *r = kError;
        auto c = core();
        const auto& fds = buffer.pixel.handle.fds;
        if (!c || !open_ || (port != kInput && port != kOutput) || fds.empty()) return ScopedAStatus::ok();
        Buffer b;
        b.fd = fds[0].dup();
        struct stat st;
        if (b.fd.get() < 0 || fstat(b.fd.get(), &st)) return ScopedAStatus::ok();
        b.id = st.st_ino;
        b.arrived = nowMs();
        b.info.pixel.offset = buffer.pixel.offset;
        b.info.pixel.allocLen = buffer.pixel.allocLen;
        b.info.pixel.filledLen = buffer.pixel.filledLen;
        b.info.pixel.validDataLen = buffer.pixel.validDataLen;
        b.info.flags = buffer.flags;
        b.info.timestamp = buffer.timestamp;
        b.info.cookieInToOut = buffer.cookieInToOut;
        b.info.cookie = buffer.cookie;
        c->queue(port, std::move(b));
        *r = kOk;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getRequirements(const vpp::VppPortParam&, const vpp::VppPortParam&, vpp::VppRequirements* r) override {
        r->error = kOk;
        return ScopedAStatus::ok();
    }
    ScopedAStatus setCtrlFrc(const vpp::VppCtrlFrc& frc, int* r) override {
        const int count = frc.segments.empty() || frc.segments[0].level == 0 ? 0 : frc.segments[0].interp;
        LOGI("frame generation: %d", count);
        return with(r, [&](Core& c) { c.setGenerated(count); });
    }

    // Upscaling follows from the port sizes; the rest is for video playback
    ScopedAStatus setCtrlAis(const vpp::VppCtrlAis&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlAie(const vpp::VppCtrlAie&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlCade(const vpp::VppCtrlCade&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlCnr(const vpp::VppCtrlCnr&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlDi(const vpp::VppCtrlDi&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlEar(const vpp::VppCtrlEar&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlMeas(const vpp::VppCtrlMeas&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlQbr(const vpp::VppCtrlQbr&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlSplitScreen(const vpp::VppCtrlSplitScreen&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlTnr(const vpp::VppCtrlTnr&, int* r) override { return fine(r); }
    ScopedAStatus setCtrlVppMode(int, int* r) override { return fine(r); }
    ScopedAStatus setVidPropCodec(int, int* r) override { return fine(r); }
    ScopedAStatus setVidPropNonRealTime(int, int* r) override { return fine(r); }
    ScopedAStatus setVidPropOperatingRate(int, int* r) override { return fine(r); }
    ScopedAStatus setVidPropPriority(int, int* r) override { return fine(r); }

  private:
    static ScopedAStatus fine(int* r) {
        *r = kOk;
        return ScopedAStatus::ok();
    }
    std::shared_ptr<Core> core() {
        std::lock_guard l(lock_);
        return core_;
    }
    template <typename F>
    ScopedAStatus with(int* r, F f) {
        auto c = core();
        *r = c ? kOk : kError;
        if (c) f(*c);
        return ScopedAStatus::ok();
    }
    void close() {
        std::shared_ptr<Core> c;
        {
            std::lock_guard l(lock_);
            c.swap(core_);
            open_ = false;
        }
        if (c) c->stop();
    }

    std::mutex lock_;
    std::shared_ptr<Core> core_;
    vpp::VppPortParam ports_[2];
    std::atomic<bool> open_ = false;
};

struct Service : public vpp::BnVppService {
    ScopedAStatus getNewVppSession(int, std::shared_ptr<vpp::IVpp>* out) override {
        *out = ndk::SharedRefBase::make<Session>();
        if (!(testOff() & 2)) AIBinder_setInheritRt((*out)->asBinder().get(), true);
        return ScopedAStatus::ok();
    }
};

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto service = ndk::SharedRefBase::make<Service>();
    const std::string name = std::string(Service::descriptor) + "/default";
    if (int e = AServiceManager_addService(service->asBinder().get(), name.c_str())) {
        LOGE("cannot register %s: %d", name.c_str(), e);
        return 1;
    }
    Pace::ask(0);                                       // left behind if we crashed
    LOGI("ready");
    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 1;
}
