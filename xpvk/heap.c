// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_EXT_descriptor_heap on the A660. The 863.1 driver exposes it as a shell only (2026-12-24, probes heapq and
// heaprun): descriptor sizes are 0, writing descriptors returns an error, binding a heap marks state as changed and
// nothing else, and shaders read nothing. Here
//   - a heap is a normal descriptor set whose GPU address is the app's heap (as descriptor buffers, dbuf.c), a descriptor
//     64 bytes; the resource heap is set 0, the sampler heap set 1, embedded samplers live in a set of ours, set 2;
//   - push data are push constants of a virtual pipeline layout (virt.c, set 3), which every heap pipeline gets;
//   - shaders are rewritten to index those sets (spv_heap.c). A pipeline whose shaders cannot be is not created.
// Not served: shader objects with heaps, capture and replay, Y'CbCr samplers in heaps.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include "heap.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

enum { RES_SLOTS = 1 << 20, SMP_SLOTS = 1 << 16, EMB_SLOTS = 2032, BORDERS = 64, STAGES = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT };
typedef struct { VkSamplerCreateInfo ci; VkSamplerReductionMode mode; uint32_t border; VkSampler s; } emb_sampler;
struct xp_heap {
	VkPipelineLayout pl; VkDescriptorSetLayout l[3]; VkDescriptorPool pool; VkDescriptorSet emb; atomic_int wide;	/* a shader reads more push data than its start */
	pthread_mutex_t lock; emb_sampler *es; int nes, cap;
	struct { VkSamplerCustomBorderColorCreateInfoEXT c; VkSampler s[2]; uint32_t where[2]; int on; } bc[BORDERS];	/* registered border colours, as float and as integer */
};
typedef struct { VkDeviceAddressRangeEXT r[2]; _Alignas(16) char set[2][XP_SET_OBJ]; } hp_cmd;	/* resource and sampler heap of a command buffer */

#define NEXT(n) ((PFN_vk##n)xp_virt_proc("vk" #n))

int xp_heap_device_init(xp_device *d)
{
	struct xp_heap *h = calloc(1, sizeof(*h)); if (!h || !d->dbuf || !d->std_ubo_layout) { free(h); return -1; }
	pthread_mutex_init(&h->lock, NULL); d->heap = h;
	VkDescriptorSetLayoutBinding b[3] = { { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RES_SLOTS, STAGES }, { 0, VK_DESCRIPTOR_TYPE_SAMPLER, SMP_SLOTS, STAGES }, { 0, VK_DESCRIPTOR_TYPE_SAMPLER, EMB_SLOTS, STAGES } };
	int ok = 1;
	for (int i = 0; i < 3 && ok; i++) {
		VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b[i] };
		ok = !NEXT(CreateDescriptorSetLayout)(d->dev, &li, NULL, &h->l[i]);
	}
	VkPushConstantRange pr = { STAGES, 0, XP_MAX_PUSH }; VkPipelineLayoutCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 3, h->l, 1, &pr };
	ok = ok && !NEXT(CreatePipelineLayout)(d->dev, &pi, NULL, &h->pl);
	if (ok) xp_layout_own_push(h->pl);
	VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_SAMPLER, EMB_SLOTS }; VkDescriptorPoolCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps };
	ok = ok && !d->CreateDescriptorPool(d->dev, &ci, NULL, &h->pool);
	VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, h->pool, 1, &h->l[2] };
	if (ok && !d->AllocateDescriptorSets(d->dev, &ai, &h->emb)) return 0;
	xp_heap_device_destroy(d); return -1;
}
void xp_heap_device_destroy(xp_device *d)	/* before virt.c frees its layouts */
{
	struct xp_heap *h = d->heap; if (!h) return;
	for (int i = 0; i < h->nes; i++) d->DestroySampler(d->dev, h->es[i].s, NULL);
	for (int i = 0; i < 2 * BORDERS; i++) if (h->bc[i / 2].s[i & 1]) d->DestroySampler(d->dev, h->bc[i / 2].s[i & 1], NULL);
	if (h->pool) d->DestroyDescriptorPool(d->dev, h->pool, NULL);
	for (int i = 0; i < 3; i++) if (h->l[i]) NEXT(DestroyDescriptorSetLayout)(d->dev, h->l[i], NULL);
	free(h->es); free(h); d->heap = NULL;
}

int xp_heap_wide(xp_device *d) { return d->heap && atomic_load_explicit(&d->heap->wide, memory_order_acquire); }

void xp_heap_props(VkBaseOutStructure *s)
{
	VkPhysicalDeviceDescriptorHeapPropertiesEXT *p = (void *)s;
	p->samplerHeapAlignment = p->resourceHeapAlignment = 64;
	p->maxSamplerHeapSize = (VkDeviceSize)SMP_SLOTS * 64; p->maxResourceHeapSize = (VkDeviceSize)RES_SLOTS * 64;
	p->minSamplerHeapReservedRange = p->minSamplerHeapReservedRangeWithEmbedded = p->minResourceHeapReservedRange = 0;
	p->samplerDescriptorSize = p->imageDescriptorSize = p->bufferDescriptorSize = 64;
	p->samplerDescriptorAlignment = p->imageDescriptorAlignment = p->bufferDescriptorAlignment = 64;
	p->maxPushDataSize = XP_MAX_PUSH; p->imageCaptureReplayOpaqueDataSize = 0; p->maxDescriptorHeapEmbeddedSamplers = EMB_SLOTS; p->samplerYcbcrConversionCount = 1;
	p->sparseDescriptorHeaps = p->protectedDescriptorHeaps = VK_FALSE;
}
static VKAPI_ATTR VkDeviceSize VKAPI_CALL xp_GetPhysicalDeviceDescriptorSizeEXT(VkPhysicalDevice pd, VkDescriptorType t) { return 64; }

/* ---------------- descriptors ---------------- */

/* A sampler's custom border colour is an entry of a table of the driver, which goes away with the sampler. The driver's
 * own functions to register colours are shells, too: a colour is registered as a sampler that stays, and descriptors with
 * its index point at its entry (bits 7 to 31 of word 2, A6XX_TEX_SAMP_2_BCOLOR). */
enum { BC_WORD = 2, BC_MASK = 0xffffff80u };
static const void *find(const void *chain, VkStructureType t) { for (const VkBaseInStructure *s = chain; s; s = s->pNext) if (s->sType == t) return s; return NULL; }
static VkResult new_sampler(xp_device *d, const VkSamplerCreateInfo *s, VkSampler *out, uint32_t *where)
{
	const VkSamplerCustomBorderColorIndexCreateInfoEXT *ix = find(s->pNext, VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_INDEX_CREATE_INFO_EXT); struct xp_heap *h = d->heap;
	VkSamplerCreateInfo c = *s; VkSamplerCustomBorderColorCreateInfoEXT col; *where = 0;
	if (ix && ix->index < BORDERS && h->bc[ix->index].on) {
		*where = h->bc[ix->index].where[s->borderColor == VK_BORDER_COLOR_INT_CUSTOM_EXT];
		if (!find(s->pNext, VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT)) { col = h->bc[ix->index].c; col.pNext = s->pNext; c.pNext = &col; }
	}
	return d->CreateSampler(d->dev, &c, NULL, out);
}
static VKAPI_ATTR VkResult VKAPI_CALL xp_RegisterCustomBorderColorEXT(VkDevice dev, const VkSamplerCustomBorderColorCreateInfoEXT *b, VkBool32 want, uint32_t *index)
{
	xp_device *d = xp_dev_of(dev); struct xp_heap *h = d->heap; uint32_t i = 0; _Alignas(64) uint32_t w[16]; VkResult r = VK_ERROR_TOO_MANY_OBJECTS;
	VkSamplerCustomBorderColorCreateInfoEXT c = *b; c.pNext = NULL; VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, &c };
	si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
	pthread_mutex_lock(&h->lock);
	if (want) i = *index; else while (i < BORDERS && h->bc[i].on) i++;
	for (int k = 0; k < 2 && i < BORDERS && (!h->bc[i].on || k); k++) {	/* which of the two is meant is known when a sampler uses it */
		si.borderColor = k ? VK_BORDER_COLOR_INT_CUSTOM_EXT : VK_BORDER_COLOR_FLOAT_CUSTOM_EXT; VkDescriptorImageInfo ii = { VK_NULL_HANDLE };
		VkResult e = d->CreateSampler(dev, &si, NULL, &ii.sampler); if (e) { if (!h->bc[i].on) r = e; continue; }
		xp_dbuf_write(d, VK_DESCRIPTOR_TYPE_SAMPLER, &ii, NULL, w); r = VK_SUCCESS;
		h->bc[i].c = c; h->bc[i].s[k] = ii.sampler; h->bc[i].where[k] = w[BC_WORD] & BC_MASK; h->bc[i].on = 1; *index = i;
	}
	pthread_mutex_unlock(&h->lock);
	return r;
}
static VKAPI_ATTR void VKAPI_CALL xp_UnregisterCustomBorderColorEXT(VkDevice dev, uint32_t i)
{
	xp_device *d = xp_dev_of(dev); struct xp_heap *h = d->heap; pthread_mutex_lock(&h->lock);
	if (i < BORDERS && h->bc[i].on) { for (int k = 0; k < 2; k++) d->DestroySampler(dev, h->bc[i].s[k], NULL); memset(&h->bc[i], 0, sizeof(h->bc[i])); }
	pthread_mutex_unlock(&h->lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_WriteSamplerDescriptorsEXT(VkDevice dev, uint32_t n, const VkSamplerCreateInfo *s, const VkHostAddressRangeEXT *to)
{
	xp_device *d = xp_dev_of(dev);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t w; VkDescriptorImageInfo ii = { VK_NULL_HANDLE }; VkResult r = new_sampler(d, &s[i], &ii.sampler, &w);
		if (r) return r;
		xp_dbuf_write(d, VK_DESCRIPTOR_TYPE_SAMPLER, &ii, NULL, to[i].address);
		if (w) { uint32_t *o = to[i].address; o[BC_WORD] = (o[BC_WORD] & ~BC_MASK) | w; }
		d->DestroySampler(dev, ii.sampler, NULL);	/* the descriptor has all there is to it */
	}
	return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_WriteResourceDescriptorsEXT(VkDevice dev, uint32_t n, const VkResourceDescriptorInfoEXT *r, const VkHostAddressRangeEXT *to)
{
	xp_device *d = xp_dev_of(dev);
	for (uint32_t i = 0; i < n; i++) switch (r[i].type) {
	case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: {
		const VkImageDescriptorInfoEXT *im = r[i].data.pImage; VkDescriptorImageInfo ii = { VK_NULL_HANDLE, VK_NULL_HANDLE, im ? im->layout : VK_IMAGE_LAYOUT_GENERAL };
		if (im) { VkResult e = d->CreateImageView(dev, im->pView, NULL, &ii.imageView); if (e) return e; if (d->degamma) xp_yuv_view(im->pView, ii.imageView); }
		xp_dbuf_write(d, r[i].type, &ii, NULL, to[i].address);
		if (im) d->DestroyImageView(dev, ii.imageView, NULL);
		break; }
	case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
		const VkTexelBufferDescriptorInfoEXT *t = r[i].data.pTexelBuffer; VkDescriptorAddressInfoEXT a = { VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT };
		if (t) { a.address = t->addressRange.address; a.range = t->addressRange.size; a.format = t->format; }
		xp_dbuf_write(d, r[i].type, NULL, &a, to[i].address);
		break; }
	case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
		const VkDeviceAddressRangeEXT *b = r[i].data.pAddressRange; VkDescriptorAddressInfoEXT a = { VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT };
		if (b) { a.address = b->address; a.range = b->size; }
		xp_dbuf_write(d, r[i].type, NULL, &a, to[i].address);
		break; }
	default: return VK_ERROR_VALIDATION_FAILED_EXT;
	}
	return VK_SUCCESS;
}

/* the slot of an embedded sampler: the same state gets the same one */
static uint32_t embed(void *ctx, const VkSamplerCreateInfo *s)
{
	xp_device *d = ctx; struct xp_heap *h = d->heap; emb_sampler e; int i; uint32_t bc; memset(&e, 0, sizeof(e));
	e.ci.sType = s->sType; memcpy((char *)&e.ci + offsetof(VkSamplerCreateInfo, flags), (const char *)s + offsetof(VkSamplerCreateInfo, flags), offsetof(VkSamplerCreateInfo, unnormalizedCoordinates) + 4 - offsetof(VkSamplerCreateInfo, flags));
	for (const VkBaseInStructure *p = s->pNext; p; p = p->pNext) {
		if (p->sType == VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO) e.mode = ((const VkSamplerReductionModeCreateInfo *)p)->reductionMode;
		if (p->sType == VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_INDEX_CREATE_INFO_EXT) e.border = ((const VkSamplerCustomBorderColorIndexCreateInfoEXT *)p)->index + 1;
	}
	pthread_mutex_lock(&h->lock);
	for (i = 0; i < h->nes; i++) if (!memcmp(&h->es[i], &e, offsetof(emb_sampler, s))) goto out;
	if (i == EMB_SLOTS || new_sampler(d, s, &e.s, &bc)) { ALOGE("embedded sampler %d not made", i); i = 0; goto out; }
	if (h->nes == h->cap) { h->cap = h->cap ? h->cap * 2 : 16; h->es = realloc(h->es, h->cap * sizeof(*h->es)); }
	h->es[h->nes++] = e;
	VkDescriptorImageInfo ii = { e.s }; VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, h->emb, 0, i, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &ii };
	d->UpdateDescriptorSets(d->dev, 1, &w, 0, NULL);
out:	pthread_mutex_unlock(&h->lock);
	return i;
}

/* ---------------- commands ---------------- */

static void bind(xp_device *d, VkCommandBuffer c, hp_cmd *x, int smp)
{
	struct xp_heap *h = d->heap; xp_dbuf_set(d, x->set[smp], x->r[smp].address, x->r[smp].size);
	VkDescriptorSet s[2] = { (VkDescriptorSet)(uintptr_t)x->set[smp], h->emb };
	for (int b = 0; b < 2; b++) d->CmdBindDescriptorSets(c, b ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, h->pl, smp, 1 + smp, s, 0, NULL);
	d->CmdPushConstants(c, h->pl, STAGES, 8 + 8 * smp, 8, &x->r[smp].address);
}
static void bind_heap(VkCommandBuffer c, const VkBindHeapInfoEXT *i, int smp)
{
	xp_device *d = xp_dev_of_cmd(c); void **p = xp_cb_heap(c); if (!p || !d->heap) return;
	if (!*p && !posix_memalign(p, 16, sizeof(hp_cmd))) memset(*p, 0, sizeof(hp_cmd));
	hp_cmd *x = *p; if (!x) return;
	x->r[smp] = i->heapRange; bind(d, c, x, smp);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdBindResourceHeapEXT(VkCommandBuffer c, const VkBindHeapInfoEXT *i) { bind_heap(c, i, 0); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdBindSamplerHeapEXT(VkCommandBuffer c, const VkBindHeapInfoEXT *i) { bind_heap(c, i, 1); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDataEXT(VkCommandBuffer c, const VkPushDataInfoEXT *i)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (d->heap) xp_push_data(c, d->heap->pl, i->offset, (uint32_t)i->data.size, i->data.address, xp_heap_wide(d));
}
static VKAPI_ATTR VkResult VKAPI_CALL xp_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi)
{
	VkResult r = NEXT(BeginCommandBuffer)(c, bi); void **p = xp_cb_heap(c); if (p && *p) memset(((hp_cmd *)*p)->r, 0, sizeof(((hp_cmd *)*p)->r));
	for (const VkBaseInStructure *s = !r && bi->pInheritanceInfo ? bi->pInheritanceInfo->pNext : NULL; s; s = s->pNext)	/* only secondary command buffers have it */
		if (s->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT) {
			const VkCommandBufferInheritanceDescriptorHeapInfoEXT *h = (const void *)s;
			if (h->pResourceHeapBindInfo) bind_heap(c, h->pResourceHeapBindInfo, 0);
			if (h->pSamplerHeapBindInfo) bind_heap(c, h->pSamplerHeapBindInfo, 1);
		}
	return r;
}
/* The heaps of the primary stay bound if the secondaries inherited them; bound again they do no harm otherwise. */
static VKAPI_ATTR void VKAPI_CALL xp_CmdExecuteCommands(VkCommandBuffer c, uint32_t n, const VkCommandBuffer *s)
{
	NEXT(CmdExecuteCommands)(c, n, s);
	xp_device *d = xp_dev_of_cmd(c); void **p = xp_cb_heap(c); hp_cmd *x = p && d->heap ? *p : NULL;
	for (int i = 0; i < 2 && x; i++) if (x->r[i].address) bind(d, c, x, i);
}

/* ---------------- pipelines ---------------- */

/* The app's chains are changed for the driver call and put back afterwards. */
typedef struct { struct { uint64_t *at, was; } p[64]; int n; VkShaderModule mod[8]; int nmod; VkPipelineShaderStageCreateInfo st[8]; } fix;
static int save(fix *f, void *at) { if (f->n == 64) return -1; f->p[f->n].at = at; f->p[f->n++].was = *(uint64_t *)at; return 0; }
static int drop(fix *f, const void **head, VkStructureType t)
{
	while (*head && ((const VkBaseInStructure *)*head)->sType == t) *head = ((const VkBaseInStructure *)*head)->pNext;
	for (VkBaseOutStructure *s = (void *)*head; s; s = s->pNext) while (s->pNext && s->pNext->sType == t) { if (save(f, &s->pNext)) return -1; s->pNext = s->pNext->pNext; }
	return 0;
}

/* 1: a heap pipeline (its flag is off now), 0: another one */
static int heap_flag(fix *f, const void *chain)
{
	VkPipelineCreateFlags2CreateInfo *x = (void *)find(chain, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO);
	if (!x || !(x->flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT) || save(f, &x->flags)) return 0;
	x->flags &= ~(VkPipelineCreateFlags2)VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT; return 1;
}
static VkResult stage(xp_device *d, fix *f, const VkPipelineShaderStageCreateInfo *in, VkPipelineShaderStageCreateInfo *out)
{
	const uint32_t *code = NULL; size_t nw = 0; *out = *in;
	const VkShaderModuleCreateInfo *inl = in->module ? NULL : find(in->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
	const VkShaderDescriptorSetAndBindingMappingInfoEXT *mi = find(in->pNext, VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT);
	if (inl) { code = inl->pCode; nw = inl->codeSize / 4; } else if (!in->module || !xp_module_code(in->module, &code, &nw)) return VK_SUCCESS;	/* an identifier only */
	uint32_t *o; size_t on; const char *why = ""; int wide = 0, r = xpvk_heap(code, nw, mi, embed, d, &o, &on, &wide, &why);
	if (wide) atomic_store(&d->heap->wide, 1);
	if (r < 0) { ALOGE("descriptor heap: shader not supported: %s", why); return VK_ERROR_INITIALIZATION_FAILED; }
	if (drop(f, &out->pNext, VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT)) return VK_ERROR_OUT_OF_HOST_MEMORY;
	if (!r) return VK_SUCCESS;
	VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, on * 4, o }; VkResult e = NEXT(CreateShaderModule)(d->dev, &ci, NULL, &out->module); free(o);
	if (e) return e;
	f->mod[f->nmod++] = out->module; if (in->module) xp_module_inherit(d, in->module, out->module);
	return inl && drop(f, &out->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
}
static void undo(xp_device *d, fix *f) { while (f->n--) *f->p[f->n].at = f->p[f->n].was; for (int i = 0; i < f->nmod; i++) NEXT(DestroyShaderModule)(d->dev, f->mod[i], NULL); }

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	xp_device *d = xp_dev_of(dev); fix *f = d->heap ? calloc(n, sizeof(*f)) : NULL; if (!f) return NEXT(CreateGraphicsPipelines)(dev, cache, n, ci, a, out);
	VkGraphicsPipelineCreateInfo *c = malloc(n * sizeof(*c)); VkResult r = VK_SUCCESS; memcpy(c, ci, n * sizeof(*c));
	for (uint32_t i = 0; i < n && !r; i++) {
		if (!heap_flag(&f[i], c[i].pNext)) continue;
		c[i].layout = d->heap->pl;
		const VkGraphicsPipelineLibraryCreateInfoEXT *lib = find(c[i].pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
		if (lib && !(lib->flags & (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT))) continue;
		if (c[i].stageCount > 8) { r = VK_ERROR_INITIALIZATION_FAILED; break; }
		for (uint32_t k = 0; k < c[i].stageCount && !r; k++) r = stage(d, &f[i], &ci[i].pStages[k], &f[i].st[k]);
		if (c[i].stageCount) c[i].pStages = f[i].st;
	}
	if (!r) r = NEXT(CreateGraphicsPipelines)(dev, cache, n, c, a, out); else memset(out, 0, n * sizeof(*out));
	for (uint32_t i = 0; r >= 0 && i < n; i++) {	/* see dbuf.c; the flags are in the chain, heap_flag has seen them there */
		const VkPipelineCreateFlags2CreateInfo *x = find(c[i].pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO);
		if (c[i].layout == d->heap->pl && x && !(x->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) && xp_a6xx_reads_pass(out[i])) atomic_store(&d->untiled, 1);
	}
	for (uint32_t i = 0; i < n; i++) undo(d, &f[i]);
	free(c); free(f); return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateComputePipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	xp_device *d = xp_dev_of(dev); fix *f = d->heap ? calloc(n, sizeof(*f)) : NULL; if (!f) return NEXT(CreateComputePipelines)(dev, cache, n, ci, a, out);
	VkComputePipelineCreateInfo *c = malloc(n * sizeof(*c)); VkResult r = VK_SUCCESS; memcpy(c, ci, n * sizeof(*c));
	for (uint32_t i = 0; i < n && !r; i++) if (heap_flag(&f[i], c[i].pNext)) { c[i].layout = d->heap->pl; r = stage(d, &f[i], &ci[i].stage, &c[i].stage); }
	if (!r) r = NEXT(CreateComputePipelines)(dev, cache, n, c, a, out); else memset(out, 0, n * sizeof(*out));
	for (uint32_t i = 0; i < n; i++) undo(d, &f[i]);
	free(c); free(f); return r;
}

PFN_vkVoidFunction xp_heap_proc(const char *n)
{
	static const struct { const char *n; PFN_vkVoidFunction f; } tab[] = {
#define F(x) { "vk" #x, (PFN_vkVoidFunction)xp_##x },
		F(WriteSamplerDescriptorsEXT) F(RegisterCustomBorderColorEXT) F(UnregisterCustomBorderColorEXT) F(WriteResourceDescriptorsEXT) F(CmdBindResourceHeapEXT) F(CmdBindSamplerHeapEXT) F(CmdPushDataEXT) F(GetPhysicalDeviceDescriptorSizeEXT)
		F(BeginCommandBuffer) F(CmdExecuteCommands) F(CreateGraphicsPipelines) F(CreateComputePipelines)
#undef F
	};
	for (size_t i = 0; xp_a6xx_ok && i < sizeof(tab) / sizeof(tab[0]); i++) if (!strcmp(n, tab[i].n)) return tab[i].f;
	return NULL;
}
