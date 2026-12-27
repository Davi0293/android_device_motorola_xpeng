// SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
// Hybrid flow interface built on ZeroFG 1.3.0 (https://github.com/ZeroFGLabs/ZeroFG).
#pragma once

#include <memory>
#include "zerofg/zerofg.h"

namespace zerofg {

struct HybridFlowInfo {
  VkImageView flow0 = VK_NULL_HANDLE;   // RGBA16F: rg = F01 (level px), b = lumaA (0..255)
  VkImageView flow1 = VK_NULL_HANDLE;   // RGBA16F: rg = F10 (level px), b = lumaB (0..255)
  VkBuffer clean = VK_NULL_HANDLE;      // CleanBuf with c_cut at byte offset 56
  VkBuffer hud = VK_NULL_HANDLE;        // HudBuf (dens[] with w4 at [CW*CH .. 2*CW*CH))
  uint32_t flow_w = 0, flow_h = 0;
  uint32_t flow_scale = 1;              // 1 << finest
  uint32_t hud_cw = 0, hud_ch = 0;
  VkSampler linear_sampler = VK_NULL_HANDLE;
};

class HybridFlow {
 public:
  virtual ~HybridFlow() = default;
  virtual Status Resize(uint32_t width, uint32_t height, VkFormat input_format,
                        uint32_t max_flow_dim = 400, bool portrait_rotated = false) = 0;
  virtual Status RecordFlow(VkCommandBuffer cmd, const Image& previous, const Image& current) = 0;
  virtual void Forget() = 0;
  virtual HybridFlowInfo Info() const = 0;
};

std::unique_ptr<HybridFlow> CreateHybridFlow(const CreateInfo& create_info, Status* status = nullptr);

}  // namespace zerofg
