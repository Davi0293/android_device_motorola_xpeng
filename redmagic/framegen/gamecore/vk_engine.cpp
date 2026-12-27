// SPDX-License-Identifier: Apache-2.0
// Native UBWC RGBA Vulkan frame generation + SGSR1 upscaling engine for Moto g200 (Adreno 660).
#include "vk_engine.h"

#include <android/log.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "shaders/shaders_spv.h"

#define LOG_TAG "xpeng-gamecore"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace xpeng_fg {
namespace {

struct MidPush {
  int32_t flowW, flowH;
  int32_t scale;
  float t;
  int32_t flags;
  float occScale;
};

struct WarpPush {
  int32_t W, H, flowW, flowH;
  int32_t scale;
  int32_t hudCW, hudCH, flags;
  float t;
  float disThresh;
  float disWidth;
  float slow;
};

struct SgsrPush {
  float invW, invH, W, H;
  float sharp, maxDelta, pad0, pad1;
};

void imgBarrier(VkCommandBuffer cmd, VkImage img, VkImageLayout oldL, VkImageLayout newL,
                VkPipelineStageFlags2 srcS, VkAccessFlags2 srcA,
                VkPipelineStageFlags2 dstS, VkAccessFlags2 dstA,
                uint32_t srcQ = VK_QUEUE_FAMILY_IGNORED, uint32_t dstQ = VK_QUEUE_FAMILY_IGNORED) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = srcS;
  b.srcAccessMask = srcA;
  b.dstStageMask = dstS;
  b.dstAccessMask = dstA;
  b.oldLayout = oldL;
  b.newLayout = newL;
  b.srcQueueFamilyIndex = srcQ;
  b.dstQueueFamilyIndex = dstQ;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.imageMemoryBarrierCount = 1;
  dep.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

bool hasExt(const std::vector<VkExtensionProperties>& exts, const char* name) {
  for (const auto& e : exts) {
    if (strcmp(e.extensionName, name) == 0) return true;
  }
  return false;
}

}  // namespace

VkEngine::~VkEngine() { destroy(); }

bool VkEngine::init() {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "xpeng-gamecore";
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  if (vkCreateInstance(&ici, nullptr, &inst_) != VK_SUCCESS) {
    LOGE("vkCreateInstance failed");
    return false;
  }

  uint32_t gpuCount = 0;
  vkEnumeratePhysicalDevices(inst_, &gpuCount, nullptr);
  if (gpuCount == 0) {
    LOGE("no Vulkan physical device");
    return false;
  }
  std::vector<VkPhysicalDevice> gpus(gpuCount);
  vkEnumeratePhysicalDevices(inst_, &gpuCount, gpus.data());
  phys_ = gpus[0];

  sscProps_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
  sgProps_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, &sscProps_};
  VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sgProps_};
  vkGetPhysicalDeviceProperties2(phys_, &p2);
  vkGetPhysicalDeviceMemoryProperties(phys_, &memProps_);

  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, nullptr);
  std::vector<VkQueueFamilyProperties> qf(qn);
  vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, qf.data());
  queueFamily_ = UINT32_MAX;
  for (uint32_t i = 0; i < qn; ++i) {
    if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
        (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
      queueFamily_ = i;
      break;
    }
  }
  if (queueFamily_ == UINT32_MAX) {
    LOGE("no graphics+compute queue family");
    return false;
  }

  uint32_t extCount = 0;
  vkEnumerateDeviceExtensionProperties(phys_, nullptr, &extCount, nullptr);
  std::vector<VkExtensionProperties> avail(extCount);
  vkEnumerateDeviceExtensionProperties(phys_, nullptr, &extCount, avail.data());

  std::vector<const char*> exts;
  const char* required[] = {
      VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
      VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
      VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
      VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
      VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
      VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
      VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
      VK_KHR_MAINTENANCE1_EXTENSION_NAME,
      VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
  };
  for (const char* r : required) {
    if (hasExt(avail, r)) exts.push_back(r);
  }
  hasForeignQueue_ = hasExt(avail, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
  if (hasForeignQueue_) exts.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
  bool hasGlobalPrio = hasExt(avail, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
  if (hasGlobalPrio) exts.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);

  float prio = 1.0f;
  VkDeviceQueueGlobalPriorityCreateInfoKHR gprio{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR};
  // Use MEDIUM priority so framegen never preempts a heavy game's active 3D render passes mid-bin on Adreno 660.
  gprio.globalPriority = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.pNext = hasGlobalPrio ? &gprio : nullptr;
  qci.queueFamilyIndex = queueFamily_;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;

  VkPhysicalDeviceFeatures feats{};
  feats.shaderStorageImageExtendedFormats = VK_TRUE;
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  f12.shaderFloat16 = VK_TRUE;
  VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
  f13.synchronization2 = VK_TRUE;
  f13.maintenance4 = VK_TRUE;
  f13.subgroupSizeControl = VK_TRUE;

  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = uint32_t(exts.size());
  dci.ppEnabledExtensionNames = exts.data();
  dci.pEnabledFeatures = &feats;

  VkResult dr = vkCreateDevice(phys_, &dci, nullptr, &dev_);
  if (dr != VK_SUCCESS && hasGlobalPrio) {
    qci.pNext = nullptr;
    dr = vkCreateDevice(phys_, &dci, nullptr, &dev_);
  }
  if (dr != VK_SUCCESS) {
    LOGE("vkCreateDevice failed: %d", dr);
    return false;
  }

  vkGetDeviceQueue(dev_, queueFamily_, 0, &queue_);
  pfnGetAhbProps_ = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
      vkGetDeviceProcAddr(dev_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
  pfnImportSemFd_ = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
      vkGetDeviceProcAddr(dev_, "vkImportSemaphoreFdKHR"));
  pfnGetSemFd_ = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
      vkGetDeviceProcAddr(dev_, "vkGetSemaphoreFdKHR"));
  if (!pfnGetAhbProps_ || !pfnImportSemFd_ || !pfnGetSemFd_) {
    LOGE("missing AHB or external semaphore Vulkan entry points");
    return false;
  }

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.queueFamilyIndex = queueFamily_;
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  if (vkCreateCommandPool(dev_, &pci, nullptr, &cmdPool_) != VK_SUCCESS) return false;

  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (vkCreateSampler(dev_, &sci, nullptr, &linearSampler_) != VK_SUCCESS) return false;

  if (!createPipelines()) return false;

  // Create ZeroFG 1.3 HybridFlow (flow-only mode)
  zerofg::CreateInfo zci{};
  zci.vulkan = {inst_, phys_, dev_, vkGetInstanceProcAddr};
  zci.mode = zerofg::Mode::kReallyZero;
  zci.backend = zerofg::Backend::kAuto;
  zci.frame_context_count = kSlots;
  zci.capabilities.effective_api_version = VK_API_VERSION_1_3;
  zci.capabilities.synchronization2_enabled = true;
  zci.capabilities.shader_storage_image_extended_formats_enabled = true;
  zci.capabilities.shader_float16_supported = zci.capabilities.shader_float16_enabled = true;
  zci.capabilities.maintenance4_supported = zci.capabilities.maintenance4_enabled = true;
  zci.capabilities.subgroup_size = sgProps_.subgroupSize;
  zci.capabilities.subgroup_min_size = sscProps_.minSubgroupSize;
  zci.capabilities.subgroup_max_size = sscProps_.maxSubgroupSize;
  zci.capabilities.subgroup_supported_operations = sgProps_.supportedOperations;
  zci.capabilities.subgroup_supported_stages = sgProps_.supportedStages;
  zci.capabilities.subgroup_size_control_supported = zci.capabilities.subgroup_size_control_enabled = true;

  zerofg::Status st{};
  flow_ = zerofg::CreateHybridFlow(zci, &st);
  if (!flow_ || st != zerofg::Status::kSuccess) {
    LOGE("CreateHybridFlow failed: %d", int(st));
    return false;
  }

  LOGI("VkEngine ready on %s (sg=%u foreign=%d highPrio=%d)",
       p2.properties.deviceName, sgProps_.subgroupSize, int(hasForeignQueue_), int(hasGlobalPrio));
  return true;
}

bool VkEngine::createPipelines() {
  // Single UBWC RGBA8 render pass (DONT_CARE load -> STORE -> COLOR_ATTACHMENT_OPTIMAL)
  VkAttachmentDescription att{};
  att.format = VK_FORMAT_R8G8B8A8_UNORM;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sp{};
  sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sp.colorAttachmentCount = 1;
  sp.pColorAttachments = &ref;
  VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rci.attachmentCount = 1;
  rci.pAttachments = &att;
  rci.subpassCount = 1;
  rci.pSubpasses = &sp;
  if (vkCreateRenderPass(dev_, &rci, nullptr, &rpRgba_) != VK_SUCCESS) return false;

  auto makeShader = [&](const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = bytes;
    smi.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    vkCreateShaderModule(dev_, &smi, nullptr, &mod);
    return mod;
  };

  // 1. Midflow compute pipeline (4 bindings: flowT0, flowT1, outMid, outFail)
  {
    VkDescriptorSetLayoutBinding b[4] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = 4;
    dci.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &midDsl_) != VK_SUCCESS) return false;
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(MidPush)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &midDsl_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev_, &plci, nullptr, &midPl_) != VK_SUCCESS) return false;
    VkShaderModule cm = makeShader(kMidFlowCompSpv, sizeof(kMidFlowCompSpv));
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, cm, "main", nullptr};
    cpci.layout = midPl_;
    VkResult r = vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &cpci, nullptr, &midPipe_);
    vkDestroyShaderModule(dev_, cm, nullptr);
    if (r != VK_SUCCESS) return false;
  }

  VkShaderModule vs = makeShader(kFullscreenVertSpv, sizeof(kFullscreenVertSpv));
  auto makeGraphics = [&](VkPipelineLayout pl, const uint32_t* fragSpv, size_t fragBytes, VkPipeline* outPipe) {
    VkShaderModule fs = makeShader(fragSpv, fragBytes);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr},
    };
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = pl;
    gpci.renderPass = rpRgba_;
    VkResult r = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gpci, nullptr, outPipe);
    vkDestroyShaderModule(dev_, fs, nullptr);
    return r == VK_SUCCESS;
  };

  // 2. Warp graphics pipeline (4 samplers + 2 storage buffers)
  {
    VkDescriptorSetLayoutBinding b[6] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = 6;
    dci.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &warpDsl_) != VK_SUCCESS) {
      vkDestroyShaderModule(dev_, vs, nullptr);
      return false;
    }
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(WarpPush)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &warpDsl_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev_, &plci, nullptr, &warpPl_) != VK_SUCCESS) {
      vkDestroyShaderModule(dev_, vs, nullptr);
      return false;
    }
    if (!makeGraphics(warpPl_, kWarpFragSpv, sizeof(kWarpFragSpv), &warpPipe_)) {
      vkDestroyShaderModule(dev_, vs, nullptr);
      return false;
    }
  }

  // 3. Post graphics pipelines (SGSR1 RGBA + Copy, 1 sampler)
  {
    VkDescriptorSetLayoutBinding b[1] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = 1;
    dci.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &postDsl_) != VK_SUCCESS) {
      vkDestroyShaderModule(dev_, vs, nullptr);
      return false;
    }
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(SgsrPush)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &postDsl_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev_, &plci, nullptr, &postPl_) != VK_SUCCESS) {
      vkDestroyShaderModule(dev_, vs, nullptr);
      return false;
    }
    bool ok = makeGraphics(postPl_, kSgsrRgbaFragSpv, sizeof(kSgsrRgbaFragSpv), &sgsrPipe_) &&
              makeGraphics(postPl_, kCopyFragSpv, sizeof(kCopyFragSpv), &copyPipe_);
    vkDestroyShaderModule(dev_, vs, nullptr);
    if (!ok) return false;
  }

  // Descriptor pool & frame slots
  VkDescriptorPoolSize ps[3] = {
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 7 * kSlots},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSlots},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * kSlots},
  };
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = 3 * kSlots;
  dpci.poolSizeCount = 3;
  dpci.pPoolSizes = ps;
  if (vkCreateDescriptorPool(dev_, &dpci, nullptr, &descPool_) != VK_SUCCESS) return false;

  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = cmdPool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;

  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  VkExportSemaphoreCreateInfo esci{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
  esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
  VkSemaphoreCreateInfo sciExp{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &esci};

  for (uint32_t i = 0; i < kSlots; ++i) {
    auto& s = slots_[i];
    if (vkAllocateCommandBuffers(dev_, &cai, &s.cmd) != VK_SUCCESS) return false;
    if (vkCreateFence(dev_, &fci, nullptr, &s.fence) != VK_SUCCESS) return false;
    if (vkCreateSemaphore(dev_, &sci, nullptr, &s.waitSem0) != VK_SUCCESS) return false;
    if (vkCreateSemaphore(dev_, &sci, nullptr, &s.waitSem1) != VK_SUCCESS) return false;
    if (vkCreateSemaphore(dev_, &sciExp, nullptr, &s.exportSem) != VK_SUCCESS) return false;

    VkDescriptorSetLayout ls[3] = {midDsl_, warpDsl_, postDsl_};
    VkDescriptorSet ds[3] = {};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool_;
    dsai.descriptorSetCount = 3;
    dsai.pSetLayouts = ls;
    if (vkAllocateDescriptorSets(dev_, &dsai, ds) != VK_SUCCESS) return false;
    s.midSet = ds[0];
    s.warpSet = ds[1];
    s.postSet = ds[2];
  }
  return true;
}

uint32_t VkEngine::findMemType(uint32_t bits, VkMemoryPropertyFlags flags) const {
  for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
    if ((bits & (1u << i)) && (memProps_.memoryTypes[i].propertyFlags & flags) == flags) return i;
  }
  for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
    if (bits & (1u << i)) return i;
  }
  return 0;
}

bool VkEngine::createInternalImages(uint32_t flowW, uint32_t flowH, uint32_t inW, uint32_t inH, bool needUpscale) {
  destroyInternalImages();
  auto makeImg = [&](InternalImg& dst, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, bool makeFb) {
    dst.w = w;
    dst.h = h;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    if (vkCreateImage(dev_, &ici, nullptr, &dst.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev_, dst.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = findMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(dev_, &mai, nullptr, &dst.mem) != VK_SUCCESS) return false;
    if (vkBindImageMemory(dev_, dst.image, dst.mem, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = dst.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(dev_, &vci, nullptr, &dst.view) != VK_SUCCESS) return false;
    if (makeFb) {
      VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fci.renderPass = rpRgba_;
      fci.attachmentCount = 1;
      fci.pAttachments = &dst.view;
      fci.width = w;
      fci.height = h;
      fci.layers = 1;
      if (vkCreateFramebuffer(dev_, &fci, nullptr, &dst.fb) != VK_SUCCESS) return false;
    }
    return true;
  };

  if (!makeImg(midImg_, flowW, flowH, VK_FORMAT_R16G16B16A16_SFLOAT,
               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false)) {
    return false;
  }
  if (!makeImg(midFail_, flowW, flowH, VK_FORMAT_R8_UNORM,
               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false)) {
    return false;
  }
  if (needUpscale) {
    // UBWC RGBA8 intermediate target (COLOR_ATTACHMENT_BIT | SAMPLED_BIT, NO STORAGE_BIT)
    if (!makeImg(warpTmp_, inW, inH, VK_FORMAT_R8G8B8A8_UNORM,
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, true)) {
      return false;
    }
  }
  return true;
}

void VkEngine::destroyInternalImages() {
  auto freeOne = [&](InternalImg& i) {
    if (i.fb) vkDestroyFramebuffer(dev_, i.fb, nullptr);
    if (i.view) vkDestroyImageView(dev_, i.view, nullptr);
    if (i.image) vkDestroyImage(dev_, i.image, nullptr);
    if (i.mem) vkFreeMemory(dev_, i.mem, nullptr);
    i = {};
  };
  freeOne(midImg_);
  freeOne(midFail_);
  freeOne(warpTmp_);
}

bool VkEngine::configure(uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH,
                         VkFormat inFormat, bool portraitRotated, uint32_t flowMaxDim) {
  if (ready_ && inW == inW_ && inH == inH_ && outW == outW_ && outH == outH_ &&
      inFormat == inFormat_ && portraitRotated == portraitRotated_ && flowMaxDim == flowMaxDim_) {
    return true;
  }
  const bool flowSame = ready_ && inW == inW_ && inH == inH_ &&
                        inFormat == inFormat_ && portraitRotated == portraitRotated_ && flowMaxDim == flowMaxDim_;
  waitIdle();
  ready_ = false;
  if (inW < 64 || inH < 64 || outW < 64 || outH < 64) {
    LOGE("VkEngine::configure invalid dims %ux%u -> %ux%u", inW, inH, outW, outH);
    return false;
  }

  if (!flowSame) {
    zerofg::Status st = flow_->Resize(inW, inH, inFormat, flowMaxDim, portraitRotated);
    if (st != zerofg::Status::kSuccess) {
      LOGE("HybridFlow::Resize(%ux%u fmt=%d max=%u rot=%d) failed: %d",
           inW, inH, int(inFormat), flowMaxDim, int(portraitRotated), int(st));
      return false;
    }
    flowInfo_ = flow_->Info();
  }
  needUpscale_ = (outW != inW || outH != inH);
  if (!createInternalImages(flowInfo_.flow_w, flowInfo_.flow_h, inW, inH, needUpscale_)) {
    LOGE("createInternalImages failed");
    return false;
  }
  inW_ = inW;
  inH_ = inH;
  outW_ = outW;
  outH_ = outH;
  inFormat_ = inFormat;
  portraitRotated_ = portraitRotated;
  flowMaxDim_ = flowMaxDim;
  ready_ = true;
  LOGI("configured %ux%u -> %ux%u (fmt=%d rot=%d flow=%ux%u scale=%u max=%u upscale=%d)",
       inW_, inH_, outW_, outH_, int(inFormat_), int(portraitRotated_),
       flowInfo_.flow_w, flowInfo_.flow_h, flowInfo_.flow_scale, flowMaxDim_, int(needUpscale_));
  return true;
}

CachedAhb* VkEngine::getBuffer(AHardwareBuffer* ahb, bool isOutput) {
  if (!ahb || !dev_) return nullptr;
  uint64_t id = 0;
  if (AHardwareBuffer_getId(ahb, &id) != 0 || id == 0) {
    id = reinterpret_cast<uintptr_t>(ahb);
  }
  auto& map = isOutput ? cacheOut_ : cacheIn_;
  ++useTick_;
  if (auto it = map.find(id); it != map.end()) {
    it->second.lastUsed = useTick_;
    return &it->second;
  }

  AHardwareBuffer_Desc desc{};
  AHardwareBuffer_describe(ahb, &desc);

  VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{
      VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
  VkAndroidHardwareBufferPropertiesANDROID ahbProps{
      VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, &fmtProps};
  if (pfnGetAhbProps_(dev_, ahb, &ahbProps) != VK_SUCCESS) {
    LOGE("vkGetAndroidHardwareBufferPropertiesANDROID failed (%ux%u ahbFmt=%u)", desc.width, desc.height, desc.format);
    return nullptr;
  }
  if (fmtProps.format == VK_FORMAT_UNDEFINED) {
    LOGE("unsupported external AHB format %u (externalFormat=%llu)", desc.format,
         static_cast<unsigned long long>(fmtProps.externalFormat));
    return nullptr;
  }

  VkExternalMemoryImageCreateInfo extImg{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &extImg};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = fmtProps.format;
  ici.extent = {desc.width, desc.height, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  // Never add STORAGE_BIT so Adreno UBWC compression stays active end-to-end!
  ici.usage = isOutput ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                       : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  CachedAhb c{};
  c.id = id;
  c.ahb = ahb;
  c.w = desc.width;
  c.h = desc.height;
  c.format = fmtProps.format;
  c.isOutput = isOutput;
  c.lastUsed = useTick_;

  if (vkCreateImage(dev_, &ici, nullptr, &c.image) != VK_SUCCESS) {
    LOGE("vkCreateImage AHB failed (%ux%u fmt=%d out=%d)", desc.width, desc.height, int(fmtProps.format), int(isOutput));
    return nullptr;
  }

  VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.image = c.image;
  VkImportAndroidHardwareBufferInfoANDROID imp{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, &ded};
  imp.buffer = ahb;
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
  mai.allocationSize = ahbProps.allocationSize;
  mai.memoryTypeIndex = findMemType(ahbProps.memoryTypeBits, 0);

  if (vkAllocateMemory(dev_, &mai, nullptr, &c.mem) != VK_SUCCESS ||
      vkBindImageMemory(dev_, c.image, c.mem, 0) != VK_SUCCESS) {
    LOGE("vkAllocateMemory/Bind AHB failed");
    freeCached(c);
    return nullptr;
  }

  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = c.image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = fmtProps.format;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(dev_, &vci, nullptr, &c.view) != VK_SUCCESS) {
    LOGE("vkCreateImageView AHB failed (%ux%u fmt=%d out=%d)", desc.width, desc.height, int(fmtProps.format), int(isOutput));
    freeCached(c);
    return nullptr;
  }

  if (isOutput) {
    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = rpRgba_;
    fci.attachmentCount = 1;
    fci.pAttachments = &c.view;
    fci.width = desc.width;
    fci.height = desc.height;
    fci.layers = 1;
    if (vkCreateFramebuffer(dev_, &fci, nullptr, &c.fb) != VK_SUCCESS) {
      LOGE("vkCreateFramebuffer AHB failed (%ux%u)", desc.width, desc.height);
      freeCached(c);
      return nullptr;
    }
  }

  AHardwareBuffer_acquire(ahb);
  auto [it, _] = map.emplace(id, c);
  return &it->second;
}

void VkEngine::freeCached(CachedAhb& c) {
  if (c.fb) vkDestroyFramebuffer(dev_, c.fb, nullptr);
  if (c.view) vkDestroyImageView(dev_, c.view, nullptr);
  if (c.image) vkDestroyImage(dev_, c.image, nullptr);
  if (c.mem) vkFreeMemory(dev_, c.mem, nullptr);
  if (c.ahb) AHardwareBuffer_release(c.ahb);
  c = {};
}

void VkEngine::gcCache() {
  if (useTick_ < 300) return;
  auto prune = [&](std::unordered_map<uint64_t, CachedAhb>& m) {
    for (auto it = m.begin(); it != m.end();) {
      if (useTick_ - it->second.lastUsed > 400) {
        freeCached(it->second);
        it = m.erase(it);
      } else {
        ++it;
      }
    }
  };
  prune(cacheIn_);
  prune(cacheOut_);
}

void VkEngine::clearCache() {
  for (auto& [_, c] : cacheIn_) freeCached(c);
  for (auto& [_, c] : cacheOut_) freeCached(c);
  cacheIn_.clear();
  cacheOut_.clear();
}

void VkEngine::forgetMotion() {
  if (flow_) flow_->Forget();
}

void VkEngine::waitIdle() {
  if (dev_) vkDeviceWaitIdle(dev_);
  for (auto& s : slots_) {
    if (s.submitted && s.fence) {
      vkResetFences(dev_, 1, &s.fence);
      s.submitted = false;
    }
  }
}

bool VkEngine::waitAndResetSlot(FrameSlot& s) {
  if (s.submitted) {
    VkResult r = vkWaitForFences(dev_, 1, &s.fence, VK_TRUE, 500'000'000ULL);
    if (r != VK_SUCCESS) {
      LOGE("vkWaitForFences failed: %d", r);
      return false;
    }
    vkResetFences(dev_, 1, &s.fence);
    s.submitted = false;
  }
  return vkResetCommandBuffer(s.cmd, 0) == VK_SUCCESS;
}

bool VkEngine::importSyncFd(VkSemaphore sem, int fd) {
  if (fd < 0) return false;
  VkImportSemaphoreFdInfoKHR info{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
  info.semaphore = sem;
  info.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
  info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
  info.fd = fd;
  VkResult r = pfnImportSemFd_(dev_, &info);
  if (r != VK_SUCCESS) {
    LOGE("vkImportSemaphoreFdKHR failed: %d", r);
    close(fd);
    return false;
  }
  return true;
}

int VkEngine::exportSyncFd(VkSemaphore sem) {
  VkSemaphoreGetFdInfoKHR info{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
  info.semaphore = sem;
  info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
  int fd = -1;
  VkResult r = pfnGetSemFd_(dev_, &info, &fd);
  if (r != VK_SUCCESS) {
    LOGE("vkGetSemaphoreFdKHR failed: %d", r);
    return -1;
  }
  return fd;
}

bool VkEngine::analyseAndGenerate(CachedAhb* a, uint64_t seqA, CachedAhb* b, uint64_t seqB, int* inFenceFdB,
                                  CachedAhb* out, float t, float slow, int outAcquireFenceFd,
                                  int* outExportFd, int* outHoldFdA) {
  if (outExportFd) *outExportFd = -1;
  if (outHoldFdA) *outHoldFdA = -1;
  if (!ready_ || !a || !b || !out) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }
  auto& s = slots_[nextSlot_];
  nextSlot_ = (nextSlot_ + 1) % kSlots;
  if (!waitAndResetSlot(s)) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  // Update midflow + warp (+ optional post) descriptors before recording
  VkDescriptorImageInfo midIm[4] = {
      {flowInfo_.linear_sampler, flowInfo_.flow0, VK_IMAGE_LAYOUT_GENERAL},
      {flowInfo_.linear_sampler, flowInfo_.flow1, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, midImg_.view, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, midFail_.view, VK_IMAGE_LAYOUT_GENERAL},
  };
  VkWriteDescriptorSet mws[4] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &midIm[0], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &midIm[1], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &midIm[2], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &midIm[3], nullptr, nullptr},
  };
  VkDescriptorImageInfo warpIm[4] = {
      {linearSampler_, a->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {linearSampler_, b->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {linearSampler_, midImg_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {linearSampler_, midFail_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
  };
  VkDescriptorBufferInfo warpBuf[2] = {
      {flowInfo_.clean, 0, VK_WHOLE_SIZE},
      {flowInfo_.hud, 0, VK_WHOLE_SIZE},
  };
  VkWriteDescriptorSet wws[6] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[0], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[1], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[2], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &warpBuf[0], nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &warpBuf[1], nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[3], nullptr, nullptr},
  };
  if (needUpscale_) {
    VkDescriptorImageInfo postIm{linearSampler_, warpTmp_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet pws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.postSet, 0, 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &postIm, nullptr, nullptr};
    VkWriteDescriptorSet all[11] = {mws[0], mws[1], mws[2], mws[3], wws[0], wws[1], wws[2], wws[3], wws[4], wws[5], pws};
    vkUpdateDescriptorSets(dev_, 11, all, 0, nullptr);
  } else {
    VkWriteDescriptorSet all[10] = {mws[0], mws[1], mws[2], mws[3], wws[0], wws[1], wws[2], wws[3], wws[4], wws[5]};
    vkUpdateDescriptorSets(dev_, 10, all, 0, nullptr);
  }

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(s.cmd, &bi) != VK_SUCCESS) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  uint32_t foreignQ = hasForeignQueue_ ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
  uint32_t myQ = hasForeignQueue_ ? queueFamily_ : VK_QUEUE_FAMILY_IGNORED;

  // 1. Acquire B from foreign queue (game producer) and run ZeroFG 1.3 optical flow + HUD S.H.I.E.L.D. + cut
  imgBarrier(s.cmd, b->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, foreignQ, myQ);

  auto wrap = [](CachedAhb* c, uint64_t seq) {
    zerofg::Image im{};
    im.image = c->image;
    im.view = c->view;
    im.format = c->format;
    im.tiling = VK_IMAGE_TILING_OPTIMAL;
    im.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    im.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    im.width = c->w;
    im.height = c->h;
    im.sequence = seq;
    return im;
  };

  zerofg::Status st = flow_->RecordFlow(s.cmd, wrap(a, seqA), wrap(b, seqB));
  if (st != zerofg::Status::kSuccess) {
    LOGE("RecordFlow failed: %d", int(st));
    vkEndCommandBuffer(s.cmd);
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  // 2. Ensure ZeroFG compute writes (flow0/flow1/clean/hud) are visible to midflow & warp
  {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    mb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(s.cmd, &dep);
  }

  // 3. Midflow refinement compute pass (at flow resolution)
  imgBarrier(s.cmd, midImg_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  imgBarrier(s.cmd, midFail_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, midPipe_);
  vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, midPl_, 0, 1, &s.midSet, 0, nullptr);
  MidPush mp{int32_t(flowInfo_.flow_w), int32_t(flowInfo_.flow_h), int32_t(flowInfo_.flow_scale), t, 3 /*occWeight|wideNeighbors*/, 2.0f};
  vkCmdPushConstants(s.cmd, midPl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mp), &mp);
  vkCmdDispatch(s.cmd, (flowInfo_.flow_w + 7) / 8, (flowInfo_.flow_h + 7) / 8, 1);

  imgBarrier(s.cmd, midImg_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  imgBarrier(s.cmd, midFail_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

  // 4. Acquire output buffer from foreign queue (SurfaceFlinger) + UBWC fragment warp (+ optional SGSR1)
  imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
             VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, foreignQ, myQ);

  VkFramebuffer warpFb = needUpscale_ ? warpTmp_.fb : out->fb;
  uint32_t warpW = inW_, warpH = inH_;
  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = rpRgba_;
  rbi.framebuffer = warpFb;
  rbi.renderArea = {{0, 0}, {warpW, warpH}};
  vkCmdBeginRenderPass(s.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, warpPipe_);
  vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, warpPl_, 0, 1, &s.warpSet, 0, nullptr);
  VkViewport vp{0.0f, 0.0f, float(warpW), float(warpH), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, {warpW, warpH}};
  vkCmdSetViewport(s.cmd, 0, 1, &vp);
  vkCmdSetScissor(s.cmd, 0, 1, &sc);
  WarpPush wp{int32_t(warpW), int32_t(warpH), int32_t(flowInfo_.flow_w), int32_t(flowInfo_.flow_h),
              int32_t(flowInfo_.flow_scale), int32_t(flowInfo_.hud_cw), int32_t(flowInfo_.hud_ch),
              15 /*hud+fallback+still+blendT*/, t, 0.07f, 0.10f, slow};
  vkCmdPushConstants(s.cmd, warpPl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(wp), &wp);
  vkCmdDraw(s.cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(s.cmd);

  if (needUpscale_) {
    imgBarrier(s.cmd, warpTmp_.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    rbi.framebuffer = out->fb;
    rbi.renderArea = {{0, 0}, {outW_, outH_}};
    vkCmdBeginRenderPass(s.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sgsrPipe_);
    vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPl_, 0, 1, &s.postSet, 0, nullptr);
    VkViewport ovp{0.0f, 0.0f, float(outW_), float(outH_), 0.0f, 1.0f};
    VkRect2D osc{{0, 0}, {outW_, outH_}};
    vkCmdSetViewport(s.cmd, 0, 1, &ovp);
    vkCmdSetScissor(s.cmd, 0, 1, &osc);
    const float edgeSharp = 0.8f + 0.6f * sharpness_;
    const float maxDelta = (11.0f + 6.0f * sharpness_) / 255.0f;
    SgsrPush sp{1.0f / float(inW_), 1.0f / float(inH_), float(inW_), float(inH_), edgeSharp, maxDelta, 0.0f, 0.0f};
    vkCmdPushConstants(s.cmd, postPl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sp), &sp);
    vkCmdDraw(s.cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(s.cmd);
  }

  imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, myQ, foreignQ);

  if (vkEndCommandBuffer(s.cmd) != VK_SUCCESS) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  VkSemaphore waitSems[2]{};
  VkPipelineStageFlags waitStages[2]{};
  uint32_t waitCount = 0;
  if (inFenceFdB && *inFenceFdB >= 0) {
    int fdB = *inFenceFdB;
    *inFenceFdB = -1;
    if (importSyncFd(s.waitSem0, fdB)) {
      waitSems[waitCount] = s.waitSem0;
      waitStages[waitCount++] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
  }
  if (outAcquireFenceFd >= 0 && importSyncFd(s.waitSem1, outAcquireFenceFd)) {
    waitSems[waitCount] = s.waitSem1;
    waitStages[waitCount++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  }

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = waitCount;
  si.pWaitSemaphores = waitSems;
  si.pWaitDstStageMask = waitStages;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &s.exportSem;
  if (vkQueueSubmit(queue_, 1, &si, s.fence) != VK_SUCCESS) {
    LOGE("analyseAndGenerate vkQueueSubmit failed");
    return false;
  }
  s.submitted = true;

  int expFd = exportSyncFd(s.exportSem);
  if (outHoldFdA && expFd >= 0) *outHoldFdA = dup(expFd);
  if (outExportFd) *outExportFd = expFd;
  else if (expFd >= 0) close(expFd);
  return true;
}

bool VkEngine::generate(CachedAhb* a, CachedAhb* b, CachedAhb* out, float t, float slow,
                        int outAcquireFenceFd, int* outExportFd, int* outHoldFdA) {
  if (outExportFd) *outExportFd = -1;
  if (outHoldFdA) *outHoldFdA = -1;
  if (!ready_ || !a || !b || !out) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }
  auto& s = slots_[nextSlot_];
  nextSlot_ = (nextSlot_ + 1) % kSlots;
  if (!waitAndResetSlot(s)) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  // Update midflow compute descriptors
  VkDescriptorImageInfo midIm[4] = {
      {flowInfo_.linear_sampler, flowInfo_.flow0, VK_IMAGE_LAYOUT_GENERAL},
      {flowInfo_.linear_sampler, flowInfo_.flow1, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, midImg_.view, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, midFail_.view, VK_IMAGE_LAYOUT_GENERAL},
  };
  VkWriteDescriptorSet mws[4] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &midIm[0], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &midIm[1], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &midIm[2], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.midSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &midIm[3], nullptr, nullptr},
  };

  // Update warp fragment descriptors
  VkDescriptorImageInfo warpIm[4] = {
      {linearSampler_, a->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {linearSampler_, b->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {linearSampler_, midImg_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {linearSampler_, midFail_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
  };
  VkDescriptorBufferInfo warpBuf[2] = {
      {flowInfo_.clean, 0, VK_WHOLE_SIZE},
      {flowInfo_.hud, 0, VK_WHOLE_SIZE},
  };
  VkWriteDescriptorSet wws[6] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[0], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[1], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[2], nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &warpBuf[0], nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &warpBuf[1], nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.warpSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &warpIm[3], nullptr, nullptr},
  };

  if (needUpscale_) {
    VkDescriptorImageInfo postIm{linearSampler_, warpTmp_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet pws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.postSet, 0, 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &postIm, nullptr, nullptr};
    VkWriteDescriptorSet all[11] = {mws[0], mws[1], mws[2], mws[3], wws[0], wws[1], wws[2], wws[3], wws[4], wws[5], pws};
    vkUpdateDescriptorSets(dev_, 11, all, 0, nullptr);
  } else {
    VkWriteDescriptorSet all[10] = {mws[0], mws[1], mws[2], mws[3], wws[0], wws[1], wws[2], wws[3], wws[4], wws[5]};
    vkUpdateDescriptorSets(dev_, 10, all, 0, nullptr);
  }

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(s.cmd, &bi) != VK_SUCCESS) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  // Ensure analyseAndGenerate()'s compute writes (flow0/flow1/clean/hud) are visible across queue submits.
  {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    mb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(s.cmd, &dep);
  }

  // 1. Midflow refinement compute pass (at flow resolution)
  imgBarrier(s.cmd, midImg_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  imgBarrier(s.cmd, midFail_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, midPipe_);
  vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, midPl_, 0, 1, &s.midSet, 0, nullptr);
  MidPush mp{int32_t(flowInfo_.flow_w), int32_t(flowInfo_.flow_h), int32_t(flowInfo_.flow_scale), t, 3 /*occWeight|wideNeighbors*/, 2.0f};
  vkCmdPushConstants(s.cmd, midPl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mp), &mp);
  vkCmdDispatch(s.cmd, (flowInfo_.flow_w + 7) / 8, (flowInfo_.flow_h + 7) / 8, 1);

  imgBarrier(s.cmd, midImg_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  imgBarrier(s.cmd, midFail_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

  // Acquire output buffer from foreign queue (SurfaceFlinger)
  uint32_t foreignQ = hasForeignQueue_ ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
  uint32_t myQ = hasForeignQueue_ ? queueFamily_ : VK_QUEUE_FAMILY_IGNORED;
  imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
             VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, foreignQ, myQ);

  // 2. UBWC fragment warp pass (into warpTmp_ if upscaling, else directly into out)
  VkFramebuffer warpFb = needUpscale_ ? warpTmp_.fb : out->fb;
  uint32_t warpW = inW_, warpH = inH_;
  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = rpRgba_;
  rbi.framebuffer = warpFb;
  rbi.renderArea = {{0, 0}, {warpW, warpH}};
  vkCmdBeginRenderPass(s.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, warpPipe_);
  vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, warpPl_, 0, 1, &s.warpSet, 0, nullptr);
  VkViewport vp{0.0f, 0.0f, float(warpW), float(warpH), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, {warpW, warpH}};
  vkCmdSetViewport(s.cmd, 0, 1, &vp);
  vkCmdSetScissor(s.cmd, 0, 1, &sc);
  WarpPush wp{int32_t(warpW), int32_t(warpH), int32_t(flowInfo_.flow_w), int32_t(flowInfo_.flow_h),
              int32_t(flowInfo_.flow_scale), int32_t(flowInfo_.hud_cw), int32_t(flowInfo_.hud_ch),
              15 /*hud+fallback+still+blendT*/, t, 0.07f, 0.10f, slow};
  vkCmdPushConstants(s.cmd, warpPl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(wp), &wp);
  vkCmdDraw(s.cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(s.cmd);

  // 3. Optional SGSR1 RGBA upscale pass (warpTmp_ -> out)
  if (needUpscale_) {
    imgBarrier(s.cmd, warpTmp_.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    rbi.framebuffer = out->fb;
    rbi.renderArea = {{0, 0}, {outW_, outH_}};
    vkCmdBeginRenderPass(s.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sgsrPipe_);
    vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPl_, 0, 1, &s.postSet, 0, nullptr);
    VkViewport ovp{0.0f, 0.0f, float(outW_), float(outH_), 0.0f, 1.0f};
    VkRect2D osc{{0, 0}, {outW_, outH_}};
    vkCmdSetViewport(s.cmd, 0, 1, &ovp);
    vkCmdSetScissor(s.cmd, 0, 1, &osc);
    const float edgeSharp = 0.8f + 0.6f * sharpness_;
    const float maxDelta = (11.0f + 6.0f * sharpness_) / 255.0f;
    SgsrPush sp{1.0f / float(inW_), 1.0f / float(inH_), float(inW_), float(inH_), edgeSharp, maxDelta, 0.0f, 0.0f};
    vkCmdPushConstants(s.cmd, postPl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sp), &sp);
    vkCmdDraw(s.cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(s.cmd);
  }

  // Release output buffer back to foreign queue (SurfaceFlinger / HWC)
  imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, myQ, foreignQ);

  if (vkEndCommandBuffer(s.cmd) != VK_SUCCESS) {
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  VkSemaphore waitSems[1]{};
  VkPipelineStageFlags waitStages[1]{VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
  uint32_t waitCount = 0;
  if (outAcquireFenceFd >= 0 && importSyncFd(s.waitSem0, outAcquireFenceFd)) {
    waitSems[waitCount++] = s.waitSem0;
  }

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = waitCount;
  si.pWaitSemaphores = waitSems;
  si.pWaitDstStageMask = waitStages;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &s.exportSem;
  if (vkQueueSubmit(queue_, 1, &si, s.fence) != VK_SUCCESS) {
    LOGE("generate vkQueueSubmit failed");
    return false;
  }
  s.submitted = true;

  int expFd = exportSyncFd(s.exportSem);
  if (outHoldFdA && expFd >= 0) *outHoldFdA = dup(expFd);
  if (outExportFd) *outExportFd = expFd;
  else if (expFd >= 0) close(expFd);
  return true;
}

bool VkEngine::presentReal(CachedAhb* b, CachedAhb* out, bool acquireB, bool keepBForNext,
                           int inFenceFdB, int outAcquireFenceFd, int* outExportFd, bool forceShaderCopy) {
  if (outExportFd) *outExportFd = -1;
  if (!ready_ || !b || !out) {
    if (inFenceFdB >= 0) close(inFenceFdB);
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }
  auto& s = slots_[nextSlot_];
  nextSlot_ = (nextSlot_ + 1) % kSlots;
  if (!waitAndResetSlot(s)) {
    if (inFenceFdB >= 0) close(inFenceFdB);
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  const bool useHwCopy = !needUpscale_ && !forceShaderCopy &&
                         b->format == VK_FORMAT_R8G8B8A8_UNORM && out->format == VK_FORMAT_R8G8B8A8_UNORM &&
                         b->w == out->w && b->h == out->h;

  if (!useHwCopy) {
    VkDescriptorImageInfo postIm{linearSampler_, b->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet pws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.postSet, 0, 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &postIm, nullptr, nullptr};
    vkUpdateDescriptorSets(dev_, 1, &pws, 0, nullptr);
  }

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(s.cmd, &bi) != VK_SUCCESS) {
    if (inFenceFdB >= 0) close(inFenceFdB);
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  uint32_t foreignQ = hasForeignQueue_ ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
  uint32_t myQ = hasForeignQueue_ ? queueFamily_ : VK_QUEUE_FAMILY_IGNORED;

  if (useHwCopy) {
    // Hardware UBWC -> UBWC 2D blitter copy (no tile binning, no fragment shader, no descriptor write).
    if (acquireB) {
      imgBarrier(s.cmd, b->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, foreignQ, myQ);
    } else {
      imgBarrier(s.cmd, b->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, foreignQ, myQ);

    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {outW_, outH_, 1};
    vkCmdCopyImage(s.cmd, b->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    if (keepBForNext) {
      imgBarrier(s.cmd, b->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, myQ, foreignQ);
  } else {
    if (acquireB) {
      imgBarrier(s.cmd, b->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, foreignQ, myQ);
    }
    imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, foreignQ, myQ);

    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = rpRgba_;
    rbi.framebuffer = out->fb;
    rbi.renderArea = {{0, 0}, {outW_, outH_}};
    vkCmdBeginRenderPass(s.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, needUpscale_ ? sgsrPipe_ : copyPipe_);
    vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPl_, 0, 1, &s.postSet, 0, nullptr);
    VkViewport vp{0.0f, 0.0f, float(outW_), float(outH_), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {outW_, outH_}};
    vkCmdSetViewport(s.cmd, 0, 1, &vp);
    vkCmdSetScissor(s.cmd, 0, 1, &sc);
    if (needUpscale_) {
      const float edgeSharp = 0.8f + 0.6f * sharpness_;
      const float maxDelta = (11.0f + 6.0f * sharpness_) / 255.0f;
      SgsrPush sp{1.0f / float(inW_), 1.0f / float(inH_), float(inW_), float(inH_), edgeSharp, maxDelta, 0.0f, 0.0f};
      vkCmdPushConstants(s.cmd, postPl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sp), &sp);
    }
    vkCmdDraw(s.cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(s.cmd);

    imgBarrier(s.cmd, out->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, myQ, foreignQ);
  }

  if (vkEndCommandBuffer(s.cmd) != VK_SUCCESS) {
    if (inFenceFdB >= 0) close(inFenceFdB);
    if (outAcquireFenceFd >= 0) close(outAcquireFenceFd);
    return false;
  }

  VkSemaphore waitSems[2]{};
  VkPipelineStageFlags waitStages[2]{};
  uint32_t waitCount = 0;
  if (inFenceFdB >= 0 && importSyncFd(s.waitSem0, inFenceFdB)) {
    waitSems[waitCount] = s.waitSem0;
    waitStages[waitCount++] = useHwCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  }
  if (outAcquireFenceFd >= 0 && importSyncFd(s.waitSem1, outAcquireFenceFd)) {
    waitSems[waitCount] = s.waitSem1;
    waitStages[waitCount++] = useHwCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  }

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = waitCount;
  si.pWaitSemaphores = waitSems;
  si.pWaitDstStageMask = waitStages;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &s.exportSem;
  if (vkQueueSubmit(queue_, 1, &si, s.fence) != VK_SUCCESS) {
    LOGE("presentReal vkQueueSubmit failed");
    return false;
  }
  s.submitted = true;

  int expFd = exportSyncFd(s.exportSem);
  if (outExportFd) *outExportFd = expFd;
  else if (expFd >= 0) close(expFd);
  return true;
}

void VkEngine::destroy() {
  if (dev_) {
    waitIdle();
    clearCache();
    destroyInternalImages();
    flow_.reset();
    for (auto& s : slots_) {
      if (s.fence) vkDestroyFence(dev_, s.fence, nullptr);
      if (s.waitSem0) vkDestroySemaphore(dev_, s.waitSem0, nullptr);
      if (s.waitSem1) vkDestroySemaphore(dev_, s.waitSem1, nullptr);
      if (s.exportSem) vkDestroySemaphore(dev_, s.exportSem, nullptr);
      s = {};
    }
    if (descPool_) vkDestroyDescriptorPool(dev_, descPool_, nullptr);
    if (midPipe_) vkDestroyPipeline(dev_, midPipe_, nullptr);
    if (warpPipe_) vkDestroyPipeline(dev_, warpPipe_, nullptr);
    if (sgsrPipe_) vkDestroyPipeline(dev_, sgsrPipe_, nullptr);
    if (copyPipe_) vkDestroyPipeline(dev_, copyPipe_, nullptr);
    if (midPl_) vkDestroyPipelineLayout(dev_, midPl_, nullptr);
    if (warpPl_) vkDestroyPipelineLayout(dev_, warpPl_, nullptr);
    if (postPl_) vkDestroyPipelineLayout(dev_, postPl_, nullptr);
    if (midDsl_) vkDestroyDescriptorSetLayout(dev_, midDsl_, nullptr);
    if (warpDsl_) vkDestroyDescriptorSetLayout(dev_, warpDsl_, nullptr);
    if (postDsl_) vkDestroyDescriptorSetLayout(dev_, postDsl_, nullptr);
    if (rpRgba_) vkDestroyRenderPass(dev_, rpRgba_, nullptr);
    if (linearSampler_) vkDestroySampler(dev_, linearSampler_, nullptr);
    if (cmdPool_) vkDestroyCommandPool(dev_, cmdPool_, nullptr);
    vkDestroyDevice(dev_, nullptr);
    dev_ = VK_NULL_HANDLE;
  }
  if (inst_) {
    vkDestroyInstance(inst_, nullptr);
    inst_ = VK_NULL_HANDLE;
  }
  ready_ = false;
}

}  // namespace xpeng_fg
