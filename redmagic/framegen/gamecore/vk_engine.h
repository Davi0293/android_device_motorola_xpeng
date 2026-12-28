// SPDX-License-Identifier: Apache-2.0
// Native UBWC RGBA Vulkan frame generation + SGSR1 upscaling engine for Moto g200 (Adreno 660).
// Driven by ZeroFG 1.3.0 bidirectional DIS optical flow (Apache-2.0).
#pragma once

#include <android/hardware_buffer.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <memory>
#include <unordered_map>
#include <vector>

#include "zerofg/hybrid_flow.h"

namespace xpeng_fg {

struct CachedAhb {
  uint64_t id = 0;
  AHardwareBuffer* ahb = nullptr;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFramebuffer fb = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
  uint64_t usage = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  bool isOutput = false;
  uint64_t lastUsed = 0;
};

class VkEngine {
 public:
  VkEngine() = default;
  ~VkEngine();

  bool init();
  void destroy();

  // Configure (or reconfigure) for input size, output size, orientation, and flow max dimension (420 or 620).
  bool configure(uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH,
                 VkFormat inFormat, bool portraitRotated, uint32_t flowMaxDim);

  // Live SGSR1 edge sharpening intensity (0.0..4.0, default 2.0 = stock Qualcomm SGSR1).
  void setSharpness(float s) { sharpness_ = s < 0.0f ? 0.0f : (s > 4.0f ? 4.0f : s); }

  // Import or fetch cached AHardwareBuffer as zero-copy UBWC VkImage.
  CachedAhb* getBuffer(AHardwareBuffer* ahb, bool isOutput);

  // Forget cached motion/pyramid state (e.g. after a loading pause or resize).
  void forgetMotion();

  // Evict cached AHardwareBuffers not used for >300 frames.
  void gcCache();

  // Wait for all GPU work to drain (used only on resize / disconnect).
  void waitIdle();

  // Fused ZeroFG 1.3 optical flow + first generated frame S_1 in a single command buffer & vkQueueSubmit.
  // Eliminates one KGSL submit/preemption per game frame. Consumes *inFenceFdB only on success (leaves valid for fallback).
  bool analyseAndGenerate(CachedAhb* a, uint64_t seqA, CachedAhb* b, uint64_t seqB, int* inFenceFdB,
                          CachedAhb* out, float t, float slow, int outAcquireFenceFd,
                          int* outExportFd, int* outHoldFdA = nullptr);

  // Generate an additional interpolated frame (S_2..S_4) at phase t in (0, 1) after analyseAndGenerate().
  // Takes ownership of outAcquireFenceFd; writes newly created sync_fd into *outExportFd.
  // If outHoldFdA != nullptr, also writes a dup'd sync_fd for releasing A back to the producer safely.
  bool generate(CachedAhb* a, CachedAhb* b, CachedAhb* out, float t, float slow,
                int outAcquireFenceFd, int* outExportFd, int* outHoldFdA = nullptr);

  // Present real frame B into out (SGSR1 upscale if out != in, else hardware UBWC vkCmdCopyImage blit).
  // Takes ownership of inFenceFdB and outAcquireFenceFd; writes newly created sync_fd into *outExportFd.
  // If acquireB is true, transitions B from FOREIGN queue (set false when analyse already ran on B).
  // If keepBForNext is true, restores B to SHADER_READ_ONLY_OPTIMAL so next frame's analyse(prev, cur) can sample it.
  bool presentReal(CachedAhb* b, CachedAhb* out, bool acquireB, bool keepBForNext,
                   int inFenceFdB, int outAcquireFenceFd, int* outExportFd, bool forceShaderCopy = false);

  uint32_t flowMaxDim() const { return flowMaxDim_; }

 private:
  static constexpr uint32_t kSlots = 8;

  struct FrameSlot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore waitSem0 = VK_NULL_HANDLE;
    VkSemaphore waitSem1 = VK_NULL_HANDLE;
    VkSemaphore exportSem = VK_NULL_HANDLE;
    VkDescriptorSet midSet = VK_NULL_HANDLE;
    VkDescriptorSet warpSet = VK_NULL_HANDLE;
    VkDescriptorSet postSet = VK_NULL_HANDLE;
    bool submitted = false;
  };

  struct InternalImg {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
  };

  bool createPipelines();
  bool createInternalImages(uint32_t flowW, uint32_t flowH, uint32_t inW, uint32_t inH, bool needUpscale);
  void updateStaticDescriptors();
  void destroyInternalImages();
  void freeCached(CachedAhb& c);
  void clearCache();
  uint32_t findMemType(uint32_t bits, VkMemoryPropertyFlags flags) const;
  bool waitAndResetSlot(FrameSlot& s);
  bool importSyncFd(VkSemaphore sem, int fd);
  int exportSyncFd(VkSemaphore sem);

  VkInstance inst_ = VK_NULL_HANDLE;
  VkPhysicalDevice phys_ = VK_NULL_HANDLE;
  VkDevice dev_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t queueFamily_ = 0;
  VkPhysicalDeviceMemoryProperties memProps_{};
  VkPhysicalDeviceSubgroupProperties sgProps_{};
  VkPhysicalDeviceSubgroupSizeControlProperties sscProps_{};
  bool hasForeignQueue_ = false;

  PFN_vkGetAndroidHardwareBufferPropertiesANDROID pfnGetAhbProps_ = nullptr;
  PFN_vkImportSemaphoreFdKHR pfnImportSemFd_ = nullptr;
  PFN_vkGetSemaphoreFdKHR pfnGetSemFd_ = nullptr;

  VkCommandPool cmdPool_ = VK_NULL_HANDLE;
  VkSampler linearSampler_ = VK_NULL_HANDLE;
  VkRenderPass rpRgba_ = VK_NULL_HANDLE;

  // Midflow compute pipeline
  VkDescriptorSetLayout midDsl_ = VK_NULL_HANDLE;
  VkPipelineLayout midPl_ = VK_NULL_HANDLE;
  VkPipeline midPipe_ = VK_NULL_HANDLE;

  // Warp graphics pipeline
  VkDescriptorSetLayout warpDsl_ = VK_NULL_HANDLE;
  VkPipelineLayout warpPl_ = VK_NULL_HANDLE;
  VkPipeline warpPipe_ = VK_NULL_HANDLE;

  // Post (SGSR1 RGBA + Copy) graphics pipelines
  VkDescriptorSetLayout postDsl_ = VK_NULL_HANDLE;
  VkPipelineLayout postPl_ = VK_NULL_HANDLE;
  VkPipeline sgsrPipe_ = VK_NULL_HANDLE;
  VkPipeline copyPipe_ = VK_NULL_HANDLE;

  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  FrameSlot slots_[kSlots]{};
  uint32_t nextSlot_ = 0;

  std::unique_ptr<zerofg::HybridFlow> flow_;
  zerofg::HybridFlowInfo flowInfo_{};

  InternalImg midImg_{};
  InternalImg midAux_{};
  InternalImg warpTmp_{};

  uint32_t inW_ = 0, inH_ = 0, outW_ = 0, outH_ = 0;
  VkFormat inFormat_ = VK_FORMAT_UNDEFINED;
  bool portraitRotated_ = false;
  uint32_t flowMaxDim_ = 420;
  float sharpness_ = 2.0f;
  bool needUpscale_ = false;
  bool ready_ = false;
  uint64_t useTick_ = 0;

  std::unordered_map<uint64_t, CachedAhb> cacheIn_;
  std::unordered_map<uint64_t, CachedAhb> cacheOut_;
};

}  // namespace xpeng_fg
