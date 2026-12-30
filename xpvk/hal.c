// SPDX-License-Identifier: Apache-2.0
// xpvk: HAL module, dispatch and physical-device reporting. Loaded as vulkan.xpvk.so (ro.hardware.vulkan=xpvk); loads
// the real driver vulkan.adreno.so from the same directory. persist.vendor.xpvk.disable=1 hands the loader the real
// driver's entry points unchanged.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include "heap.h"
#include <hardware/hwvulkan.h>
#include <cutils/properties.h>
#include <log/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

xp_map g_devices, g_cmd_dev;
static xp_map g_instances, g_pdevs;	/* VkInstance -> xp_instance, VkPhysicalDevice -> xp_instance */
static int g_rawf;	/* tests: see is_raw */
static int g_keepstore;
int g_log, g_rt, g_prof;	/* g_rt: ray tracing is offered (accel.c); g_prof: measure the app (prof.c), 1: only devices with ray tracing (an app's menus have their own), 2: any */

static void *real_so;
static hwvulkan_device_t *real_dev;
static hwvulkan_device_t xp_dev;

void xp_log(const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt);
	__android_log_vprint(ANDROID_LOG_INFO, LOG_TAG, fmt, ap);
	va_end(ap);
}

/* ---- map ---- */
static unsigned hk(uint64_t k) { k ^= k >> 29; k *= 0xbf58476d1ce4e5b9ull; k ^= k >> 32; return (unsigned)k; }
void xp_map_init(xp_map *m)
{
	memset(m, 0, sizeof(*m));
	for (int i = 0; i < 16; i++) pthread_mutex_init(&m->s[i].lock, NULL);
}
void *xp_map_get(xp_map *m, uint64_t k)
{
	unsigned h = hk(k); xp_map_shard *s = &m->s[h & 15]; void *v = NULL;
	pthread_mutex_lock(&s->lock);
	for (xp_map_ent *e = s->b[(h >> 4) & 255]; e; e = e->next) if (e->k == k) { v = e->v; break; }
	pthread_mutex_unlock(&s->lock);
	return v;
}
void xp_map_put(xp_map *m, uint64_t k, void *v)
{
	unsigned h = hk(k); xp_map_shard *s = &m->s[h & 15];
	pthread_mutex_lock(&s->lock);
	xp_map_ent **pe = &s->b[(h >> 4) & 255], *e;
	for (e = *pe; e; e = e->next) if (e->k == k) { e->v = v; break; }
	if (!e) { e = malloc(sizeof(*e)); e->k = k; e->v = v; e->next = *pe; *pe = e; }
	pthread_mutex_unlock(&s->lock);
}
void *xp_map_del(xp_map *m, uint64_t k)
{
	unsigned h = hk(k); xp_map_shard *s = &m->s[h & 15]; void *v = NULL;
	pthread_mutex_lock(&s->lock);
	for (xp_map_ent **pe = &s->b[(h >> 4) & 255]; *pe; pe = &(*pe)->next)
		if ((*pe)->k == k) { xp_map_ent *e = *pe; v = e->v; *pe = e->next; free(e); break; }
	pthread_mutex_unlock(&s->lock);
	return v;
}

/* Device lookup on every wrapped command. The Android loader stores its per-device data pointer in the first word of
 * every dispatchable object of a device (hwvulkan_dispatch_t), so a few (key -> device) entries keyed on that word
 * answer without the map's lock; the map stays the authority (misses, and a key seen with two devices turns the
 * cache off). Measured on xpeng: 2000 draws with 4500 wrapped commands, record time +1.5 ms with the map alone. */
#define XP_KC 8
typedef struct { _Atomic(uintptr_t) key; xp_device *_Atomic dev; } kc_ent;
static kc_ent g_kc_cmd[XP_KC], g_kc_dev[XP_KC];
static atomic_int g_kc_off;
static pthread_mutex_t g_kc_lock = PTHREAD_MUTEX_INITIALIZER;
/* The first two of g_kc_cmd once more, for the hot hooks to compare in line. Nearly every game has two devices: its own
 * and the one Android draws the app's menus with, in the same process. debug.vendor.xpvk.twodev=0: not used */
xp_two g_xp_two[2] __attribute__((aligned(64)));
static int g_twodev = 1;

static inline xp_device *kc_get(kc_ent *t, uintptr_t k)
{
	for (int i = 0; i < XP_KC; i++)
		if (atomic_load_explicit(&t[i].key, memory_order_acquire) == k) return atomic_load_explicit(&t[i].dev, memory_order_relaxed);
	return NULL;
}

static void kc_put(kc_ent *t, uintptr_t k, xp_device *d)
{
	pthread_mutex_lock(&g_kc_lock);
	int slot = -1;
	for (int i = 0; i < XP_KC; i++) {
		uintptr_t ki = atomic_load(&t[i].key);
		if (ki == k) {
			if (atomic_load(&t[i].dev) != d) { atomic_store(&g_kc_off, 1); for (int j = 0; j < 2; j++) atomic_store(&g_xp_two[j].key, 0); }
			slot = -2; break;
		}
		if (!ki && slot == -1) slot = i;
	}
	if (slot >= 0) { atomic_store_explicit(&t[slot].dev, d, memory_order_relaxed); atomic_store_explicit(&t[slot].key, k, memory_order_release); }
	if (t == g_kc_cmd && slot >= 0 && slot < 2 && g_twodev && !atomic_load(&g_kc_off)) {
		atomic_store_explicit(&g_xp_two[slot].dev, d, memory_order_relaxed); atomic_store_explicit(&g_xp_two[slot].key, k, memory_order_release); if (slot && g_log) xp_count(&g_cnt.two, 1);
	}
	pthread_mutex_unlock(&g_kc_lock);
}

static void kc_drop(xp_device *d)
{
	pthread_mutex_lock(&g_kc_lock);
	for (int i = 0; i < 2; i++) if (atomic_load(&g_xp_two[i].dev) == d) { atomic_store(&g_xp_two[i].key, 0); atomic_store(&g_xp_two[i].dev, NULL); }
	for (int i = 0; i < XP_KC; i++) {
		if (atomic_load(&g_kc_cmd[i].dev) == d) { atomic_store(&g_kc_cmd[i].key, 0); atomic_store(&g_kc_cmd[i].dev, NULL); }
		if (atomic_load(&g_kc_dev[i].dev) == d) { atomic_store(&g_kc_dev[i].key, 0); atomic_store(&g_kc_dev[i].dev, NULL); }
	}
	pthread_mutex_unlock(&g_kc_lock);
}

/* The device when exactly one exists: every handle then belongs to it, so the hot command hooks find
 * it with a single load. Changed under g_dl_lock before a second device's handles reach the app and before a destroyed
 * device is freed. */
_Atomic(xp_device *) g_xp_one;
static xp_device *g_dlist;
static int g_ndev;
static pthread_mutex_t g_dl_lock = PTHREAD_MUTEX_INITIALIZER;

static void dl_update(void)
{
	atomic_store_explicit(&g_xp_one, g_ndev == 1 ? g_dlist : NULL, memory_order_release);
}

xp_device *xp_dev_of(VkDevice h)
{
	xp_device *o = atomic_load_explicit(&g_xp_one, memory_order_acquire);
	if (o) return o;
	uintptr_t k = *(const uintptr_t *)h;
	if (k == HWVULKAN_DISPATCH_MAGIC) k = 0;	/* not yet set by the loader */
	xp_device *d = atomic_load_explicit(&g_kc_off, memory_order_relaxed) || !k ? NULL : kc_get(g_kc_dev, k);
	if (d) return d;
	d = xp_map_get(&g_devices, (uint64_t)(uintptr_t)h);
	if (d && k && !atomic_load(&g_kc_off)) kc_put(g_kc_dev, k, d);
	return d;
}

xp_device *xp_dev_of_cmd(VkCommandBuffer h)
{
	xp_device *o = atomic_load_explicit(&g_xp_one, memory_order_acquire);
	if (o) return o;
	uintptr_t k = *(const uintptr_t *)h;
	if (k == HWVULKAN_DISPATCH_MAGIC) k = 0;
	xp_device *d = atomic_load_explicit(&g_kc_off, memory_order_relaxed) || !k ? NULL : kc_get(g_kc_cmd, k);
	if (d) return d;
	d = xp_map_get(&g_cmd_dev, (uint64_t)(uintptr_t)h);
	if (d && k && !atomic_load(&g_kc_off)) kc_put(g_kc_cmd, k, d);
	return d;
}

/* ---- physical device reporting ---- */
static int g_restart;	/* see list_restart_asked */
static int g_logicop = 1, g_wide;	/* see xp_GetPhysicalDeviceFeatures */
static void fix_limits(VkPhysicalDeviceLimits *l)
{
	if (l->maxBoundDescriptorSets < XP_MAX_SETS) l->maxBoundDescriptorSets = XP_MAX_SETS;
	if (g_wide) { l->lineWidthRange[1] = 127.5f; l->lineWidthGranularity = 0.5f; }
	if (l->maxPushConstantsSize < XP_MAX_PUSH) l->maxPushConstantsSize = XP_MAX_PUSH;
}

static void fix_features(void *chain)
{
	for (VkBaseOutStructure *s = chain; s; s = s->pNext) {
		switch (s->sType) {
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
			VkPhysicalDeviceVulkan12Features *f = (void *)s;
			f->storageBuffer8BitAccess = VK_TRUE;	/* spv_8bit.c */
			f->uniformAndStorageBuffer8BitAccess = f->storagePushConstant8 = xp_small;	/* spv_small.c */
			if (xp_at64) f->shaderBufferInt64Atomics = f->shaderSharedInt64Atomics = VK_TRUE;	/* spv_at64.c */
			f->shaderInt8 = VK_TRUE;
			break;
		}
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: if (xp_small) {
			VkPhysicalDeviceVulkan11Features *f = (void *)s; f->uniformAndStorageBuffer16BitAccess = f->storagePushConstant16 = f->storageInputOutput16 = VK_TRUE;
			} break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES: if (xp_at64) {
			VkPhysicalDeviceShaderAtomicInt64Features *f = (void *)s; f->shaderBufferInt64Atomics = f->shaderSharedInt64Atomics = VK_TRUE;
			} break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: if (xp_small) {
			VkPhysicalDevice16BitStorageFeatures *f = (void *)s; f->uniformAndStorageBuffer16BitAccess = f->storagePushConstant16 = f->storageInputOutput16 = VK_TRUE;
			} break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
			VkPhysicalDevice8BitStorageFeatures *f = (void *)s;
			f->storageBuffer8BitAccess = VK_TRUE;
			f->uniformAndStorageBuffer8BitAccess = f->storagePushConstant8 = xp_small;
			break;
		}
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES:
			((VkPhysicalDeviceShaderFloat16Int8Features *)s)->shaderInt8 = VK_TRUE;
			break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVES_GENERATED_QUERY_FEATURES_EXT: {
			/* ext.c counts clipping invocations, which stop with rasterizer discard (measured: 0 for 4) */
			VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT *f = (void *)s;
			f->primitivesGeneratedQueryWithRasterizerDiscard = VK_FALSE;
			f->primitivesGeneratedQueryWithNonZeroStreams = VK_FALSE;
			break;
		}
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT: {	/* dbuf.c */
			VkPhysicalDeviceDescriptorBufferFeaturesEXT *f = (void *)s;
			f->descriptorBufferCaptureReplay = VK_FALSE; f->descriptorBufferImageLayoutIgnored = VK_FALSE; f->descriptorBufferPushDescriptors = f->descriptorBuffer;
			break;
		}
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COPY_MEMORY_INDIRECT_FEATURES_KHR:	/* cmi.c */
			((VkPhysicalDeviceCopyMemoryIndirectFeaturesKHR *)s)->indirectMemoryToImageCopy = VK_FALSE;
			break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT:
			((VkPhysicalDeviceConditionalRenderingFeaturesEXT *)s)->inheritedConditionalRendering = VK_FALSE;	/* a6xx.c */
			break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR: if (g_rt) {	/* accel.c */
			VkPhysicalDeviceAccelerationStructureFeaturesKHR *f = (void *)s; f->accelerationStructure = f->descriptorBindingAccelerationStructureUpdateAfterBind = VK_TRUE;
			f->accelerationStructureCaptureReplay = f->accelerationStructureIndirectBuild = f->accelerationStructureHostCommands = VK_FALSE;
			} break;
		case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR: if (g_rt) ((VkPhysicalDeviceRayQueryFeaturesKHR *)s)->rayQuery = VK_TRUE; break;
		default: break;
		}
	}
}

xp_instance *xp_inst_of_pd(VkPhysicalDevice pd) { return xp_map_get(&g_pdevs, (uint64_t)(uintptr_t)pd); }
#define inst_of_pd xp_inst_of_pd

static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
	xp_instance *in = inst_of_pd(pd);
	in->GetPhysicalDeviceProperties(pd, p);
	fix_limits(&p->limits);
}

/* VK_KHR_shader_subgroup_rotate: the driver exposes the extension and both features and compiles
 * OpGroupNonUniformRotateKHR (plain and clustered) correctly, but leaves the ROTATE bits out of the supported
 * subgroup operations (measured 2026-12-16: 0xbf). */
#define XP_ROTATE_OPS (VK_SUBGROUP_FEATURE_ROTATE_BIT_KHR | VK_SUBGROUP_FEATURE_ROTATE_CLUSTERED_BIT_KHR)
static void fix_props(const VkPhysicalDeviceLimits *l, void *chain)
{
	for (VkBaseOutStructure *s = chain; s; s = s->pNext) {
		if (g_rt && s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR) xp_as_props((void *)s, l->maxPerStageDescriptorSampledImages, l->maxDescriptorSetSampledImages);
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES)
			((VkPhysicalDeviceSubgroupProperties *)s)->supportedOperations |= XP_ROTATE_OPS;
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES)
			((VkPhysicalDeviceVulkan11Properties *)s)->subgroupSupportedOperations |= XP_ROTATE_OPS;
		/* barycentrics come from a geometry shader (bary.c), whose strip vertex order follows the provoking vertex */
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_PROPERTIES_KHR)
			((VkPhysicalDeviceFragmentShaderBarycentricPropertiesKHR *)s)->triStripVertexOrderIndependentOfProvokingVertex = VK_FALSE;
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT) xp_dbuf_props((void *)s);
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT) xp_heap_props(s);
		/* linking compiles (gpl.c): engines that look at these keep complete pipelines, which are as fast here */
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT) {
			VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT *g = (void *)s;
			g->graphicsPipelineLibraryFastLinking = VK_FALSE; g->graphicsPipelineLibraryIndependentInterpolationDecoration = VK_FALSE;
		}
		/* what the geometry shader of bary.c does: triangles only, overestimation, any extra size */
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONSERVATIVE_RASTERIZATION_PROPERTIES_EXT) {
			VkPhysicalDeviceConservativeRasterizationPropertiesEXT *c = (void *)s;
			c->primitiveOverestimationSize = 0.5f; c->maxExtraPrimitiveOverestimationSize = 0.75f;
			c->extraPrimitiveOverestimationSizeGranularity = 0.0f; c->primitiveUnderestimation = VK_FALSE;
			c->conservativePointAndLineRasterization = VK_FALSE; c->degenerateTrianglesRasterized = VK_FALSE;
			c->degenerateLinesRasterized = VK_FALSE; c->fullyCoveredFragmentShaderInputVariable = VK_FALSE;
			c->conservativeRasterizationPostDepthCoverage = VK_FALSE;
		}
	}
}

static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
	xp_instance *in = inst_of_pd(pd);
	in->GetPhysicalDeviceProperties2(pd, p);
	fix_limits(&p->properties.limits);
	fix_props(&p->properties.limits, p->pNext);
}

/* shaderInt64: the driver reports it unsupported and refuses it at device creation, but the A660 compiler handles
 * 64-bit integer code correctly: add/mul/div/mod, shifts, signed ops, compares, conversions, min/max, u64vec2, 64-bit
 * push constants, compute and fragment stages (vkexttest shader_int64, 768 ops + 4096 pixels against the CPU,
 * 2026-12-16). It is reported here and taken out of the device request. 64-bit atomics stay off: the compiler
 * accepts them but emits nothing (the buffer is never written). */
/* logicOp: reported as missing, yet the driver programs it as Turnip does (RB_MRT_CONTROL.ROP_ENABLE and ROP_CODE, BLEND_READS_DEST for the operations that need it, none on float
 * targets). Only sRGB targets need a hand (virt.c, plain_srgb). debug.vendor.xpvk.logicop=0: as the driver says.
 * wideLines: the width gets into GRAS_SU_CNTL.LINEHALFWIDTH (0.5 steps, up to 127.5), but Turnip does not offer it on the A6xx, and nobody has looked at the lines yet:
 * only with debug.vendor.xpvk.widelines=1. */
static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures *f)
{
	xp_instance *in = inst_of_pd(pd);
	in->GetPhysicalDeviceFeatures(pd, f);
	f->shaderInt64 = VK_TRUE; f->logicOp |= g_logicop; f->wideLines |= g_wide;
}

static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f)
{
	xp_instance *in = inst_of_pd(pd);
	in->GetPhysicalDeviceFeatures2(pd, f);
	f->features.shaderInt64 = VK_TRUE; f->features.logicOp |= g_logicop; f->features.wideLines |= g_wide;
	fix_features(f->pNext);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_EnumeratePhysicalDevices(VkInstance inst, uint32_t *n, VkPhysicalDevice *pds)
{
	xp_instance *in = xp_map_get(&g_instances, (uint64_t)(uintptr_t)inst);
	PFN_vkEnumeratePhysicalDevices f = (PFN_vkEnumeratePhysicalDevices)in->gipa(inst, "vkEnumeratePhysicalDevices");
	VkResult r = f(inst, n, pds);
	if (pds && (r == VK_SUCCESS || r == VK_INCOMPLETE))
		for (uint32_t i = 0; i < *n; i++) xp_map_put(&g_pdevs, (uint64_t)(uintptr_t)pds[i], in);
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_EnumeratePhysicalDeviceGroups(VkInstance inst, uint32_t *n, VkPhysicalDeviceGroupProperties *g)
{
	xp_instance *in = xp_map_get(&g_instances, (uint64_t)(uintptr_t)inst);
	PFN_vkEnumeratePhysicalDeviceGroups f = (PFN_vkEnumeratePhysicalDeviceGroups)in->gipa(inst, "vkEnumeratePhysicalDeviceGroups");
	VkResult r = f(inst, n, g);
	if (g && (r == VK_SUCCESS || r == VK_INCOMPLETE))
		for (uint32_t i = 0; i < *n; i++)
			for (uint32_t j = 0; j < g[i].physicalDeviceCount; j++) xp_map_put(&g_pdevs, (uint64_t)(uintptr_t)g[i].physicalDevices[j], in);
	return r;
}

/* The driver lists the DRM format modifier QCOM 3 but reports images made with it as QCOM 4 (measured 2026-12-24), which
 * an importer cannot use: it is taken out of the lists. */
#define BAD_MODIFIER 0x0500000000000003ull
static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice pd, VkFormat f, VkFormatProperties2 *p)
{
	xp_instance *in = inst_of_pd(pd);
	in->GetPhysicalDeviceFormatProperties2(pd, f, p);
	if (g_rt && xp_as_vertex_format(f)) {
		p->formatProperties.bufferFeatures |= VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR;
		for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) ((VkFormatProperties3 *)s)->bufferFeatures |= VK_FORMAT_FEATURE_2_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR;
	}
#define CUT(T, S) case S: { \
		T *l = (void *)s; T one = { S }; __typeof__(*l->pDrmFormatModifierProperties) e[32]; VkFormatProperties2 q = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &one }; \
		uint32_t cap = l->pDrmFormatModifierProperties ? l->drmFormatModifierCount : 0, k = 0; \
		if (!l->drmFormatModifierCount) break; \
		one.drmFormatModifierCount = 32; one.pDrmFormatModifierProperties = e; \
		in->GetPhysicalDeviceFormatProperties2(pd, f, &q); \
		for (uint32_t i = 0; i < one.drmFormatModifierCount; i++) if (e[i].drmFormatModifier != BAD_MODIFIER) { if (k < cap) l->pDrmFormatModifierProperties[k] = e[i]; k++; } \
		l->drmFormatModifierCount = cap && k > cap ? cap : k; \
		break; }
	for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext) switch ((int)s->sType) {
	CUT(VkDrmFormatModifierPropertiesListEXT, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT)
	CUT(VkDrmFormatModifierPropertiesList2EXT, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT)
	}
#undef CUT
}

static VKAPI_ATTR void VKAPI_CALL xp_GetPhysicalDeviceFormatProperties(VkPhysicalDevice pd, VkFormat f, VkFormatProperties *p)
{
	inst_of_pd(pd)->GetPhysicalDeviceFormatProperties(pd, f, p);
	if (g_rt && xp_as_vertex_format(f)) p->bufferFeatures |= VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR;
}

/* what a6xx.c supplies is hidden on a driver build it does not know; ray tracing is added */
static const VkExtensionProperties g_rt_ext[] = { { VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_SPEC_VERSION }, { VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_RAY_QUERY_SPEC_VERSION }, { VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_SPEC_VERSION } };
#define NRT 3
static const VkExtensionProperties g_at64_ext = { VK_KHR_SHADER_ATOMIC_INT64_EXTENSION_NAME, VK_KHR_SHADER_ATOMIC_INT64_SPEC_VERSION };	/* spv_at64.c */
static int rt_ext(const char *n) { for (int i = 0; i < NRT; i++) if (!strcmp(n, g_rt_ext[i].extensionName)) return 1; return 0; }
static VKAPI_ATTR VkResult VKAPI_CALL xp_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer, uint32_t *n, VkExtensionProperties *p)
{
	xp_instance *in = inst_of_pd(pd);
	if ((xp_a6xx_ok && !g_rt && !xp_at64) || layer) return in->EnumerateDeviceExtensionProperties(pd, layer, n, p);
	uint32_t have = 0, k = 0;
	VkResult r = in->EnumerateDeviceExtensionProperties(pd, NULL, &have, NULL);
	VkExtensionProperties *all = r == VK_SUCCESS ? malloc((have + NRT + 2) * sizeof(*all)) : NULL;
	if (!all) return r ? r : VK_ERROR_OUT_OF_HOST_MEMORY;
	r = in->EnumerateDeviceExtensionProperties(pd, NULL, &have, all);
	if (g_rt && r == VK_SUCCESS) { uint32_t m = 0; for (uint32_t i = 0; i < have; i++) if (!rt_ext(all[i].extensionName)) all[m++] = all[i]; for (int i = 0; i < NRT; i++) all[m++] = g_rt_ext[i]; have = m; }
	if (xp_at64 && r == VK_SUCCESS) { int own = 0; for (uint32_t i = 0; i < have; i++) own |= !strcmp(all[i].extensionName, g_at64_ext.extensionName); if (!own) all[have++] = g_at64_ext; }
	for (uint32_t i = 0; r == VK_SUCCESS && i < have; i++) {
		if (!xp_a6xx_ok && (!strcmp(all[i].extensionName, VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) || !strcmp(all[i].extensionName, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME) || !strcmp(all[i].extensionName, VK_KHR_COPY_MEMORY_INDIRECT_EXTENSION_NAME) || !strcmp(all[i].extensionName, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME) || !strcmp(all[i].extensionName, VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME))) continue;
		if (p && k == *n) { r = VK_INCOMPLETE; break; }
		if (p) p[k] = all[i];
		k++;
	}
	free(all);
	if (r >= 0) *n = k;
	return r;
}

/* ---- device ---- */
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xp_GetDeviceProcAddr(VkDevice dev, const char *name);

static int robust_asked(const VkDeviceCreateInfo *ci)
{
	const VkPhysicalDeviceFeatures *f = ci->pEnabledFeatures; for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) f = &((const VkPhysicalDeviceFeatures2 *)s)->features;
	return f && f->robustBufferAccess;
}

/* primitive restart on lists of points, lines and triangles needs a feature (VK_EXT_primitive_topology_list_restart); without it the bit must be off. 863.1 obeys it all the
 * same, and once about half the draws of a pass have it (and enough indices), the pass is drawn without tiles. With debug.vendor.xpvk.restart=1 the bit goes in apps that did not
 * enable the feature. Off by default: whether tiles are faster there has not been measured. xpvk's log counts such pipelines either way (count.c). */
static int list_restart_asked(const VkDeviceCreateInfo *ci)
{
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT) {
		const VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT *f = (const void *)s; return f->primitiveTopologyListRestart || f->primitiveTopologyPatchListRestart;
	}
	return 0;
}

/* robustBufferAccess that nobody asked for: many engines pass vkGetPhysicalDeviceFeatures' answer on to vkCreateDevice as it is. The compiler then checks every
 * index into a uniform array (sel.b32 on each value read from the constant file) and does not combine the reads, which makes a vertex shader with bones 11 to 26%
 * longer and one with a light loop 39%. Without the feature nothing can be read outside the app's memory either: uniform values come from the constant file or
 * through a descriptor, and the GPU checks the size in every descriptor by itself. So it is on only if the app picked its features, or asks for more of the kind
 * (VK_EXT_robustness2, pipeline robustness). debug.vendor.xpvk.norobust=0: always as the app says */
static int g_norobust = 1;
static int robust_by_copy(const xp_instance *in, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci)
{
	VkPhysicalDeviceFeatures has; const VkPhysicalDeviceFeatures *f = ci->pEnabledFeatures; if (!g_norobust) return 0;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) f = &((const VkPhysicalDeviceFeatures2 *)s)->features;
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT && ((const VkPhysicalDeviceRobustness2FeaturesEXT *)s)->robustBufferAccess2) return 0;
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES && ((const VkPhysicalDevicePipelineRobustnessFeatures *)s)->pipelineRobustness) return 0;
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES && ((const VkPhysicalDeviceVulkan14Features *)s)->pipelineRobustness) return 0;
	}
	if (!f || !f->robustBufferAccess) return 0;
	in->GetPhysicalDeviceFeatures(pd, &has);
	const VkBool32 *a = (const VkBool32 *)f, *b = (const VkBool32 *)&has;
	for (size_t i = 0; i < sizeof has / sizeof *b; i++) if (b[i] && !a[i]) return 0;
	return 1;
}

/* The locks of 64-bit atomics (spv_at64.c): words the shaders reach by address */
static int at64_locks(xp_device *d)
{
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, XP_AT64_LOCKS * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }; VkMemoryRequirements mr; void *p;
	if (d->CreateBuffer(d->dev, &bi, NULL, &d->at64_buf)) return -1;
	d->GetBufferMemoryRequirements(d->dev, d->at64_buf, &mr); uint32_t t = 0, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	while (t < d->memprops.memoryTypeCount && !((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want)) t++;
	VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT }; VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, mr.size, t };
	if (t == d->memprops.memoryTypeCount || d->AllocateMemory(d->dev, &ma, NULL, &d->at64_mem) || d->BindBufferMemory(d->dev, d->at64_buf, d->at64_mem, 0) || d->MapMemory(d->dev, d->at64_mem, 0, VK_WHOLE_SIZE, 0, &p)) return -1;
	memset(p, 0, XP_AT64_LOCKS * 4); return (d->at64 = xp_pd_address(d, d->at64_buf)) ? 0 : -1;
}

static VkResult create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out, int rt)
{
	xp_instance *in = inst_of_pd(pd);
	/* What the wrapper needs from the driver: shaderInt8 for the 8-bit lowering, uniformBufferStandardLayout for the
	 * push-constant buffer (std430 offsets). Both are supported natively; add them to the app's chain. */
	VkDeviceCreateInfo c = *ci;
	VkPhysicalDeviceVulkan12Features own12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
	int at64 = 0, logicop = 0, norobust = robust_by_copy(in, pd, ci); if (norobust && g_log) xp_log("robustBufferAccess is off: the app switched on everything there is");
	int have12 = 0, have16 = 0, scalar = 0, std_ubo = 0, zero_one = 0, vattr = 0, dbuf = 0, heap = 0;
	VkPhysicalDeviceDepthClipEnableFeaturesEXT *clip_f = NULL;
	/* the app's structs are switched on for the driver call and restored afterwards */
	VkBool32 *restore[48]; VkBool32 saved[48]; int nrestore = 0;
	/* VK_EXT_depth_range_unrestricted is served with depth clamp and clipping control (dru.c) */
	int unrestricted = 0;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) unrestricted |= !strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
	/* VK_KHR_fragment_shader_barycentric is served with a geometry shader (bary.c) */
	int bary = 0;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
		bary |= !strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME) || !strcmp(ci->ppEnabledExtensionNames[i], VK_NV_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
	/* VK_EXT_conservative_rasterization: geometry shader variants, fragments outside demoted to helpers */
	int conservative = 0;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) conservative |= !strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME);
#define SET_TO(field, x) do { restore[nrestore] = &(field); saved[nrestore++] = (field); (field) = (x); } while (0)
#define SET_ON(field) SET_TO(field, VK_TRUE)
	for (VkBaseOutStructure *s = (void *)ci->pNext; s && nrestore < 32; s = s->pNext) {	/* spv_small.c supplies these, the driver refuses them */
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) { VkPhysicalDeviceVulkan11Features *f = (void *)s; SET_TO(f->uniformAndStorageBuffer16BitAccess, VK_FALSE); SET_TO(f->storagePushConstant16, VK_FALSE); SET_TO(f->storageInputOutput16, VK_FALSE); }
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES) { VkPhysicalDevice16BitStorageFeatures *f = (void *)s; SET_TO(f->uniformAndStorageBuffer16BitAccess, VK_FALSE); SET_TO(f->storagePushConstant16, VK_FALSE); SET_TO(f->storageInputOutput16, VK_FALSE); }
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) { VkPhysicalDeviceVulkan12Features *f = (void *)s; SET_TO(f->uniformAndStorageBuffer8BitAccess, VK_FALSE); SET_TO(f->storagePushConstant8, VK_FALSE);
			if (xp_at64) { at64 |= f->shaderBufferInt64Atomics; SET_TO(f->shaderBufferInt64Atomics, VK_FALSE); SET_TO(f->shaderSharedInt64Atomics, VK_FALSE); } }
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES && xp_at64) { VkPhysicalDeviceShaderAtomicInt64Features *f = (void *)s; at64 |= f->shaderBufferInt64Atomics; SET_TO(f->shaderBufferInt64Atomics, VK_FALSE); SET_TO(f->shaderSharedInt64Atomics, VK_FALSE); }
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES) { VkPhysicalDevice8BitStorageFeatures *f = (void *)s; SET_TO(f->uniformAndStorageBuffer8BitAccess, VK_FALSE); SET_TO(f->storagePushConstant8, VK_FALSE); }
	}
	int few = nrestore;	/* the limits below count from here */
	for (VkBaseOutStructure *s = (void *)ci->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
			VkPhysicalDeviceVulkan12Features *f = (void *)s;
			have12 = 1; SET_ON(f->shaderInt8); SET_ON(f->uniformBufferStandardLayout); if (rt) SET_ON(f->shaderFloat16);	/* rt: the box test in half precision (as/rq.glsl) */
			scalar = f->scalarBlockLayout; std_ubo = 1;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES && nrestore < few + 4) {
			SET_ON(((VkPhysicalDeviceShaderFloat16Int8Features *)s)->shaderInt8); if (rt) SET_ON(((VkPhysicalDeviceShaderFloat16Int8Features *)s)->shaderFloat16);
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES && nrestore < few + 4) {
			SET_ON(((VkPhysicalDeviceUniformBufferStandardLayoutFeatures *)s)->uniformBufferStandardLayout); std_ubo = 1;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES && !have16) {
			SET_ON(((VkPhysicalDeviceVulkan11Features *)s)->storageBuffer16BitAccess); have16 = 1;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_FEATURES_EXT && nrestore < few + 15) {
			/* libvulkan reports it by itself once the driver has VK_EXT_image_compression_control, and hands it on:
			 * the driver refuses the device (ANGLE asks for it) */
			VkBool32 *f = &((VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT *)s)->imageCompressionControlSwapchain;
			restore[nrestore] = f; saved[nrestore++] = *f; *f = VK_FALSE;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES && !have16) {
			SET_ON(((VkPhysicalDevice16BitStorageFeatures *)s)->storageBuffer16BitAccess); have16 = 1;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES) {
			scalar = ((VkPhysicalDeviceScalarBlockLayoutFeatures *)s)->scalarBlockLayout;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLAMP_ZERO_ONE_FEATURES_KHR) {
			zero_one = ((VkPhysicalDeviceDepthClampZeroOneFeaturesKHR *)s)->depthClampZeroOne;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_ROBUSTNESS_FEATURES_EXT) {
			vattr = ((VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT *)s)->vertexAttributeRobustness;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT) {
			dbuf = ((VkPhysicalDeviceDescriptorBufferFeaturesEXT *)s)->descriptorBuffer;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT) {
			heap = ((VkPhysicalDeviceDescriptorHeapFeaturesEXT *)s)->descriptorHeap;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT) {
			clip_f = (VkPhysicalDeviceDepthClipEnableFeaturesEXT *)s;
		} else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 && nrestore < few + 9) {
			/* VK_EXT_primitives_generated_query is served by pipeline-statistics queries (ext.c) */
			VkPhysicalDeviceFeatures *pf = &((VkPhysicalDeviceFeatures2 *)s)->features;
			SET_ON(pf->pipelineStatisticsQuery);
			if (unrestricted) SET_ON(pf->depthClamp);
			if (rt) SET_ON(pf->shaderInt16);
			if (bary || conservative) SET_ON(pf->geometryShader);
			SET_TO(pf->shaderInt64, VK_FALSE); if (g_logicop) { logicop = pf->logicOp; SET_TO(pf->logicOp, VK_FALSE); } if (g_wide) SET_TO(pf->wideLines, VK_FALSE);
			if (norobust) { restore[nrestore] = &pf->robustBufferAccess; saved[nrestore++] = VK_TRUE; pf->robustBufferAccess = VK_FALSE; }
		}
	}
#undef SET_ON
#undef SET_TO
	VkPhysicalDeviceFeatures core;
	int have_f2 = 0;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) have_f2 |= s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	if (ci->pEnabledFeatures) { core = *ci->pEnabledFeatures; if (!(g_rawf & 4)) { core.pipelineStatisticsQuery = VK_TRUE; core.shaderInt64 = VK_FALSE; } if (g_logicop) { logicop = core.logicOp; core.logicOp = VK_FALSE; } if (g_wide) core.wideLines = VK_FALSE; c.pEnabledFeatures = &core; }
	else if (!have_f2) { memset(&core, 0, sizeof(core)); core.pipelineStatisticsQuery = VK_TRUE; c.pEnabledFeatures = &core; }
	if (norobust && c.pEnabledFeatures) core.robustBufferAccess = VK_FALSE;
	if (unrestricted && c.pEnabledFeatures) core.depthClamp = VK_TRUE;
	if (rt && c.pEnabledFeatures) core.shaderInt16 = VK_TRUE;
	if ((bary || conservative) && c.pEnabledFeatures) core.geometryShader = VK_TRUE;
	/* A Vulkan12Features struct may not be chained with the per-extension structs it covers. */
	int has_ext_struct = 0;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES ||
		    s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES ||
		    s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES ||
		    s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES ||
		    s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES ||
		    s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES ||
		    s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES)
			has_ext_struct = 1;
	VkPhysicalDeviceShaderFloat16Int8Features own_i8 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES };
	VkPhysicalDeviceUniformBufferStandardLayoutFeatures own_ubo = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES };
	if (g_rawf & 2) ;
	else if (!have12 && in->api >= VK_API_VERSION_1_2 && !has_ext_struct) {
		own12.shaderInt8 = VK_TRUE; own12.shaderFloat16 = rt; own12.uniformBufferStandardLayout = VK_TRUE;
		own12.pNext = (void *)c.pNext; c.pNext = &own12; std_ubo = 1;
	} else if (!have12) {
		int has_i8 = 0, has_ubo = 0;
		for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
			has_i8 |= s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
			has_ubo |= s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES;
		}
		if (!has_i8) { own_i8.shaderInt8 = VK_TRUE; own_i8.shaderFloat16 = rt; own_i8.pNext = (void *)c.pNext; c.pNext = &own_i8; }
		if (!has_ubo) { own_ubo.uniformBufferStandardLayout = VK_TRUE; own_ubo.pNext = (void *)c.pNext; c.pNext = &own_ubo; std_ubo = 1; }
	}
	/* The driver compiles length() of a storage buffer's array for descriptors that count 2-byte elements, but writes
	 * such descriptors only for devices with storageBuffer16BitAccess: half the length for all other apps (probe len,
	 * 2026-12-24, with any configuration). So it is always on. */
	VkPhysicalDevice16BitStorageFeatures own16 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, NULL, VK_TRUE };
	if (!have16 && !(g_rawf & 1)) { own16.pNext = (void *)c.pNext; c.pNext = &own16; }
	/* depthClampZeroOne is served with depth clipping control (ext.c: xp_zero_one_rs): add VK_EXT_depth_clip_enable */
	const char **exts = NULL;
	VkPhysicalDeviceDepthClipEnableFeaturesEXT own_clip = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, NULL, VK_TRUE };
	VkBool32 clip_saved = VK_FALSE;
	if (zero_one || unrestricted) {
		int have = 0;
		for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) have |= !strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
		if (!have && (exts = malloc((ci->enabledExtensionCount + 1) * sizeof(*exts)))) {
			memcpy(exts, ci->ppEnabledExtensionNames, ci->enabledExtensionCount * sizeof(*exts));
			exts[ci->enabledExtensionCount] = VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME;
			c.ppEnabledExtensionNames = exts; c.enabledExtensionCount = ci->enabledExtensionCount + 1;
		}
		if (clip_f) { clip_saved = clip_f->depthClipEnable; clip_f->depthClipEnable = VK_TRUE; }
		else { own_clip.pNext = (void *)c.pNext; c.pNext = &own_clip; }
	}
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR own_pep = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, NULL, VK_TRUE }; int pep = 0;
	if (g_prof) {
		const char **e = malloc((c.enabledExtensionCount + 1) * sizeof(*e)); int have = !e;
		for (uint32_t i = 0; i < c.enabledExtensionCount; i++) have |= !strcmp(c.ppEnabledExtensionNames[i], VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
		if (have) free(e);
		else {
			memcpy(e, c.ppEnabledExtensionNames, c.enabledExtensionCount * sizeof(*e)); e[c.enabledExtensionCount++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
			c.ppEnabledExtensionNames = e; free(exts); exts = e; own_pep.pNext = (void *)c.pNext; c.pNext = &own_pep; pep = 1;
		}
	}
	VkResult r = in->CreateDevice(pd, &c, a, out);
	for (int i = nrestore - 1; i >= 0; i--) *restore[i] = saved[i];
	if (clip_f) clip_f->depthClipEnable = clip_saved;
	free(exts);
	if (r != VK_SUCCESS) {
		if (g_log) xp_log("vkCreateDevice with added features = %d, retrying as given", r);
		r = in->CreateDevice(pd, ci, a, out);
		std_ubo = 0; zero_one = 0; unrestricted = 0; pep = 0;
		if (r != VK_SUCCESS) return r;
	}
	xp_device *d = calloc(1, sizeof(*d));
	d->dev = *out; d->pd = pd; d->inst = in;
	PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)in->gipa(in->inst, "vkGetDeviceProcAddr");
#define X(n) d->n = (PFN_vk##n)gdpa(*out, "vk" #n);
	XP_DEVICE_FUNCS(X) XP_DEVICE_FUNCS_OPT(X)
#undef X
	if (!d->CmdPushDescriptorSet) d->CmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSet)gdpa(*out, "vkCmdPushDescriptorSetKHR");
	if (!d->CmdPushDescriptorSetWithTemplate) d->CmdPushDescriptorSetWithTemplate = (PFN_vkCmdPushDescriptorSetWithTemplate)gdpa(*out, "vkCmdPushDescriptorSetWithTemplateKHR");
	if (!d->CreateSamplerYcbcrConversion) d->CreateSamplerYcbcrConversion = (PFN_vkCreateSamplerYcbcrConversion)gdpa(*out, "vkCreateSamplerYcbcrConversionKHR");
	if (!d->DestroySamplerYcbcrConversion) d->DestroySamplerYcbcrConversion = (PFN_vkDestroySamplerYcbcrConversion)gdpa(*out, "vkDestroySamplerYcbcrConversionKHR");
	if (!d->CmdBeginRendering) d->CmdBeginRendering = (PFN_vkCmdBeginRendering)gdpa(*out, "vkCmdBeginRenderingKHR");
	if (!d->CmdEndRendering) d->CmdEndRendering = (PFN_vkCmdEndRendering)gdpa(*out, "vkCmdEndRenderingKHR");
	if (!d->GetDeviceImageMemoryRequirements) d->GetDeviceImageMemoryRequirements = (PFN_vkGetDeviceImageMemoryRequirements)gdpa(*out, "vkGetDeviceImageMemoryRequirementsKHR");
	if (!d->CreateRenderPass2) d->CreateRenderPass2 = (PFN_vkCreateRenderPass2)gdpa(*out, "vkCreateRenderPass2KHR");
	if (!d->CmdBeginRenderPass2) d->CmdBeginRenderPass2 = (PFN_vkCmdBeginRenderPass2)gdpa(*out, "vkCmdBeginRenderPass2KHR");
	if (!d->CmdEndRenderPass2) d->CmdEndRenderPass2 = (PFN_vkCmdEndRenderPass2)gdpa(*out, "vkCmdEndRenderPass2KHR");
	if (!d->CmdPipelineBarrier2) d->CmdPipelineBarrier2 = (PFN_vkCmdPipelineBarrier2)gdpa(*out, "vkCmdPipelineBarrier2KHR");
	if (!d->CmdNextSubpass2) d->CmdNextSubpass2 = (PFN_vkCmdNextSubpass2)gdpa(*out, "vkCmdNextSubpass2KHR");
	if (!d->CmdSetRenderingAttachmentLocations) d->CmdSetRenderingAttachmentLocations = (PFN_vkCmdSetRenderingAttachmentLocations)gdpa(*out, "vkCmdSetRenderingAttachmentLocationsKHR");
	if (!d->CmdSetRenderingInputAttachmentIndices) d->CmdSetRenderingInputAttachmentIndices = (PFN_vkCmdSetRenderingInputAttachmentIndices)gdpa(*out, "vkCmdSetRenderingInputAttachmentIndicesKHR");
	in->GetPhysicalDeviceMemoryProperties(pd, &d->memprops);
	VkPhysicalDeviceProperties pp; in->GetPhysicalDeviceProperties(pd, &pp);
	d->ubo_align = pp.limits.minUniformBufferOffsetAlignment ? pp.limits.minUniformBufferOffsetAlignment : 256;
	d->std_ubo_layout = std_ubo; d->scalar_layout = scalar; d->zero_one = zero_one; d->unrestricted = unrestricted; d->bary = bary; d->conservative = conservative; d->logicop = logicop; d->norestart = g_restart && !list_restart_asked(ci);
	if (!d->CmdSetViewportWithCount) d->CmdSetViewportWithCount = (PFN_vkCmdSetViewportWithCount)gdpa(*out, "vkCmdSetViewportWithCountEXT");
	if (!d->CmdSetDepthTestEnable) d->CmdSetDepthTestEnable = (PFN_vkCmdSetDepthTestEnable)gdpa(*out, "vkCmdSetDepthTestEnableEXT");
	pthread_mutex_init(&d->lock, NULL);
	xp_virt_device_init(d);
	xp_lr_device_init(d, ci);
	xp_tile_device_init(d, ci);
	xp_keep_init(d); if (XP_COUNTS(d)) { xp_count(&g_cnt.devices, 1); if (robust_asked(ci)) xp_count(&g_cnt.robust, 1); if (norobust) xp_count(&g_cnt.robust_off, 1); }
	if (at64 && at64_locks(d)) ALOGE("64-bit atomics are not available");
	uint32_t ne = 0; if (!g_keepstore && in->EnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL) == VK_SUCCESS && ne) {
		VkExtensionProperties *x = malloc(ne * sizeof(*x)); if (x && in->EnumerateDeviceExtensionProperties(pd, NULL, &ne, x) == VK_SUCCESS)
			for (uint32_t i = 0; i < ne && !d->store_none; i++) d->store_none = !strcmp(x[i].extensionName, "VK_EXT_load_store_op_none");
		free(x);
	}
	int cond = 0, cmi = 0;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
		const char *e = ci->ppEnabledExtensionNames[i];
		d->ext_cwe |= !strcmp(e, VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME);
		d->ext_pgq |= !strcmp(e, VK_EXT_PRIMITIVES_GENERATED_QUERY_EXTENSION_NAME);
		d->roaa |= !strcmp(e, VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME);
		d->ilock |= !strcmp(e, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME); d->floop |= !strcmp(e, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
		d->degamma |= !strcmp(e, VK_QCOM_YCBCR_DEGAMMA_EXTENSION_NAME);
		d->mdraw |= !strcmp(e, VK_EXT_MULTI_DRAW_EXTENSION_NAME);
		d->gpl |= !strcmp(e, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
		cond |= !strcmp(e, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME);
		cmi |= !strcmp(e, VK_KHR_COPY_MEMORY_INDIRECT_EXTENSION_NAME);
		d->compctl |= !strcmp(e, VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME);
	}
	for (uint32_t i = 0; d->mdraw && i < ci->enabledExtensionCount; i++) if (!strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_SHADER_OBJECT_EXTENSION_NAME)) d->mdraw = 0;	/* their code is not looked at */
	d->vattr = vattr;
	if (cond) xp_cond_device_init(d);
	if ((cmi || rt) && xp_cmi_device_init(d)) ALOGE("indirect copies are not available");
	if ((dbuf || heap) && xp_dbuf_device_init(d)) ALOGE("descriptor buffers are not available");
	xp_map_put(&g_devices, (uint64_t)(uintptr_t)*out, d);
	if (heap && xp_heap_device_init(d)) ALOGE("descriptor heaps are not available");
	if (g_rt && xp_as_device_init(d, rt, xp_GetDeviceProcAddr)) ALOGE("ray tracing is not available");
	if (g_prof > !rt && !in->hwui) { VkPhysicalDeviceProperties p; in->GetPhysicalDeviceProperties(pd, &p); xp_prof_device_init(d, gdpa, p.limits.timestampPeriod, pep, g_prof > 2); }
	pthread_mutex_lock(&g_dl_lock);
	d->dnext = g_dlist; g_dlist = d; g_ndev++; dl_update();
	pthread_mutex_unlock(&g_dl_lock);
	return VK_SUCCESS;
}

/* Ray tracing is not for the driver to see: its extensions and features are taken out of the request, and what the
 * builder's shaders need (a fixed subgroup size) is added. */
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out)
{
	int rt = 0, ssc = 0, a64 = 0; const char **names; VkDeviceCreateInfo c = *ci;
	for (uint32_t i = 0; g_rt && i < ci->enabledExtensionCount; i++) rt |= !strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
	for (uint32_t i = 0; xp_at64 && i < ci->enabledExtensionCount; i++) a64 |= !strcmp(ci->ppEnabledExtensionNames[i], g_at64_ext.extensionName);	/* the driver does not know it */
	if ((!g_rt && !a64) || !(names = malloc((ci->enabledExtensionCount + 1) * sizeof(*names)))) return create_device(pd, ci, a, out, 0);
	c.ppEnabledExtensionNames = names; c.enabledExtensionCount = 0;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) if ((!a64 || strcmp(ci->ppEnabledExtensionNames[i], g_at64_ext.extensionName)) && (!g_rt || !rt_ext(ci->ppEnabledExtensionNames[i]) || (!rt && !strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)))) {	/* the driver's own then */
		ssc |= !strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME); names[c.enabledExtensionCount++] = ci->ppEnabledExtensionNames[i]; }
	VkBaseOutStructure *cut[4], *before[4], *prev = NULL; int ncut = 0; VkBool32 *on = NULL, old[2] = { 0 };
	for (VkBaseOutStructure *s = (void *)ci->pNext; s; s = s->pNext) {
		if (g_rt && (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR || s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR) && ncut < 4) {
			cut[ncut] = s; before[ncut++] = prev; if (prev) prev->pNext = s->pNext; else c.pNext = s->pNext;
			continue;
		}
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) on = &((VkPhysicalDeviceVulkan13Features *)s)->subgroupSizeControl;
		else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES) on = &((VkPhysicalDeviceSubgroupSizeControlFeatures *)s)->subgroupSizeControl;
		prev = s;
	}
	VkPhysicalDeviceSubgroupSizeControlFeatures own = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES, (void *)c.pNext, VK_TRUE, VK_TRUE };	/* computeFullSubgroups follows in both */
	if (rt && on) { old[0] = on[0]; old[1] = on[1]; on[0] = on[1] = VK_TRUE; }
	else if (rt) { c.pNext = &own; if (!ssc && inst_of_pd(pd)->api < VK_API_VERSION_1_3) names[c.enabledExtensionCount++] = VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME; }
	VkResult r = create_device(pd, &c, a, out, rt);
	if (rt && on) { on[0] = old[0]; on[1] = old[1]; }
	while (ncut--) if (before[ncut]) before[ncut]->pNext = cut[ncut];
	free(names);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyDevice(VkDevice dev, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_map_get(&g_devices, (uint64_t)(uintptr_t)dev);
	if (!d) return;
	if (g_prof) xp_prof_gone(dev);
	xp_as_device_destroy(d);
	xp_heap_device_destroy(d);	/* uses hooks, which look the device up */
	xp_map_del(&g_devices, (uint64_t)(uintptr_t)dev);
	pthread_mutex_lock(&g_dl_lock);
	for (xp_device **p = &g_dlist; *p; p = &(*p)->dnext) if (*p == d) { *p = d->dnext; g_ndev--; break; }
	dl_update();
	pthread_mutex_unlock(&g_dl_lock);
	kc_drop(d);
	xp_keep_end(d);
	xp_cond_device_destroy(d);
	xp_dbuf_device_destroy(d); xp_pd_device_destroy(d);
	xp_cmi_device_destroy(d);
	if (d->at64_buf) d->DestroyBuffer(dev, d->at64_buf, NULL);
	if (d->at64_mem) d->FreeMemory(dev, d->at64_mem, NULL);
	xp_virt_device_destroy(d);
	xp_lr_device_destroy(d);
	d->DestroyDevice(dev, a);
	free(d);
}

/* Hooks this device can never need: it gets the driver's own entry point, so they cost nothing. (Through
 * vkGetInstanceProcAddr the hooks are returned; they check the same flags.) The hooks that depend on what the app
 * creates later (virtual layouts, color-write-enable pipelines) stay and pass through on one load and a test. */
static int hook_unneeded(const xp_device *d, const char *n)
{
	if (!strncmp(n, "vkCmdSetViewport", 16)) return !d->unrestricted && !d->conservative;
	if (!strcmp(n, "vkCmdSetColorWriteEnableEXT")) return !d->ext_cwe;
	if (!strncmp(n, "vkCmdBeginRendering", 19) || !strncmp(n, "vkCmdEndRendering", 17) || !strncmp(n, "vkCmdSetRendering", 17) ||
	    (!strcmp(n, "vkDestroyImage") && !d->nolist) || (!strcmp(n, "vkCreateImageView") && !d->degamma && !d->nolist) || !strcmp(n, "vkDestroyImageView"))
		return !d->local_read && !d->passes;
	if (!strncmp(n, "vkCmdDrawMulti", 14)) return !d->mdraw;
	if (!strncmp(n, "vkCmdPipelineBarrier", 20) || !strncmp(n, "vkCmdEndRenderPass", 18)) return !xp_flush;
	if (!strcmp(n, "vkCreateImage")) return !xp_tile_on && !d->local_read && !d->passes && !d->compctl && !d->ilock && !d->floop;
	if (!strcmp(n, "vkCreateQueryPool") || !strcmp(n, "vkDestroyQueryPool") || !strcmp(n, "vkCmdBeginQueryIndexedEXT") || !strcmp(n, "vkCmdEndQueryIndexedEXT"))
		return !d->ext_pgq;
	return 0;
}

/* Which part of this library breaks an app? debug.vendor.xpvk.raw, raw1, raw2: functions that go straight to the driver ("CmdUpdateBuffer,CmdPush*").
 * debug.vendor.xpvk.rawf: features left as the app asked for them, 1 16-bit storage, 2 int8 and the standard uniform layout, 4 int64 and statistics. */
static char g_raw[3][PROPERTY_VALUE_MAX];
static int is_raw(const char *n)
{
	n += 2;
	for (int i = 0; i < 3; i++) for (const char *p = g_raw[i]; *p; p += *p == ',') {
		size_t k = strcspn(p, ","); if (k && (p[k - 1] == '*' ? !strncmp(p, n, k - 1) : strlen(n) == k && !strncmp(p, n, k))) return 1; p += k;
	}
	return 0;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xp_GetDeviceProcAddr(VkDevice dev, const char *name);
static PFN_vkVoidFunction device_proc(VkDevice dev, const char *name)
{
	if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)xp_GetDeviceProcAddr;
	if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)xp_DestroyDevice;
	xp_device *d = xp_dev_of(dev);
	PFN_vkVoidFunction real = d ? d->GetDeviceProcAddr(dev, name) : NULL;
	if (__builtin_expect(g_raw[0][0], 0) && is_raw(name)) return real;
	PFN_vkVoidFunction rw = d && xp_as_on(d) ? xp_as_proc(name, real) : NULL;
	if (rw) return rw;
	PFN_vkVoidFunction w = d && d->heap ? xp_heap_proc(name) : NULL;
	if (!real && !w) return NULL;	/* do not expose what the driver does not have */
	if (!w) w = xp_ext_device_proc(name);
	if (!w) w = xp_lr_proc(name);
	if (!w) w = xp_tile_proc(name);
	if (!w) w = xp_virt_proc(name);
	if (!w) w = xp_sets_proc(name);
	if (!w && d->dbuf) w = xp_dbuf_proc(name);
	if (!w && d->degamma) w = xp_yuv_proc(name);
	if (w && hook_unneeded(d, name)) w = NULL;
	if (!w) w = real;
	PFN_vkVoidFunction lw = xp_layers_proc(d, name, w);
	if (lw) w = lw;
	PFN_vkVoidFunction mw = d->cmi ? xp_cmi_proc(d, name, w) : NULL;
	if (mw) return mw;
	PFN_vkVoidFunction cw = d->cond ? xp_cond_proc(d, name, w) : NULL;
	return cw ? cw : w;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xp_GetDeviceProcAddr(VkDevice dev, const char *name)
{
	PFN_vkVoidFunction f = device_proc(dev, name); xp_device *d = __builtin_expect(g_prof, 0) && f ? xp_dev_of(dev) : NULL;
	return d ? xp_prof_proc(d, name, f) : f;
}

/* ---- instance ---- */
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xp_GetInstanceProcAddr(VkInstance inst, const char *name);

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out)
{
	VkResult r = real_dev->CreateInstance(ci, a, out);
	if (r != VK_SUCCESS) return r;
	xp_instance *in = calloc(1, sizeof(*in));
	in->inst = *out; in->gipa = real_dev->GetInstanceProcAddr;
	in->hwui = ci->pApplicationInfo && ci->pApplicationInfo->pEngineName && !strcmp(ci->pApplicationInfo->pEngineName, "android framework");	/* menus: Android draws them with Vulkan, in the app's process */
	const VkApplicationInfo *ai = ci->pApplicationInfo; in->who = 2166136261u;
	for (int i = 0; ai && i < 2; i++) for (const char *q = i ? ai->pEngineName : ai->pApplicationName; q && *q; q++) in->who = (in->who ^ (uint8_t)*q) * 16777619u;
	in->api = ci->pApplicationInfo && ci->pApplicationInfo->apiVersion ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
#define G(n) in->n = (PFN_vk##n)in->gipa(*out, "vk" #n);
	G(DestroyInstance) G(CreateDevice) G(GetPhysicalDeviceProperties) G(GetPhysicalDeviceProperties2) G(GetPhysicalDeviceFeatures)
	G(GetPhysicalDeviceFeatures2) G(GetPhysicalDeviceMemoryProperties) G(EnumerateDeviceExtensionProperties)
	G(GetPhysicalDeviceMemoryProperties2) G(GetPhysicalDeviceFormatProperties) G(GetPhysicalDeviceFormatProperties2)
#undef G
	if (!in->GetPhysicalDeviceProperties2) in->GetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)in->gipa(*out, "vkGetPhysicalDeviceProperties2KHR");
	if (!in->GetPhysicalDeviceFormatProperties2) in->GetPhysicalDeviceFormatProperties2 = (PFN_vkGetPhysicalDeviceFormatProperties2)in->gipa(*out, "vkGetPhysicalDeviceFormatProperties2KHR");
	if (!in->GetPhysicalDeviceMemoryProperties2) in->GetPhysicalDeviceMemoryProperties2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)in->gipa(*out, "vkGetPhysicalDeviceMemoryProperties2KHR");
	if (!in->GetPhysicalDeviceFeatures2) in->GetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)in->gipa(*out, "vkGetPhysicalDeviceFeatures2KHR");
	xp_map_put(&g_instances, (uint64_t)(uintptr_t)*out, in);
	return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyInstance(VkInstance inst, const VkAllocationCallbacks *a)
{
	xp_instance *in = xp_map_del(&g_instances, (uint64_t)(uintptr_t)inst);
	if (!in) return;
	in->DestroyInstance(inst, a);
	free(in);	/* stale g_pdevs entries point at freed memory only until the handles are reused by a new instance */
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xp_GetInstanceProcAddr(VkInstance inst, const char *name)
{
	static const struct { const char *n; PFN_vkVoidFunction f; } tab[] = {
		{ "vkGetInstanceProcAddr", (PFN_vkVoidFunction)xp_GetInstanceProcAddr },
		{ "vkCreateInstance", (PFN_vkVoidFunction)xp_CreateInstance },
		{ "vkDestroyInstance", (PFN_vkVoidFunction)xp_DestroyInstance },
		{ "vkEnumeratePhysicalDevices", (PFN_vkVoidFunction)xp_EnumeratePhysicalDevices },
		{ "vkEnumeratePhysicalDeviceGroups", (PFN_vkVoidFunction)xp_EnumeratePhysicalDeviceGroups },
		{ "vkEnumeratePhysicalDeviceGroupsKHR", (PFN_vkVoidFunction)xp_EnumeratePhysicalDeviceGroups },
		{ "vkGetPhysicalDeviceProperties", (PFN_vkVoidFunction)xp_GetPhysicalDeviceProperties },
		{ "vkGetPhysicalDeviceProperties2", (PFN_vkVoidFunction)xp_GetPhysicalDeviceProperties2 },
		{ "vkGetPhysicalDeviceProperties2KHR", (PFN_vkVoidFunction)xp_GetPhysicalDeviceProperties2 },
		{ "vkGetPhysicalDeviceFeatures", (PFN_vkVoidFunction)xp_GetPhysicalDeviceFeatures },
		{ "vkGetPhysicalDeviceFeatures2", (PFN_vkVoidFunction)xp_GetPhysicalDeviceFeatures2 },
		{ "vkGetPhysicalDeviceFeatures2KHR", (PFN_vkVoidFunction)xp_GetPhysicalDeviceFeatures2 },
		{ "vkGetPhysicalDeviceFormatProperties", (PFN_vkVoidFunction)xp_GetPhysicalDeviceFormatProperties },
		{ "vkGetPhysicalDeviceFormatProperties2", (PFN_vkVoidFunction)xp_GetPhysicalDeviceFormatProperties2 },
		{ "vkGetPhysicalDeviceFormatProperties2KHR", (PFN_vkVoidFunction)xp_GetPhysicalDeviceFormatProperties2 },
		{ "vkEnumerateDeviceExtensionProperties", (PFN_vkVoidFunction)xp_EnumerateDeviceExtensionProperties },
		{ "vkCreateDevice", (PFN_vkVoidFunction)xp_CreateDevice },
		{ "vkGetDeviceProcAddr", (PFN_vkVoidFunction)xp_GetDeviceProcAddr },
		{ "vkDestroyDevice", (PFN_vkVoidFunction)xp_DestroyDevice },
	};
	PFN_vkVoidFunction real = real_dev->GetInstanceProcAddr(inst, name);
	for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
		if (!strcmp(name, tab[i].n)) return real || !inst ? tab[i].f : NULL;
	if (inst && !real && (!strcmp(name, "vkGetPhysicalDeviceDescriptorSizeEXT") || !strcmp(name, "vkWriteSamplerDescriptorsEXT"))) return xp_heap_proc(name);	/* the driver lacks these */
	if (inst && g_rt) { PFN_vkVoidFunction w = xp_as_proc(name, real); if (w) return w; }
	if (inst && real) {
		PFN_vkVoidFunction w = xp_heap_proc(name);
		if (!w) w = xp_ext_instance_proc(name);
		if (!w) w = xp_ext_device_proc(name);
		if (!w) w = xp_lr_proc(name);
		if (!w) w = xp_virt_proc(name);
		if (!w) w = xp_sets_proc(name);
		if (!w) w = xp_cond_instance_proc(name);
		if (!w) w = xp_dbuf_proc(name);
		if (!w) w = xp_cmi_instance_proc(name);
		if (w) return w;
	}
	return real;
}

/* ---- module ---- */
static int load_real(void)
{
	if (real_dev) return 0;
	Dl_info self; dladdr((void *)load_real, &self);
	/* debug.vendor.xpvk.driver=786: hw/vulkan.drv786.so, another driver version beside the installed one, if a test build has it (tools/xpvk-test/side-driver.py).
	 * debug.vendor.xpvk.driver_app: only in processes with that text in their name */
	char side[PROPERTY_VALUE_MAX], app[PROPERTY_VALUE_MAX], file[PROPERTY_VALUE_MAX + 16]; property_get("debug.vendor.xpvk.driver", side, ""); property_get("debug.vendor.xpvk.driver_app", app, ""); int mine = 1;
	if (app[0]) { char me[256] = ""; FILE *f = fopen("/proc/self/cmdline", "r"); if (f) { if (!fgets(me, sizeof me, f)) me[0] = 0; fclose(f); } if (!strstr(me, app)) side[0] = mine = 0; }
	snprintf(file, sizeof file, "vulkan.drv%s.so", side);
	const char *names[] = { side[0] && !strchr(side, '/') ? file : "vulkan.adreno.so", "vulkan.adreno.so", "vulkan.real.so" };
	for (size_t i = 0; i < 3 && !real_so; i++) {
		void *h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
		if (!h) continue;
		Dl_info di;
		void *sym = dlsym(h, HAL_MODULE_INFO_SYM_AS_STR);
		if (!sym || (dladdr(sym, &di) && self.dli_fbase == di.dli_fbase)) { dlclose(h); continue; }	/* ourselves */
		real_so = h;
	}
	if (!real_so) { ALOGE("cannot load the real Vulkan driver"); return -ENOENT; }
	hwvulkan_module_t *m = dlsym(real_so, HAL_MODULE_INFO_SYM_AS_STR);
	if (!m || strcmp(m->common.id, HWVULKAN_HARDWARE_MODULE_ID)) return -EINVAL;
	m->common.dso = real_so;
	Dl_info di; int known = dladdr(m, &di);
	if (known && mine) xp_qgl_init(di.dli_fbase);
	xp_code_init();
	int r = m->common.methods->open(&m->common, HWVULKAN_DEVICE_0, (hw_device_t **)&real_dev);
	if (r) { real_dev = NULL; return r; }
	if (known) xp_a6xx_init(di.dli_fbase);
	return 0;
}

static pthread_mutex_t g_open_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_open_refs, g_maps_inited;

static int xp_close(struct hw_device_t *dev)
{
	(void)dev;
	pthread_mutex_lock(&g_open_lock);
	if (g_open_refs > 0 && --g_open_refs == 0) {
		if (real_dev && real_dev->common.close) real_dev->common.close(&real_dev->common);
		real_dev = NULL;
	}
	pthread_mutex_unlock(&g_open_lock);
	return 0;
}

static int xp_open(const struct hw_module_t *mod, const char *id, struct hw_device_t **out)
{
	if (strcmp(id, HWVULKAN_DEVICE_0)) return -ENOENT;
	pthread_mutex_lock(&g_open_lock);
	if (g_open_refs > 0) {
		g_open_refs++;
		*out = &xp_dev.common;
		pthread_mutex_unlock(&g_open_lock);
		return 0;
	}
	int r = load_real();
	if (r) { pthread_mutex_unlock(&g_open_lock); return r; }
	if (!g_maps_inited) {
		xp_map_init(&g_devices); xp_map_init(&g_cmd_dev); xp_map_init(&g_instances); xp_map_init(&g_pdevs);
		g_maps_inited = 1;
	}
	g_keepstore = property_get_bool("debug.vendor.xpvk.keepstore", 0);	/* to compare: read-only depth is stored as the app says */
	xp_keep_on = property_get_bool("debug.vendor.xpvk.keep", 1);
	g_norobust = property_get_bool("debug.vendor.xpvk.norobust", 1);
	g_logicop = property_get_bool("debug.vendor.xpvk.logicop", 1); g_wide = property_get_bool("debug.vendor.xpvk.widelines", 0);
	g_twodev = property_get_bool("debug.vendor.xpvk.twodev", 1); g_restart = property_get_bool("debug.vendor.xpvk.restart", 0);
	xp_small = property_get_bool("debug.vendor.xpvk.small", 1); xp_lane = property_get_bool("debug.vendor.xpvk.lane", 1); xp_flush = xp_a6xx_ok && property_get_bool("debug.vendor.xpvk.flush", 1); xp_bytes = property_get_bool("debug.vendor.xpvk.bytes", 1); xp_lists = xp_a6xx_ok && property_get_bool("debug.vendor.xpvk.lists", 1);
	xp_at64 = xp_a6xx_ok && property_get_bool("debug.vendor.xpvk.atomic64", 1);
	xp_matorder = property_get_bool("debug.vendor.xpvk.matorder", 1); xp_plain = property_get_bool("debug.vendor.xpvk.plain", 1);
	int fmts = property_get_int32("debug.vendor.xpvk.fmtlist", 2); xp_tile_on = !!property_get_bool("debug.vendor.xpvk.alias", 1) | (fmts > 1 ? 6 : fmts == 1 ? 2 : 0);
	g_log = property_get_bool("debug.vendor.xpvk.log", 0); g_prof = property_get_bool("debug.vendor.xpvk.prof", 0);
	property_get("debug.vendor.xpvk.raw", g_raw[0], ""); property_get("debug.vendor.xpvk.raw1", g_raw[1], ""); property_get("debug.vendor.xpvk.raw2", g_raw[2], ""); g_rawf = property_get_int32("debug.vendor.xpvk.rawf", 0);
	g_rt = xp_a6xx_ok && (property_get_bool("persist.vendor.xpvk.rt", 0) || property_get_bool("debug.vendor.xpvk.rt", 0));
	if (g_rt && property_get_bool("debug.vendor.xpvk.rt_empty", 0)) g_rt |= 2;
	if (g_rt && property_get_bool("debug.vendor.xpvk.rt_far", 0)) g_rt |= 4;	/* always through addresses */
	if (g_rt) xp_rt_level = (uint32_t)property_get_int32("debug.vendor.xpvk.rt_level", (int32_t)xp_rt_level);
	if (g_rt && !property_get_bool("debug.vendor.xpvk.rt_tree", 1)) g_rt |= 8;	/* the builder's last steps as they were (as_old.inc) */
	if (g_rt) xp_rq_pad = property_get_int32("debug.vendor.xpvk.rt_pad", 0), xp_rq_early = property_get_bool("debug.vendor.xpvk.rq_early", 1), xp_rq_lib = property_get_bool("debug.vendor.xpvk.rq_lib", 1);
	g_prof = g_prof ? 1 + property_get_int32("debug.vendor.xpvk.prof_all", 0) : 0;
	xp_dev = *real_dev;
	xp_dev.common.module = (struct hw_module_t *)mod;
	xp_dev.common.close = xp_close;
	if (!property_get_bool("persist.vendor.xpvk.disable", 0)) {
		xp_dev.CreateInstance = xp_CreateInstance;
		xp_dev.GetInstanceProcAddr = xp_GetInstanceProcAddr;
	} else ALOGI("disabled by persist.vendor.xpvk.disable: real driver entry points");
	g_open_refs = 1;
	*out = &xp_dev.common;
	pthread_mutex_unlock(&g_open_lock);
	return 0;
}

static struct hw_module_methods_t xp_methods = { .open = xp_open };

__attribute__((visibility("default"))) hwvulkan_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = HWVULKAN_MODULE_API_VERSION_0_1,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = HWVULKAN_HARDWARE_MODULE_ID,
		.name = "xpvk (Adreno 863.1 for A660)",
		.author = "xpeng",
		.methods = &xp_methods,
	},
};
