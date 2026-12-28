// SPDX-License-Identifier: Apache-2.0
// Minimal binary-verified C++ ABI bridge to NX819J's /system/lib64/{libgui,libui,libutils}.so.
// Every struct size, field offset, and vtable slot is verified against NX819J system libraries.
#pragma once

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>

struct ANativeWindow;
struct ANativeWindowBuffer;

namespace android {

struct Rect {
  int32_t left = 0, top = 0, right = 0, bottom = 0;
};

// Matches Android libutils RefBase layout (vptr + mRefs).
class RefBase {
 public:
  void incStrong(const void* id) const;
  void decStrong(const void* id) const;
  void* createWeak(const void* id) const;

 protected:
  RefBase();
  virtual ~RefBase();
  virtual void onFirstRef();
  virtual void onLastStrongRef(const void* id);
  virtual bool onIncStrongAttempted(uint32_t flags, const void* id);
  virtual void onLastWeakRef(const void* id);

 private:
  void* mRefs;
};

template <typename T>
class sp {
 public:
  sp() : m_ptr(nullptr) {}
  explicit sp(T* p) : m_ptr(p) {
    if (m_ptr) m_ptr->incStrong(this);
  }
  sp(const sp& o) : m_ptr(o.m_ptr) {
    if (m_ptr) m_ptr->incStrong(this);
  }
  sp(sp&& o) noexcept : m_ptr(o.m_ptr) { o.m_ptr = nullptr; }
  ~sp() {
    if (m_ptr) m_ptr->decStrong(this);
  }
  sp& operator=(const sp& o) {
    T* op = o.m_ptr;
    if (op) op->incStrong(this);
    if (m_ptr) m_ptr->decStrong(this);
    m_ptr = op;
    return *this;
  }
  sp& operator=(T* p) {
    if (p) p->incStrong(this);
    if (m_ptr) m_ptr->decStrong(this);
    m_ptr = p;
    return *this;
  }
  void clear() {
    if (m_ptr) {
      m_ptr->decStrong(this);
      m_ptr = nullptr;
    }
  }
  T* get() const { return m_ptr; }
  T* operator->() const { return m_ptr; }
  explicit operator bool() const { return m_ptr != nullptr; }

 private:
  T* m_ptr;
};

class IBinder;
class IGraphicBufferProducer;
class IGraphicBufferConsumer;
class GraphicBuffer;
class Fence;
class BufferItem;

// Exact 13-slot vtable matching NX819J BufferQueue::ProxyConsumerListener (_ZTVN7android11BufferQueue21ProxyConsumerListenerE).
class IConsumerListener : public virtual RefBase {
 public:
  virtual ~IConsumerListener() = default;                                          // +0x00/+0x08
  virtual void onDisconnect() {}                                                   // +0x10
  virtual void onFrameDequeued(uint64_t) {}                                        // +0x18
  virtual void onFrameCancelled(uint64_t) {}                                       // +0x20
  virtual void onFrameDetached(uint64_t) {}                                        // +0x28
  virtual void onFrameAvailable(const BufferItem& item) = 0;                       // +0x30
  virtual void onFrameReplaced(const BufferItem& item) { onFrameAvailable(item); } // +0x38
  virtual void onBuffersReleased() = 0;                                            // +0x40
  virtual void onSidebandStreamChanged() = 0;                                      // +0x48
  virtual void addAndGetFrameTimestamps(const void*, void*) {}                     // +0x50
  virtual void onSetFrameRate(float, int8_t, int8_t) {}                            // +0x58
  virtual void onSlotCountChanged(int) {}                                          // +0x60
};

}  // namespace android

namespace xpeng_fg {

// Read an LLVM libc++ ABI v1 std::string passed across DSO boundary without depending on STL headers.
inline std::string readLibcxxString(const void* s) {
  if (!s) return {};
  const uint8_t* p = static_cast<const uint8_t*>(s);
  if ((p[0] & 1u) == 0u) {
    const size_t len = p[0] >> 1;
    return std::string(reinterpret_cast<const char*>(p + 1), len);
  }
  size_t len = 0;
  const char* data = nullptr;
  memcpy(&len, p + 8, sizeof(len));
  memcpy(&data, p + 16, sizeof(data));
  return data ? std::string(data, len) : std::string();
}

// Direct mangled imports from NX819J /system/lib64/{libgui,libui}.so
namespace abi {
extern "C" {
// Heap allocator matching /system/lib64/libc++.so for objects freed inside libgui/libui
inline void* sysNew(size_t n) {
  using Fn = void* (*)(size_t);
  static Fn fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "_Znwm"));
  return fn ? fn(n) : malloc(n);
}

// BufferQueue & BufferQueueConsumer
void _ZN7android11BufferQueue17createBufferQueueEPNS_2spINS_22IGraphicBufferProducerEEEPNS1_INS_22IGraphicBufferConsumerEEEb(
    void* outProducer, void* outConsumer, bool consumerIsSurfaceFlinger);
int32_t _ZN7android19BufferQueueConsumer7connectERKNS_2spINS_17IConsumerListenerEEEb(
    void* self, const void* listenerSp, bool controlledByApp);
int32_t _ZN7android19BufferQueueConsumer10disconnectEv(void* self);
int32_t _ZN7android19BufferQueueConsumer13acquireBufferEPNS_10BufferItemElm(
    void* self, void* outBufferItem, int64_t expectedPresent, uint64_t maxFrameNumber);
int32_t _ZN7android19BufferQueueConsumer13releaseBufferEimRKNS_2spINS_5FenceEEE(
    void* self, int slot, uint64_t frameNumber, const void* releaseFenceSp);
int32_t _ZN7android19BufferQueueConsumer25setMaxAcquiredBufferCountEi(void* self, int maxAcquired);
int32_t _ZN7android19BufferQueueConsumer20setConsumerUsageBitsEm(void* self, uint64_t usage);
int32_t _ZN7android19BufferQueueConsumer20setDefaultBufferSizeEjj(void* self, uint32_t w, uint32_t h);
int32_t _ZN7android19BufferQueueConsumer22setDefaultBufferFormatEi(void* self, int format);
int32_t _ZN7android19BufferQueueConsumer16setTransformHintEj(void* self, uint32_t hint);

// BufferItem (sizeof == 0x130 on NX819J)
void _ZN7android10BufferItemC1Ev(void* self);
void _ZN7android10BufferItemD1Ev(void* self);

// GraphicBuffer & Fence
AHardwareBuffer* _ZN7android13GraphicBuffer17toAHardwareBufferEv(void* self);
int _ZNK7android5Fence3dupEv(const void* self);
int _ZN7android5Fence4waitEi(void* self, int timeoutMs);
void _ZN7android5FenceC1Ei(void* self, int fenceFd);
extern void* _ZN7android5Fence8NO_FENCEE;  // android::sp<android::Fence>

// Surface (sizeof == 0x4e0 on NX819J; ANativeWindow* is (char*)surface + 0x10)
void _ZN7android7SurfaceC1ERKNS_2spINS_22IGraphicBufferProducerEEEbRKNS1_INS_7IBinderEEE(
    void* self, const void* gbpSp, bool controlledByApp, const void* surfaceControlHandleSp);
int _ZN7android7Surface7connectEi(void* self, int api);
int _ZN7android7Surface10disconnectEiNS_22IGraphicBufferProducer14DisconnectModeE(void* self, int api, int mode);
int _ZN7android7Surface20setBuffersDimensionsEjj(void* self, uint32_t w, uint32_t h);
int _ZN7android7Surface16setBuffersFormatEi(void* self, int format);
int _ZN7android7Surface8setUsageEm(void* self, uint64_t usage);
int _ZN7android7Surface19setBuffersTransformEj(void* self, uint32_t transform);
int _ZN7android7Surface19setBuffersDataSpaceENS_8hardware8graphics6common4V1_29DataspaceE(void* self, int32_t ds);
int _ZN7android7Surface14setScalingModeEi(void* self, int mode);
int _ZN7android7Surface7setCropEPKNS_4RectE(void* self, const android::Rect* rect);
int _ZN7android7Surface19setBuffersTimestampEl(void* self, int64_t timestampNs);
int _ZN7android7Surface25setMaxDequeuedBufferCountEi(void* self, int maxDequeued);
int _ZN7android7Surface12setAsyncModeEb(void* self, bool async);
int _ZN7android7Surface17setDequeueTimeoutEl(void* self, int64_t timeoutNs);
int _ZNK7android7Surface5queryEiPi(const void* self, int what, int* value);
int _ZN7android7Surface21dequeueBufferInternalEP13ANativeWindowPP19ANativeWindowBufferPi(
    ANativeWindow* win, ANativeWindowBuffer** outBuf, int* outFenceFd);
int _ZN7android7Surface19queueBufferInternalEP13ANativeWindowP19ANativeWindowBufferi(
    ANativeWindow* win, ANativeWindowBuffer* buf, int fenceFd);
int _ZN7android7Surface20cancelBufferInternalEP13ANativeWindowP19ANativeWindowBufferi(
    ANativeWindow* win, ANativeWindowBuffer* buf, int fenceFd);

// DisplayEventReceiver (sizeof == 0x18, Event sizeof == 0xe0 on NX819J; ftl::Flags passed indirectly via x1)
void _ZN7android20DisplayEventReceiverC1ENS_3ftl5FlagsINS_3gui16ISurfaceComposer17EventRegistrationEEERKNS_2spINS_7IBinderEEE(
    void* self, const uint8_t* flagsPtr, const void* vsyncSourceSp);
void _ZN7android20DisplayEventReceiverD1Ev(void* self);
int32_t _ZNK7android20DisplayEventReceiver9initCheckEv(const void* self);
int _ZNK7android20DisplayEventReceiver5getFdEv(const void* self);
int32_t _ZN7android20DisplayEventReceiver16requestNextVsyncEv(void* self);
ssize_t _ZN7android20DisplayEventReceiver9getEventsEPNS0_5EventEm(void* self, void* events, size_t count);
}  // extern "C"

inline void* refBaseInc(void* obj) {
  if (obj) reinterpret_cast<android::RefBase*>(obj)->incStrong(obj);
  return obj;
}
inline void refBaseDec(void* obj) {
  if (obj) reinterpret_cast<android::RefBase*>(obj)->decStrong(obj);
}

// Wrap a raw sync_fd in a libui sp<Fence> (takes ownership of fd; -1 returns NO_FENCE).
struct FenceSp {
  void* ptr = nullptr;
  FenceSp() {
    ptr = _ZN7android5Fence8NO_FENCEE;
    if (ptr) incLight();
  }
  explicit FenceSp(int fd) {
    if (fd < 0) {
      ptr = _ZN7android5Fence8NO_FENCEE;
      if (ptr) incLight();
    } else {
      ptr = sysNew(16);
      _ZN7android5FenceC1Ei(ptr, fd);
      incLight();
    }
  }
  ~FenceSp() { decLight(); }
  FenceSp(const FenceSp&) = delete;
  FenceSp& operator=(const FenceSp&) = delete;

 private:
  void incLight() {
    if (!ptr) return;
    auto* cnt = reinterpret_cast<std::atomic<int32_t>*>(static_cast<char*>(ptr) + 8);
    cnt->fetch_add(1, std::memory_order_relaxed);
  }
  void decLight() {
    if (!ptr) return;
    auto* cnt = reinterpret_cast<std::atomic<int32_t>*>(static_cast<char*>(ptr) + 8);
    if (cnt->fetch_sub(1, std::memory_order_release) == 1) {
      std::atomic_thread_fence(std::memory_order_acquire);
      using DtorFn = void (*)(void*);
      void** vtbl = *reinterpret_cast<void***>(ptr);
      reinterpret_cast<DtorFn>(vtbl[3])(ptr);  // LightRefBase deleting dtor at +0x18 (verified in BufferItem::~BufferItem)
    }
    ptr = nullptr;
  }
};
}  // namespace abi

// Stack-safe wrapper for NX819J android::BufferItem (verified offsets).
class ScopedBufferItem {
 public:
  ScopedBufferItem() { abi::_ZN7android10BufferItemC1Ev(raw_); }
  ~ScopedBufferItem() { abi::_ZN7android10BufferItemD1Ev(raw_); }
  ScopedBufferItem(const ScopedBufferItem&) = delete;
  ScopedBufferItem& operator=(const ScopedBufferItem&) = delete;

  void* ptr() { return raw_; }
  void* graphicBuffer() const { return readAt<void*>(0x00); }
  void* fence() const { return readAt<void*>(0x08); }
  android::Rect crop() const { return readAt<android::Rect>(0x20); }
  uint32_t transform() const { return readAt<uint32_t>(0x30); }
  uint32_t scalingMode() const { return readAt<uint32_t>(0x34); }
  int64_t timestamp() const { return readAt<int64_t>(0x38); }
  int32_t dataSpace() const { return readAt<int32_t>(0x44); }
  uint64_t frameNumber() const { return readAt<uint64_t>(0xa8); }
  int32_t slot() const { return readAt<int32_t>(0xb4); }

  int dupFenceFd() const {
    void* f = fence();
    return f ? abi::_ZNK7android5Fence3dupEv(f) : -1;
  }

 private:
  template <typename T>
  T readAt(size_t off) const {
    T v{};
    memcpy(&v, raw_ + off, sizeof(T));
    return v;
  }
  alignas(16) uint8_t raw_[0x160]{};
};

// Output android::Surface wrapper (zero-copy UBWC RGBA8 dequeue/queue with nanosecond timestamps).
class SurfaceOut {
 public:
  static constexpr int kApiEgl = 1;
  static constexpr int kFormatRgba8888 = 1;
  // Bit 28 = GRALLOC_USAGE_PRIVATE_ALLOC_UBWC (QtiGrallocDefs.h): required by Qualcomm gralloc4 IsUBwcEnabled()
  // so SurfaceOut allocates RGBA_8888_UBWC (0x10000b00, matching SurfaceView/VRI) instead of uncompressed RGBA_8888.
  static constexpr uint64_t kUsageUbwcRgba =
      0x00000100ull | 0x00000200ull | 0x00000800ull | 0x10000000ull;  // HW_TEXTURE | HW_RENDER | HW_COMPOSER | QTI_ALLOC_UBWC

  SurfaceOut() = default;
  ~SurfaceOut() { close(); }

  bool open(const void* outGbpSp) {
    close();
    void* mem = abi::sysNew(0x4e0);
    if (!mem) return false;
    void* nullBinder = nullptr;
    abi::_ZN7android7SurfaceC1ERKNS_2spINS_22IGraphicBufferProducerEEEbRKNS1_INS_7IBinderEEE(mem, outGbpSp, true, &nullBinder);
    surf_ = mem;
    abi::refBaseInc(surf_);
    win_ = reinterpret_cast<ANativeWindow*>(static_cast<char*>(surf_) + 0x10);
    int r = abi::_ZN7android7Surface7connectEi(surf_, kApiEgl);
    if (r != 0) {
      __android_log_print(ANDROID_LOG_ERROR, "xpeng-gamecore", "Surface::connect failed: %d", r);
      close();
      return false;
    }
    connected_ = true;
    abi::_ZN7android7Surface12setAsyncModeEb(surf_, false);
    abi::_ZN7android7Surface17setDequeueTimeoutEl(surf_, 80'000'000LL);  // 80 ms cap so disconnect never deadlocks
    abi::_ZN7android7Surface25setMaxDequeuedBufferCountEi(surf_, 4);
    abi::_ZN7android7Surface8setUsageEm(surf_, kUsageUbwcRgba);
    abi::_ZN7android7Surface16setBuffersFormatEi(surf_, kFormatRgba8888);
    return true;
  }

  int query(int what, int defVal = 0) const {
    if (!surf_) return defVal;
    int v = defVal;
    return (abi::_ZNK7android7Surface5queryEiPi(surf_, what, &v) == 0) ? v : defVal;
  }

  void configure(uint32_t w, uint32_t h, uint32_t transform, int32_t dataSpace, int scalingMode, const android::Rect& crop, bool hasCrop) {
    if (!surf_) return;
    if (w != w_ || h != h_) {
      abi::_ZN7android7Surface20setBuffersDimensionsEjj(surf_, w, h);
      w_ = w;
      h_ = h;
    }
    if (transform != transform_) {
      abi::_ZN7android7Surface19setBuffersTransformEj(surf_, transform);
      transform_ = transform;
    }
    if (dataSpace != dataSpace_) {
      abi::_ZN7android7Surface19setBuffersDataSpaceENS_8hardware8graphics6common4V1_29DataspaceE(surf_, dataSpace);
      dataSpace_ = dataSpace;
    }
    if (scalingMode != scalingMode_) {
      abi::_ZN7android7Surface14setScalingModeEi(surf_, scalingMode);
      scalingMode_ = scalingMode;
    }
    if (hasCrop && (crop.left != crop_.left || crop.top != crop_.top || crop.right != crop_.right || crop.bottom != crop_.bottom)) {
      abi::_ZN7android7Surface7setCropEPKNS_4RectE(surf_, &crop);
      crop_ = crop;
    }
  }

  void setTimestamp(int64_t ns) {
    if (surf_) abi::_ZN7android7Surface19setBuffersTimestampEl(surf_, ns);
  }

  bool dequeue(ANativeWindowBuffer** outBuf, AHardwareBuffer** outAhb, int* outFenceFd) {
    if (!win_) return false;
    *outBuf = nullptr;
    *outAhb = nullptr;
    *outFenceFd = -1;
    int r = abi::_ZN7android7Surface21dequeueBufferInternalEP13ANativeWindowPP19ANativeWindowBufferPi(win_, outBuf, outFenceFd);
    if (r != 0 || !*outBuf) return false;
    // Verified in NX819J libgui.so (dequeueBufferInternal: add x8, x0, #0x10) and libui.so (GraphicBuffer::from: sub x20, x0, #0x10).
    void* gb = static_cast<char*>(static_cast<void*>(*outBuf)) - 0x10;
    *outAhb = abi::_ZN7android13GraphicBuffer17toAHardwareBufferEv(gb);
    return *outAhb != nullptr;
  }

  int queue(ANativeWindowBuffer* buf, int fenceFd) {
    if (!win_ || !buf) {
      if (fenceFd >= 0) ::close(fenceFd);
      return -1;
    }
    return abi::_ZN7android7Surface19queueBufferInternalEP13ANativeWindowP19ANativeWindowBufferi(win_, buf, fenceFd);
  }

  void cancel(ANativeWindowBuffer* buf, int fenceFd) {
    if (!win_ || !buf) {
      if (fenceFd >= 0) ::close(fenceFd);
      return;
    }
    abi::_ZN7android7Surface20cancelBufferInternalEP13ANativeWindowP19ANativeWindowBufferi(win_, buf, fenceFd);
  }

  void close() {
    if (surf_) {
      if (connected_) {
        abi::_ZN7android7Surface10disconnectEiNS_22IGraphicBufferProducer14DisconnectModeE(surf_, kApiEgl, 0);
        connected_ = false;
      }
      abi::refBaseDec(surf_);
      surf_ = nullptr;
      win_ = nullptr;
    }
    w_ = h_ = 0;
    transform_ = ~0u;
    dataSpace_ = -1;
    scalingMode_ = -1;
    crop_ = {};
  }

 private:
  void* surf_ = nullptr;
  ANativeWindow* win_ = nullptr;
  bool connected_ = false;
  uint32_t w_ = 0, h_ = 0, transform_ = ~0u;
  int32_t dataSpace_ = -1, scalingMode_ = -1;
  android::Rect crop_{};
};

// Display VSync phase/period tracker using SurfaceFlinger's DisplayEventReceiver (zero extra SELinux permissions).
struct VsyncClock {
  int64_t lastNs = 0;
  int64_t periodNs = 8'333'333LL;  // default 120 Hz until measured
  bool valid = false;
};

class DisplayVsync {
 public:
  DisplayVsync() = default;
  ~DisplayVsync() { stop(); }

  void start() {
    if (running_.exchange(true)) return;
    thr_ = std::thread([this] { run(); });
  }

  void stop() {
    if (!running_.exchange(false)) return;
    if (thr_.joinable()) thr_.join();
  }

  VsyncClock snapshot() const {
    std::lock_guard<std::mutex> l(mu_);
    return clk_;
  }

 private:
  static constexpr uint32_t kEventVsync = 0x7673796eu;  // 'vsyn'

  void run() {
    pthread_setname_np(pthread_self(), "fg-vsync");
    alignas(16) uint8_t recBuf[0x20]{};
    uint8_t flags = 0;
    void* nullBinder = nullptr;
    abi::_ZN7android20DisplayEventReceiverC1ENS_3ftl5FlagsINS_3gui16ISurfaceComposer17EventRegistrationEEERKNS_2spINS_7IBinderEEE(
        recBuf, &flags, &nullBinder);
    if (abi::_ZNK7android20DisplayEventReceiver9initCheckEv(recBuf) != 0) {
      __android_log_print(ANDROID_LOG_WARN, "xpeng-gamecore", "DisplayEventReceiver initCheck failed");
      abi::_ZN7android20DisplayEventReceiverD1Ev(recBuf);
      return;
    }
    int fd = abi::_ZNK7android20DisplayEventReceiver5getFdEv(recBuf);
    int64_t prevTs = 0;
    int goodSamples = 0;

    while (running_.load(std::memory_order_relaxed)) {
      // Sample 10 consecutive vsyncs every ~250 ms so we track refresh rate switches (60/90/120/144 Hz) with <0.05 ms jitter.
      int64_t firstTs = 0, lastTs = 0;
      int n = 0;
      for (int burst = 0; burst < 12 && running_.load(std::memory_order_relaxed); ++burst) {
        abi::_ZN7android20DisplayEventReceiver16requestNextVsyncEv(recBuf);
        pollfd pfd{fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr <= 0) break;
        alignas(16) uint8_t ev[0x100 * 4]{};
        ssize_t cnt = abi::_ZN7android20DisplayEventReceiver9getEventsEPNS0_5EventEm(recBuf, ev, 4);
        for (ssize_t i = 0; i < cnt; ++i) {
          uint32_t type = 0;
          int64_t ts = 0;
          memcpy(&type, ev + i * 0xe0 + 0x00, 4);
          memcpy(&ts, ev + i * 0xe0 + 0x10, 8);
          if (type != kEventVsync || ts <= 0) continue;
          if (prevTs > 0) {
            int64_t dt = ts - prevTs;
            if (dt > 5'000'000LL && dt < 20'000'000LL) {  // 50 Hz .. 200 Hz
              if (!firstTs) firstTs = ts;
              else ++n;
              lastTs = ts;
            } else {
              firstTs = ts;
              lastTs = ts;
              n = 0;
            }
          }
          prevTs = ts;
        }
      }
      if (n >= 4 && lastTs > firstTs) {
        int64_t p = (lastTs - firstTs) / n;
        std::lock_guard<std::mutex> l(mu_);
        bool same = clk_.valid && std::llabs(p - clk_.periodNs) < clk_.periodNs / 50;
        clk_.periodNs = same ? (clk_.periodNs * 3 + p) / 4 : p;
        clk_.lastNs = lastTs;
        clk_.valid = true;
        ++goodSamples;
      }
      // Sleep in short slices so stop() returns promptly
      for (int s = 0; s < (goodSamples < 3 ? 4 : 25) && running_.load(std::memory_order_relaxed); ++s) {
        usleep(10'000);
      }
    }
    abi::_ZN7android20DisplayEventReceiverD1Ev(recBuf);
  }

  mutable std::mutex mu_;
  VsyncClock clk_{};
  std::atomic<bool> running_{false};
  std::thread thr_;
};

}  // namespace xpeng_fg
