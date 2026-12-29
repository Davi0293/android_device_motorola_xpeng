// SPDX-License-Identifier: Apache-2.0
// xpvk: extensions the 863.1 driver exposes on the A660 but does not implement correctly, repaired in the wrapper.
//
// VK_EXT_memory_budget: the driver exposes it but never writes VkPhysicalDeviceMemoryBudgetPropertiesEXT (verified
// 2026-12-16: the struct comes back untouched). heapUsage is what this process has allocated per heap through
// vkAllocateMemory; heapBudget is that plus the memory the kernel reports as available (the A660 shares system RAM),
// capped at the heap size.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------- memory budget ---------------- */

static _Atomic uint64_t g_heap_usage[VK_MAX_MEMORY_HEAPS];
static xp_map g_mem;	/* VkDeviceMemory -> (heap << 56) | size */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static xp_map g_pgq;
static void init(void) { xp_map_init(&g_mem); xp_map_init(&g_pgq); }

/* read at most every 20 ms: it takes the kernel 4 us, and some engines ask every frame or more often */
static uint64_t mem_available(void)
{
	static _Atomic uint64_t when, last; struct timespec t; clock_gettime(CLOCK_MONOTONIC_COARSE, &t);
	uint64_t now = t.tv_sec * 1000ull + t.tv_nsec / 1000000 + 1, w = atomic_load_explicit(&when, memory_order_acquire);
	if (w && now - w < 20) return atomic_load_explicit(&last, memory_order_relaxed);
	FILE *f = fopen("/proc/meminfo", "re");
	if (!f) return 0;
	char line[128]; unsigned long long kb = 0;
	while (fgets(line, sizeof(line), f)) if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) break;
	fclose(f);
	atomic_store_explicit(&last, (uint64_t)kb * 1024, memory_order_relaxed); atomic_store_explicit(&when, now, memory_order_release);
	return (uint64_t)kb * 1024;
}

static void fill_budget(const VkPhysicalDeviceMemoryProperties *mp, VkPhysicalDeviceMemoryBudgetPropertiesEXT *b)
{
	uint64_t avail = mem_available();
	/* keep headroom for the rest of the system: the low-memory killer acts well before MemAvailable reaches 0 */
	avail = avail / 10 * 8;
	for (uint32_t h = 0; h < VK_MAX_MEMORY_HEAPS; h++) {
		if (h >= mp->memoryHeapCount) { b->heapUsage[h] = b->heapBudget[h] = 0; continue; }
		uint64_t use = atomic_load(&g_heap_usage[h]), size = mp->memoryHeaps[h].size;
		uint64_t bud = use + avail;
		if (bud > size) bud = size;
		if (bud < use) bud = use;
		b->heapUsage[h] = use; b->heapBudget[h] = bud;
	}
}

static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2 *p)
{
	xp_instance *in = xp_inst_of_pd(pd);
	/* the budget is ours alone: the driver need not work one out */
	VkBaseOutStructure *l = (VkBaseOutStructure *)p, *b = NULL;
	while (l->pNext && l->pNext->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) l = l->pNext;
	if ((b = l->pNext)) l->pNext = b->pNext;
	in->GetPhysicalDeviceMemoryProperties2(pd, p);
	if (b) { l->pNext = b; fill_budget(&p->memoryProperties, (void *)b); }
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->AllocateMemory(dev, ai, a, out);
	if (r == VK_SUCCESS && ai->memoryTypeIndex < d->memprops.memoryTypeCount) {
		pthread_once(&g_once, init);
		uint32_t h = d->memprops.memoryTypes[ai->memoryTypeIndex].heapIndex;
		atomic_fetch_add(&g_heap_usage[h], ai->allocationSize);
		xp_map_put(&g_mem, (uint64_t)(uintptr_t)*out, (void *)(uintptr_t)(((uint64_t)h << 56) | (ai->allocationSize & 0x00ffffffffffffffull)));
	}
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_FreeMemory(VkDevice dev, VkDeviceMemory m, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (m) {
		pthread_once(&g_once, init);
		uint64_t v = (uint64_t)(uintptr_t)xp_map_del(&g_mem, (uint64_t)(uintptr_t)m);
		if (v) atomic_fetch_sub(&g_heap_usage[v >> 56], v & 0x00ffffffffffffffull);
	}
	d->FreeMemory(dev, m, a);
}

/* ---------------- primitives generated query ----------------
 * The driver exposes VK_EXT_primitives_generated_query but vkCreateQueryPool(VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT)
 * returns VK_ERROR_OUT_OF_HOST_MEMORY. Such pools are created as pipeline-statistics pools counting clipping
 * invocations (one 32/64-bit value per query, the same result layout); the indexed begin/end calls with index 0
 * become plain begin/end. */
/* g_pgq: emulated VkQueryPool -> 1 */

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateQueryPool(VkDevice dev, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *out)
{
	xp_device *d = xp_dev_of(dev);
	if (ci->queryType != VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT) return d->CreateQueryPool(dev, ci, a, out);
	VkQueryPoolCreateInfo c = *ci;
	c.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
	c.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT;
	VkResult r = d->CreateQueryPool(dev, &c, a, out);
	if (r == VK_SUCCESS) { pthread_once(&g_once, init); xp_map_put(&g_pgq, (uint64_t)*out, (void *)1); }
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyQueryPool(VkDevice dev, VkQueryPool p, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (p) { pthread_once(&g_once, init); xp_map_del(&g_pgq, (uint64_t)p); }
	d->DestroyQueryPool(dev, p, a);
}

static int is_pgq(VkQueryPool p) { pthread_once(&g_once, init); return xp_map_get(&g_pgq, (uint64_t)p) != NULL; }

static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginQueryIndexedEXT(VkCommandBuffer c, VkQueryPool p, uint32_t q, VkQueryControlFlags f, uint32_t idx)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (is_pgq(p)) d->CmdBeginQuery(c, p, q, f & ~VK_QUERY_CONTROL_PRECISE_BIT);
	else d->CmdBeginQueryIndexedEXT(c, p, q, f, idx);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdEndQueryIndexedEXT(VkCommandBuffer c, VkQueryPool p, uint32_t q, uint32_t idx)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (is_pgq(p)) d->CmdEndQuery(c, p, q);
	else d->CmdEndQueryIndexedEXT(c, p, q, idx);
}

/* ---------------- mutable descriptor type ----------------
 * The driver exposes VK_EXT_mutable_descriptor_type, but a pipeline whose layout has a VK_DESCRIPTOR_TYPE_MUTABLE_EXT
 * binding fails with VK_ERROR_FRAGMENTED_POOL (-13). Its descriptor slots do not depend on the binding's declared
 * type, though: measured on the A660 (8-element arrays, any element, through writes and copies), a binding declared
 * SAMPLED_IMAGE or UNIFORM_TEXEL_BUFFER takes storage/uniform buffers, texel buffers, sampled and storage images, and
 * the shader reads whatever was written last. A binding declared STORAGE_BUFFER or STORAGE_IMAGE does not take
 * sampled images. So a mutable binding is declared SAMPLED_IMAGE, or STORAGE_BUFFER when its list holds only buffers
 * (both work for buffers; the buffer case keeps the storage-buffer limits instead of the sampled-image ones). */

static int is_bufferish(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; }

static VkDescriptorType mut_concrete(const VkMutableDescriptorTypeListEXT *l)
{
	int buffers = l && l->descriptorTypeCount > 0, comb = 0;
	for (uint32_t i = 0; l && i < l->descriptorTypeCount; i++) {
		if (!is_bufferish(l->pDescriptorTypes[i])) buffers = 0;
		if (l->pDescriptorTypes[i] == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) comb = 1;
	}
	return comb ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : buffers ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
}

static const VkMutableDescriptorTypeCreateInfoEXT *mut_info(const void *pnext)
{
	for (const VkBaseInStructure *s = pnext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT) return (const void *)s;
	return NULL;
}

int xp_mut_layout(const VkDescriptorSetLayoutCreateInfo *ci, VkDescriptorSetLayoutCreateInfo *out, VkDescriptorSetLayoutBinding **tmp)
{
	uint32_t i;
	for (i = 0; i < ci->bindingCount; i++) if (ci->pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_MUTABLE_EXT) break;
	if (i == ci->bindingCount) return 0;
	const VkMutableDescriptorTypeCreateInfoEXT *mi = mut_info(ci->pNext);
	VkDescriptorSetLayoutBinding *b = malloc(sizeof(*b) * ci->bindingCount);
	if (!b) return 0;
	memcpy(b, ci->pBindings, sizeof(*b) * ci->bindingCount);
	for (i = 0; i < ci->bindingCount; i++)
		if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_MUTABLE_EXT)
			b[i].descriptorType = mut_concrete(mi && i < mi->mutableDescriptorTypeListCount ? &mi->pMutableDescriptorTypeLists[i] : NULL);
	*out = *ci; out->pBindings = b; *tmp = b;	/* the type lists stay chained: they only apply to MUTABLE bindings */
	return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateDescriptorPool(VkDevice dev, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *out)
{
	xp_device *d = xp_dev_of(dev);
	uint32_t i;
	for (i = 0; i < ci->poolSizeCount; i++) if (ci->pPoolSizes[i].type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT) break;
	if (i == ci->poolSizeCount) return d->CreateDescriptorPool(dev, ci, a, out);
	const VkMutableDescriptorTypeCreateInfoEXT *mi = mut_info(ci->pNext);
	/* a set takes the concrete type of its layout's binding, whose list may differ from the pool's: count the
	 * descriptors for both candidates */
	VkDescriptorPoolSize *s = malloc(sizeof(*s) * (ci->poolSizeCount + 2));
	if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
	uint32_t n = 0, extra_img = 0, extra_buf = 0;
	for (i = 0; i < ci->poolSizeCount; i++) {
		if (ci->pPoolSizes[i].type != VK_DESCRIPTOR_TYPE_MUTABLE_EXT) { s[n++] = ci->pPoolSizes[i]; continue; }
		VkDescriptorType t = mut_concrete(mi && i < mi->mutableDescriptorTypeListCount ? &mi->pMutableDescriptorTypeLists[i] : NULL);
		if (t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) s[n++] = (VkDescriptorPoolSize){ t, ci->pPoolSizes[i].descriptorCount };
		extra_img += ci->pPoolSizes[i].descriptorCount; extra_buf += ci->pPoolSizes[i].descriptorCount;
	}
	if (extra_img) s[n++] = (VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, extra_img };
	if (extra_buf) s[n++] = (VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, extra_buf };
	VkDescriptorPoolCreateInfo c = *ci; c.poolSizeCount = n; c.pPoolSizes = s;
	VkResult r = d->CreateDescriptorPool(dev, &c, a, out);
	free(s);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_GetDescriptorSetLayoutSupport(VkDevice dev, const VkDescriptorSetLayoutCreateInfo *ci, VkDescriptorSetLayoutSupport *s)
{
	xp_device *d = xp_dev_of(dev);
	VkDescriptorSetLayoutCreateInfo m; VkDescriptorSetLayoutBinding *tmp = NULL;
	d->GetDescriptorSetLayoutSupport(dev, xp_mut_layout(ci, &m, &tmp) ? &m : ci, s);
	free(tmp);
}

/* ---------------- tables ---------------- */

/* ---- VK_EXT/KHR_depth_clamp_zero_one
 * The driver accepts depthClampZeroOne but still clamps to the viewport's depth range (measured: viewport [0.2, 0.4],
 * window z 0.5 stored as 0.4). With depth clamp off, the A660 clamps the fixed-function depth to [0, 1] by itself
 * (Turnip notes the same: only A7xx stops doing that), so a pipeline with depthClampEnable becomes depth clamp off
 * plus depth clipping off (VK_EXT_depth_clip_enable, which the wrapper enables with the feature; hal.c). An explicit
 * VkPipelineRasterizationDepthClipStateCreateInfoEXT from the app keeps its value. No extended_dynamic_state3 or
 * shader objects are exposed, so depth clamp is always static pipeline state. Measured on xpeng (2026-12-16):
 * window z 0.5 / 1.2 / -0.4 stored as 0.5 / 1.0 / 0.0, nothing clipped. */
int xp_zero_one_rs(const xp_device *d, const VkGraphicsPipelineCreateInfo *ci, VkPipelineRasterizationStateCreateInfo *rs,
		   VkPipelineRasterizationDepthClipStateCreateInfoEXT *dc)
{
	if (!d->zero_one || !ci->pRasterizationState || !ci->pRasterizationState->depthClampEnable) return 0;
	*rs = *ci->pRasterizationState;
	rs->depthClampEnable = VK_FALSE;
	for (const VkBaseInStructure *s = rs->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) return 1;
	*dc = (VkPipelineRasterizationDepthClipStateCreateInfoEXT){ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
		rs->pNext, 0, VK_FALSE };
	rs->pNext = dc;
	return 1;
}

/* ---- VK_EXT_color_write_enable
 * The driver takes VkPipelineColorWriteCreateInfoEXT and vkCmdSetColorWriteEnableEXT but applies neither on the A660
 * (KGSL capture: RB_MRT[0].CONTROL keeps COMPONENT_ENABLE 0xf with the attachment disabled). Static enables are folded
 * into colorWriteMask here; dynamic ones select pipeline variants made at creation (virt.c). */
uint32_t xp_cwe_info(const VkGraphicsPipelineCreateInfo *ci, int *dyn, uint32_t *mask)
{
	const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
	*dyn = 0; *mask = ~0u;
	if (!cb || !cb->attachmentCount || !cb->pAttachments || cb->attachmentCount > XP_CWE_MAX) return 0;
	if (ci->pDynamicState)
		for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++)
			*dyn |= ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT;
	const VkPipelineColorWriteCreateInfoEXT *cw = NULL;
	for (const VkBaseInStructure *s = cb->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT) cw = (const void *)s;
	if (cw && !*dyn)
		for (uint32_t i = 0; i < cw->attachmentCount && i < cb->attachmentCount; i++)
			if (!cw->pColorWriteEnables[i]) *mask &= ~(1u << i);
	return cb->attachmentCount;
}

void xp_cwe_blend(const VkPipelineColorBlendStateCreateInfo *in, uint32_t mask, VkPipelineColorBlendStateCreateInfo *out,
		  VkPipelineColorBlendAttachmentState *att)
{
	*out = *in;
	for (uint32_t i = 0; i < in->attachmentCount; i++) {
		att[i] = in->pAttachments[i];
		if (!(mask & (1u << i))) att[i].colorWriteMask = 0;
	}
	out->pAttachments = att;
}

/* VK_EXT_multi_draw. The driver gives every draw of the list its DrawIndex, and that makes the list slower than the
 * same draws one by one (bench3d multi, 8000 draws, 2026-12-24: 3.9 against 2.7 ms on the GPU, 0.81 against 0.61 ms to
 * record). While no shader of the device reads DrawIndex, single draws they are, and most of a long list is written into
 * the command buffer without the driver (xp_a6xx_list; debug.vendor.xpvk.lists, 0: all of them through the driver). */
int xp_lists;
enum { LIST = 6 };	/* shorter ones are not worth it: the first two or three draws of a list always go through the driver */
static VKAPI_ATTR void VKAPI_CALL xp_CmdDrawMultiEXT(VkCommandBuffer c, uint32_t n, const VkMultiDrawInfoEXT *i, uint32_t inst, uint32_t first, uint32_t stride)
{
	xp_device *d = xp_dev_of_cmd(c); const char *p = (const char *)i;
	if (atomic_load_explicit(&d->draw_index, memory_order_relaxed)) { d->CmdDrawMultiEXT(c, n, i, inst, first, stride); return; }
	for (uint32_t k; xp_lists && n >= LIST && (k = xp_a6xx_list(d, c, n, p, stride, inst, first, 0, NULL)); p += (size_t)k * stride) n -= k;
	for (; n; n--, p += stride) { i = (const void *)p; d->CmdDraw(c, i->vertexCount, inst, i->firstVertex, first); }
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdDrawMultiIndexedEXT(VkCommandBuffer c, uint32_t n, const VkMultiDrawIndexedInfoEXT *i, uint32_t inst, uint32_t first, uint32_t stride, const int32_t *off)
{
	xp_device *d = xp_dev_of_cmd(c); const char *p = (const char *)i;
	if (atomic_load_explicit(&d->draw_index, memory_order_relaxed)) { d->CmdDrawMultiIndexedEXT(c, n, i, inst, first, stride, off); return; }
	for (uint32_t k; xp_lists && n >= LIST && (k = xp_a6xx_list(d, c, n, p, stride, inst, first, 1, off)); p += (size_t)k * stride) n -= k;
	for (; n; n--, p += stride) { i = (const void *)p; d->CmdDrawIndexed(c, i->indexCount, inst, i->firstIndex, off ? *off : i->vertexOffset, first); }
}

PFN_vkVoidFunction xp_ext_instance_proc(const char *n)
{
	if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties2") || !strcmp(n, "vkGetPhysicalDeviceMemoryProperties2KHR"))
		return (PFN_vkVoidFunction)xp_GetPhysicalDeviceMemoryProperties2;
	return NULL;
}

PFN_vkVoidFunction xp_ext_device_proc(const char *n)
{
	if (!strcmp(n, "vkCmdDrawMultiEXT")) return (PFN_vkVoidFunction)xp_CmdDrawMultiEXT;
	if (!strcmp(n, "vkCmdDrawMultiIndexedEXT")) return (PFN_vkVoidFunction)xp_CmdDrawMultiIndexedEXT;
	if (!strcmp(n, "vkAllocateMemory")) return (PFN_vkVoidFunction)xp_AllocateMemory;
	if (!strcmp(n, "vkFreeMemory")) return (PFN_vkVoidFunction)xp_FreeMemory;
	if (!strcmp(n, "vkCreateQueryPool")) return (PFN_vkVoidFunction)xp_CreateQueryPool;
	if (!strcmp(n, "vkDestroyQueryPool")) return (PFN_vkVoidFunction)xp_DestroyQueryPool;
	if (!strcmp(n, "vkCmdBeginQueryIndexedEXT")) return (PFN_vkVoidFunction)xp_CmdBeginQueryIndexedEXT;
	if (!strcmp(n, "vkCmdEndQueryIndexedEXT")) return (PFN_vkVoidFunction)xp_CmdEndQueryIndexedEXT;
	if (!strcmp(n, "vkCreateDescriptorPool")) return (PFN_vkVoidFunction)xp_CreateDescriptorPool;
	if (!strcmp(n, "vkGetDescriptorSetLayoutSupport") || !strcmp(n, "vkGetDescriptorSetLayoutSupportKHR"))
		return (PFN_vkVoidFunction)xp_GetDescriptorSetLayoutSupport;
	return NULL;
}
