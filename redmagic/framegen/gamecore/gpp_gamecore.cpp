// SPDX-License-Identifier: Apache-2.0
// Native Vulkan UBWC RGBA Frame Generation & SGSR1 Upscaling replacement for libgppgamecore.so.
//
// Plugs directly into RedMagic's /system/bin/gppservice via CreateFactory() -> Factory -> GPPSession,
// eliminating RGBToNV12, linear uncompressed NV12 output, AIDL IPC to framegen-service, and SF FIFO pileup.
// Setprop debug.framegen.legacy=1 falls back to /system/lib64/libgppvppgfrcplussession.so for A/B testing.

#define LOG_TAG "xpeng-gamecore"

#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "nx819j_gui.h"
#include "pacer.h"
#include "vk_engine.h"

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// Required by gppservice's Clang Cross-DSO CFI (__cfi_slowpath) when invoking Factory/GPPSession virtual methods.
extern "C" __attribute__((visibility("default"), aligned(4096))) void __cfi_check(
    uint64_t /*call_site_type_id*/, void* /*target_addr*/, void* /*diag*/) {}

namespace {

using namespace xpeng_fg;

// Exact GPPSession base interface expected by gppservice (verified from gppservice disassembly).
class GPPSessionBase : public android::RefBase {
 public:
  // [+0x00/+0x08] ~GPPSessionBase()
  // [+0x10..+0x28] RefBase virtuals (onFirstRef, onLastStrongRef, onIncStrongAttempted, onLastWeakRef)
  virtual bool connect(const void* layerStr, const void* sessionStr,
                       const void* outGbpSp, void* inGbpSp) = 0;  // [+0x30]
  virtual void disconnect() = 0;                                   // [+0x38]
  virtual bool reattach() = 0;                                     // [+0x40]
  virtual void onSessionCallback(const void*) {}                   // [+0x48] (called by gppservice right after connect)
};

class FactoryBase {
 public:
  virtual GPPSessionBase* createSession() = 0;  // [+0x00]
  virtual ~FactoryBase() = default;             // [+0x08/+0x10]
};

// Listener receiving frame availability notifications from the game's input BufferQueue.
class QueueListener final : public android::IConsumerListener {
 public:
  explicit QueueListener(std::function<void()> onFrame) : onFrame_(std::move(onFrame)) {}
  void onFrameAvailable(const android::BufferItem&) override {
    if (onFrame_) onFrame_();
  }
  void onBuffersReleased() override {}
  void onSidebandStreamChanged() override {}

 private:
  std::function<void()> onFrame_;
};

struct HeldInput {
  int slot = -1;
  uint64_t frameNumber = 0;
  void* gbPtr = nullptr;  // strong-ref held while in slot table
  AHardwareBuffer* ahb = nullptr;
  CachedAhb* vk = nullptr;
  uint64_t seq = 0;
  int64_t arrivedNs = 0;
};

class XpengGPPSession final : public GPPSessionBase {
 public:
  XpengGPPSession() = default;
  ~XpengGPPSession() override { disconnect(); }

  bool connect(const void* layerStr, const void* sessionStr,
               const void* outGbpSp, void* inGbpSp) override {
    std::lock_guard<std::mutex> lock(apiMu_);
    if (connected_) disconnectLocked();

    layerName_ = readLibcxxString(layerStr);
    sessionName_ = readLibcxxString(sessionStr);
    // Extract exact package name from sessionName_ ("pkg.name-N") so Pace/framegen-mode.sh always target the active game.
    pkgName_ = sessionName_;
    if (auto dash = pkgName_.rfind('-'); dash != std::string::npos) {
      pkgName_.resize(dash);
    }
    pace_.setPackage(pkgName_);
    LOGI("connect: layer='%s' session='%s' pkg='%s'", layerName_.c_str(), sessionName_.c_str(), pkgName_.c_str());

    if (!outGbpSp || !inGbpSp) {
      LOGE("connect: null producer pointer");
      return false;
    }

    // 1. Wrap SurfaceFlinger's outGbp in android::Surface (UBWC RGBA8)
    if (!outSurf_.open(outGbpSp)) {
      LOGE("connect: SurfaceOut::open failed");
      return false;
    }

    // 2. Create input BufferQueue (producer returned to game via *inGbpSp; consumer owned by us)
    void* prodSp = nullptr;
    void* consSp = nullptr;
    abi::_ZN7android11BufferQueue17createBufferQueueEPNS_2spINS_22IGraphicBufferProducerEEEPNS1_INS_22IGraphicBufferConsumerEEEb(
        &prodSp, &consSp, false);
    if (!prodSp || !consSp) {
      LOGE("connect: createBufferQueue failed");
      outSurf_.close();
      return false;
    }

    // Query output Surface default geometry/format/transformHint and mirror onto input BufferQueue!
    // Without setDefaultBufferSize, Android BufferQueue defaults to 1x1 and EGL allocates 1x1 buffers!
    int defW = outSurf_.query(6 /*NATIVE_WINDOW_DEFAULT_WIDTH*/, 0);
    int defH = outSurf_.query(7 /*NATIVE_WINDOW_DEFAULT_HEIGHT*/, 0);
    if (defW < 64 || defH < 64) {
      defW = outSurf_.query(0 /*NATIVE_WINDOW_WIDTH*/, 0);
      defH = outSurf_.query(1 /*NATIVE_WINDOW_HEIGHT*/, 0);
    }
    int defFmt = outSurf_.query(2 /*NATIVE_WINDOW_FORMAT*/, SurfaceOut::kFormatRgba8888);
    int xformHint = outSurf_.query(8 /*NATIVE_WINDOW_TRANSFORM_HINT*/, 0);

    // Configure input consumer (HW_TEXTURE | HW_COMPOSER matches SurfaceFlinger BLAST so games keep UBWC intact; maxAcquired=4 prevents blocking game!)
    abi::_ZN7android19BufferQueueConsumer25setMaxAcquiredBufferCountEi(consSp, 4);
    abi::_ZN7android19BufferQueueConsumer20setConsumerUsageBitsEm(
        consSp, 0x00000100ull | 0x00000800ull /*GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_COMPOSER*/);
    if (defW >= 64 && defH >= 64) {
      abi::_ZN7android19BufferQueueConsumer20setDefaultBufferSizeEjj(consSp, uint32_t(defW), uint32_t(defH));
    }
    if (defFmt > 0) {
      abi::_ZN7android19BufferQueueConsumer22setDefaultBufferFormatEi(consSp, defFmt);
    }
    abi::_ZN7android19BufferQueueConsumer16setTransformHintEj(consSp, uint32_t(xformHint));
    LOGI("input queue defaults: %dx%d fmt=%d hint=0x%x", defW, defH, defFmt, xformHint);

    listener_ = new QueueListener([this] { notifyFrame(); });
    void* listenerRaw = listener_.get();
    int32_t cr = abi::_ZN7android19BufferQueueConsumer7connectERKNS_2spINS_17IConsumerListenerEEEb(
        consSp, &listenerRaw, false);
    if (cr != 0) {
      LOGE("connect: BufferQueueConsumer::connect failed: %d", cr);
      abi::refBaseDec(prodSp);
      abi::refBaseDec(consSp);
      listener_.clear();
      outSurf_.close();
      return false;
    }

    inCons_ = consSp;
    // Transfer prodSp strong reference into caller's sp<IGraphicBufferProducer>* inGbpSp
    void** dstSp = static_cast<void**>(inGbpSp);
    void* oldDst = *dstSp;
    *dstSp = prodSp;
    if (oldDst) abi::refBaseDec(oldDst);

    // Clear input slot cache
    for (auto& g : slotGb_) g = nullptr;

    running_.store(true, std::memory_order_release);
    connected_ = true;
    vsync_.start();
    worker_ = std::thread([this] { workerLoop(); });
    return true;
  }

  void disconnect() override {
    std::lock_guard<std::mutex> lock(apiMu_);
    disconnectLocked();
  }

  bool reattach() override {
    LOGI("reattach: layer='%s'", layerName_.c_str());
    return connected_;
  }

 private:
  static constexpr int kMaxSlots = 64;
  static constexpr uint32_t kTransformRot90 = 0x04;  // HAL_TRANSFORM_ROT_90 (also covers ROT_270 = 0x07)

  void disconnectLocked() {
    if (!connected_) return;
    LOGI("disconnect: layer='%s'", layerName_.c_str());
    connected_ = false;
    running_.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> l(wakeMu_);
      wakeCv_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    vsync_.stop();
    if (inCons_) {
      abi::_ZN7android19BufferQueueConsumer10disconnectEv(inCons_);
      abi::refBaseDec(inCons_);
      inCons_ = nullptr;
    }
    listener_.clear();
    for (auto& g : slotGb_) {
      if (g) {
        abi::refBaseDec(g);
        g = nullptr;
      }
    }
    outSurf_.close();
  }

  void notifyFrame() {
    pendingFrames_.fetch_add(1, std::memory_order_release);
    std::lock_guard<std::mutex> l(wakeMu_);
    wakeCv_.notify_one();
  }

  void releaseInput(HeldInput& h, int releaseFenceFd) {
    if (h.slot >= 0 && inCons_) {
      abi::FenceSp f(releaseFenceFd);
      abi::_ZN7android19BufferQueueConsumer13releaseBufferEimRKNS_2spINS_5FenceEEE(inCons_, h.slot, h.frameNumber, &f.ptr);
    } else if (releaseFenceFd >= 0) {
      close(releaseFenceFd);
    }
    h = {};
  }

  void setUrgentPriority() {
    if (getPropInt("debug.framegen.off", 0) & 2) return;
    sched_param sp{};
    sp.sched_priority = 1;
    if (sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) != 0) {
      // Fallback to high nice priority if CAP_SYS_NICE is not granted to gppservice
      setpriority(PRIO_PROCESS, 0, -10);
    }
  }

  void refreshSettings(double now, bool forcePoll = false) {
    int rate = getPropInt("vendor.gpp.gfrc.interp.rate", 1);
    if (rate > 0) interpLevel_ = std::clamp(rate, 1, 3);
    // Poll Game Space settings on connect, once at +2s, after pauses (>250ms, e.g. Game Space overlay),
    // or every 60s (mode switches already trigger instantaneously via init on vendor.gpp.gfrc.interp.rate=*).
    const double pollPeriod = (pollCount_ < 2) ? 2000.0 : 60000.0;
    if (forcePoll || (now - lastPollMs_ > pollPeriod)) {
      __system_property_set("vendor.xpeng.framegen.poll", "1");
      lastPollMs_ = now;
      pollCount_++;
    }
    int fps = getPropInt("debug.framegen.fps", 0);
    chosenFps_ = (fps >= 24 && fps <= 120) ? fps : 0;
    int hz = getPropInt("debug.framegen.hz", 0);
    chosenHz_ = (hz == 60 || hz == 90) ? hz : 0;
    onlyUpscale_ = getPropInt("debug.framegen.only", 0) != 0;
    offFlags_ = getPropInt("debug.framegen.off", 0);
    float up = getPropFloat("vendor.gpp.gfrc.upscale.ratio", 0.0f);
    if (up < 1.05f || up > 3.0f) {
      up = getPropFloat("debug.framegen.upscale", 1.0f);
    }
    upscaleRatio_ = (up >= 1.05f && up <= 3.0f) ? up : 1.0f;
    float sharp = getPropFloat("debug.framegen.sharp", 2.0f);
    if (sharp < 0.0f || sharp > 4.0f) sharp = 2.0f;
    vk_.setSharpness(sharp);
    wantFlowMax_ = care_.chooseFlowMax(lastGenMs_, pacer_.intervalMs());
    gpuClockFrac_ = care_.gpuClockFrac();
    lastSettingsMs_ = now;
  }

  void computeOutputSize(uint32_t inW, uint32_t inH, uint32_t* outW, uint32_t* outH) const {
    if (upscaleRatio_ <= 1.05f) {
      *outW = inW;
      *outH = inH;
      return;
    }
    // Cap to Moto g200 panel resolution (1080x2460 or 2460x1080)
    const uint32_t maxW = (inH > inW) ? 1080u : 2460u;
    const uint32_t maxH = (inH > inW) ? 2460u : 1080u;
    uint32_t w = std::min(maxW, uint32_t(std::lround(double(inW) * upscaleRatio_)) & ~1u);
    uint32_t h = std::min(maxH, uint32_t(std::lround(double(inH) * upscaleRatio_)) & ~1u);
    *outW = std::max(inW, w);
    *outH = std::max(inH, h);
  }

  void workerLoop() {
    pthread_setname_np(pthread_self(), "fg-vulkan");
    setUrgentPriority();

    double tInit = nowMs();
    if (!vk_.init()) {
      LOGE("VkEngine::init failed; passing frames through? No Vulkan device");
      return;
    }
    LOGI("VkEngine initialized in %.1f ms", nowMs() - tInit);

    // Poll Game Space settings immediately on session start
    pollCount_ = 0;
    lastPollMs_ = 0.0;
    refreshSettings(nowMs(), true);
    lastSettingsMs_ = nowMs() - 300.0;  // re-read quickly after async framegen-mode.sh finishes (~200 ms)
    pacer_.reset();
    pace_.reset();

    HeldInput prev{};
    int benchFd = -1;
    int64_t benchStartNs = 0;
    bool haveRealCost = false;
    uint64_t seqCounter = 1;
    uint64_t framesIn = 0;
    uint64_t framesGen = 0;
    uint64_t totalFrames = 0;
    uint64_t arErrCount = 0;
    uint64_t nullGbCount = 0;
    double reportAt = nowMs();
    double sumWorkMs = 0.0;
    double sumDeqMs = 0.0;
    double sumVkMs = 0.0;
    double sumQueueMs = 0.0;
    double maxWorkMs = 0.0;

    while (running_.load(std::memory_order_acquire)) {
      if (pendingFrames_.load(std::memory_order_acquire) == 0) {
        std::unique_lock<std::mutex> l(wakeMu_);
        wakeCv_.wait_for(l, std::chrono::milliseconds(100), [this] {
          return !running_.load(std::memory_order_acquire) || pendingFrames_.load(std::memory_order_acquire) > 0;
        });
      }
      if (!running_.load(std::memory_order_acquire)) break;

      if (pendingFrames_.load(std::memory_order_acquire) == 0) {
        pace_.idle(nowMs());
        continue;
      }

      // Acquire next available frame from game's BufferQueue.
      ScopedBufferItem item;
      int32_t ar = abi::_ZN7android19BufferQueueConsumer13acquireBufferEPNS_10BufferItemElm(inCons_, item.ptr(), 0, 0);
      if (ar != 0) {
        if (++arErrCount <= 5 || (arErrCount % 300) == 0) {
          LOGW("acquireBuffer returned %d (count=%llu pending=%d)", ar,
               static_cast<unsigned long long>(arErrCount), pendingFrames_.load(std::memory_order_relaxed));
        }
        pendingFrames_.store(0, std::memory_order_release);
        pace_.idle(nowMs());
        continue;
      }
      if (pendingFrames_.load(std::memory_order_relaxed) > 0) {
        pendingFrames_.fetch_sub(1, std::memory_order_release);
      }

      int slot = item.slot();
      if (slot < 0 || slot >= kMaxSlots) {
        LOGW("invalid buffer slot %d", slot);
        continue;
      }
      void* gb = item.graphicBuffer();
      if (gb) {
        abi::refBaseInc(gb);
        if (slotGb_[slot]) abi::refBaseDec(slotGb_[slot]);
        slotGb_[slot] = gb;
      } else {
        gb = slotGb_[slot];
      }
      if (!gb) {
        if (++nullGbCount <= 10 || (nullGbCount % 120) == 0) {
          LOGW("null GraphicBuffer for slot=%d fn=%llu (count=%llu)", slot,
               static_cast<unsigned long long>(item.frameNumber()),
               static_cast<unsigned long long>(nullGbCount));
        }
        abi::FenceSp noFence;
        abi::_ZN7android19BufferQueueConsumer13releaseBufferEimRKNS_2spINS_5FenceEEE(
            inCons_, slot, item.frameNumber(), &noFence.ptr);
        continue;
      }

      const int64_t arrivedNs = nowNs();
      const double arrivedMs = double(arrivedNs) * 1e-6;
      const bool afterPause = (prev.arrivedNs > 0 && (arrivedNs - prev.arrivedNs) > 250'000'000LL);
      if (afterPause || (arrivedMs - lastSettingsMs_ > 500.0)) refreshSettings(arrivedMs, afterPause);

      AHardwareBuffer* ahbIn = abi::_ZN7android13GraphicBuffer17toAHardwareBufferEv(gb);
      CachedAhb* vkIn = vk_.getBuffer(ahbIn, false);
      int inFenceFd = item.dupFenceFd();
      if (!vkIn) {
        LOGW("vk_.getBuffer(in) returned null for slot=%d ahb=%p", slot, ahbIn);
        if (inFenceFd >= 0) close(inFenceFd);
        abi::FenceSp noFence;
        abi::_ZN7android19BufferQueueConsumer13releaseBufferEimRKNS_2spINS_5FenceEEE(
            inCons_, slot, item.frameNumber(), &noFence.ptr);
        continue;
      }

      // Compute target output dimensions & configure Vulkan + SurfaceFlinger output
      uint32_t outW = vkIn->w, outH = vkIn->h;
      computeOutputSize(vkIn->w, vkIn->h, &outW, &outH);
      const uint32_t xform = item.transform();
      const bool portraitRotated = (xform & kTransformRot90) != 0;

      // Scale crop rect if upscaling
      android::Rect crop = item.crop();
      bool hasCrop = (crop.right > crop.left && crop.bottom > crop.top);
      if (hasCrop && (outW != vkIn->w || outH != vkIn->h)) {
        crop.left = int32_t(int64_t(crop.left) * outW / vkIn->w);
        crop.right = int32_t(int64_t(crop.right) * outW / vkIn->w);
        crop.top = int32_t(int64_t(crop.top) * outH / vkIn->h);
        crop.bottom = int32_t(int64_t(crop.bottom) * outH / vkIn->h);
      }

      // Harvest real kernel dma_fence completion latency for S_1 (arrivedNs -> GPU ready) without ever blocking!
      if (benchFd >= 0) {
        pollfd pfd{benchFd, POLLIN, 0};
        if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
          sync_fence_info fi[4]{};
          sync_file_info sfi{};
          sfi.num_fences = 4;
          sfi.sync_fence_info = reinterpret_cast<uint64_t>(fi);
          int64_t maxTs = 0;
          if (::ioctl(benchFd, SYNC_IOC_FILE_INFO, &sfi) == 0 && sfi.num_fences > 0) {
            uint32_t cnt = std::min<uint32_t>(sfi.num_fences, 4);
            for (uint32_t k = 0; k < cnt; ++k) {
              if (int64_t(fi[k].timestamp_ns) > maxTs) maxTs = int64_t(fi[k].timestamp_ns);
            }
          }
          if (maxTs > benchStartNs) {
            int64_t dtNs = maxTs - benchStartNs;
            if (dtNs > 1'000'000LL && dtNs < 28'000'000LL) {
              pacer_.recordGenCost(dtNs);
              lastGenMs_ = double(dtNs) * 1e-6;
              haveRealCost = true;
            }
          }
          close(benchFd);
          benchFd = -1;
        } else if (arrivedNs - benchStartNs > 200'000'000LL) {
          close(benchFd);
          benchFd = -1;
        }
      }

      // If input size/format changed, release prev and reset motion cleanly
      if (prev.slot >= 0 && (prev.vk->w != vkIn->w || prev.vk->h != vkIn->h || prev.vk->format != vkIn->format)) {
        releaseInput(prev, -1);
        vk_.forgetMotion();
        pacer_.reset();
        haveRealCost = false;
      }

      if (!vk_.configure(vkIn->w, vkIn->h, outW, outH, vkIn->format, portraitRotated, wantFlowMax_)) {
        LOGW("vk_.configure failed (%ux%u -> %ux%u fmt=%d)", vkIn->w, vkIn->h, outW, outH, int(vkIn->format));
        if (inFenceFd >= 0) close(inFenceFd);
        abi::FenceSp noFence;
        abi::_ZN7android19BufferQueueConsumer13releaseBufferEimRKNS_2spINS_5FenceEEE(
            inCons_, slot, item.frameNumber(), &noFence.ptr);
        continue;
      }

      outSurf_.configure(outW, outH, xform, item.dataSpace(), int(item.scalingMode()), crop, hasCrop);

      // Update Game Space Pace (game FPS limiter):
      // Pass chosenFps_ / chosenHz_/2 when explicit; in 120 Hz Auto let Pace avoid capping native 60 fps games
      // (Surface::queueBufferImpl's usleep() holds Vulkan queue locks!) while clearing any stale RedMagic cap.
      const bool genEnabled = !onlyUpscale_ && interpLevel_ > 0;
      const int targetCap = !genEnabled ? 0 : chosenFps_ ? chosenFps_ : chosenHz_ ? chosenHz_ / 2 : 0;
      pace_.picture(arrivedMs, genEnabled, genEnabled && interpLevel_ > 1, targetCap);

      // Seed pacer with GPU-clock-scaled estimate until kernel sync_fd completion feedback arrives
      if (!haveRealCost) {
        const bool isLarge = (uint64_t(vkIn->w) * vkIn->h) > 1'500'000ULL;
        const double baseAt840 = (vk_.flowMaxDim() > 500) ? (isLarge ? 6.5 : 4.0) : (isLarge ? 4.2 : 2.8);
        const double upAdd = (outW != vkIn->w || outH != vkIn->h) ? 0.8 : 0.0;
        const double estGenMs = (baseAt840 + upAdd) / std::clamp(double(gpuClockFrac_), 0.35, 1.0);
        lastGenMs_ = estGenMs;
        pacer_.recordGenCost(int64_t(estGenMs * 1e6));
      }

      const bool havePrev = (prev.slot >= 0 && (arrivedNs - prev.arrivedNs) < 120'000'000LL);
      const VsyncClock clk = vsync_.snapshot();
      PresentPlan plan = pacer_.plan(arrivedNs, clk, genEnabled ? interpLevel_ : 0, genEnabled && havePrev, offFlags_, chosenFps_);

      // Find last generated frame index so we release prev input buffer A immediately after it submits
      // (before presentReal()'s dequeue/queue IPC, returning the swapchain buffer to the game 3-8 ms earlier).
      int lastGenIdx = -1;
      for (int i = 0; i < plan.count; ++i) {
        if (plan.phase[i] < 0.999f) lastGenIdx = i;
      }

      const uint64_t curSeq = ++seqCounter;
      bool analysed = false;
      bool prevReleased = false;
      int holdFdForPrev = -1;
      int holdFdForCur = -1;
      const float slow = pacer_.intervalMs() > 26.0 ? 1.0f : 0.25f;
      const bool forceShaderCopy = (offFlags_ & 4) != 0;

      // Emit each planned frame (fused analyse+S_1 first, optional S_2..S_4, then real R_B) with zero-wait sync_fd handoff!
      int queuedThisFrame = 0;
      uint64_t lastOutUsage = 0;
      for (int i = 0; i < plan.count && running_.load(std::memory_order_acquire); ++i) {
        ANativeWindowBuffer* outAnw = nullptr;
        AHardwareBuffer* outAhb = nullptr;
        int outAcqFd = -1;
        const int64_t tDeq0 = nowNs();
        if (!outSurf_.dequeue(&outAnw, &outAhb, &outAcqFd)) {
          LOGW("SurfaceOut::dequeue failed (frame %llu phase %.2f)",
               static_cast<unsigned long long>(totalFrames), plan.phase[i]);
          continue;
        }
        const int64_t tVk0 = nowNs();
        sumDeqMs += double(tVk0 - tDeq0) * 1e-6;
        CachedAhb* vkOut = vk_.getBuffer(outAhb, true);
        if (!vkOut) {
          LOGW("vk_.getBuffer(out) failed (frame %llu)", static_cast<unsigned long long>(totalFrames));
          outSurf_.cancel(outAnw, outAcqFd);
          continue;
        }
        lastOutUsage = vkOut->usage;

        int exportFd = -1;
        bool ok = false;
        const bool isReal = (plan.phase[i] >= 0.999f);
        if (!isReal && prev.vk) {
          int holdFd = -1;
          const bool wantHold = (i == lastGenIdx);
          if (!analysed) {
            ok = vk_.analyseAndGenerate(prev.vk, prev.seq, vkIn, curSeq, &inFenceFd,
                                        vkOut, plan.phase[i], slow, outAcqFd, &exportFd,
                                        wantHold ? &holdFd : nullptr);
            analysed = ok;
            if (!ok) {
              // Optical flow failed: cancel this output buffer and fall back cleanly to presenting real frame B alone.
              outSurf_.cancel(outAnw, exportFd);
              plan.count = i + 2;
              if (plan.count > kMaxOutPerGame) plan.count = kMaxOutPerGame;
              plan.phase[i + 1] = 1.0f;
              plan.presentNs[i + 1] = arrivedNs;
              lastGenIdx = -1;
              continue;
            }
          } else {
            ok = vk_.generate(prev.vk, vkIn, vkOut, plan.phase[i], slow, outAcqFd, &exportFd,
                              wantHold ? &holdFd : nullptr);
          }
          if (holdFd >= 0) {
            if (holdFdForPrev >= 0) close(holdFdForPrev);
            holdFdForPrev = holdFd;
          }
          if (ok) {
            framesGen++;
            if (i == 0 && benchFd < 0 && exportFd >= 0 && ((totalFrames & 7u) == 0u || !haveRealCost)) {
              benchFd = dup(exportFd);
              benchStartNs = arrivedNs;
            }
          }
        } else {
          ok = vk_.presentReal(vkIn, vkOut, !analysed, genEnabled, inFenceFd, outAcqFd, &exportFd, forceShaderCopy);
          inFenceFd = -1;
          if (!genEnabled && exportFd >= 0) {
            if (holdFdForCur >= 0) close(holdFdForCur);
            holdFdForCur = dup(exportFd);
          }
        }
        const int64_t tQ0 = nowNs();
        sumVkMs += double(tQ0 - tVk0) * 1e-6;

        // Release previous input buffer A BEFORE outSurf_.queue() Binder IPC once the last generated frame referencing A
        // has submitted to Vulkan (returning the swapchain slot to the game 2-4 ms earlier!).
        if (ok && i == lastGenIdx && prev.slot >= 0 && !prevReleased) {
          releaseInput(prev, holdFdForPrev);
          holdFdForPrev = -1;
          prevReleased = true;
        }

        if (ok) {
          outSurf_.setTimestamp(plan.presentNs[i]);
          int qr = outSurf_.queue(outAnw, exportFd);
          if (qr != 0) {
            LOGW("SurfaceOut::queue failed: %d (frame %llu)", qr, static_cast<unsigned long long>(totalFrames));
          } else {
            queuedThisFrame++;
          }
        } else {
          LOGW("vk %s failed (frame %llu)", isReal ? "presentReal" : "generate", static_cast<unsigned long long>(totalFrames));
          outSurf_.cancel(outAnw, exportFd);
        }
        sumQueueMs += double(nowNs() - tQ0) * 1e-6;
      }
      if (totalFrames < 3) {
        LOGI("frame#%llu: slot=%d fn=%llu plan=%d analysed=%d queued=%d inU=0x%llx outU=0x%llx expTs=%.1fms dt=%.1fms",
             static_cast<unsigned long long>(totalFrames), slot, static_cast<unsigned long long>(item.frameNumber()),
             plan.count, int(analysed), queuedThisFrame,
             static_cast<unsigned long long>(vkIn->usage), static_cast<unsigned long long>(lastOutUsage),
             (plan.count > 0 ? double(plan.presentNs[0] - arrivedNs) * 1e-6 : 0.0),
             (nowNs() - arrivedNs) * 1e-6);
      }
      totalFrames++;

      if (inFenceFd >= 0) close(inFenceFd);

      // Release previous input buffer A if not already released above (e.g. passthrough or fallback frame).
      if (prev.slot >= 0) {
        releaseInput(prev, holdFdForPrev);
        holdFdForPrev = -1;
      } else if (holdFdForPrev >= 0) {
        close(holdFdForPrev);
      }

      if (genEnabled) {
        prev = {slot, item.frameNumber(), gb, ahbIn, vkIn, curSeq, arrivedNs};
        if (holdFdForCur >= 0) close(holdFdForCur);
      } else {
        HeldInput cur{slot, item.frameNumber(), gb, ahbIn, vkIn, curSeq, arrivedNs};
        releaseInput(cur, holdFdForCur);
        holdFdForCur = -1;
      }

      const double cpuWorkMs = (nowNs() - arrivedNs) * 1e-6;
      sumWorkMs += cpuWorkMs;
      maxWorkMs = std::max(maxWorkMs, cpuWorkMs);
      framesIn++;
      if ((framesIn & 63u) == 0u) vk_.gcCache();

      if (arrivedMs - reportAt > 10000.0) {
        const double sec = (arrivedMs - reportAt) * 1e-3;
        const double denom = double(std::max(framesIn, uint64_t(1)));
        LOGI("%.1f game fps, %.1f gen fps, cpu %.2f ms (deq %.2f vk %.2f q %.2f, max %.2f), flowMax=%u; %s",
             double(framesIn) / sec, double(framesGen) / sec, sumWorkMs / denom,
             sumDeqMs / denom, sumVkMs / denom, sumQueueMs / denom,
             maxWorkMs, vk_.flowMaxDim(), pacer_.report(clk).c_str());
        reportAt = arrivedMs;
        framesIn = 0;
        framesGen = 0;
        sumWorkMs = sumDeqMs = sumVkMs = sumQueueMs = 0.0;
        maxWorkMs = 0.0;
      }
    }

    // Drain GPU before releasing buffers & destroying VkEngine
    if (benchFd >= 0) close(benchFd);
    vk_.waitIdle();
    if (prev.slot >= 0) releaseInput(prev, -1);
    pace_.stop();
    vk_.destroy();
    LOGI("worker exited cleanly");
  }

  std::mutex apiMu_;
  bool connected_ = false;
  std::string layerName_, sessionName_, pkgName_;
  void* inCons_ = nullptr;
  void* slotGb_[kMaxSlots]{};
  android::sp<android::IConsumerListener> listener_;
  SurfaceOut outSurf_;
  DisplayVsync vsync_;
  VkEngine vk_;
  LowLatencyPacer pacer_;
  Pace pace_;
  Care care_;

  std::atomic<bool> running_{false};
  std::atomic<int> pendingFrames_{0};
  std::mutex wakeMu_;
  std::condition_variable wakeCv_;
  std::thread worker_;

  int interpLevel_ = 1;
  int chosenFps_ = 0;
  int chosenHz_ = 0;
  bool onlyUpscale_ = false;
  int offFlags_ = 0;
  float upscaleRatio_ = 1.0f;
  uint32_t wantFlowMax_ = 420;
  float gpuClockFrac_ = 0.7f;
  double lastGenMs_ = 5.0;
  double lastSettingsMs_ = 0.0;
  double lastPollMs_ = 0.0;
  int pollCount_ = 0;
};

class XpengFactory final : public FactoryBase {
 public:
  GPPSessionBase* createSession() override {
    if (xpeng_fg::getPropInt("debug.framegen.legacy", 0) != 0) {
      if (!legacyFactory_) {
        void* h = dlopen("/system/lib64/libgppvppgfrcplussession.so", RTLD_NOW | RTLD_LOCAL);
        if (h) {
          using Fn = FactoryBase* (*)();
          if (auto fn = reinterpret_cast<Fn>(dlsym(h, "CreateFactory"))) {
            legacyFactory_ = fn();
          }
        } else {
          LOGE("failed to dlopen legacy libgppvppgfrcplussession.so: %s", dlerror());
        }
      }
      if (legacyFactory_) {
        LOGI("debug.framegen.legacy=1 -> creating stock libgppvppgfrcplussession session");
        return legacyFactory_->createSession();
      }
    }
    LOGI("createSession: native Vulkan UBWC ZeroFG 1.3 + LowLatencyPacer");
    return new XpengGPPSession();
  }

 private:
  FactoryBase* legacyFactory_ = nullptr;
};

}  // namespace

extern "C" __attribute__((visibility("default"))) FactoryBase* CreateFactory() {
  LOGI("CreateFactory: xpeng-gamecore ready (ZeroFG 1.3 Vulkan UBWC, live debug.framegen.legacy toggle)");
  return new XpengFactory();
}
