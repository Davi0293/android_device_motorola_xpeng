// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_EXT_descriptor_buffer on the A660. The 863.1 driver exposes it but its A6xx half is empty: set layouts have
// size 0, vkGetDescriptorEXT writes nothing and the sets' base registers get address 0 (measured 2026-12-24).
//
// The hardware reads a normal descriptor set the same way: 64-byte descriptors in GPU memory behind a base register per
// set. So here a "descriptor buffer" layout or pipeline is a normal one to the driver, and
//   - binding offsets are those of the driver's own layout object;
//   - vkGetDescriptorEXT lets the driver write image descriptors into a set object whose CPU pointer is the app's memory,
//     and builds those of buffers itself;
//   - vkCmdSetDescriptorBufferOffsetsEXT binds a set object whose GPU address points into the app's buffer.
// These set objects are copies of a real one with those fields changed. Offsets belong to one driver build (xp_a6xx_ok).
// Not possible this way: more than 4 sets, or a 4th set together with push constants over 128 bytes (virt.c would have
// to merge sets the CPU cannot read); such pipeline layouts are refused.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { SET_CPU = 0x130, SET_GPU = 0x138, SET_BYTES = 0x140, SET_RECS = 0x148, SET_SHADOW = 0x160, SET_BUFS = 0x180, SET_OBJ = XP_SET_OBJ,
       LAYOUT_NBIND = 0x100, LAYOUT_SLOTS = 0x118, LAYOUT_BINDS = 0x178, BIND_SIZE = 0x40, BIND_OFFSET = 0x18,
       SET_LAYOUT = 0xf0, LAYOUT_LAST = 0xf0, LAYOUT_NUMS = 0xf8, LAYOUT_OBJ = 0x180, NUMS = 1 << 20 };
#define AT(p, off, type) (*(type *)((char *)(p) + (off)))
#define NTYPE 11	/* descriptor types up to INPUT_ATTACHMENT */

struct xp_dbuf {
	VkDescriptorPool pool;
	VkDescriptorSet tmpl[NTYPE];	/* a set with one descriptor of the type */
	/* What is bound for the app's memory. After a pass the driver changes the input attachments its draws used, by the set
	 * object (sets.c), but the images are not known here, the app only gave memory. So those passes are drawn without tiles
	 * (d->untiled), where the descriptors are right as they are, and the object has a layout in which every binding is empty. */
	_Alignas(16) char base[SET_OBJ], layout[LAYOUT_OBJ], empty[BIND_SIZE]; uint32_t *nums;
	VkBuffer buf; VkDeviceMemory mem;	/* for the descriptors buffer_desc() starts from */
	pthread_mutex_t lock; struct texel { uint32_t type; VkFormat format; uint32_t size, w[4]; } *texels; int ntexels;	/* type 0: storage buffer */ VkDescriptorPool *pools; int npools;	/* of embedded sampler sets */
};
typedef struct { uint64_t addr[32]; _Alignas(16) char set[2][XP_NATIVE_SETS][SET_OBJ]; } db_cmd;	/* per command buffer */

/* the driver writes one descriptor into out */
static void driver_desc(xp_device *d, VkDescriptorType type, const VkDescriptorImageInfo *ii, const VkDescriptorBufferInfo *bi, const VkBufferView *bv, void *out)
{
	_Alignas(16) char set[SET_OBJ]; uint64_t shadow[24], recs[12] = { 0 }, bufs[4];	/* the driver keeps more per descriptor: a copy, a 24-byte record, the buffer */
	memcpy(set, (void *)(uintptr_t)d->dbuf->tmpl[type], SET_OBJ);
	AT(set, SET_CPU, void *) = out; AT(set, SET_SHADOW, void *) = shadow; AT(set, SET_RECS, void *) = recs; AT(set, SET_BUFS, void *) = bufs;
	VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, (VkDescriptorSet)(uintptr_t)set, 0, 0, 1, type, ii, bi, bv };
	d->UpdateDescriptorSets(d->dev, 1, &w, 0, NULL);
}

/* The driver clamps a range to its VkBuffer, and here there are only addresses. So buffer descriptors are its own with
 * another address and size: words 1 = elements, 2 = first element behind a 64-byte aligned address (bits 16-21),
 * 4 and 5 = address. Returns the first four words for a storage buffer (type 0) or a texel buffer format. */
static const struct texel *texel_of(xp_device *d, uint32_t type, VkFormat format)
{
	struct xp_dbuf *x = d->dbuf; static _Thread_local struct texel last; static _Thread_local struct xp_dbuf *last_x;
	if (last_x == x && last.type == type && last.format == format) return &last;
	pthread_mutex_lock(&x->lock);
	struct texel *t = NULL;
	for (int i = 0; i < x->ntexels && !t; i++) if (x->texels[i].type == type && x->texels[i].format == format) t = &x->texels[i];
	if (!t) {
		uint32_t out[16] = { 0 }; VkBufferView bv = VK_NULL_HANDLE; VkDescriptorBufferInfo bi = { x->buf, 0, 768 };	/* a multiple of every element size */
		VkBufferViewCreateInfo vi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, x->buf, format, 0, 768 };
		if (!type) driver_desc(d, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi, NULL, out);
		else if (!d->CreateBufferView(d->dev, &vi, NULL, &bv)) { driver_desc(d, type, NULL, NULL, &bv, out); d->DestroyBufferView(d->dev, bv, NULL); }
		struct texel *n = out[1] ? realloc(x->texels, (x->ntexels + 1) * sizeof(*n)) : NULL;
		if (n) {
			x->texels = n; t = &n[x->ntexels++];
			*t = (struct texel){ type, format, 768 / out[1], { out[0], 0, out[2], out[3] } };
		}
	}
	if (t) { last = *t; last_x = x; }
	pthread_mutex_unlock(&x->lock);
	return t ? &last : NULL;
}

void xp_dbuf_write(xp_device *d, VkDescriptorType type, const VkDescriptorImageInfo *ii, const VkDescriptorAddressInfoEXT *a, void *out)
{
	if (type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;	/* the same, but as an input attachment the address stays out until the pass has ended */
	switch (type) {
	case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
		uint64_t n = a && a->address ? (a->range + 15) >> 4 : 0, q[2] = { 0 };
		if (n) { q[1] = a->address; q[0] = q[1] | (n < 0x1000 ? n : 0x1000) << 49; }
		memcpy(out, q, sizeof(q));
		return;
	}
	case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
		int ssbo = type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, null = !a || !a->address;
		const struct texel *t = null && !ssbo ? NULL : texel_of(d, ssbo ? 0 : type, ssbo ? VK_FORMAT_UNDEFINED : a->format);
		uint32_t w[8] = { 0 };
		if (t) {
			memcpy(w, t->w, sizeof(t->w));
			if (!null) {
				w[1] = (uint32_t)((ssbo ? (a->range + 3) & ~3ull : a->range) / t->size) & 0x3fffffff; w[2] |= (uint32_t)(a->address & 63) / t->size << 16;
				w[4] = (uint32_t)a->address & ~63u; w[5] = (uint32_t)(a->address >> 32) & 0x1ffff;
			}
		}
		memcpy(out, w, sizeof(w));
		return;
	}
	default: driver_desc(d, type, ii, NULL, NULL, out);
	}
}

void xp_dbuf_set(xp_device *d, void *s, uint64_t addr, uint64_t bytes)
{
	memcpy(s, d->dbuf->base, SET_OBJ); AT(s, SET_GPU, uint64_t) = addr; AT(s, SET_BYTES, uint64_t) = bytes;
}

static VKAPI_ATTR void VKAPI_CALL xp_GetDescriptorEXT(VkDevice dev, const VkDescriptorGetInfoEXT *i, size_t size, void *out)
{
	xp_device *d = xp_dev_of(dev); struct xp_dbuf *x = d->dbuf;
	if (!x || (uint32_t)i->type >= NTYPE || !x->tmpl[i->type]) return;
	VkDescriptorImageInfo si = { 0 };
	if (i->type == VK_DESCRIPTOR_TYPE_SAMPLER) { if (i->data.pSampler) si.sampler = *i->data.pSampler; }
	else if (i->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && i->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && i->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER && i->type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER &&
		 i->data.pSampledImage) si = *i->data.pSampledImage;	/* the union's image pointers are one */
	xp_dbuf_write(d, i->type, &si, i->data.pUniformBuffer, out);
}

int xp_dbuf_device_init(xp_device *d)
{
	struct xp_dbuf *x = calloc(1, sizeof(*x));
	if (!x || !xp_a6xx_ok) { free(x); return -1; }
	pthread_mutex_init(&x->lock, NULL);
	VkDescriptorPoolSize ps[NTYPE]; uint32_t n = 0;
	for (int t = 0; t < NTYPE; t++) if (t != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC && t != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) ps[n++] = (VkDescriptorPoolSize){ t, 1 };
	VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, n, n, ps };
	int ok = !d->CreateDescriptorPool(d->dev, &pi, NULL, &x->pool);
	for (uint32_t i = 0; ok && i < n; i++) {
		VkDescriptorSetLayoutBinding b = { 0, ps[i].type, 1, ps[i].type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_ALL };
		VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b }; VkDescriptorSetLayout l;
		if (d->CreateDescriptorSetLayout(d->dev, &li, NULL, &l)) { ok = 0; break; }
		VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, x->pool, 1, &l };
		ok = !d->AllocateDescriptorSets(d->dev, &ai, &x->tmpl[ps[i].type]);
		d->DestroyDescriptorSetLayout(d->dev, l, NULL);
	}
	if (ok) {	/* every binding number -> index 0 of a table whose only binding has no descriptors */
		x->nums = mmap(NULL, NUMS * 4ul, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (x->nums == MAP_FAILED) { x->nums = NULL; ok = 0; }
		memcpy(x->base, (void *)(uintptr_t)x->tmpl[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER], SET_OBJ); memcpy(x->layout, AT(x->base, SET_LAYOUT, void *), LAYOUT_OBJ); AT(x->base, SET_LAYOUT, void *) = x->layout;
		AT(x->layout, LAYOUT_LAST, uint32_t) = 0; AT(x->layout, LAYOUT_NUMS, void *) = x->nums; AT(x->layout, LAYOUT_BINDS, void *) = x->empty;
	}
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
		VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT };
	VkMemoryRequirements mr;
	if (ok && !(ok = !d->CreateBuffer(d->dev, &bi, NULL, &x->buf))) x->buf = VK_NULL_HANDLE;
	if (ok) {
		d->GetBufferMemoryRequirements(d->dev, x->buf, &mr);
		VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, __builtin_ctz(mr.memoryTypeBits) };
		ok = !d->AllocateMemory(d->dev, &ma, NULL, &x->mem) && !d->BindBufferMemory(d->dev, x->buf, x->mem, 0);
	}
	d->dbuf = x;
	if (!ok || !texel_of(d, 0, VK_FORMAT_UNDEFINED)) { xp_dbuf_device_destroy(d); return -1; }
	return 0;
}

void xp_dbuf_device_destroy(xp_device *d)
{
	struct xp_dbuf *x = d->dbuf;
	if (!x) return;
	if (x->pool) d->DestroyDescriptorPool(d->dev, x->pool, NULL);
	for (int i = 0; i < x->npools; i++) d->DestroyDescriptorPool(d->dev, x->pools[i], NULL);
	if (x->buf) d->DestroyBuffer(d->dev, x->buf, NULL);
	if (x->mem) d->FreeMemory(d->dev, x->mem, NULL);
	if (x->nums) munmap(x->nums, NUMS * 4ul);
	free(x->pools); free(x->texels); free(x);
	d->dbuf = NULL;
}

/* the size of a set of this layout: 64 bytes per slot */
uint32_t xp_dbuf_layout_bytes(VkDescriptorSetLayout l) { return AT(l, LAYOUT_SLOTS, uint32_t) * 64; }

/* a layout of embedded immutable samplers: a real set with them */
VkDescriptorSet xp_dbuf_embedded(xp_device *d, VkDescriptorSetLayout l, const VkDescriptorSetLayoutCreateInfo *ci)
{
	struct xp_dbuf *x = d->dbuf; VkDescriptorPool p; VkDescriptorSet s = VK_NULL_HANDLE;
	VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_SAMPLER, 0 };
	for (uint32_t i = 0; i < ci->bindingCount; i++) ps.descriptorCount += ci->pBindings[i].descriptorCount;
	VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, ps.descriptorCount ? 1 : 0, &ps };
	if (d->CreateDescriptorPool(d->dev, &pi, NULL, &p)) return s;
	VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, p, 1, &l };
	if (d->AllocateDescriptorSets(d->dev, &ai, &s)) s = VK_NULL_HANDLE;
	pthread_mutex_lock(&x->lock);
	x->pools = realloc(x->pools, (x->npools + 1) * sizeof(*x->pools)); x->pools[x->npools++] = p;	/* until the device goes */
	pthread_mutex_unlock(&x->lock);
	return s;
}

static VKAPI_ATTR void VKAPI_CALL xp_GetDescriptorSetLayoutSizeEXT(VkDevice dev, VkDescriptorSetLayout l, VkDeviceSize *sz) { *sz = xp_dbuf_layout_bytes(l); }

static VKAPI_ATTR void VKAPI_CALL xp_GetDescriptorSetLayoutBindingOffsetEXT(VkDevice dev, VkDescriptorSetLayout l, uint32_t binding, VkDeviceSize *off)
{
	uint32_t n = AT(l, LAYOUT_NBIND, uint32_t); const char *b = AT(l, LAYOUT_BINDS, const char *);
	*off = 0;
	for (uint32_t i = 0; i < n; i++, b += BIND_SIZE) if (AT(b, 0, uint32_t) == binding) { *off = AT(b, BIND_OFFSET, uint32_t); return; }
}

static db_cmd *cmd_of(VkCommandBuffer c, xp_device *d)
{
	void **p = xp_cb_dbuf(c);
	if (!p || *p) return p ? *p : NULL;
	db_cmd *x = malloc(sizeof(*x));
	if (!x) return NULL;
	memset(x->addr, 0, sizeof(x->addr));
	for (int b = 0; b < 2; b++) for (int s = 0; s < XP_NATIVE_SETS; s++) memcpy(x->set[b][s], d->dbuf->base, SET_OBJ);
	return *p = x;
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBindDescriptorBuffersEXT(VkCommandBuffer c, uint32_t n, const VkDescriptorBufferBindingInfoEXT *i)
{
	db_cmd *x = cmd_of(c, xp_dev_of_cmd(c));
	for (uint32_t k = 0; x && k < n && k < 32; k++) x->addr[k] = i[k].address;
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetDescriptorBufferOffsetsEXT(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
								     const uint32_t *idx, const VkDeviceSize *off)
{
	xp_device *d = xp_dev_of_cmd(c); db_cmd *x = cmd_of(c, d); int b = bp == VK_PIPELINE_BIND_POINT_COMPUTE;
	VkDescriptorSet h[XP_NATIVE_SETS]; uint32_t bytes[XP_NATIVE_SETS];
	if (!x || first + n > XP_NATIVE_SETS || (!b && bp != VK_PIPELINE_BIND_POINT_GRAPHICS)) return;
	xp_layout_bytes(l, first, n, bytes);
	for (uint32_t k = 0; k < n; k++) {
		char *s = x->set[b][first + k];
		AT(s, SET_GPU, uint64_t) = x->addr[idx[k] & 31] + off[k]; AT(s, SET_BYTES, uint64_t) = bytes[k];
		h[k] = (VkDescriptorSet)(uintptr_t)s;
	}
	d->CmdBindDescriptorSets(c, bp, l, first, n, h, 0, NULL);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBindDescriptorBufferEmbeddedSamplersEXT(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set)
{
	VkDescriptorSet s = xp_layout_embedded(l, set);
	if (s) xp_dev_of_cmd(c)->CmdBindDescriptorSets(c, bp, l, set, 1, &s, 0, NULL);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetDescriptorBufferOffsets2EXT(VkCommandBuffer c, const VkSetDescriptorBufferOffsetsInfoEXT *i)
{
	if (i->stageFlags & ~VK_SHADER_STAGE_COMPUTE_BIT) xp_CmdSetDescriptorBufferOffsetsEXT(c, VK_PIPELINE_BIND_POINT_GRAPHICS, i->layout, i->firstSet, i->setCount, i->pBufferIndices, i->pOffsets);
	if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) xp_CmdSetDescriptorBufferOffsetsEXT(c, VK_PIPELINE_BIND_POINT_COMPUTE, i->layout, i->firstSet, i->setCount, i->pBufferIndices, i->pOffsets);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdBindDescriptorBufferEmbeddedSamplers2EXT(VkCommandBuffer c, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT *i)
{
	if (i->stageFlags & ~VK_SHADER_STAGE_COMPUTE_BIT) xp_CmdBindDescriptorBufferEmbeddedSamplersEXT(c, VK_PIPELINE_BIND_POINT_GRAPHICS, i->layout, i->set);
	if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) xp_CmdBindDescriptorBufferEmbeddedSamplersEXT(c, VK_PIPELINE_BIND_POINT_COMPUTE, i->layout, i->set);
}

void xp_dbuf_props(VkPhysicalDeviceDescriptorBufferPropertiesEXT *p)
{
	p->combinedImageSamplerDescriptorSingleArray = VK_FALSE;	/* all textures of an array, then all samplers */
	 p->bufferlessPushDescriptors = VK_TRUE; p->allowSamplerImageViewPostSubmitCreation = VK_FALSE;
	p->descriptorBufferOffsetAlignment = 64;
	p->maxDescriptorBufferBindings = p->maxResourceDescriptorBufferBindings = p->maxSamplerDescriptorBufferBindings = 32;
	p->maxEmbeddedImmutableSamplerBindings = p->maxEmbeddedImmutableSamplers = 2032;
	p->samplerDescriptorSize = p->sampledImageDescriptorSize = p->storageImageDescriptorSize = p->inputAttachmentDescriptorSize = 64;
	p->combinedImageSamplerDescriptorSize = 128;
	p->uniformTexelBufferDescriptorSize = p->robustUniformTexelBufferDescriptorSize = p->storageTexelBufferDescriptorSize = p->robustStorageTexelBufferDescriptorSize = 64;
	p->uniformBufferDescriptorSize = p->robustUniformBufferDescriptorSize = p->storageBufferDescriptorSize = p->robustStorageBufferDescriptorSize = 64;
}

PFN_vkVoidFunction xp_dbuf_proc(const char *name)
{
	static const struct { const char *n; PFN_vkVoidFunction f; } tab[] = {
#define F(n) { "vk" #n, (PFN_vkVoidFunction)xp_##n },
		F(GetDescriptorSetLayoutSizeEXT) F(GetDescriptorSetLayoutBindingOffsetEXT) F(GetDescriptorEXT) F(CmdBindDescriptorBuffersEXT)
		F(CmdSetDescriptorBufferOffsetsEXT) F(CmdBindDescriptorBufferEmbeddedSamplersEXT) F(CmdSetDescriptorBufferOffsets2EXT)
		F(CmdBindDescriptorBufferEmbeddedSamplers2EXT)
#undef F
	};
	for (size_t i = 0; xp_a6xx_ok && i < sizeof(tab) / sizeof(tab[0]); i++) if (!strcmp(name, tab[i].n)) return tab[i].f;
	return NULL;
}
