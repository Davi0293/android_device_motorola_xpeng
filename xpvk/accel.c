// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_KHR_acceleration_structure and VK_KHR_ray_query on a GPU without ray tracing hardware.
//  - An acceleration structure is an 8-wide tree in the app's buffer (as/build.glsl, as/wide.comp), made by compute shaders in the
//    app's command buffer: leaves, Morton sort, H-PLOC two-way tree, wide tree. Updates are new builds.
//  - Shaders get the traversal linked in (spv_rq.c). A descriptor of an acceleration structure is a texel buffer that shows the 2 GB
//    around the tree: the 660 reads a node (4 texels) through it a lot faster than through its address.
//  - So the bottom levels must lie within 1 GB of the top level. Shaders and pipelines exist twice, and once all trees together span
//    more than that (never seen), the version that reads through addresses is bound instead.
//  - Queries for compacted sizes are kept in a buffer; the pool handle is one of the driver's.
//  - Offered only when persist.vendor.xpvk.rt or debug.vendor.xpvk.rt is set. The hooks below exist only on devices that enable
//    the extension, in front of all others of this library ("next").
// Not offered: host builds, indirect builds, capture and replay, serialization, ray tracing pipelines, positions of hits.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include "spv_caps.h"
#include <log/log.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "as_spv.inc"
#include "as_old.inc"
enum { P_INIT, P_COPY, P_PROP, P_LEAF, P_OTHER, P_KEYS, P_COUNT, P_SUM, P_MOVE, P_SMALL, P_PLOC, P_ROOT, P_WIDE, P_LEVEL, P_LEVEL2, P_N };	/* LEVEL2: LEVEL once more, see below */
enum { HEADER = 128, SLOT = 64, BLOCK = 4096, WORK = 256, MAXLEAVES = 65535 * 64 };
#define NEXT(X) X(CreateBuffer) X(CreateDescriptorPool) X(CreateDescriptorSetLayout) X(GetDescriptorSetLayoutSupport) X(UpdateDescriptorSets) \
	X(CreateDescriptorUpdateTemplate) X(DestroyDescriptorUpdateTemplate) X(UpdateDescriptorSetWithTemplate) X(CmdPushDescriptorSet) X(CmdPushDescriptorSet2) \
	X(CmdPushDescriptorSetWithTemplate) X(CmdPushDescriptorSetWithTemplate2) X(CmdPipelineBarrier) X(CmdPipelineBarrier2) X(CreateQueryPool) X(DestroyQueryPool) \
	X(ResetQueryPool) X(CmdResetQueryPool) X(GetQueryPoolResults) X(CmdCopyQueryPoolResults) X(GetDeviceBufferMemoryRequirements) X(CmdWriteTimestamp) X(CmdWriteTimestamp2) \
	X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(DestroyPipeline) X(CmdBindPipeline)
typedef struct { uint64_t dst, work, leaf, bins, a, b, src, idx, xf; uint32_t n, first, count, stride, fmt, ifmt, geom, kind, shift, pad, ext[2]; } push;
typedef struct accel { VkBuffer buf; VkDeviceSize off, size; uint64_t addr; VkBuffer wide; VkBufferView view; struct accel *prev, *next; } accel;	/* wide, view: the memory around it, for descriptors; the list of all that exist */
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint64_t *map, addr; uint32_t n; } sizes;	/* a pool: value and availability per query */
typedef struct { uint32_t data, bytes, n; struct { uint32_t off, stride, count; } e[]; } tmpl;	/* the app's data, and that padded; its acceleration structures */
struct xp_as {
	int on; uint32_t wave; VkPipelineLayout layout; VkPipeline p[P_N]; int state; pthread_mutex_t lock; atomic_int npools, ntmpls, npairs, far; xp_map pools, tmpls, mods, pipes;	/* mods, pipes: the other version (addresses) of a shader module, a pipeline; far: they are needed */
	accel *live; uint64_t lo, hi, anchor; VkBuffer abuf; VkDeviceMemory amem; VkBufferView none;	/* what all trees span; memory of our own that wide buffers are bound to, all zero; the view of an empty scene */
#define X(n) PFN_vk##n n;
	NEXT(X)
#undef X
};
#define H(x) ((uint64_t)(uintptr_t)(x))
#define ACCEL(h) ((accel *)(uintptr_t)(h))
#ifndef AS_MARK
#define AS_MARK(c, pass)
#endif

/* ---- the builder's pipelines, made at the first use ---- */
static int ready(xp_device *d)
{
	struct xp_as *x = d->as;
	if (__atomic_load_n(&x->state, __ATOMIC_ACQUIRE)) return x->state;
	pthread_mutex_lock(&x->lock);
	if (!x->state) {
		static const struct { const uint32_t *code; size_t bytes; uint32_t mode; } k[P_N] = {
			{ g_misc, sizeof(g_misc), 0 }, { g_misc, sizeof(g_misc), 1 }, { g_misc, sizeof(g_misc), 2 }, { g_leaf, sizeof(g_leaf), 0 }, { g_leaf, sizeof(g_leaf), 1 }, { g_sort, sizeof(g_sort), 0 }, { g_sort, sizeof(g_sort), 1 },
			{ g_sort, sizeof(g_sort), 2 }, { g_sort, sizeof(g_sort), 3 }, { g_sort, sizeof(g_sort), 4 }, { g_ploc, sizeof(g_ploc), 0 }, { g_wide, sizeof(g_wide), 1 }, { g_wide, sizeof(g_wide), 0 }, { g_wide, sizeof(g_wide), 2 }, { g_wide, sizeof(g_wide), 2 } };
		const int old = !!(g_rt & 8);	/* debug.vendor.xpvk.rt_tree=0 */
		VkPushConstantRange r = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push) }; int ok;
		VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &r };
		ok = !d->CreatePipelineLayout(d->dev, &li, NULL, &x->layout);
		for (int i = 0; ok && i < P_N; i++) {
			if (old && i >= P_LEVEL) continue;	/* it has none */
			const int ploc = old && k[i].code == g_ploc, wide = old && k[i].code == g_wide; VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ploc ? sizeof(g_ploc_old) : wide ? sizeof(g_wide_old) : k[i].bytes, ploc ? g_ploc_old : wide ? g_wide_old : k[i].code }; VkShaderModule m = VK_NULL_HANDLE;
			uint32_t v[2] = { x->wave, k[i].mode }; VkSpecializationMapEntry e[2] = { { 0, 0, 4 }, { 1, 4, 4 } }; VkSpecializationInfo si = { 2, e, 8, v };
			VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rq = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, NULL, x->wave };
			ok = !d->CreateShaderModule(d->dev, &mi, NULL, &m);
			VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &rq,
				VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", &si }, x->layout };
			ok = ok && !d->CreateComputePipelines(d->dev, xp_device_cache(d), 1, &ci, NULL, &x->p[i]);
			if (m) d->DestroyShaderModule(d->dev, m, NULL);
			if (g_log) xp_log("ray tracing: builder pipeline %d: %d", i, ok);
			if (!ok) ALOGE("ray tracing: builder pipeline %d failed", i);
		}
		__atomic_store_n(&x->state, ok ? 1 : -1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&x->lock);
	return x->state;
}

/* ---- sizes ----
 * A wide node has 8 children, or fewer that are all leaves: at most n / 2 + n / 14 nodes. */
static uint64_t tree_bytes(uint64_t n) { return HEADER + SLOT * (n + (4 * n + 6) / 7 + 2); }
/* Room for objects that go into the top level in parts, up to 8 each (as/leaf.comp). */
static uint64_t top_leaves(uint64_t n) { return n + (7 * n < 16384 ? 7 * n : 16384); }
typedef struct { uint64_t leaf, bins, a, b, ones, cnt, end; uint32_t blocks; } parts;	/* of the scratch memory */
static parts split(uint64_t n)
{
	parts p; p.blocks = (uint32_t)((n + BLOCK - 1) / BLOCK); p.leaf = WORK; p.bins = p.leaf + 64 * n; p.a = p.bins + 88 * n; p.b = p.a + 8 * n + 64; p.ones = p.b + 8 * n + 64;
	p.cnt = (p.ones + 12 * n + 63) & ~63ull; p.end = p.cnt + 1024ull * p.blocks; return p;
}
static VKAPI_ATTR void VKAPI_CALL as_GetAccelerationStructureBuildSizesKHR(VkDevice dev, VkAccelerationStructureBuildTypeKHR t, const VkAccelerationStructureBuildGeometryInfoKHR *i, const uint32_t *max, VkAccelerationStructureBuildSizesInfoKHR *o)
{
	uint64_t n = 0; for (uint32_t k = 0; k < i->geometryCount; k++) n += max ? max[k] : 0;
	if (i->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) n = top_leaves(n);
	o->accelerationStructureSize = (tree_bytes(n) + 255) & ~255ull; o->buildScratchSize = (split(n).end + 255) & ~255ull; o->updateScratchSize = o->buildScratchSize;
}

/* ---- objects ---- */
#define REACH (1ull << 30)
#ifndef SMALL
#define SMALL 8192	/* builds up to here are sorted by one group */
#endif
#ifndef SPAN
#define SPAN REACH	/* tests set a smaller one */
#endif
static uint64_t address(xp_device *d, accel *a)	/* memory may be bound after creation */
{
	uint64_t at = __atomic_load_n(&a->addr, __ATOMIC_ACQUIRE); if (at || !(at = xp_buffer_address(a->buf, a->off))) return at;
	struct xp_as *x = d->as; pthread_mutex_lock(&x->lock);
	if (a->addr) { pthread_mutex_unlock(&x->lock); return at; }	/* another thread was first */
	a->next = x->live; if (x->live) x->live->prev = a; x->live = a; __atomic_store_n(&a->addr, at, __ATOMIC_RELEASE);
	if (!x->hi || at < x->lo) x->lo = at;
	if (at + a->size > x->hi) x->hi = at + a->size;
	if (x->hi - x->lo > SPAN) { x->lo = at; x->hi = at + a->size; for (accel *b = x->live; b; b = b->next) { if (b->addr < x->lo) x->lo = b->addr; if (b->addr + b->size > x->hi) x->hi = b->addr + b->size; } }	/* without those that are gone */
	if (x->hi - x->lo > SPAN && !atomic_load(&x->far)) { atomic_store(&x->far, 1); ALOGI("ray tracing: the scene spans %llu MB, now through addresses (slower)", (unsigned long long)((x->hi - x->lo) >> 20)); }
	if (g_log) xp_log("ray tracing: tree at %llx, %llu KB; all span %llu MB", (unsigned long long)a->addr, (unsigned long long)(a->size >> 10), (unsigned long long)((x->hi - x->lo) >> 20));
	pthread_mutex_unlock(&x->lock); return a->addr;
}
/* A buffer of 2 GB with the tree in its middle. No memory is that large: it is bound to a small piece of ours, at the distance (modulo 2^64) from there to the
 * tree. The driver only adds the two, and everything the app has lies in one address space. */
static int anchor(xp_device *d)	/* with x->lock held */
{
	struct xp_as *x = d->as; if (x->none) return 0;
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }; VkMemoryRequirements mr;
	if (!x->abuf && d->CreateBuffer(d->dev, &bi, NULL, &x->abuf)) return -1;
	d->GetBufferMemoryRequirements(d->dev, x->abuf, &mr); uint32_t t = 0, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; while (t < d->memprops.memoryTypeCount && !((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want)) t++;
	VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT }; VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, mr.size, t };
	if (d->AllocateMemory(d->dev, &ma, NULL, &x->amem) || d->BindBufferMemory(d->dev, x->abuf, x->amem, 0)) return -1;
	void *p; if (d->MapMemory(d->dev, x->amem, 0, VK_WHOLE_SIZE, 0, &p)) return -1;
	memset(p, 0, 4096); x->anchor = xp_buffer_address(x->abuf, 0);
	VkBufferViewCreateInfo vi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, x->abuf, VK_FORMAT_R32G32B32A32_UINT, 0, 4096 };	/* what is read behind its end is zero too */
	return d->CreateBufferView(d->dev, &vi, NULL, &x->none) ? -1 : 0;
}
static VkBufferView view_of(xp_device *d, VkAccelerationStructureKHR h)
{
	accel *a = ACCEL(h); struct xp_as *x = d->as; VkBufferView v = a ? __atomic_load_n(&a->view, __ATOMIC_ACQUIRE) : VK_NULL_HANDLE; if (v) return v;
	uint64_t at = a ? address(d, a) : 0; pthread_mutex_lock(&x->lock);
	if (!anchor(d) && a && !(v = a->view) && at) {
#ifdef AS_HEADER_ONLY	/* tests on the PC: drivers there refuse what follows, so everything goes through addresses and XP_AS_MID is 0 */
		VkBufferViewCreateInfo vi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, a->buf, VK_FORMAT_R32G32B32A32_UINT, a->off, HEADER }; if (d->CreateBufferView(d->dev, &vi, NULL, &v)) v = VK_NULL_HANDLE;
#else
		VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 2 * REACH, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }; VkMemoryRequirements mr;
		if (!d->CreateBuffer(d->dev, &bi, NULL, &a->wide)) {
			d->GetBufferMemoryRequirements(d->dev, a->wide, &mr);
			VkBufferViewCreateInfo vi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, a->wide, VK_FORMAT_R32G32B32A32_UINT, 0, VK_WHOLE_SIZE };
			if (d->BindBufferMemory(d->dev, a->wide, x->amem, at - REACH - x->anchor) || d->CreateBufferView(d->dev, &vi, NULL, &v)) v = VK_NULL_HANDLE;
		}
#endif
		if (!v) ALOGE("ray tracing: no view of an acceleration structure, it stays empty");
		__atomic_store_n(&a->view, v, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&x->lock); return v ? v : x->none;
}
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateAccelerationStructureKHR(VkDevice dev, const VkAccelerationStructureCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkAccelerationStructureKHR *out)
{
	accel *x = calloc(1, sizeof(*x)); if (!x) return VK_ERROR_OUT_OF_HOST_MEMORY;
	x->buf = ci->buffer; x->off = ci->offset; x->size = ci->size; address(xp_dev_of(dev), x);
	*out = (VkAccelerationStructureKHR)(uintptr_t)x; return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL as_DestroyAccelerationStructureKHR(VkDevice dev, VkAccelerationStructureKHR h, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev); accel *x = ACCEL(h); if (!x) return;
	pthread_mutex_lock(&d->as->lock); if (x->addr) { if (x->prev) x->prev->next = x->next; else d->as->live = x->next; if (x->next) x->next->prev = x->prev; } pthread_mutex_unlock(&d->as->lock);
	if (x->view) d->DestroyBufferView(dev, x->view, NULL);
	if (x->wide) d->DestroyBuffer(dev, x->wide, NULL);
	free(x);
}
static VKAPI_ATTR VkDeviceAddress VKAPI_CALL as_GetAccelerationStructureDeviceAddressKHR(VkDevice dev, const VkAccelerationStructureDeviceAddressInfoKHR *i) { return address(xp_dev_of(dev), ACCEL(i->accelerationStructure)); }
static VKAPI_ATTR void VKAPI_CALL as_GetDeviceAccelerationStructureCompatibilityKHR(VkDevice dev, const VkAccelerationStructureVersionInfoKHR *i, VkAccelerationStructureCompatibilityKHR *c) { *c = VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR; }

/* ---- builds ---- */
uint32_t xp_rt_level = 4096;	/* trees with this many primitives or more: the last step level by level (debug.vendor.xpvk.rt_level; 0: never) */
static int vertex_format(VkFormat f)	/* as/leaf.comp */
{
	switch (f) {
	case VK_FORMAT_R32G32B32_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 0;
	case VK_FORMAT_R32G32_SFLOAT: return 1;
	case VK_FORMAT_R16G16B16_SFLOAT: case VK_FORMAT_R16G16B16A16_SFLOAT: return 2;
	case VK_FORMAT_R16G16_SFLOAT: return 3;
	case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R16G16B16A16_SNORM: return 4;
	case VK_FORMAT_R16G16_SNORM: return 5;
	case VK_FORMAT_R16G16B16_UNORM: case VK_FORMAT_R16G16B16A16_UNORM: return 6;
	case VK_FORMAT_R16G16_UNORM: return 7;
	case VK_FORMAT_R8G8B8_SNORM: case VK_FORMAT_R8G8B8A8_SNORM: return 8;
	case VK_FORMAT_R8G8_SNORM: return 9;
	case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8A8_UNORM: return 10;
	case VK_FORMAT_R8G8_UNORM: return 11;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 12;
	default: return -1;
	}
}
int xp_as_vertex_format(VkFormat f) { return vertex_format(f) >= 0; }

static void barrier_to(xp_device *d, VkCommandBuffer c, VkPipelineStageFlags also, VkAccessFlags by)
{
	VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | by };
	d->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | also, 0, 1, &b, 0, NULL, 0, NULL);
}
static void barrier(xp_device *d, VkCommandBuffer c) { barrier_to(d, c, 0, 0); }
static void run(xp_device *d, VkCommandBuffer c, const push *p, uint32_t groups)
{
	d->CmdPushConstants(c, d->as->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(*p), p); d->CmdDispatch(c, groups, 1, 1);
}
static void begin(xp_device *d, VkCommandBuffer c) { xp_cond_pause(c, 1); }
static void end(xp_device *d, VkCommandBuffer c) { xp_compute_restore(c); xp_cond_pause(c, 0); }

static VKAPI_ATTR void VKAPI_CALL as_CmdBuildAccelerationStructuresKHR(VkCommandBuffer c, uint32_t ni, const VkAccelerationStructureBuildGeometryInfoKHR *info, const VkAccelerationStructureBuildRangeInfoKHR *const *range)
{
	xp_device *d = xp_dev_of_cmd(c); struct xp_as *x = d->as; uint32_t w = x->wave, most = 0, few = 0; if (!ni || ready(d) < 0) return;
	struct { push p; parts s; uint32_t levels; } *b = calloc(ni, sizeof(*b)); if (!b) return;
	for (uint32_t i = 0; i < ni; i++) {
		uint64_t n = 0, at = info[i].scratchData.deviceAddress; for (uint32_t g = 0; g < info[i].geometryCount; g++) n += range[i][g].primitiveCount;
		if ((g_rt & 2) && info[i].type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) n = 0;	/* debug.vendor.xpvk.rt_empty: what do the rays cost? */
		if (n > MAXLEAVES - 16384) { ALOGE("ray tracing: %llu primitives in one acceleration structure are too many, it stays empty", (unsigned long long)n); n = 0; }
		uint32_t given = (uint32_t)n; if (info[i].type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) n = top_leaves(n);
		parts s = split(n); push *p = &b[i].p; p->count = given; b[i].s = s; p->n = (uint32_t)n; if (n > most) most = (uint32_t)n; if (n <= SMALL && n > few) few = (uint32_t)n;
		p->dst = address(d, ACCEL(info[i].dstAccelerationStructure)); p->work = at; p->leaf = at + s.leaf; p->bins = at + s.bins; p->a = at + s.a; p->b = at + s.b;
		p->ext[0] = (uint32_t)(at + s.ones); p->ext[1] = (uint32_t)((at + s.ones) >> 32);
	}
#define PASS(pass) d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, x->p[pass]); for (uint32_t i = 0; i < ni; i++)
#define DONE(pass) barrier(d, c); AS_MARK(c, pass)
	begin(d, c);
	PASS(P_INIT) run(d, c, &b[i].p, 1);
	DONE(P_INIT);
	int bound = 0;
	PASS(P_LEAF) for (uint32_t g = 0, first = 0; b[i].p.n && g < info[i].geometryCount; g++) {
		const VkAccelerationStructureGeometryKHR *q = info[i].pGeometries ? &info[i].pGeometries[g] : info[i].ppGeometries[g]; const VkAccelerationStructureBuildRangeInfoKHR *r = &range[i][g]; push p = b[i].p;
		p.first = first; p.count = r->primitiveCount; first += p.count; p.geom = g | (q->flags & VK_GEOMETRY_OPAQUE_BIT_KHR ? 1u << 31 : 0);
		if (q->geometryType == VK_GEOMETRY_TYPE_TRIANGLES_KHR) {
			const VkAccelerationStructureGeometryTrianglesDataKHR *t = &q->geometry.triangles; int f = vertex_format(t->vertexFormat);
			p.kind = 0; p.fmt = f < 0 ? 0 : f; p.stride = (uint32_t)t->vertexStride; p.src = t->vertexData.deviceAddress; p.shift = r->firstVertex;
			p.ifmt = t->indexType == VK_INDEX_TYPE_UINT16 ? 1 : t->indexType == VK_INDEX_TYPE_UINT32 ? 2 : t->indexType == VK_INDEX_TYPE_UINT8_EXT ? 3 : 0;
			if (p.ifmt) p.idx = t->indexData.deviceAddress + r->primitiveOffset; else p.src += r->primitiveOffset;
			p.xf = t->transformData.deviceAddress ? t->transformData.deviceAddress + r->transformOffset : 0;
		} else if (q->geometryType == VK_GEOMETRY_TYPE_AABBS_KHR) { p.kind = 1; p.src = q->geometry.aabbs.data.deviceAddress + r->primitiveOffset; p.stride = (uint32_t)q->geometry.aabbs.stride; }
		else { p.kind = 2; p.src = q->geometry.instances.data.deviceAddress + r->primitiveOffset; p.stride = q->geometry.instances.arrayOfPointers ? 8 : 64; }
		b[i].p.kind = p.kind; if (!p.kind != !bound) { bound = p.kind; d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, x->p[bound ? P_OTHER : P_LEAF]); }
		if (p.count) run(d, c, &p, (p.count + w - 1) / w);
	}
	DONE(P_LEAF);
#define GROUPS(n) (((n) + w - 1) / w)
	if (most) {
		PASS(P_KEYS) if (b[i].p.n) run(d, c, &b[i].p, GROUPS(b[i].p.n));
		DONE(P_KEYS);
		if (few > 1) { PASS(P_SMALL) if (b[i].p.n > 1 && b[i].p.n <= SMALL) run(d, c, &b[i].p, 1); }
		if (few > 1 && most <= SMALL) { DONE(P_SMALL); }
		if (most > SMALL) for (int k = 0; k < 4; k++) {	/* four digits: the pairs end up where they were */
			for (uint32_t i = 0; i < ni; i++) if (b[i].p.n > SMALL) { push *p = &b[i].p; p->shift = 8 * k; p->a = p->work + (k & 1 ? b[i].s.b : b[i].s.a); p->b = p->work + (k & 1 ? b[i].s.a : b[i].s.b); p->dst = p->work + b[i].s.cnt; }
			PASS(P_COUNT) if (b[i].p.n > SMALL) run(d, c, &b[i].p, b[i].s.blocks);
			DONE(P_COUNT);
			PASS(P_SUM) if (b[i].p.n > SMALL) run(d, c, &b[i].p, 1);
			DONE(P_SUM);
			PASS(P_MOVE) if (b[i].p.n > SMALL) run(d, c, &b[i].p, b[i].s.blocks);
			DONE(P_MOVE);
		}
	}
	for (uint32_t i = 0; i < ni; i++) { push *p = &b[i].p; p->dst = address(d, ACCEL(info[i].dstAccelerationStructure)); p->a = p->work + b[i].s.a; p->b = p->work + b[i].s.ones; }
	if (most > 1) {
		PASS(P_PLOC) if (b[i].p.n > 1) run(d, c, &b[i].p, GROUPS(b[i].p.n));
		DONE(P_PLOC);
	}
	/* wide.comp: threads wait for the tasks of others. With 64 waves the new one leaves tasks undone on the 660 until the waiting ones give up (2026-12-30: up to 1 s and half a tree;
	 * seen with 3 waves too). Why is not proven: it needs 32 registers and not 48, so more waves share a core, and those that wait may keep the one with work from running. One wave never
	 * waits for another: always right, 2 to 3 times faster than 64 of the old ones up to 2,500 triangles, the same at 10,000, slower for one mesh of 344,000 (38 ms, not 23).
	 * So big trees go level by level: each level is a dispatch with as many threads as it has nodes, and nobody waits. How many groups that takes stands in the tree's header. The first three
	 * levels have 64 nodes at most. What is deeper than the levels recorded here goes to one wave at the end; there is nothing left for it nearly always */
	const uint32_t waves = g_rt & 8 ? 64 : 1; uint32_t deep = 0, small = 0;
	for (uint32_t i = 0; i < ni; i++) {
		push *p = &b[i].p; p->b += 4ull * ((p->n + 1ull) & ~1ull);	/* pairs: at a multiple of 8. There is room: end of the ones rounded up to 64 */
		p->shift = 0; b[i].levels = p->n >= xp_rt_level && xp_rt_level && waves == 1 ? 4 + (33 - (uint32_t)__builtin_clz(p->n)) / 2 : 0; if (b[i].levels > deep) deep = b[i].levels; small |= p->n && !b[i].levels;
	}
	PASS(P_ROOT) run(d, c, &b[i].p, 1);
	DONE(P_ROOT);
	if (small) { PASS(P_WIDE) if (b[i].p.n && !b[i].levels) run(d, c, &b[i].p, GROUPS(b[i].p.n) < waves ? GROUPS(b[i].p.n) : waves); }
	/* The levels take turns with two pipelines of the same shader, and only a barrier in front of an indirect dispatch says so. With one pipeline the first dispatch behind such a barrier did
	 * nothing, wrote somewhere else or lost the GPU (863.1 on the 660, 2026-12-30, without this layer too). That needs a big shader (a test: 3,768 instructions right, 3,868 wrong; this one has
	 * 3,757) and an odd number of dispatches before. It looks like the fault of the chip that Mesa works around in tu_dispatch (emit_instrlen_workaround): code that does not fit into the
	 * instruction memory, 2,032 of them, and the wrong one of two sets of registers */
	for (uint32_t l = 0; l < deep; l++) {
		PASS(l & 1 ? P_LEVEL2 : P_LEVEL) if (l < b[i].levels) {
			push *p = &b[i].p; p->shift = l; if (l < 3) { run(d, c, p, GROUPS(1u << 3 * l)); continue; }
			const accel *t = ACCEL(info[i].dstAccelerationStructure); d->CmdPushConstants(c, x->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(*p), p); d->CmdDispatchIndirect(c, t->buf, t->off + 80 + 16 * (l & 1));
		}
		if (l + 1 < deep && l + 1 >= 3) barrier_to(d, c, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT); else barrier(d, c);
	}
	if (deep) { PASS(P_WIDE) if (b[i].levels) { b[i].p.shift = b[i].levels; run(d, c, &b[i].p, 1); } }
	AS_MARK(c, P_WIDE);
	end(d, c); free(b);
}

/* ---- copies and sizes ---- */
static VKAPI_ATTR void VKAPI_CALL as_CmdCopyAccelerationStructureKHR(VkCommandBuffer c, const VkCopyAccelerationStructureInfoKHR *i)
{
	xp_device *d = xp_dev_of_cmd(c); accel *s = ACCEL(i->src), *t = ACCEL(i->dst); if (ready(d) < 0) return;
	uint64_t n = (s->size < t->size ? s->size : t->size) / SLOT; push p = { address(d, t) }; p.src = address(d, s); p.ext[0] = (uint32_t)n;
	begin(d, c); d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, d->as->p[P_COPY]);
	for (uint64_t k = 0; k < n; k += p.count) { uint64_t m = n - k < MAXLEAVES ? n - k : MAXLEAVES; p.first = (uint32_t)k; p.count = (uint32_t)m; run(d, c, &p, (p.count + d->as->wave - 1) / d->as->wave); }
	end(d, c);
}
static sizes *pool_of(struct xp_as *x, VkQueryPool q) { return atomic_load_explicit(&x->npools, memory_order_relaxed) ? xp_map_get(&x->pools, H(q)) : NULL; }
static VKAPI_ATTR void VKAPI_CALL as_CmdWriteAccelerationStructuresPropertiesKHR(VkCommandBuffer c, uint32_t n, const VkAccelerationStructureKHR *as, VkQueryType t, VkQueryPool q, uint32_t first)
{
	xp_device *d = xp_dev_of_cmd(c); sizes *s = pool_of(d->as, q); if (!s || ready(d) < 0) return;
	begin(d, c); d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, d->as->p[P_PROP]);
	for (uint32_t i = 0; i < n; i++) { push p = { s->addr + 16ull * (first + i) }; p.src = address(d, ACCEL(as[i])); run(d, c, &p, 1); }
	VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT };
	d->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
	end(d, c);
}

static VKAPI_ATTR VkResult VKAPI_CALL as_CreateQueryPool(VkDevice dev, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *out)
{
	xp_device *d = xp_dev_of(dev); struct xp_as *x = d->as;
	if (ci->queryType != VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR && ci->queryType != VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR) return x->CreateQueryPool(dev, ci, a, out);
	VkQueryPoolCreateInfo c = *ci; c.queryType = VK_QUERY_TYPE_TIMESTAMP; VkResult r = x->CreateQueryPool(dev, &c, a, out); if (r) return r;
	sizes *s = calloc(1, sizeof(*s)); VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 16ull * ci->queryCount, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT };
	VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT }; VkMemoryRequirements mr; uint32_t t = 0, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	if (!s || (r = d->CreateBuffer(dev, &bi, NULL, &s->buf))) goto fail;
	d->GetBufferMemoryRequirements(dev, s->buf, &mr);
	while (t < d->memprops.memoryTypeCount && !((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want)) t++;
	VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, mr.size, t };
	if ((r = d->AllocateMemory(dev, &ma, NULL, &s->mem)) || (r = d->BindBufferMemory(dev, s->buf, s->mem, 0)) || (r = d->MapMemory(dev, s->mem, 0, VK_WHOLE_SIZE, 0, (void **)&s->map))) goto fail;
	s->addr = xp_buffer_address(s->buf, 0); s->n = ci->queryCount; memset(s->map, 0, 16ull * s->n);
	xp_map_put(&x->pools, H(*out), s); atomic_fetch_add(&x->npools, 1); return VK_SUCCESS;
fail:
	if (s) { if (s->buf) d->DestroyBuffer(dev, s->buf, NULL); if (s->mem) d->FreeMemory(dev, s->mem, NULL); free(s); }
	x->DestroyQueryPool(dev, *out, a); *out = VK_NULL_HANDLE; return r ? r : VK_ERROR_OUT_OF_HOST_MEMORY;
}
static VKAPI_ATTR void VKAPI_CALL as_DestroyQueryPool(VkDevice dev, VkQueryPool q, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev); sizes *s = q ? pool_of(d->as, q) : NULL;
	if (s) { xp_map_del(&d->as->pools, H(q)); atomic_fetch_sub(&d->as->npools, 1); d->DestroyBuffer(dev, s->buf, NULL); d->FreeMemory(dev, s->mem, NULL); free(s); }
	d->as->DestroyQueryPool(dev, q, a);
}
static VKAPI_ATTR void VKAPI_CALL as_ResetQueryPool(VkDevice dev, VkQueryPool q, uint32_t first, uint32_t n)
{
	xp_device *d = xp_dev_of(dev); sizes *s = pool_of(d->as, q);
	if (s) memset(s->map + 2 * first, 0, 16ull * n); else d->as->ResetQueryPool(dev, q, first, n);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdResetQueryPool(VkCommandBuffer c, VkQueryPool q, uint32_t first, uint32_t n)
{
	xp_device *d = xp_dev_of_cmd(c); sizes *s = pool_of(d->as, q);
	if (!s) { d->as->CmdResetQueryPool(c, q, first, n); return; }
	static const uint32_t zero[1024]; VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT };
	for (uint32_t k = 0; k < n; k += 256) d->CmdUpdateBuffer(c, s->buf, 16ull * (first + k), 16ull * (n - k < 256 ? n - k : 256), zero);
	d->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static VKAPI_ATTR VkResult VKAPI_CALL as_GetQueryPoolResults(VkDevice dev, VkQueryPool q, uint32_t first, uint32_t n, size_t bytes, void *data, VkDeviceSize stride, VkQueryResultFlags f)
{
	xp_device *d = xp_dev_of(dev); sizes *s = pool_of(d->as, q); VkResult r = VK_SUCCESS;
	if (!s) return d->as->GetQueryPoolResults(dev, q, first, n, bytes, data, stride, f);
	for (uint32_t i = 0; i < n; i++) {
		volatile uint32_t *m = (volatile uint32_t *)(s->map + 2 * (first + i)); char *o = (char *)data + i * stride;
		for (int k = 0; (f & VK_QUERY_RESULT_WAIT_BIT) && !m[2] && k < 20000; k++) if (k < 100) sched_yield(); else usleep(100);	/* two seconds: a lost device never answers */
		if ((f & VK_QUERY_RESULT_WAIT_BIT) && !m[2]) return VK_ERROR_DEVICE_LOST;
		uint32_t have = m[2]; __atomic_thread_fence(__ATOMIC_ACQUIRE); uint64_t v[2] = { m[0] | (uint64_t)m[1] << 32, have }; int k = f & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ? 2 : 1;
		if (!have) r = VK_NOT_READY;
		for (int j = have || f & VK_QUERY_RESULT_PARTIAL_BIT ? 0 : 1; j < k; j++) if (f & VK_QUERY_RESULT_64_BIT) memcpy(o + 8 * j, &v[j], 8); else { uint32_t u = (uint32_t)v[j]; memcpy(o + 4 * j, &u, 4); }
	}
	return r;
}
static VKAPI_ATTR void VKAPI_CALL as_CmdCopyQueryPoolResults(VkCommandBuffer c, VkQueryPool q, uint32_t first, uint32_t n, VkBuffer dst, VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags f)
{
	xp_device *d = xp_dev_of_cmd(c); sizes *s = pool_of(d->as, q);
	if (!s) { d->as->CmdCopyQueryPoolResults(c, q, first, n, dst, off, stride, f); return; }
	uint32_t e = f & VK_QUERY_RESULT_64_BIT ? 8 : 4;
	for (uint32_t i = 0; i < n; i++) { VkBufferCopy r[2] = { { 16ull * (first + i), off + i * stride, e }, { 16ull * (first + i) + 8, off + i * stride + e, e } }; d->CmdCopyBuffer(c, s->buf, dst, f & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ? 2 : 1, r); }
}

/* ---- buffers: the driver knows them as storage buffers ---- */
#define AS_USAGE (VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR)
static VkBufferUsageFlags usage(VkBufferUsageFlags u) { return u & AS_USAGE ? (u & ~AS_USAGE) | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : u; }
static VkBufferUsageFlags2CreateInfo *usage2(const void *chain)
{
	for (VkBaseOutStructure *s = (void *)chain; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO) return (void *)s;
	return NULL;
}
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateBuffer(VkDevice dev, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *out)
{
	VkBufferCreateInfo c = *ci; c.usage = usage(c.usage); VkBufferUsageFlags2CreateInfo *f = usage2(ci->pNext); VkBufferUsageFlags2 old = f ? f->usage : 0;
	if (f && old & AS_USAGE) f->usage = (old & ~(VkBufferUsageFlags2)AS_USAGE) | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	VkResult r = xp_dev_of(dev)->as->CreateBuffer(dev, &c, a, out); if (f) f->usage = old;
	return r;
}
static VKAPI_ATTR void VKAPI_CALL as_GetDeviceBufferMemoryRequirements(VkDevice dev, const VkDeviceBufferMemoryRequirements *i, VkMemoryRequirements2 *m)
{
	VkBufferCreateInfo c = *i->pCreateInfo; VkDeviceBufferMemoryRequirements q = *i; q.pCreateInfo = &c; c.usage = usage(c.usage);
	xp_dev_of(dev)->as->GetDeviceBufferMemoryRequirements(dev, &q, m);
}

/* ---- descriptors: a texel buffer around the tree ---- */
#define T_AS VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateDescriptorPool(VkDevice dev, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *out)
{
	VkDescriptorPoolCreateInfo c = *ci; VkDescriptorPoolSize *s = malloc((c.poolSizeCount + 1) * sizeof(*s)); if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
	for (uint32_t i = 0; i < c.poolSizeCount; i++) { s[i] = ci->pPoolSizes[i]; if (s[i].type == T_AS) s[i].type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; }
	c.pPoolSizes = s; VkResult r = xp_dev_of(dev)->as->CreateDescriptorPool(dev, &c, a, out); free(s); return r;
}
static VkDescriptorSetLayoutBinding *layout(const VkDescriptorSetLayoutCreateInfo *ci, VkDescriptorSetLayoutCreateInfo *c)
{
	*c = *ci; uint32_t i = 0; while (i < ci->bindingCount && ci->pBindings[i].descriptorType != T_AS) i++;
	VkDescriptorSetLayoutBinding *b = i < ci->bindingCount ? malloc(ci->bindingCount * sizeof(*b)) : NULL; if (!b) return NULL;
	for (i = 0; i < ci->bindingCount; i++) { b[i] = ci->pBindings[i]; if (b[i].descriptorType == T_AS) b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; }
	c->pBindings = b; return b;
}
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateDescriptorSetLayout(VkDevice dev, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
	VkDescriptorSetLayoutCreateInfo c; void *t = layout(ci, &c); VkResult r = xp_dev_of(dev)->as->CreateDescriptorSetLayout(dev, &c, a, out); free(t); return r;
}
static VKAPI_ATTR void VKAPI_CALL as_GetDescriptorSetLayoutSupport(VkDevice dev, const VkDescriptorSetLayoutCreateInfo *ci, VkDescriptorSetLayoutSupport *s)
{
	VkDescriptorSetLayoutCreateInfo c; void *t = layout(ci, &c); xp_dev_of(dev)->as->GetDescriptorSetLayoutSupport(dev, &c, s); free(t);
}
/* the writes with acceleration structures as texel buffers: NULL if there are none, else a copy to be freed */
static VkWriteDescriptorSet *writes(xp_device *d, uint32_t n, const VkWriteDescriptorSet *w)
{
	uint32_t m = 0; for (uint32_t i = 0; i < n; i++) if (w[i].descriptorType == T_AS) m += w[i].descriptorCount;
	if (!m) return NULL;
	VkWriteDescriptorSet *o = malloc(n * sizeof(*o) + m * sizeof(VkBufferView)); if (!o) return NULL;
	VkBufferView *bv = (void *)(o + n);
	for (uint32_t i = 0; i < n; i++) {
		o[i] = w[i]; if (w[i].descriptorType != T_AS) continue;
		const VkWriteDescriptorSetAccelerationStructureKHR *as = NULL;
		for (const VkBaseInStructure *s = w[i].pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR) as = (const void *)s;
		o[i].pNext = NULL; o[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; o[i].pTexelBufferView = bv;
		for (uint32_t k = 0; k < w[i].descriptorCount; k++) *bv++ = view_of(d, as && k < as->accelerationStructureCount ? as->pAccelerationStructures[k] : VK_NULL_HANDLE);
	}
	return o;
}
static VKAPI_ATTR void VKAPI_CALL as_UpdateDescriptorSets(VkDevice dev, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *cp)
{
	xp_device *d = xp_dev_of(dev); VkWriteDescriptorSet *t = writes(d, nw, w); d->as->UpdateDescriptorSets(dev, nw, t ? t : w, nc, cp); free(t);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdPushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n, const VkWriteDescriptorSet *w)
{
	xp_device *d = xp_dev_of_cmd(c); VkWriteDescriptorSet *t = writes(d, n, w); d->as->CmdPushDescriptorSet(c, bp, l, set, n, t ? t : w); free(t);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdPushDescriptorSet2(VkCommandBuffer c, const VkPushDescriptorSetInfo *i)
{
	xp_device *d = xp_dev_of_cmd(c); VkPushDescriptorSetInfo q = *i; VkWriteDescriptorSet *t = writes(d, i->descriptorWriteCount, i->pDescriptorWrites); if (t) q.pDescriptorWrites = t;
	d->as->CmdPushDescriptorSet2(c, &q); free(t);
}
/* templates: the views stand behind the app's data */
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateDescriptorUpdateTemplate(VkDevice dev, const VkDescriptorUpdateTemplateCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
	struct xp_as *x = xp_dev_of(dev)->as; uint32_t n = ci->descriptorUpdateEntryCount, k = 0; size_t end = 0;
	for (uint32_t i = 0; i < n; i++) { const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i]; k += e->descriptorType == T_AS;
		size_t el = e->descriptorType == T_AS || e->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || e->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ? 8 : 24;	/* a handle, or an image or buffer info */
		size_t one = e->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? e->descriptorCount : e->descriptorCount ? (e->descriptorCount - 1) * e->stride + el : 0; if (e->offset + one > end) end = e->offset + one; }
	if (!k) return x->CreateDescriptorUpdateTemplate(dev, ci, a, out);
	size_t data = end; end = (end + 15) & ~(size_t)15; VkDescriptorUpdateTemplateCreateInfo c = *ci; VkDescriptorUpdateTemplateEntry *e = malloc(n * sizeof(*e)); tmpl *t = malloc(sizeof(*t) + k * sizeof(t->e[0])); VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
	if (e && t) {
		size_t at = end; t->data = (uint32_t)data; t->bytes = (uint32_t)end; t->n = 0;
		for (uint32_t i = 0; i < n; i++) { e[i] = ci->pDescriptorUpdateEntries[i]; if (e[i].descriptorType != T_AS) continue;
			t->e[t->n].off = (uint32_t)e[i].offset; t->e[t->n].stride = (uint32_t)e[i].stride; t->e[t->n++].count = e[i].descriptorCount;
			e[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; e[i].offset = at; e[i].stride = sizeof(VkBufferView); at += e[i].descriptorCount * sizeof(VkBufferView); }
		c.pDescriptorUpdateEntries = e; r = x->CreateDescriptorUpdateTemplate(dev, &c, a, out);
	}
	free(e); if (r) { free(t); return r; }
	xp_map_put(&x->tmpls, H(*out), t); atomic_fetch_add(&x->ntmpls, 1); return r;
}
static VKAPI_ATTR void VKAPI_CALL as_DestroyDescriptorUpdateTemplate(VkDevice dev, VkDescriptorUpdateTemplate h, const VkAllocationCallbacks *a)
{
	struct xp_as *x = xp_dev_of(dev)->as; if (h && atomic_load(&x->ntmpls)) { void *t = xp_map_del(&x->tmpls, H(h)); if (t) { free(t); atomic_fetch_sub(&x->ntmpls, 1); } }
	x->DestroyDescriptorUpdateTemplate(dev, h, a);
}
static void *template_data(xp_device *d, VkDescriptorUpdateTemplate h, const void *data)
{
	struct xp_as *x = d->as;
	tmpl *t = atomic_load_explicit(&x->ntmpls, memory_order_relaxed) ? xp_map_get(&x->tmpls, H(h)) : NULL; if (!t) return NULL;
	size_t m = 0; for (uint32_t i = 0; i < t->n; i++) m += t->e[i].count;
	char *o = malloc(t->bytes + m * sizeof(VkBufferView)); if (!o) return NULL;
	memcpy(o, data, t->data); VkBufferView *bv = (void *)(o + t->bytes);
	for (uint32_t i = 0; i < t->n; i++) for (uint32_t k = 0; k < t->e[i].count; k++) { VkAccelerationStructureKHR as; memcpy(&as, (const char *)data + t->e[i].off + k * (size_t)t->e[i].stride, sizeof(as)); *bv++ = view_of(d, as); }
	return o;
}
static VKAPI_ATTR void VKAPI_CALL as_UpdateDescriptorSetWithTemplate(VkDevice dev, VkDescriptorSet s, VkDescriptorUpdateTemplate h, const void *data)
{
	xp_device *d = xp_dev_of(dev); void *t = template_data(d, h, data); d->as->UpdateDescriptorSetWithTemplate(dev, s, h, t ? t : data); free(t);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdPushDescriptorSetWithTemplate(VkCommandBuffer c, VkDescriptorUpdateTemplate h, VkPipelineLayout l, uint32_t set, const void *data)
{
	xp_device *d = xp_dev_of_cmd(c); void *t = template_data(d, h, data); d->as->CmdPushDescriptorSetWithTemplate(c, h, l, set, t ? t : data); free(t);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdPushDescriptorSetWithTemplate2(VkCommandBuffer c, const VkPushDescriptorSetWithTemplateInfo *i)
{
	xp_device *d = xp_dev_of_cmd(c); VkPushDescriptorSetWithTemplateInfo q = *i; void *t = template_data(d, i->descriptorUpdateTemplate, i->pData); if (t) q.pData = t;
	d->as->CmdPushDescriptorSetWithTemplate2(c, &q); free(t);
}

/* ---- shaders and pipelines, twice ---- */
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
	struct xp_as *x = xp_dev_of(dev)->as; uint32_t *o = NULL; size_t n = 0; VkShaderModule far = VK_NULL_HANDLE;
	if (!(xpvk_caps(ci->pCode, ci->codeSize / 4) & XPC_RAYQUERY) || atomic_load(&x->far) || xpvk_ray_query(ci->pCode, ci->codeSize / 4, 1, &o, &n) != 1) return x->CreateShaderModule(dev, ci, a, out);	/* the rest of the way changes it, through addresses */
	VkShaderModuleCreateInfo c = *ci; c.pCode = o; c.codeSize = n * 4; VkResult r = x->CreateShaderModule(dev, &c, a, out); free(o); if (r) return r;
	if ((r = x->CreateShaderModule(dev, ci, a, &far))) { x->DestroyShaderModule(dev, *out, a); *out = VK_NULL_HANDLE; return r; }
	xp_map_put(&x->mods, H(*out), (void *)(uintptr_t)far); atomic_fetch_add(&x->npairs, 1); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL as_DestroyShaderModule(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks *a)
{
	struct xp_as *x = xp_dev_of(dev)->as; void *f = m && atomic_load(&x->npairs) ? xp_map_del(&x->mods, H(m)) : NULL;
	if (f) { atomic_fetch_sub(&x->npairs, 1); x->DestroyShaderModule(dev, (VkShaderModule)(uintptr_t)f, a); }
	x->DestroyShaderModule(dev, m, a);
}
static int other(struct xp_as *x, uint32_t n, const VkPipelineShaderStageCreateInfo *in, VkPipelineShaderStageCreateInfo *st)	/* the stages through addresses; 0: there is no difference */
{
	int k = 0; if (!atomic_load(&x->npairs) || n > 8) return 0;
	for (uint32_t i = 0; i < n; i++) { st[i] = in[i]; void *f = in[i].module ? xp_map_get(&x->mods, H(in[i].module)) : NULL; if (f) { st[i].module = (VkShaderModule)(uintptr_t)f; k = 1; } }
	return k;
}
static void pair(struct xp_as *x, VkPipeline p, VkPipeline far) { if (p && far) { xp_map_put(&x->pipes, H(p), (void *)(uintptr_t)far); } }
#define LONE(c) do { c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT; c.basePipelineHandle = VK_NULL_HANDLE; c.basePipelineIndex = -1; } while (0)
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	struct xp_as *x = xp_dev_of(dev)->as; VkPipelineShaderStageCreateInfo st[8]; int any = 0; for (uint32_t i = 0; i < n; i++) any |= other(x, ci[i].stageCount, ci[i].pStages, st);
	if (!any) return x->CreateGraphicsPipelines(dev, pc, n, ci, a, out);
	VkResult all = VK_SUCCESS; for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < n; i++) {
		VkGraphicsPipelineCreateInfo c = ci[i], f; int k = other(x, c.stageCount, c.pStages, st), lib = !!(c.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR);
		for (const VkBaseInStructure *s = c.pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) lib = !!(((const VkPipelineCreateFlags2CreateInfo *)s)->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR);
		LONE(c); f = c; f.pStages = st; int only = k && (lib || atomic_load(&x->far));	/* what a library is linked into cannot be told apart later */
		VkResult r = x->CreateGraphicsPipelines(dev, pc, 1, only ? &f : &c, a, &out[i]); VkPipeline o = VK_NULL_HANDLE;
		if (r) { if (!all || r < 0) all = r; if (r < 0 || ci[i].flags & VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT) break; continue; }
		if (k && !only && !x->CreateGraphicsPipelines(dev, pc, 1, &f, a, &o)) pair(x, out[i], o);
	}
	return all;
}
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateComputePipelines(VkDevice dev, VkPipelineCache pc, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	struct xp_as *x = xp_dev_of(dev)->as; VkPipelineShaderStageCreateInfo st; int any = 0; for (uint32_t i = 0; i < n; i++) any |= other(x, 1, &ci[i].stage, &st);
	if (!any) return x->CreateComputePipelines(dev, pc, n, ci, a, out);
	VkResult all = VK_SUCCESS; for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < n; i++) {
		VkComputePipelineCreateInfo c = ci[i], f; int k = other(x, 1, &c.stage, &st), only = k && atomic_load(&x->far); LONE(c); f = c; if (k) f.stage = st;
		VkResult r = x->CreateComputePipelines(dev, pc, 1, only ? &f : &c, a, &out[i]); VkPipeline o = VK_NULL_HANDLE;
		if (r) { if (!all || r < 0) all = r; if (r < 0 || ci[i].flags & VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT) break; continue; }
		if (k && !only && !x->CreateComputePipelines(dev, pc, 1, &f, a, &o)) pair(x, out[i], o);
	}
	return all;
}
static VKAPI_ATTR void VKAPI_CALL as_DestroyPipeline(VkDevice dev, VkPipeline p, const VkAllocationCallbacks *a)
{
	struct xp_as *x = xp_dev_of(dev)->as; void *f = p ? xp_map_del(&x->pipes, H(p)) : NULL; if (f) x->DestroyPipeline(dev, (VkPipeline)(uintptr_t)f, a);
	x->DestroyPipeline(dev, p, a);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	struct xp_as *x = xp_dev_of_cmd(c)->as; void *f = atomic_load_explicit(&x->far, memory_order_relaxed) ? xp_map_get(&x->pipes, H(p)) : NULL;
	x->CmdBindPipeline(c, bp, f ? (VkPipeline)(uintptr_t)f : p);
}

/* ---- barriers: builds are compute work ---- */
static VkPipelineStageFlags2 stages(VkPipelineStageFlags2 s)
{
	const VkPipelineStageFlags2 m = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_COPY_BIT_KHR;
	return s & m ? (s & ~m) | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : s;
}
static VkAccessFlags2 access_of(VkAccessFlags2 a)
{
	const VkAccessFlags2 r = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR, w = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	return (a & ~(r | w | VK_ACCESS_2_SHADER_BINDING_TABLE_READ_BIT_KHR)) | (a & r ? VK_ACCESS_2_SHADER_READ_BIT : 0) | (a & w ? VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT : 0);
}
#define COPY(T, o, n, from) T s_##o[16], *o = (n) <= 16 ? s_##o : malloc((n) * sizeof(T)); for (uint32_t i = 0; i < (n); i++) { o[i] = (from)[i]; o[i].srcAccessMask = access_of(o[i].srcAccessMask); o[i].dstAccessMask = access_of(o[i].dstAccessMask); }
#define COPY2(T, o, n, from) COPY(T, o, n, from) for (uint32_t i = 0; i < (n); i++) { o[i].srcStageMask = stages(o[i].srcStageMask); o[i].dstStageMask = stages(o[i].dstStageMask); }
#define DROP(o) if (o != s_##o) free(o)
static VKAPI_ATTR void VKAPI_CALL as_CmdPipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im)
{
	COPY(VkMemoryBarrier, om, nm, m) COPY(VkBufferMemoryBarrier, ob, nb, b)
	xp_dev_of_cmd(c)->as->CmdPipelineBarrier(c, (VkPipelineStageFlags)stages(s), (VkPipelineStageFlags)stages(t), f, nm, om, nb, ob, ni, im);
	DROP(om); DROP(ob);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdPipelineBarrier2(VkCommandBuffer c, const VkDependencyInfo *d)
{
	COPY2(VkMemoryBarrier2, om, d->memoryBarrierCount, d->pMemoryBarriers) COPY2(VkBufferMemoryBarrier2, ob, d->bufferMemoryBarrierCount, d->pBufferMemoryBarriers) COPY2(VkImageMemoryBarrier2, oi, d->imageMemoryBarrierCount, d->pImageMemoryBarriers)
	VkDependencyInfo q = *d; q.pMemoryBarriers = om; q.pBufferMemoryBarriers = ob; q.pImageMemoryBarriers = oi;
	xp_dev_of_cmd(c)->as->CmdPipelineBarrier2(c, &q);
	DROP(om); DROP(ob); DROP(oi);
}
static VKAPI_ATTR void VKAPI_CALL as_CmdWriteTimestamp(VkCommandBuffer c, VkPipelineStageFlagBits s, VkQueryPool q, uint32_t i) { xp_dev_of_cmd(c)->as->CmdWriteTimestamp(c, (VkPipelineStageFlagBits)stages(s), q, i); }
static VKAPI_ATTR void VKAPI_CALL as_CmdWriteTimestamp2(VkCommandBuffer c, VkPipelineStageFlags2 s, VkQueryPool q, uint32_t i) { xp_dev_of_cmd(c)->as->CmdWriteTimestamp2(c, stages(s), q, i); }

/* ---- not offered (their features are off), but apps look them up ---- */
static VKAPI_ATTR void VKAPI_CALL as_CmdBuildAccelerationStructuresIndirectKHR(VkCommandBuffer c, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR *i, const VkDeviceAddress *a, const uint32_t *s, const uint32_t *const *m) { ALOGE("ray tracing: indirect builds are not there"); }
static VKAPI_ATTR VkResult VKAPI_CALL as_BuildAccelerationStructuresKHR(VkDevice d, VkDeferredOperationKHR o, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR *i, const VkAccelerationStructureBuildRangeInfoKHR *const *r) { return VK_ERROR_FEATURE_NOT_PRESENT; }
static VKAPI_ATTR VkResult VKAPI_CALL as_CopyAccelerationStructureKHR(VkDevice d, VkDeferredOperationKHR o, const VkCopyAccelerationStructureInfoKHR *i) { return VK_ERROR_FEATURE_NOT_PRESENT; }
static VKAPI_ATTR VkResult VKAPI_CALL as_CopyAccelerationStructureToMemoryKHR(VkDevice d, VkDeferredOperationKHR o, const VkCopyAccelerationStructureToMemoryInfoKHR *i) { return VK_ERROR_FEATURE_NOT_PRESENT; }
static VKAPI_ATTR VkResult VKAPI_CALL as_CopyMemoryToAccelerationStructureKHR(VkDevice d, VkDeferredOperationKHR o, const VkCopyMemoryToAccelerationStructureInfoKHR *i) { return VK_ERROR_FEATURE_NOT_PRESENT; }
static VKAPI_ATTR VkResult VKAPI_CALL as_WriteAccelerationStructuresPropertiesKHR(VkDevice d, uint32_t n, const VkAccelerationStructureKHR *a, VkQueryType t, size_t b, void *p, size_t s) { return VK_ERROR_FEATURE_NOT_PRESENT; }
static VKAPI_ATTR void VKAPI_CALL as_CmdCopyAccelerationStructureToMemoryKHR(VkCommandBuffer c, const VkCopyAccelerationStructureToMemoryInfoKHR *i) { ALOGE("ray tracing: serialization is not there"); }
static VKAPI_ATTR void VKAPI_CALL as_CmdCopyMemoryToAccelerationStructureKHR(VkCommandBuffer c, const VkCopyMemoryToAccelerationStructureInfoKHR *i) { ALOGE("ray tracing: serialization is not there"); }

/* VK_KHR_deferred_host_operations, which the extension needs: nothing here is ever deferred */
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateDeferredOperationKHR(VkDevice d, const VkAllocationCallbacks *a, VkDeferredOperationKHR *o) { void *p = malloc(8); *o = (VkDeferredOperationKHR)(uintptr_t)p; return p ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY; }
static VKAPI_ATTR void VKAPI_CALL as_DestroyDeferredOperationKHR(VkDevice d, VkDeferredOperationKHR o, const VkAllocationCallbacks *a) { free((void *)(uintptr_t)o); }
static VKAPI_ATTR uint32_t VKAPI_CALL as_GetDeferredOperationMaxConcurrencyKHR(VkDevice d, VkDeferredOperationKHR o) { return 0; }
static VKAPI_ATTR VkResult VKAPI_CALL as_GetDeferredOperationResultKHR(VkDevice d, VkDeferredOperationKHR o) { return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL as_DeferredOperationJoinKHR(VkDevice d, VkDeferredOperationKHR o) { return VK_SUCCESS; }

/* ---- tables ---- */
static const struct { const char *n; PFN_vkVoidFunction f; } g_own[] = {
#define X(n) { "vk" #n, (PFN_vkVoidFunction)as_##n },
	X(CreateAccelerationStructureKHR) X(DestroyAccelerationStructureKHR) X(CmdBuildAccelerationStructuresKHR) X(CmdBuildAccelerationStructuresIndirectKHR) X(BuildAccelerationStructuresKHR)
	X(CopyAccelerationStructureKHR) X(CopyAccelerationStructureToMemoryKHR) X(CopyMemoryToAccelerationStructureKHR) X(WriteAccelerationStructuresPropertiesKHR) X(CmdCopyAccelerationStructureKHR)
	X(CmdCopyAccelerationStructureToMemoryKHR) X(CmdCopyMemoryToAccelerationStructureKHR) X(GetAccelerationStructureDeviceAddressKHR) X(CmdWriteAccelerationStructuresPropertiesKHR)
	X(GetDeviceAccelerationStructureCompatibilityKHR) X(GetAccelerationStructureBuildSizesKHR)
	X(CreateDeferredOperationKHR) X(DestroyDeferredOperationKHR) X(GetDeferredOperationMaxConcurrencyKHR) X(GetDeferredOperationResultKHR) X(DeferredOperationJoinKHR)
};
static const struct { const char *n; PFN_vkVoidFunction f; size_t next; } g_hooks[] = {
#undef X
#define X(n) { "vk" #n, (PFN_vkVoidFunction)as_##n, offsetof(struct xp_as, n) },
	NEXT(X)
#undef X
};
static int same(const char *name, const char *base)	/* with or without KHR or EXT */
{
	size_t l = strlen(base); return !strncmp(name, base, l) && (!name[l] || !strcmp(name + l, "KHR") || !strcmp(name + l, "EXT"));
}
PFN_vkVoidFunction xp_as_proc(const char *name, PFN_vkVoidFunction real)	/* real: what the driver has */
{
	for (size_t i = 0; i < sizeof(g_own) / sizeof(g_own[0]); i++) if (!strcmp(name, g_own[i].n)) return g_own[i].f;
	for (size_t i = 0; real && i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) if (same(name, g_hooks[i].n)) return g_hooks[i].f;
	return NULL;
}
/* on: the app enabled the extension; else only the way through is prepared, for what the app got from vkGetInstanceProcAddr */
int xp_as_device_init(xp_device *d, int on, PFN_vkGetDeviceProcAddr gdpa)
{
	struct xp_as *x = calloc(1, sizeof(*x)); if (!x) return -1;
	pthread_mutex_init(&x->lock, NULL); xp_map_init(&x->pools); xp_map_init(&x->tmpls); xp_map_init(&x->mods); xp_map_init(&x->pipes); x->wave = 64; atomic_store(&x->far, !!(g_rt & 4));
	for (size_t i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
		PFN_vkVoidFunction f = gdpa(d->dev, g_hooks[i].n); char n[80];
		if (!f) { strcat(strcpy(n, g_hooks[i].n), "KHR"); f = gdpa(d->dev, n); }
		if (!f) { strcat(strcpy(n, g_hooks[i].n), "EXT"); f = gdpa(d->dev, n); }
		*(PFN_vkVoidFunction *)((char *)x + g_hooks[i].next) = f;
	}
	d->as = x; x->on = on;	/* from here on lookups give the hooks */
	return 0;
}
int xp_as_on(const xp_device *d) { return d->as && d->as->on; }
void xp_as_device_destroy(xp_device *d)
{
	struct xp_as *x = d->as; if (!x) return;
	for (int i = 0; i < P_N; i++) if (x->p[i]) d->DestroyPipeline(d->dev, x->p[i], NULL);
	if (x->layout) d->DestroyPipelineLayout(d->dev, x->layout, NULL);
	if (x->none) d->DestroyBufferView(d->dev, x->none, NULL);
	if (x->abuf) d->DestroyBuffer(d->dev, x->abuf, NULL);
	if (x->amem) d->FreeMemory(d->dev, x->amem, NULL);
	pthread_mutex_destroy(&x->lock); free(x); d->as = NULL;
}
void xp_as_props(VkPhysicalDeviceAccelerationStructurePropertiesKHR *p, uint32_t per_stage, uint32_t per_set)
{
	p->maxGeometryCount = p->maxInstanceCount = (1u << 24) - 1; p->maxPrimitiveCount = (1u << 29) - 1;
	p->maxPerStageDescriptorAccelerationStructures = p->maxPerStageDescriptorUpdateAfterBindAccelerationStructures = per_stage;
	p->maxDescriptorSetAccelerationStructures = p->maxDescriptorSetUpdateAfterBindAccelerationStructures = per_set; p->minAccelerationStructureScratchOffsetAlignment = 64;
}
