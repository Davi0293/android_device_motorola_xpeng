// SPDX-License-Identifier: Apache-2.0
// xpvk: Vulkan HAL wrapper around the Adreno 863.1 driver for the A660 (moto g200 / xpeng).
//
// The 863.1 blob reports Vulkan 1.4 on the A660 when its settings allow it, but three 1.4 requirements do not work on
// this GPU (measured 2026-12-16, see README.md):
//   storageBuffer8BitAccess  8-bit SSBO loads read the wrong byte, stores fail pipeline creation -> spv_8bit.c
//   maxBoundDescriptorSets 7  the hardware has 4 usable descriptor sets             -> virt.c (set 3..6 merged)
//   maxPushConstantsSize 256  shaders reading push constants at offset >= 128 fail  -> virt.c (hidden UBO)
// Pipeline layouts within the native limits are passed through untouched.
// Emulated extensions with draw-time pipeline variants: VK_EXT_depth_range_unrestricted (dru.c, with the vk863-zclamp
// blob patch), VK_KHR_fragment_shader_barycentric and VK_EXT_conservative_rasterization (bary.c: generated geometry
// shaders). Each costs nothing for pipelines that do not use it.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>

#define XP_NATIVE_SETS 4	/* descriptor sets the A660 path of the blob handles */
#define XP_NATIVE_PUSH 128	/* push-constant bytes the compiler accepts */
#define XP_MAX_SETS 7		/* reported maxBoundDescriptorSets (Vulkan 1.4 minimum) */
#define XP_MAX_PUSH 256		/* reported maxPushConstantsSize (Vulkan 1.4 minimum) */
#define XP_VSET (XP_NATIVE_SETS - 1)	/* the driver set that holds app sets 3..6 and the push-constant buffer */
#define XP_PUSH_SLOT XP_MAX_PUSH	/* bytes per push-constant slot (the array stride of the slot buffer) */
#define XP_PUSH_SLOTS 256	/* slots per buffer chunk: 64 KiB, maxUniformBufferRange on the A660 */

/* ---- handle map (sharded, open hashing) ---- */
typedef struct xp_map_ent { uint64_t k; void *v; struct xp_map_ent *next; } xp_map_ent;
typedef struct { pthread_mutex_t lock; xp_map_ent *b[256]; } xp_map_shard;
typedef struct { xp_map_shard s[16]; } xp_map;
void xp_map_init(xp_map *m);
void *xp_map_get(xp_map *m, uint64_t k);
void xp_map_put(xp_map *m, uint64_t k, void *v);
void *xp_map_del(xp_map *m, uint64_t k);

/* ---- real driver entry points used by the wrapper ---- */
#define XP_DEVICE_FUNCS(X) \
	X(DestroyDevice) X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(CreateComputePipelines) \
	X(DestroyPipeline) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) \
	X(DestroyPipelineLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) \
	X(FreeDescriptorSets) X(UpdateDescriptorSets) X(CreateDescriptorUpdateTemplate) X(DestroyDescriptorUpdateTemplate) \
	X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(ResetCommandBuffer) X(ResetCommandPool) \
	X(DestroyCommandPool) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdExecuteCommands) \
	X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) \
	X(BindBufferMemory) X(MapMemory) X(GetDeviceProcAddr) X(CreateQueryPool) X(DestroyQueryPool) X(CmdBeginQuery) X(CmdEndQuery)
#define XP_DEVICE_FUNCS_OPT(X) \
	X(CmdPushDescriptorSet) X(CmdPushDescriptorSetWithTemplate) X(GetDeviceBufferMemoryRequirements) \
	X(CmdBeginQueryIndexedEXT) X(CmdEndQueryIndexedEXT) X(GetDescriptorSetLayoutSupport) \
	X(CmdBeginRendering) X(CmdEndRendering) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CreateRenderPass2) X(DestroyRenderPass) \
	X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) \
	X(CmdSetRenderingAttachmentLocations) X(CmdSetRenderingInputAttachmentIndices) X(CmdSetColorWriteEnableEXT) X(CreatePipelineCache) X(DestroyPipelineCache) \
	X(CmdSetViewport) X(CmdSetViewportWithCount)

typedef struct xp_device {
	VkDevice dev;
	VkPhysicalDevice pd;
	struct xp_instance *inst;
#define X(n) PFN_vk##n n;
	XP_DEVICE_FUNCS(X) XP_DEVICE_FUNCS_OPT(X)
#undef X
	VkPhysicalDeviceMemoryProperties memprops;
	VkDeviceSize ubo_align;
	int std_ubo_layout;	/* uniformBufferStandardLayout enabled (needed by the push-constant buffer) */
	int scalar_layout;	/* scalarBlockLayout enabled by the app */
	atomic_int virt;	/* a virtual pipeline layout exists: command-buffer tracking is on */
	int local_read;	/* the app enabled dynamicRenderingLocalRead (lr.c) */
	atomic_int lr_reads;	/* a dynamic-rendering pipeline reads input attachments (lr.c converts from then on) */
	int zero_one;	/* the app enabled depthClampZeroOne (ext.c: xp_zero_one_rs) */
	int unrestricted;	/* the app enabled VK_EXT_depth_range_unrestricted (dru.c) */
	int bary;	/* the app enabled VK_KHR_fragment_shader_barycentric (bary.c) */
	int conservative;	/* the app enabled VK_EXT_conservative_rasterization (bary.c, virt.c) */
	VkPipelineCache cwe_cache;	/* for color write enable variants of pipelines created without a cache */
	atomic_int cwe;	/* a pipeline with dynamic color write enable exists (virt.c binds its variants) */
	int ext_cwe, ext_pgq;	/* the app enabled VK_EXT_color_write_enable / VK_EXT_primitives_generated_query */
	struct xp_device *dnext;	/* hal.c: list of live devices */
	pthread_mutex_t lock;
	struct xp_vdsl *vdsls;	/* merged set layouts (cached by content) */
	struct xp_chunk *free_chunks;	/* push-constant buffer chunks ready for reuse */
} xp_device;

typedef struct xp_instance {
	VkInstance inst;
	PFN_vkGetInstanceProcAddr gipa;
	PFN_vkDestroyInstance DestroyInstance;
	PFN_vkCreateDevice CreateDevice;
	PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
	PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
	PFN_vkGetPhysicalDeviceFeatures GetPhysicalDeviceFeatures;
	PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2;
	PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
	PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
	PFN_vkGetPhysicalDeviceMemoryProperties2 GetPhysicalDeviceMemoryProperties2;
	uint32_t api;
} xp_instance;

extern xp_map g_devices;	/* VkDevice -> xp_device */
extern xp_map g_cmd_dev;	/* VkCommandBuffer -> xp_device */
extern int g_log;		/* debug.vendor.xpvk.log */

xp_device *xp_dev_of(VkDevice d);
xp_device *xp_dev_of_cmd(VkCommandBuffer c);
/* hal.c: the device when exactly one exists, else NULL (the per-draw hooks' fast path) */
extern _Atomic(xp_device *) g_xp_one __attribute__((visibility("hidden")));
void xp_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

xp_instance *xp_inst_of_pd(VkPhysicalDevice pd);

/* ext.c: emulated or repaired extensions */
PFN_vkVoidFunction xp_ext_instance_proc(const char *name);
PFN_vkVoidFunction xp_ext_device_proc(const char *name);
/* VK_EXT_mutable_descriptor_type: if ci has mutable bindings, *out becomes a copy with concrete types (its bindings in
 * *tmp, to be freed by the caller) and 1 is returned */
int xp_mut_layout(const VkDescriptorSetLayoutCreateInfo *ci, VkDescriptorSetLayoutCreateInfo *out, VkDescriptorSetLayoutBinding **tmp);
/* VK_EXT/KHR_depth_clamp_zero_one: if the pipeline's rasterization state must change, fill *rs (and *dc, chained in
 * front of the app's pNext) and return 1 */
int xp_zero_one_rs(const xp_device *d, const VkGraphicsPipelineCreateInfo *ci, VkPipelineRasterizationStateCreateInfo *rs,
		   VkPipelineRasterizationDepthClipStateCreateInfoEXT *dc);

/* VK_EXT_color_write_enable: the attachment count of ci's blend state (0: nothing to do), whether the enables are
 * dynamic, and the static enables as a mask */
uint32_t xp_cwe_info(const VkGraphicsPipelineCreateInfo *ci, int *dyn, uint32_t *mask);
/* a copy of ci's blend state with the attachments outside mask not written (att: room for its attachments) */
void xp_cwe_blend(const VkPipelineColorBlendStateCreateInfo *in, uint32_t mask, VkPipelineColorBlendStateCreateInfo *out,
		  VkPipelineColorBlendAttachmentState *att);
#define XP_CWE_MAX 8	/* maxColorAttachments */

/* lr.c: VK_KHR_dynamic_rendering_local_read */
PFN_vkVoidFunction xp_lr_proc(const char *name);
void xp_lr_device_init(xp_device *d, const VkDeviceCreateInfo *ci);
void xp_lr_device_destroy(xp_device *d);
/* 1 if the SPIR-V module declares subpass-data images (input attachments) */
int xp_spv_reads_subpass(const uint32_t *code, size_t nwords);

/* dru.c: VK_EXT_depth_range_unrestricted */
typedef struct xp_dru xp_dru;
typedef struct {
	VkGraphicsPipelineCreateInfo ci; VkPipelineShaderStageCreateInfo st[8];
	VkPipelineRasterizationStateCreateInfo rs; VkPipelineRasterizationDepthClipStateCreateInfoEXT dc;
} xp_dru_ci;
/* a deep copy of ci if the pipeline can draw with a viewport depth range outside [0, 1], else NULL */
xp_dru *xp_dru_clone(const xp_device *d, const VkGraphicsPipelineCreateInfo *ci);
void xp_dru_free(xp_dru *x);
xp_dru *xp_ci_clone(const VkGraphicsPipelineCreateInfo *ci);	/* generic deep copy (needs a fragment stage) */
const VkGraphicsPipelineCreateInfo *xp_clone_ci(const xp_dru *x);
const void *xp_clone_fs_next(const xp_dru *x);	/* the fragment stage's pNext without inline module code */
int xp_dru_static(const xp_dru *x);	/* its static viewports are outside [0, 1]: always the variant */
const VkPipelineShaderStageCreateInfo *xp_dru_fs(const xp_dru *x);
/* the variant's create info in *v (fs_module: the fragment stage's rewritten module, or VK_NULL_HANDLE) */
void xp_dru_build(const xp_dru *x, VkShaderModule fs_module, xp_dru_ci *v);
/* gl_FragDepth = gl_FragCoord.z at every return of the fragment entry point: 1 changed, 0 it writes depth, <0 error */
int xpvk_add_frag_depth(const uint32_t *code, size_t nwords, const char *entry, uint32_t **out, size_t *outn);

/* bary.c: VK_KHR_fragment_shader_barycentric through a generated geometry shader */
int xp_spv_has_cap(const uint32_t *code, size_t nwords, uint32_t cap);
/* 0: *fs_out is the rewritten fragment shader and *gs_out the geometry shader to add (both malloc'd); <0: not done */
int xpvk_bary(const uint32_t *vs, size_t vsn, const char *vs_entry, const uint32_t *fs, size_t fsn, const char *fs_entry,
	      VkPrimitiveTopology topo, uint32_t **fs_out, size_t *fs_outn, uint32_t **gs_out, size_t *gs_outn);

/* VK_EXT_conservative_rasterization (overestimation) for one viewport {x, y, width, height}: 0 and the geometry shader
 * to add in *gs_out (malloc'd), <0 not done */
int xpvk_conservative(const uint32_t *vs, size_t vsn, const char *vs_entry, const uint32_t *fs, size_t fsn, const char *fs_entry,
		      const float *viewport, float extra, int prov_last, uint32_t **gs_out, size_t *gs_outn);

/* virt.c */
PFN_vkVoidFunction xp_virt_proc(const char *name);
void xp_virt_device_init(xp_device *d);
void xp_virt_device_destroy(xp_device *d);

/* spv passes */
int xpvk_lower_8bit(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_strip_hints(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
typedef struct {
	uint32_t base[XP_MAX_SETS];	/* binding offset in the merged set for app set s (s >= XP_VSET) */
	int nsets;
	int push_binding;	/* >= 0: move the push-constant block to a uniform buffer at (XP_VSET, push_binding) */
} xp_remap;
int xpvk_remap(const uint32_t *code, size_t nwords, const xp_remap *r, uint32_t **out, size_t *outn);
