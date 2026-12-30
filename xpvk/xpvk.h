// SPDX-License-Identifier: Apache-2.0
// xpvk: Vulkan HAL wrapper around the Adreno 863.1 driver for the A660 (moto g200 / xpeng).
//
// The 863.1 blob reports Vulkan 1.4 on the A660 when its settings allow it, but three 1.4 requirements do not work on
// this GPU (measured 2026-12-16, see README.md):
//   storageBuffer8BitAccess  8-bit SSBO loads read the wrong byte, stores fail pipeline creation -> spv_8bit.c
//   maxBoundDescriptorSets 7  the hardware has 4 usable descriptor sets             -> virt.c (set 3..7 merged)
//   maxPushConstantsSize 256  shaders reading push constants at offset >= 128 fail  -> virt.c (hidden UBO)
// Pipeline layouts within the native limits are passed through untouched.
// Emulated extensions with draw-time pipeline variants: VK_EXT_depth_range_unrestricted (dru.c, with the vk863-zclamp
// blob patch), VK_KHR_fragment_shader_barycentric and VK_EXT_conservative_rasterization (bary.c: generated geometry
// shaders). Each costs nothing for pipelines that do not use it.
// Driver faults repaired for every app: length() of storage buffers (hal.c), loaded attachments read in the same subpass
// (lr.c), 64-bit bitcasts (spv_int64.c). Push descriptors are bound faster than by the driver (pushd.c).
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>

#define XP_NATIVE_SETS 4	/* descriptor sets the A660 path of the blob handles */
#define XP_NATIVE_PUSH 128	/* push-constant bytes the compiler accepts */
#define XP_MAX_SETS 8		/* reported maxBoundDescriptorSets (Vulkan 1.4 wants 7, 3DMark Solar Bay 8) */
#define XP_MAX_PUSH 256		/* reported maxPushConstantsSize (Vulkan 1.4 minimum) */
#define XP_VSET (XP_NATIVE_SETS - 1)	/* the driver set that holds app sets 3..7 and the push-constant buffer */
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
	X(FreeDescriptorSets) X(UpdateDescriptorSets) X(UpdateDescriptorSetWithTemplate) X(CreateDescriptorUpdateTemplate) X(DestroyDescriptorUpdateTemplate) \
	X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(ResetCommandBuffer) X(ResetCommandPool) \
	X(DestroyCommandPool) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdExecuteCommands) \
	X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) \
	X(BindBufferMemory) X(CmdPipelineBarrier) X(CmdUpdateBuffer) X(CmdCopyBuffer) X(CmdDispatch) X(CmdDispatchIndirect) X(CreateBufferView) X(DestroyBufferView) X(MapMemory) X(GetDeviceProcAddr) X(CreateQueryPool) X(DestroyQueryPool) X(CmdBeginQuery) X(CmdEndQuery) X(CmdResetQueryPool)
#define XP_DEVICE_FUNCS_OPT(X) \
	X(CmdPushDescriptorSet) X(CmdPushDescriptorSetWithTemplate) X(GetDeviceBufferMemoryRequirements) \
	X(CmdBeginQueryIndexedEXT) X(CmdEndQueryIndexedEXT) X(GetDescriptorSetLayoutSupport) X(GetDeviceImageMemoryRequirements) \
	X(CmdBeginRendering) X(CmdEndRendering) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CreateRenderPass2) X(DestroyRenderPass) \
	X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) \
	X(CmdSetRenderingAttachmentLocations) X(CmdSetRenderingInputAttachmentIndices) X(CmdSetColorWriteEnableEXT) X(CreatePipelineCache) X(DestroyPipelineCache) X(MergePipelineCaches) X(GetPipelineCacheData) \
	X(CmdSetViewport) X(CmdSetViewportWithCount) X(CmdSetDepthTestEnable) X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawMultiEXT) X(CmdDrawMultiIndexedEXT) X(CreateRenderPass) X(CmdBeginRenderPass2) X(CmdNextSubpass) X(CmdNextSubpass2) X(CmdPipelineBarrier2) X(CmdEndRenderPass2) \
	X(CreateSampler) X(DestroySampler) X(CreateSamplerYcbcrConversion) X(DestroySamplerYcbcrConversion)

typedef struct xp_device {
	VkDevice dev;
	VkPhysicalDevice pd;
	struct xp_instance *inst;
#define X(n) PFN_vk##n n;
	XP_DEVICE_FUNCS(X) XP_DEVICE_FUNCS_OPT(X)
#undef X
	VkPhysicalDeviceMemoryProperties memprops;
	VkDeviceSize ubo_align;
	VkBuffer at64_buf; VkDeviceMemory at64_mem; uint64_t at64;	/* the locks of 64-bit atomics and their address (spv_at64.c) */
	int std_ubo_layout;	/* uniformBufferStandardLayout enabled (needed by the push-constant buffer) */
	int scalar_layout;	/* scalarBlockLayout enabled by the app */
	atomic_int virt;	/* a virtual pipeline layout exists: command-buffer tracking is on */
	atomic_int recs;	/* pipelines with a record in virt.c */
	atomic_int varcount;	/* a set layout with a variable descriptor count exists */
	atomic_int order_mod;	/* a shader module with fragment shader interlock exists */
	atomic_int mod_refs;	/* shader modules are referenced by kept create infos */
	int roaa, gpl, vattr;	/* enabled: rasterization order access, pipeline libraries, vertex attribute robustness */
	int compctl;	/* VK_EXT_image_compression_control is on */
	int ilock;	/* VK_EXT_fragment_shader_interlock is on: storage images are made uncompressed */
	int floop;	/* VK_EXT_attachment_feedback_loop_layout is on: so are images for feedback loops */
	int degamma;	/* VK_QCOM_ycbcr_degamma is on (yuv.c) */
	struct xp_cmi *cmi;	/* cmi.c: indirect copies are on */
	struct xp_as *as;	/* accel.c: ray tracing is offered */
	struct xp_heap *heap;	/* heap.c: descriptor heaps are on */
	struct xp_dbuf *dbuf;	/* dbuf.c: descriptor buffers are on */
	struct xp_pd *pds; atomic_int pushd;	/* pushd.c: push descriptor layouts exist */
	int cond;	/* a6xx.c: conditional rendering is on */
	VkBuffer cond_buf; VkDeviceMemory cond_mem; uint64_t *cond_map; atomic_int cond_most; VkQueryPool cond_q;
	PFN_vkCmdBeginRendering lCmdBeginRendering; PFN_vkCmdBeginRenderPass lCmdBeginRenderPass; PFN_vkCmdBeginRenderPass2 lCmdBeginRenderPass2; atomic_int layfb;	/* a6xx.c: layered passes; framebuffers with layers exist */
	PFN_vkCmdBeginRendering cCmdBeginRendering; PFN_vkCmdBeginRenderPass cCmdBeginRenderPass; PFN_vkCmdBeginRenderPass2 cCmdBeginRenderPass2;
	PFN_vkCmdNextSubpass cCmdNextSubpass; PFN_vkCmdNextSubpass2 cCmdNextSubpass2; PFN_vkCmdEndRendering cCmdEndRendering;
	PFN_vkCmdEndRenderPass cCmdEndRenderPass; PFN_vkCmdEndRenderPass2 cCmdEndRenderPass2;
	struct xp_keep *keep;	/* keep.c: compiled pipelines go to a file */
	int logicop;	/* the app enabled logic operations */
	int norestart;	/* primitive restart on lists goes: the app did not enable it there (virt.c, plain_restart) */
	int nolist;	/* tile.c: the app has no way to list the formats of an image */
	int local_read;	/* the app enabled dynamicRenderingLocalRead (lr.c) */
	int passes;	/* the app enabled dynamicRendering: its renderings run as render passes (lr.c) */
	int store_none;	/* the driver knows store op NONE: depth that a pass only reads is not written back (lr.c) */
	void *_Atomic lr;	/* lr.c: them */
	atomic_int lr_remap;	/* a pipeline with an attachment mapping of its own exists: only the driver's rendering knows these */
	int mdraw;	/* the app enabled VK_EXT_multi_draw */
	atomic_int draw_index;	/* with it: a shader reads DrawIndex, or one whose code was not seen may (ext.c) */
	atomic_int feedback;	/* lr.c: 1: a render pass with a subpass that reads what it writes exists, 2: past the first subpass */
	atomic_int waits;	/* lr.c's barrier in passes that read what they write waits for the first pipeline that reads (xp_settled) */
	atomic_int lr_reads;	/* a dynamic-rendering pipeline reads input attachments (lr.c converts from then on) */
	int zero_one;	/* the app enabled depthClampZeroOne (ext.c: xp_zero_one_rs) */
	int unrestricted;	/* the app enabled VK_EXT_depth_range_unrestricted (dru.c) */
	int bary;	/* the app enabled VK_KHR_fragment_shader_barycentric (bary.c) */
	int conservative;	/* the app enabled VK_EXT_conservative_rasterization (bary.c, virt.c) */
	VkPipelineCache cwe_cache; atomic_int ncached;	/* for pipelines created without a cache, their variants and libraries */
	atomic_int untiled;	/* a pipeline reads input attachments from a descriptor buffer or heap: passes that have any are drawn without tiles (dbuf.c) */
	atomic_int cwe;	/* a pipeline with dynamic color write enable exists (virt.c binds its variants) */
	atomic_int ds_dyn, ds_seen;	/* a pipeline with all 6 EDS1 depth/stencil states dynamic exists; SetDepthTestEnable was called */
	int ext_cwe, ext_pgq;	/* the app enabled VK_EXT_color_write_enable / VK_EXT_primitives_generated_query */
	struct xp_device *dnext;	/* hal.c: list of live devices */
	pthread_mutex_t lock;
	struct xp_vdsl *vdsls;	/* merged set layouts (cached by content) */
	struct xp_chunk *free_chunks[2];	/* push-constant buffers ready for reuse: small, large */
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
	PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
	PFN_vkGetPhysicalDeviceFormatProperties2 GetPhysicalDeviceFormatProperties2;
	uint32_t api, who; int hwui;	/* who: hash of the names the app gave of itself and its engine */
} xp_instance;

extern xp_map g_devices;	/* VkDevice -> xp_device */
extern xp_map g_cmd_dev;	/* VkCommandBuffer -> xp_device */
extern int g_log;		/* debug.vendor.xpvk.log */

xp_device *xp_dev_of(VkDevice d);
xp_device *xp_dev_of_cmd(VkCommandBuffer c);
/* hal.c: the device when exactly one exists, else NULL (the per-draw hooks' fast path) */
extern _Atomic(xp_device *) g_xp_one __attribute__((visibility("hidden")));
/* ... and with two devices the loader's word of each one's command buffers. key 0: none (a word is never 0) */
typedef struct { _Atomic(uintptr_t) key; xp_device *_Atomic dev; } xp_two;
extern xp_two g_xp_two[2] __attribute__((visibility("hidden")));
static inline xp_device *xp_dev_hot(VkCommandBuffer c)
{
	xp_device *d = atomic_load_explicit(&g_xp_one, memory_order_acquire); if (__builtin_expect(!!d, 1)) return d;
	uintptr_t k = *(const uintptr_t *)c;
	for (int i = 0; i < 2; i++) if (atomic_load_explicit(&g_xp_two[i].key, memory_order_acquire) == k) return atomic_load_explicit(&g_xp_two[i].dev, memory_order_relaxed);
	return NULL;
}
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

/* tile.c: images kept out of the linear layout */
typedef struct { VkImageCreateInfo ci; VkImageFormatListCreateInfo l; VkFormat f[3]; int listed; } xp_tile_own;
/* what the patches did in this app, for debug.vendor.xpvk.log=1 (count.c) */
typedef struct { atomic_uint vert, mats, reordered, frag, comp, other, small, at64, logicop, restrip, relist, relist_off, pipes, noblend, nostencil, noother, images, targets, alias, alias_fast, alias_rt, mut, mut_fast, mut_rt, devices, robust, robust_off, two, kept_kb, ord_seen, ord_done, ord_few, ord_hit, ord_was, ord_now, ord_us; } xp_counts;
extern xp_counts g_cnt;
void xp_count(atomic_uint *c, unsigned n);
void xp_count_shader(const uint32_t *w, size_t n);
void xp_count_image(const VkImageCreateInfo *app, const VkImageCreateInfo *made);
#define XP_COUNTS(d) __builtin_expect(g_log && !(d)->inst->hwui, 0)
extern int xp_tile_on;	/* 1: VK_IMAGE_CREATE_ALIAS_BIT, 2, 4: VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT without a list */
void xp_tile_device_init(xp_device *d, const VkDeviceCreateInfo *ci);
void xp_tile_made(const xp_tile_own *o, VkImage i);
void xp_tile_gone(VkImage i);
void xp_tile_view(const VkImageViewCreateInfo *ci);
const VkImageCreateInfo *xp_tile_image(const xp_device *d, const VkImageCreateInfo *ci, xp_tile_own *o);	/* what to create instead, or ci itself */
PFN_vkVoidFunction xp_tile_proc(const char *name);
int xp_srgb_only(uint32_t n, const VkFormat *f);	/* lr.c: targets that logic operations do not apply to although the driver would */
int xp_rp_srgb(VkRenderPass rp, uint32_t subpass);
/* keep.c: compiled pipelines stay on disk */
extern int xp_keep_on;
int xp_app_file(char *p, size_t n, const char *name);	/* path of a file in the app's code_cache; 0: no app */
void xp_keep_init(xp_device *d);
VkResult xp_keep_cache(xp_device *d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *out, int own);
void xp_keep_gone(xp_device *d, VkPipelineCache c);
void xp_keep_made(xp_device *d);	/* only with d->keep */
void xp_keep_end(xp_device *d);
uint64_t xp_self_id(void);	/* another one for every build of this library */

/* yuv.c: VK_QCOM_ycbcr_degamma */
PFN_vkVoidFunction xp_yuv_proc(const char *name);
void xp_yuv_view(const VkImageViewCreateInfo *ci, VkImageView v);
uint32_t xp_yuv_sampler(VkSampler s);	/* xp_yuv.mode if shaders have to do it, else 0 */
/* yuv.c: the sRGB curve on luma or chroma after samples of these bindings */
typedef struct { uint32_t set, binding, mode; } xp_yuv;
int xpvk_yuv(const uint32_t *code, size_t nwords, const xp_yuv *t, int n, uint32_t **out, size_t *outn);

/* spv_heap.c: descriptor heap accesses as arrays; embed gives the slot of an embedded sampler. 1: changed, 0: nothing to do, < 0: *why */
struct VkShaderDescriptorSetAndBindingMappingInfoEXT;
typedef uint32_t (*xp_embed)(void *ctx, const VkSamplerCreateInfo *s);
int xpvk_heap(const uint32_t *code, size_t nwords, const struct VkShaderDescriptorSetAndBindingMappingInfoEXT *mi, xp_embed embed, void *ctx, uint32_t **out, size_t *outn, int *wide, const char **why);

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
/* the state of some VkGraphicsPipelineLibraryFlagBitsEXT parts only; no fragment stage needed */
xp_dru *xp_ci_clone_parts(const VkGraphicsPipelineCreateInfo *ci, uint32_t parts);
xp_dru *xp_arena(void);	/* empty: an owner for xp_chain_one's copies */
const void *xp_chain_one(xp_dru *x, const VkBaseInStructure *s);	/* a copy of one structure of a chain, pNext NULL */
const VkGraphicsPipelineCreateInfo *xp_clone_ci(const xp_dru *x);
const void *xp_clone_fs_next(const xp_dru *x);	/* the fragment stage's pNext without inline module code */
int xp_dru_static(const xp_dru *x);	/* its static viewports go above 1: always the variant */
int xp_dru_out(const VkViewport *v);	/* a depth range that needs the variant */
int xp_rp_float_depth(VkRenderPass rp, uint32_t subpass);
int xp_rp_colors(VkRenderPass rp, uint32_t subpass);	/* how many colour attachments, -1: not known */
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
 * to add in *gs_out (malloc'd), <0 not done. change_fs: one sample per pixel; then *fs_out may be a fragment shader to use
 * instead of the app's (malloc'd, else NULL). early: depth or stencil may be 1 tested, 2 written. cull: 1 / -1: triangles that go clockwise / counterclockwise on the screen
 * are not drawn. *clip: the pipeline clips depth; still set afterwards: the shaders do it, the variant must not */
int xpvk_conservative(const uint32_t *vs, size_t vsn, const char *vs_entry, const uint32_t *fs, size_t fsn, const char *fs_entry,
		      const float *viewport, float extra, int prov_last, int change_fs, int early, int cull, int *clip, uint32_t **gs_out, size_t *gs_outn, uint32_t **fs_out, size_t *fs_outn);

/* a6xx.c: conditional rendering and primitive order, through the driver's own objects */
extern int xp_at64;	/* spv_at64.c is on: 64-bit atomics */
extern int xp_lane;	/* spv_lane.c is on: gl_SubgroupInvocationID in 32 bits */
extern int xp_small;	/* spv_small.c is on: 8 and 16-bit uniforms, push constants, stage interfaces */
extern int xp_bytes;	/* spv_8bit.c: 8-bit data by whole words where the place in the word is known */
extern int xp_matorder;	/* spv_mat.c is on */
extern int xp_plain;	/* state that changes nothing is switched off (virt.c, plain_state) */
extern int xp_a6xx_ok;	/* the driver is the build whose offsets are known */
void xp_a6xx_init(void *driver_base);
int xp_module_code(VkShaderModule m, const uint32_t **code, size_t *nw);	/* the driver's copy of a module's code */
enum { XP_ORDER_NONE = 0, XP_ORDER_FLUSH = 1 };	/* GRAS_SC_CNTL.SINGLE_PRIM_MODE: flush per overlap and overwrite */
void xp_order_pipeline(VkPipeline p, int mode);
int xp_order_of(const VkGraphicsPipelineCreateInfo *ci);
void xp_cond_device_init(xp_device *d);
void xp_cond_device_destroy(xp_device *d);
void xp_cond_begin(VkCommandBuffer c, int in_pass);	/* vkBeginCommandBuffer */
void xp_cond_forget(VkCommandBuffer c);
PFN_vkVoidFunction xp_layers_proc(xp_device *d, const char *name, PFN_vkVoidFunction next);
PFN_vkVoidFunction xp_cond_proc(xp_device *d, const char *name, PFN_vkVoidFunction next);
PFN_vkVoidFunction xp_cond_instance_proc(const char *name);

uint64_t xp_buffer_address(VkBuffer b, uint64_t off);

void xp_cond_pause(VkCommandBuffer c, int pause);

/* cmi.c: VK_KHR_copy_memory_indirect */
int xp_cmi_device_init(xp_device *d);
void xp_cmi_device_destroy(xp_device *d);
PFN_vkVoidFunction xp_cmi_instance_proc(const char *name);
PFN_vkVoidFunction xp_cmi_proc(xp_device *d, const char *name, PFN_vkVoidFunction next);

/* qgl.c: extra driver settings for tests (debug.vendor.xpvk.qgl) */
void xp_qgl_init(void *base);
int xp_import(void *base, const char *name, void *to);	/* redirects an import of a loaded library */

/* code.c, order.c: finished machine code in a better order (debug.vendor.xpvk.order) */
void xp_code_init(void);
void xp_code_save(void);

/* prof.c: GPU time per pass, dispatch and build in the log (debug.vendor.xpvk.prof) */
void xp_prof_device_init(xp_device *d, PFN_vkGetDeviceProcAddr gdpa, float period, int stats, int all);
void xp_prof_gone(VkDevice d);
PFN_vkVoidFunction xp_prof_proc(xp_device *d, const char *name, PFN_vkVoidFunction next);

void xp_compute_restore(VkCommandBuffer c);	/* the app's compute pipeline and push constants again, after work of our own */

/* accel.c, spv_rq.c: VK_KHR_acceleration_structure, VK_KHR_ray_query */
extern uint32_t xp_rt_level;	/* accel.c */
extern int g_rt;	/* they are offered (hal.c) */
int xp_as_device_init(xp_device *d, int on, PFN_vkGetDeviceProcAddr gdpa);
void xp_as_device_destroy(xp_device *d);
int xp_as_on(const xp_device *d);
int xp_as_vertex_format(VkFormat f);
void xp_as_props(VkPhysicalDeviceAccelerationStructurePropertiesKHR *p, uint32_t per_stage, uint32_t per_set);
PFN_vkVoidFunction xp_as_proc(const char *name, PFN_vkVoidFunction real);
int xpvk_ray_query(const uint32_t *code, size_t nwords, int near, uint32_t **out, size_t *outn);
extern int xp_rq_pad, xp_rq_early, xp_rq_lib;

/* dbuf.c: VK_EXT_descriptor_buffer */
int xp_dbuf_device_init(xp_device *d);
void xp_dbuf_device_destroy(xp_device *d);
uint32_t xp_dbuf_layout_bytes(VkDescriptorSetLayout l);
VkDescriptorSet xp_dbuf_embedded(xp_device *d, VkDescriptorSetLayout l, const VkDescriptorSetLayoutCreateInfo *ci);
void xp_dbuf_props(VkPhysicalDeviceDescriptorBufferPropertiesEXT *p);
PFN_vkVoidFunction xp_dbuf_proc(const char *name);
#define XP_SET_OBJ 0x1c0	/* bytes of the driver's set object */
void xp_dbuf_write(xp_device *d, VkDescriptorType type, const VkDescriptorImageInfo *ii, const VkDescriptorAddressInfoEXT *a, void *out);	/* one descriptor, 64 bytes */
void xp_dbuf_set(xp_device *d, void *obj, uint64_t addr, uint64_t bytes);	/* makes obj a set object that reads GPU memory at addr */

/* heap.c: VK_EXT_descriptor_heap */
int xp_heap_device_init(xp_device *d);
void xp_heap_device_destroy(xp_device *d);
void xp_heap_props(VkBaseOutStructure *p);
PFN_vkVoidFunction xp_heap_proc(const char *name);
#define XP_PUSH_NEAR_AT 32	/* heap devices: the first XP_PUSH_NEAR bytes of the push data are native push constants from here on */
#define XP_PUSH_NEAR 96
void xp_push_data(VkCommandBuffer c, VkPipelineLayout l, uint32_t off, uint32_t size, const void *data, int wide);	/* virt.c; wide: some shader reads more */
int xp_heap_wide(xp_device *d);
void xp_layout_own_push(VkPipelineLayout l);	/* virt.c: the shaders of l read the push slots by themselves */
void xp_module_inherit(xp_device *d, VkShaderModule from, VkShaderModule to);	/* virt.c: what is known about from is true for to */
void **xp_cb_heap(VkCommandBuffer c);	/* heap.c's state of a command buffer (freed with it) */

/* pushd.c: push descriptors */
struct xp_pd;
struct xp_pd *xp_pd_layout(xp_device *d, const VkDescriptorSetLayoutCreateInfo *ci);
VkDescriptorSetLayout xp_pd_handle(const struct xp_pd *l);
void xp_pd_device_destroy(xp_device *d);
void xp_pd_cmd_free(void *p);
void xp_pd_push(xp_device *d, VkCommandBuffer c, int bpi, VkPipelineLayout layout, struct xp_pd *l, uint32_t set, uint32_t nw, const VkWriteDescriptorSet *w);
void xp_pd_push_template(xp_device *d, VkCommandBuffer c, int bpi, VkPipelineLayout layout, struct xp_pd *l, uint32_t set, VkDescriptorUpdateTemplate tm, const void *data);
uint64_t xp_pd_address(xp_device *d, VkBuffer buf);

/* gpl.c: VK_EXT_graphics_pipeline_library */
int xp_gpl_wanted(uint32_t n, const VkGraphicsPipelineCreateInfo *ci);
VkResult xp_gpl_create(xp_device *d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out);
int xp_gpl_destroy(xp_device *d, VkPipeline p);

/* virt.c */
VkResult xp_create_pipelines(xp_device *d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out);
VkPipelineCache xp_device_cache(xp_device *d);
void xp_destroy_pipeline(xp_device *d, VkPipeline p);
void **xp_cb_cmi(VkCommandBuffer c);	/* cmi.c's state of a recording (freed at the next one) */
int xp_cb_scratch(VkCommandBuffer c, uint32_t bytes, VkBuffer *buf, uint32_t *off);	/* storage and indirect memory until the next recording */
void **xp_cb_pushd(VkCommandBuffer c);	/* pushd.c's (freed with it) */
int xp_cb_descriptors(VkCommandBuffer c, uint32_t bytes, uint8_t **map, uint64_t *addr);	/* GPU memory for descriptors until the next recording */
void **xp_cb_dbuf(VkCommandBuffer c);	/* dbuf.c's state of a command buffer (freed with it) */
void xp_layout_bytes(VkPipelineLayout l, uint32_t first, uint32_t n, uint32_t *bytes);	/* sizes of its sets */
VkDescriptorSet xp_layout_embedded(VkPipelineLayout l, uint32_t set);
/* a module kept create infos use outlives the app's vkDestroyShaderModule */
void xp_module_ref(xp_device *d, VkShaderModule m);
void xp_module_unref(xp_device *d, VkShaderModule m);
PFN_vkVoidFunction xp_virt_proc(const char *name);

/* sets.c: descriptor copies, dynamic offsets, vkCmdUpdateBuffer */
int xp_cb_scratch_map(VkCommandBuffer c, uint32_t bytes, VkBuffer *buf, uint32_t *off, uint8_t **map);
void **xp_cb_dyn(VkCommandBuffer c);
void xp_dyn_forget(void *p);
void xp_update_sets(xp_device *d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c);
void xp_bind_dynamic(xp_device *d, VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn);
PFN_vkVoidFunction xp_sets_proc(const char *name);
VkDescriptorSet *xp_a6xx_bound_sets(VkCommandBuffer c, int bp);	/* a6xx.c */
int xp_a6xx_reads_pass(VkPipeline p);	/* its shaders read input attachments; p is a whole graphics pipeline of the driver's, no library */
uint32_t xp_a6xx_pass_flags(VkCommandBuffer c);	/* of the pass being recorded */
void xp_a6xx_untile(VkCommandBuffer c);	/* draw it without tiles */
/* lr.c: need: the barrier that the pass being recorded still owes, 1 colour, 3 depth too, 0 none; reader: the bound pipeline reads input attachments */
typedef struct { uint32_t need, reader; } xp_settled;
xp_settled *xp_cb_settled(VkCommandBuffer c);
void xp_lr_bound(xp_device *d, VkCommandBuffer c, xp_settled *s, VkPipeline p);
uint32_t xp_a6xx_list(xp_device *d, VkCommandBuffer c, uint32_t n, const char *list, uint32_t stride, uint32_t inst, uint32_t first, int indexed, const int32_t *off);
extern int xp_lists;	/* ext.c */
extern int xp_flush;	/* lr.c: no more cache flushes in a pass than needed */
int xp_pass_reads(VkRenderPass rp);	/* lr.c: some subpass has input attachments */
void xp_virt_device_init(xp_device *d);
void xp_virt_device_destroy(xp_device *d);

/* spv passes */
#include "spv_caps.h"
int xpvk_vattr(const uint32_t *code, size_t nwords, uint64_t have, uint32_t **out, size_t *outn);
int xpvk_atomic64(const uint32_t *code, size_t nwords, uint64_t locks, uint32_t **out, size_t *outn);	/* spv_at64.c */
int xpvk_lower_small(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_lower_8bit(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_strip_hints(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_coord(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_lane(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_int64(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_matorder(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);	/* spv_mat.c */
typedef struct {
	uint32_t base[XP_MAX_SETS];	/* binding offset in the merged set for app set s (s >= XP_VSET) */
	int nsets;
	int push_binding;	/* >= 0: move the push-constant block to a uniform buffer at (XP_VSET, push_binding) */
} xp_remap;
int xpvk_remap(const uint32_t *code, size_t nwords, const xp_remap *r, uint32_t **out, size_t *outn);
