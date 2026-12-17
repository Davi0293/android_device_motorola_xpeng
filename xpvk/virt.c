// SPDX-License-Identifier: Apache-2.0
// xpvk: descriptor-set and push-constant virtualization, shader rewriting at module/pipeline creation.
//
// A pipeline layout is "virtual" when it has more than XP_NATIVE_SETS sets or a push range past XP_NATIVE_PUSH bytes.
// Its driver layout keeps app sets 0..2 and replaces sets 3..6 with one merged set (struct xp_vdsl): app set s binding b
// becomes binding base[s] + b of driver set 3. Push constants of such a layout live in 256-byte slots of a 64 KiB
// host-visible buffer bound as a uniform buffer at binding 0 of the merged set; the slot index is the layout's only
// native push constant (4 bytes); shaders are rewritten to match (spv_remap.c).
//
// The app keeps allocating, updating and binding its own sets. When it binds sets >= 3 (or pushes constants, or binds a
// pipeline whose layout needs another set-3 representation), the command buffer's merged set is filled with
// vkUpdateDescriptorSets copies from the app's sets and bound in place of them. Merged sets and push slots belong to
// the command buffer until it is reset, freed or begun again.
//
// Layouts within the native limits are passed through; command-buffer calls only look at state once a virtual layout
// exists on the device (d->virt).
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

#define XP_MAX_DYN 32	/* dynamic offsets tracked per set */
#define XP_POOL_SETS 64
#define XP_CHUNK 65536
#define XP_VAR_CAP 16384	/* descriptor count used in a merged set for a variable-count binding */

typedef struct xp_dsl {
	VkDescriptorSetLayoutCreateFlags flags;
	uint32_t n;
	VkDescriptorSetLayoutBinding *b;
	VkDescriptorBindingFlags *bf;
	uint32_t max_binding, ndyn;
	int var_binding;	/* index into b of the variable-count binding, -1 */
	int is_push, uab;
} xp_dsl;

typedef struct xp_vdsl {
	struct xp_vdsl *next;
	int nsrc;
	VkDescriptorSetLayout src[XP_MAX_SETS - XP_VSET];	/* app layouts of sets 3..6 (key) */
	xp_dsl *srcd[XP_MAX_SETS - XP_VSET];
	int push;
	VkDescriptorSetLayout dsl;
	uint32_t base[XP_MAX_SETS - XP_VSET];
	VkDescriptorPoolSize sizes[24]; int nsizes;
	uint32_t inline_bindings;
	int uab;
	pthread_mutex_t lock;
	VkDescriptorSet *free; int nfree, capfree;
	VkDescriptorPool pool; uint32_t pool_left;
	VkDescriptorPool *pools; int npools;
} xp_vdsl;

typedef struct xp_pl {
	int nsets;
	VkDescriptorSetLayout set[XP_MAX_SETS];
	xp_dsl *dsl[XP_MAX_SETS];
	uint32_t ndyn[XP_MAX_SETS];
	int virt;
	xp_vdsl *v;
	xp_remap remap;
	int push_virt;
	VkShaderStageFlags push_stages;
	VkPipelineLayout handle;	/* driver layout (virtual layouts are rebound with it) */
} xp_pl;

typedef struct xp_chunk { struct xp_chunk *next; VkBuffer buf; VkDeviceMemory mem; uint8_t *map; } xp_chunk;

enum { K_NONE, K_NATIVE, K_VIRT };
typedef struct {
	VkDescriptorSet set[XP_MAX_SETS];	/* app sets >= XP_VSET */
	uint32_t dyn[XP_MAX_SETS][XP_MAX_DYN], ndyn[XP_MAX_SETS];
	VkPipelineLayout native_layout;	/* last layout used to bind set 3 natively */
	int pipe_kind; xp_pl *pipe_pl;
	int phys;	/* what set 3 holds now */
	VkDescriptorSet merged; xp_vdsl *merged_v; xp_chunk *merged_chunk; xp_pl *merged_pl;
} xp_bp;

typedef struct xp_cb {
	xp_device *d;
	VkCommandPool pool;
	xp_bp bp[2];
	uint8_t push[XP_MAX_PUSH];
	xp_chunk *chunk; uint32_t chunk_off, slot;	/* current push slot: chunk + slot offset */
	int have_slot;
	xp_chunk *chunks;	/* owned, returned on reset */
	struct { xp_vdsl *v; VkDescriptorSet s; } *owned; int nowned, capowned;
	VkPipeline cwe_pipe;	/* bound graphics pipeline with color write enable variants */
	uint32_t cwe_mask; int cwe_set;	/* vkCmdSetColorWriteEnableEXT state */
	VkPipeline dru_pipe;	/* bound graphics pipeline with a depth-range variant (dru.c) */
	uint32_t vp_out;	/* viewports whose depth range leaves [0, 1] (bit per viewport) */
	VkPipeline cons_pipe;	/* bound graphics pipeline with conservative variants (bary.c) */
	VkViewport vp0; int vp0_set;	/* viewport 0 as last set */
} xp_cb;

typedef struct { VkShaderModule m; uint32_t *code; size_t n; } xp_module;
/* cwe_n: attachments of a pipeline with dynamic color write enable; cwe_var[k] is the pipeline for enable mask
 * cwe_mask[k] (the app's pipeline is the all-enabled one) */
/* dru: deep copy for the depth-range variant (dru.c), made on first use: dru_var 0 not yet, 1 failed, else the variant */
typedef struct { int kind; xp_pl *pl; uint32_t cwe_n, cwe_nvar; uint32_t cwe_mask[4]; VkPipeline cwe_var[4];
	xp_dru *dru; int dru_static; _Atomic uint64_t dru_var;
	xp_dru *cons; float cons_extra; int cons_last, cons_static, ncons; VkViewport cons_vp[8]; VkPipeline cons_var[8]; } xp_pipe;
static pthread_mutex_t g_cons_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { VkDescriptorUpdateTemplateType type; uint32_t n; VkDescriptorUpdateTemplateEntry *e; VkPipelineLayout layout; uint32_t set; VkPipelineBindPoint bp; } xp_tmpl;

static xp_map g_dsls, g_pls, g_modules, g_pipes, g_cbs, g_tmpls, g_varcount;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void init_maps(void)
{
	xp_map_init(&g_dsls); xp_map_init(&g_pls); xp_map_init(&g_modules); xp_map_init(&g_pipes); xp_map_init(&g_cbs);
	xp_map_init(&g_tmpls); xp_map_init(&g_varcount);
}

#define H(x) ((uint64_t)(uintptr_t)(x))

/* Thread-local one-entry caches in front of the layout and command-buffer maps (every wrapped command looks one up;
 * the maps lock). A generation counter, bumped whenever an entry is freed, invalidates them. */
static atomic_uint g_pl_gen, g_cb_gen;
static __thread struct { uint64_t k; unsigned gen; void *v; } tl_pl, tl_cb;
static xp_pl *pl_of(VkPipelineLayout l)
{
	unsigned g = atomic_load_explicit(&g_pl_gen, memory_order_acquire);
	if (tl_pl.k == H(l) && tl_pl.gen == g && tl_pl.v) return tl_pl.v;
	xp_pl *pl = xp_map_get(&g_pls, H(l));
	if (pl) { tl_pl.k = H(l); tl_pl.gen = g; tl_pl.v = pl; }
	return pl;
}

static int is_dynamic(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC; }
static inline int bp_index(VkPipelineBindPoint bp) { return bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : -1; }
static VkPipelineBindPoint bp_of(int i) { return i ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS; }

/* ================= descriptor set layouts ================= */

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateDescriptorSetLayout(VkDevice dev, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
	xp_device *d = xp_dev_of(dev);
	VkDescriptorSetLayoutCreateInfo mci; VkDescriptorSetLayoutBinding *mtmp = NULL;
	if (xp_mut_layout(ci, &mci, &mtmp)) ci = &mci;
	VkResult r = d->CreateDescriptorSetLayout(dev, ci, a, out);
	if (r) { free(mtmp); return r; }
	xp_dsl *l = calloc(1, sizeof(*l));
	l->flags = ci->flags; l->n = ci->bindingCount; l->var_binding = -1;
	l->is_push = !!(ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT);
	l->uab = !!(ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT);
	l->b = calloc(l->n ? l->n : 1, sizeof(*l->b)); l->bf = calloc(l->n ? l->n : 1, sizeof(*l->bf));
	const VkDescriptorSetLayoutBindingFlagsCreateInfo *fl = NULL;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) fl = (const void *)s;
	/* keep bindings sorted by number (dynamic offsets follow binding order) */
	for (uint32_t i = 0; i < l->n; i++) {
		VkDescriptorSetLayoutBinding b = ci->pBindings[i];
		VkDescriptorBindingFlags f = fl && fl->bindingCount == l->n ? fl->pBindingFlags[i] : 0;
		if (b.pImmutableSamplers && (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || b.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
			VkSampler *s = malloc(sizeof(VkSampler) * (b.descriptorCount ? b.descriptorCount : 1));
			memcpy(s, b.pImmutableSamplers, sizeof(VkSampler) * b.descriptorCount); b.pImmutableSamplers = s;
		} else b.pImmutableSamplers = NULL;
		uint32_t j = i;
		while (j > 0 && l->b[j - 1].binding > b.binding) { l->b[j] = l->b[j - 1]; l->bf[j] = l->bf[j - 1]; j--; }
		l->b[j] = b; l->bf[j] = f;
		if (b.binding > l->max_binding) l->max_binding = b.binding;
		if (is_dynamic(b.descriptorType)) l->ndyn += b.descriptorCount;
	}
	for (uint32_t i = 0; i < l->n; i++) if (l->bf[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) l->var_binding = i;
	free(mtmp);
	xp_map_put(&g_dsls, H(*out), l);
	return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyDescriptorSetLayout(VkDevice dev, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	/* the app's layout stays referenced by merged layouts and pipeline layouts: keep our description; only the driver
	 * object goes (a merged layout is its own driver object) */
	d->DestroyDescriptorSetLayout(dev, l, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_AllocateDescriptorSets(VkDevice dev, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->AllocateDescriptorSets(dev, ai, out);
	if (r) return r;
	const VkDescriptorSetVariableDescriptorCountAllocateInfo *vc = NULL;
	for (const VkBaseInStructure *s = ai->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO) vc = (const void *)s;
	for (uint32_t i = 0; i < ai->descriptorSetCount; i++) {
		xp_dsl *l = xp_map_get(&g_dsls, H(ai->pSetLayouts[i]));
		if (l && l->var_binding >= 0)
			xp_map_put(&g_varcount, H(out[i]), (void *)(uintptr_t)(vc && vc->descriptorSetCount == ai->descriptorSetCount ? vc->pDescriptorCounts[i] : 0));
	}
	return VK_SUCCESS;
}

/* ================= merged layouts ================= */

static void add_size(xp_vdsl *v, VkDescriptorType t, uint32_t n)
{
	for (int i = 0; i < v->nsizes; i++) if (v->sizes[i].type == t) { v->sizes[i].descriptorCount += n; return; }
	if (v->nsizes < 24) v->sizes[v->nsizes++] = (VkDescriptorPoolSize){ t, n };
}

static uint32_t merged_count(const xp_dsl *l, uint32_t i)
{
	uint32_t c = l->b[i].descriptorCount;
	if ((int)i == l->var_binding && c > XP_VAR_CAP) c = XP_VAR_CAP;
	return c;
}

static xp_vdsl *get_vdsl(xp_device *d, int nsrc, const VkDescriptorSetLayout *src, xp_dsl *const *srcd, int push)
{
	pthread_mutex_lock(&d->lock);
	for (xp_vdsl *v = d->vdsls; v; v = v->next)
		if (v->nsrc == nsrc && v->push == push && !memcmp(v->srcd, srcd, nsrc * sizeof(*srcd))) { pthread_mutex_unlock(&d->lock); return v; }
	xp_vdsl *v = calloc(1, sizeof(*v));
	v->nsrc = nsrc; v->push = push; memcpy(v->src, src, nsrc * sizeof(*src)); memcpy(v->srcd, srcd, nsrc * sizeof(*srcd));
	pthread_mutex_init(&v->lock, NULL);
	uint32_t nb = push ? 1 : 0, next = push ? 1 : 0;
	for (int s = 0; s < nsrc; s++) { v->base[s] = next; next += srcd[s]->max_binding + 1; nb += srcd[s]->n; if (srcd[s]->uab) v->uab = 1; }
	VkDescriptorSetLayoutBinding *b = calloc(nb ? nb : 1, sizeof(*b));
	VkDescriptorBindingFlags *bf = calloc(nb ? nb : 1, sizeof(*bf));
	uint32_t k = 0;
	if (push) { b[k] = (VkDescriptorSetLayoutBinding){ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL }; add_size(v, b[k].descriptorType, 1); k++; }
	for (int s = 0; s < nsrc; s++) {
		const xp_dsl *l = srcd[s];
		for (uint32_t i = 0; i < l->n; i++) {
			b[k] = l->b[i]; b[k].binding += v->base[s]; b[k].descriptorCount = merged_count(l, i);
			bf[k] = l->bf[i] & ~VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
			if (b[k].descriptorCount) {
				if (b[k].descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) v->inline_bindings++;
				add_size(v, b[k].descriptorType, b[k].descriptorCount);
			}
			k++;
		}
	}
	VkDescriptorSetLayoutBindingFlagsCreateInfo fci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, nb, bf };
	VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fci,
		v->uab ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0, nb, b };
	VkResult r = d->CreateDescriptorSetLayout(d->dev, &ci, NULL, &v->dsl);
	free(b); free(bf);
	if (r) { ALOGE("merged set layout: %d", r); free(v); pthread_mutex_unlock(&d->lock); return NULL; }
	v->next = d->vdsls; d->vdsls = v;
	pthread_mutex_unlock(&d->lock);
	return v;
}

static VkDescriptorSet vdsl_alloc(xp_device *d, xp_vdsl *v)
{
	VkDescriptorSet s = VK_NULL_HANDLE;
	pthread_mutex_lock(&v->lock);
	if (v->nfree) { s = v->free[--v->nfree]; pthread_mutex_unlock(&v->lock); return s; }
	if (!v->pool_left) {
		VkDescriptorPoolSize sz[24];
		for (int i = 0; i < v->nsizes; i++) { sz[i] = v->sizes[i]; sz[i].descriptorCount *= XP_POOL_SETS; }
		VkDescriptorPoolInlineUniformBlockCreateInfo iub = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO, NULL, v->inline_bindings * XP_POOL_SETS };
		VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, v->inline_bindings ? &iub : NULL,
			v->uab ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0, XP_POOL_SETS, v->nsizes, sz };
		VkDescriptorPool p;
		if (d->CreateDescriptorPool(d->dev, &pci, NULL, &p)) { pthread_mutex_unlock(&v->lock); return VK_NULL_HANDLE; }
		v->pools = realloc(v->pools, (v->npools + 1) * sizeof(*v->pools)); v->pools[v->npools++] = p;
		v->pool = p; v->pool_left = XP_POOL_SETS;
	}
	VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, v->pool, 1, &v->dsl };
	if (d->AllocateDescriptorSets(d->dev, &ai, &s) == VK_SUCCESS) v->pool_left--;
	else { s = VK_NULL_HANDLE; v->pool_left = 0; }
	pthread_mutex_unlock(&v->lock);
	return s;
}

static void vdsl_release(xp_vdsl *v, VkDescriptorSet s)
{
	pthread_mutex_lock(&v->lock);
	if (v->nfree == v->capfree) { v->capfree = v->capfree ? v->capfree * 2 : 64; v->free = realloc(v->free, v->capfree * sizeof(*v->free)); }
	v->free[v->nfree++] = s;
	pthread_mutex_unlock(&v->lock);
}

/* ================= pipeline layouts ================= */

static VkDescriptorSetLayout empty_dsl(xp_device *d)
{
	static VkDescriptorSetLayout e;	/* per process; one device in practice */
	static VkDevice owner;
	if (e && owner == d->dev) return e;
	VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	d->CreateDescriptorSetLayout(d->dev, &ci, NULL, &e); owner = d->dev;
	return e;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineLayout *out)
{
	xp_device *d = xp_dev_of(dev);
	uint32_t push_end = 0; VkShaderStageFlags push_stages = 0;
	for (uint32_t i = 0; i < ci->pushConstantRangeCount; i++) {
		uint32_t e = ci->pPushConstantRanges[i].offset + ci->pPushConstantRanges[i].size;
		if (e > push_end) push_end = e;
		push_stages |= ci->pPushConstantRanges[i].stageFlags;
	}
	int push_virt = push_end > XP_NATIVE_PUSH && d->std_ubo_layout;
	int nsets = ci->setLayoutCount;
	if (nsets > XP_MAX_SETS) return VK_ERROR_INITIALIZATION_FAILED;
	xp_pl *pl = calloc(1, sizeof(*pl));
	pl->nsets = nsets; pl->push_virt = push_virt; pl->push_stages = push_stages;
	for (int s = 0; s < nsets; s++) {
		pl->set[s] = ci->pSetLayouts[s];
		pl->dsl[s] = xp_map_get(&g_dsls, H(ci->pSetLayouts[s]));
		pl->ndyn[s] = pl->dsl[s] ? pl->dsl[s]->ndyn : 0;
	}
	if (nsets <= XP_NATIVE_SETS && !push_virt) {
		VkResult r = d->CreatePipelineLayout(dev, ci, a, out);
		if (r) { free(pl); return r; }
		xp_map_put(&g_pls, H(*out), pl);
		return VK_SUCCESS;
	}
	/* virtual */
	for (int s = XP_VSET; s < nsets; s++) if (!pl->dsl[s]) { free(pl); return VK_ERROR_INITIALIZATION_FAILED; }
	int nsrc = nsets > XP_VSET ? nsets - XP_VSET : 0;
	pl->v = get_vdsl(d, nsrc, pl->set + XP_VSET, pl->dsl + XP_VSET, push_virt);
	if (!pl->v) { free(pl); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
	VkDescriptorSetLayout sl[XP_NATIVE_SETS];
	for (int s = 0; s < XP_VSET; s++) sl[s] = s < nsets ? pl->set[s] : empty_dsl(d);
	sl[XP_VSET] = pl->v->dsl;
	VkPipelineLayoutCreateInfo c = *ci;
	c.setLayoutCount = XP_NATIVE_SETS; c.pSetLayouts = sl;
	VkPushConstantRange idx_range = { push_stages, 0, 4 };	/* the slot index (spv_remap.c) */
	if (push_virt) { c.pushConstantRangeCount = 1; c.pPushConstantRanges = &idx_range; }
	VkResult r = d->CreatePipelineLayout(dev, &c, a, out);
	if (r) { free(pl); return r; }
	pl->virt = 1;
	pl->remap.nsets = nsets; pl->remap.push_binding = push_virt ? 0 : -1;
	for (int s = XP_VSET; s < nsets; s++) pl->remap.base[s] = pl->v->base[s - XP_VSET];
	xp_map_put(&g_pls, H(*out), pl);
	pl->handle = *out;
	if (!atomic_exchange(&d->virt, 1) && g_log) xp_log("virtual pipeline layouts in use (%d sets, %u push bytes)", nsets, push_end);
	return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyPipelineLayout(VkDevice dev, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	xp_pl *pl = xp_map_get(&g_pls, H(l));
	if (pl && pl->virt) return;	/* kept: command buffers rebind set 3 with it; freed with the device */
	if (pl) { xp_map_del(&g_pls, H(l)); atomic_fetch_add(&g_pl_gen, 1); free(pl); }
	d->DestroyPipelineLayout(dev, l, a);
}

/* ================= shader modules and pipelines ================= */

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
	xp_device *d = xp_dev_of(dev);
	uint32_t *lo = NULL, *hs = NULL; size_t lon = 0, hsn = 0;
	VkShaderModuleCreateInfo c = *ci;
	if (xpvk_strip_hints(c.pCode, c.codeSize / 4, &hs, &hsn) == 1) { c.pCode = hs; c.codeSize = hsn * 4; }
	if (xpvk_lower_8bit(c.pCode, c.codeSize / 4, &lo, &lon) == 1) { c.pCode = lo; c.codeSize = lon * 4; }
	VkResult r = d->CreateShaderModule(dev, &c, a, out);
	if (r == VK_SUCCESS) {
		xp_module *m = malloc(sizeof(*m));
		m->m = *out; m->n = c.codeSize / 4;
		m->code = malloc(c.codeSize); memcpy(m->code, c.pCode, c.codeSize);
		xp_map_put(&g_modules, H(*out), m);
	}
	free(lo); free(hs);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyShaderModule(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	xp_module *x = xp_map_del(&g_modules, H(m));
	if (x) { free(x->code); free(x); }
	d->DestroyShaderModule(dev, m, a);
}

/* Prepare the shader stages of one pipeline: inline module code (VkShaderModuleCreateInfo in the stage's pNext) gets
 * the 8-bit lowering; virtual layouts get the set/push remap. Rewritten code goes into a temporary module; an inline
 * create info is unlinked from the app's chain for the driver call (restored afterwards), since the driver must not
 * see both a module and inline code. */
typedef struct {
	VkPipelineShaderStageCreateInfo st[8];
	VkShaderModule tmp[8]; int ntmp;
	uint32_t *bufs[26]; int nbufs;
	VkBaseOutStructure *unlinked_pred[9]; const void *unlinked_next[9]; int nunlinked;
} stage_fix;

static VkShaderModule tmp_module(xp_device *d, stage_fix *f, const uint32_t *code, size_t nw)
{
	VkShaderModuleCreateInfo mci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, nw * 4, code };
	VkShaderModule tm;
	if (d->CreateShaderModule(d->dev, &mci, NULL, &tm)) return VK_NULL_HANDLE;
	f->tmp[f->ntmp++] = tm;
	return tm;
}

/* the stage now uses a module: its inline VkShaderModuleCreateInfo (if still chained) is unlinked for the driver call */
static void unlink_inline(stage_fix *f, VkPipelineShaderStageCreateInfo *st)
{
	const VkBaseInStructure *head = st->pNext;
	if (head && head->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) { st->pNext = head->pNext; return; }
	for (VkBaseOutStructure *p = (void *)head; p && p->pNext; p = p->pNext)
		if (p->pNext->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
			f->unlinked_pred[f->nunlinked] = p; f->unlinked_next[f->nunlinked++] = p->pNext;
			p->pNext = p->pNext->pNext;
			return;
		}
}

/* VK_KHR_fragment_shader_barycentric (bary.c): fragment shader rewritten, geometry shader added */
static int fix_bary(xp_device *d, stage_fix *f, uint32_t *n, const uint32_t *const *code, const size_t *nw, VkPrimitiveTopology topo)
{
	int vs = -1, fs = -1;
	for (uint32_t i = 0; i < *n; i++) {
		VkShaderStageFlagBits s = f->st[i].stage;
		if (s == VK_SHADER_STAGE_VERTEX_BIT) vs = i;
		else if (s == VK_SHADER_STAGE_FRAGMENT_BIT) fs = i;
		else return 0;	/* own geometry / tessellation stages */
	}
	if (vs < 0 || fs < 0 || !code[fs] || !code[vs] || *n >= 8 || !xp_spv_has_cap(code[fs], nw[fs], 5284 /* FragmentBarycentricKHR */)) return 0;
	uint32_t *nf, *gs; size_t nfn, gsn;
	if (xpvk_bary(code[vs], nw[vs], f->st[vs].pName, code[fs], nw[fs], f->st[fs].pName, topo, &nf, &nfn, &gs, &gsn)) {
		xp_log("barycentric: pipeline not supported, left as it is");
		return 0;
	}
	f->bufs[f->nbufs++] = nf; f->bufs[f->nbufs++] = gs;
	VkShaderModule fm = tmp_module(d, f, nf, nfn), gm = fm ? tmp_module(d, f, gs, gsn) : VK_NULL_HANDLE;
	if (!gm) return -1;
	unlink_inline(f, &f->st[fs]);
	f->st[fs].module = fm;
	f->st[*n] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gm, "main", NULL };
	(*n)++;
	return 1;
}

static int fix_stages(xp_device *d, const VkPipelineShaderStageCreateInfo *in, uint32_t *pn, xp_pl *pl, stage_fix *f, VkPrimitiveTopology topo)
{
	uint32_t n = *pn;
	if (n > 8) return 0;
	int any = 0;
	const uint32_t *fcode[8] = { 0 }; size_t fnw[8] = { 0 };
	for (uint32_t i = 0; i < n; i++) {
		f->st[i] = in[i];
		const uint32_t *code = NULL; size_t nw = 0; int ch = 0;
		const VkShaderModuleCreateInfo *inl = NULL;
		for (const VkBaseInStructure *s = in[i].pNext; s; s = s->pNext)
			if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) inl = (const void *)s;
		if (in[i].module) {
			xp_module *m = xp_map_get(&g_modules, H(in[i].module));
			if (!m) continue;
			fcode[i] = m->code; fnw[i] = m->n;
			if (!pl || !pl->virt) continue;
			code = m->code; nw = m->n;
		} else if (inl) {
			code = inl->pCode; nw = inl->codeSize / 4;
			uint32_t *lo; size_t lon;
			if (xpvk_strip_hints(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if (xpvk_lower_8bit(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
		} else continue;
		if (pl && pl->virt) {
			uint32_t *rm; size_t rmn;
			if (xpvk_remap(code, nw, &pl->remap, &rm, &rmn) == 1) { f->bufs[f->nbufs++] = rm; code = rm; nw = rmn; ch = 1; }
		}
		fcode[i] = code; fnw[i] = nw;
		if (!ch) continue;
		VkShaderModule tm = tmp_module(d, f, code, nw);
		if (!tm) return -1;
		f->st[i].module = tm;
		if (inl) {
			if (in[i].pNext == (const void *)inl) f->st[i].pNext = inl->pNext;
			else for (VkBaseOutStructure *p = (void *)in[i].pNext; p; p = p->pNext)
				if (p->pNext == (const void *)inl) {
					f->unlinked_pred[f->nunlinked] = p; f->unlinked_next[f->nunlinked++] = inl;
					p->pNext = (void *)inl->pNext;
					break;
				}
		}
		any = 1;
	}
	if (d->bary) {
		int b = fix_bary(d, f, &n, fcode, fnw, topo);
		if (b < 0) return -1;
		if (b) { any = 1; *pn = n; }
	}
	return any;
}

static void free_fix(xp_device *d, stage_fix *f)
{
	for (int i = 0; i < f->nunlinked; i++) f->unlinked_pred[i]->pNext = (void *)f->unlinked_next[i];
	for (int i = 0; i < f->ntmp; i++) d->DestroyShaderModule(d->dev, f->tmp[i], NULL);
	for (int i = 0; i < f->nbufs; i++) free(f->bufs[i]);
}

static void record_pipes(VkPipeline *p, uint32_t n, xp_pl *const *pls, xp_pipe *const *cwe)
{
	for (uint32_t i = 0; i < n; i++) {
		if (!p[i]) continue;
		xp_pipe *x = cwe && cwe[i] ? cwe[i] : calloc(1, sizeof(*x));
		x->pl = pls[i] && pls[i]->virt ? pls[i] : NULL; x->kind = x->pl ? K_VIRT : K_NATIVE;
		xp_map_put(&g_pipes, H(p[i]), x);
	}
}

/* dynamic color write enable: the variants for enable masks other than all-enabled. Every mask for up to 2
 * attachments; with more, only all-disabled (the pattern layered drivers such as Zink use): other masks of those
 * pipelines draw with every attachment enabled. */
static xp_pipe *cwe_variants(xp_device *d, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, uint32_t n, const VkAllocationCallbacks *a)
{
	xp_pipe *x = calloc(1, sizeof(*x));
	uint32_t full = (1u << n) - 1;
	x->cwe_n = n;
	for (uint32_t m = 0; m < full && x->cwe_nvar < 4; m++) {
		if (n > 2 && m) break;
		VkGraphicsPipelineCreateInfo c = *ci; VkPipelineColorBlendStateCreateInfo cb; VkPipelineColorBlendAttachmentState att[XP_CWE_MAX];
		xp_cwe_blend(ci->pColorBlendState, m, &cb, att); c.pColorBlendState = &cb;
		c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
		VkPipeline v = VK_NULL_HANDLE;
		if (d->CreateGraphicsPipelines(d->dev, cache, 1, &c, a, &v) != VK_SUCCESS) continue;
		x->cwe_mask[x->cwe_nvar] = m; x->cwe_var[x->cwe_nvar++] = v;
	}
	atomic_store(&d->cwe, 1);
	return x;
}

static VkPipeline cwe_pick(const xp_pipe *x, VkPipeline p, uint32_t mask)
{
	mask &= (1u << x->cwe_n) - 1;
	for (uint32_t k = 0; k < x->cwe_nvar; k++) if (x->cwe_mask[k] == mask) return x->cwe_var[k];
	return p;	/* all enabled, or a mask without a variant */
}

static __thread int t_dru_inner;	/* creating a depth-range variant: no copy, not recorded */

/* VK_EXT_conservative_rasterization: pipelines asking for overestimation keep a copy of their create info; a variant
 * with the geometry shader of bary.c is made per viewport they are drawn with (up to 8, then the pipeline as it is) */
static void cons_record(xp_device *d, const VkGraphicsPipelineCreateInfo *ci, VkPipeline p)
{
	const VkPipelineRasterizationConservativeStateCreateInfoEXT *cs = NULL; int last = 0;
	if (!ci->pRasterizationState || ci->pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL || (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)) return;
	for (const VkBaseInStructure *s = ci->pRasterizationState->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT) cs = (const void *)s;
		if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT)
			last = ((const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT *)s)->provokingVertexMode == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
	}
	if (!cs || cs->conservativeRasterizationMode != VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT) return;
	VkPrimitiveTopology t = ci->pInputAssemblyState ? ci->pInputAssemblyState->topology : VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
	if (t != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && t != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP && t != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) return;
	if (ci->stageCount != 2) return;	/* vertex + fragment only */
	int dyn_vp = 0;
	if (ci->pDynamicState)
		for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++)
			dyn_vp |= ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_VIEWPORT || ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT;
	xp_pipe *x = xp_map_get(&g_pipes, H(p));
	if (!x || x->cwe_n) return;
	xp_dru *c = xp_ci_clone(ci);
	if (!c) return;
	x->cons = c; x->cons_extra = cs->extraPrimitiveOverestimationSize; x->cons_last = last;
	const VkPipelineViewportStateCreateInfo *v = xp_clone_ci(c)->pViewportState;
	if (!dyn_vp && v && v->pViewports && v->viewportCount) { x->cons_static = 1; x->cons_vp[0] = v->pViewports[0]; }
	(void)d;
}

static int stage_code(const VkPipelineShaderStageCreateInfo *st, const uint32_t **code, size_t *nw)
{
	xp_module *xm = st->module ? xp_map_get(&g_modules, H(st->module)) : NULL;
	if (xm) { *code = xm->code; *nw = xm->n; return 1; }
	for (const VkBaseInStructure *s = st->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
			*code = ((const VkShaderModuleCreateInfo *)s)->pCode; *nw = ((const VkShaderModuleCreateInfo *)s)->codeSize / 4;
			return 1;
		}
	return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out);
static VkPipelineCache device_cache(xp_device *d);
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out);
static VKAPI_ATTR void VKAPI_CALL xp_DestroyShaderModule(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks *a);

static VkPipeline cons_get(xp_device *d, xp_pipe *x, const VkViewport *vp)
{
	VkPipeline r = VK_NULL_HANDLE;
	pthread_mutex_lock(&g_cons_lock);
	for (int i = 0; i < x->ncons; i++)
		if (x->cons_vp[i].x == vp->x && x->cons_vp[i].y == vp->y && x->cons_vp[i].width == vp->width && x->cons_vp[i].height == vp->height) {
			r = x->cons_var[i]; goto out;
		}
	if (x->ncons >= 8) goto out;
	const VkGraphicsPipelineCreateInfo *ci = xp_clone_ci(x->cons);
	int vs = -1, fs = -1;
	for (uint32_t i = 0; i < ci->stageCount; i++) {
		if (ci->pStages[i].stage == VK_SHADER_STAGE_VERTEX_BIT) vs = i;
		if (ci->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = i;
	}
	const uint32_t *vc, *fc; size_t vn, fn;
	if (vs < 0 || fs < 0 || !stage_code(&ci->pStages[vs], &vc, &vn) || !stage_code(&ci->pStages[fs], &fc, &fn)) goto fail;
	float v[4] = { vp->x, vp->y, vp->width, vp->height };
	uint32_t *gs; size_t gsn;
	if (xpvk_conservative(vc, vn, ci->pStages[vs].pName, fc, fn, ci->pStages[fs].pName, v, x->cons_extra, x->cons_last, &gs, &gsn)) goto fail;
	VkShaderModule gm = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, gsn * 4, gs };
	VkResult e = xp_CreateShaderModule(d->dev, &mi, NULL, &gm);
	free(gs);
	VkPipeline p = VK_NULL_HANDLE;
	if (e == VK_SUCCESS) {
		VkGraphicsPipelineCreateInfo c = *ci; VkPipelineShaderStageCreateInfo st[3];
		memcpy(st, ci->pStages, 2 * sizeof(st[0]));
		st[2] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gm, "main", NULL };
		c.stageCount = 3; c.pStages = st;
		t_dru_inner = 1;
		e = xp_CreateGraphicsPipelines(d->dev, device_cache(d), 1, &c, NULL, &p);
		t_dru_inner = 0;
	}
	if (gm) xp_DestroyShaderModule(d->dev, gm, NULL);
	if (g_log) xp_log("conservative variant for viewport %.0fx%.0f+%.0f+%.0f: %d", vp->width, vp->height, vp->x, vp->y, e);
	if (e != VK_SUCCESS) goto fail;
	x->cons_vp[x->ncons] = *vp; x->cons_var[x->ncons++] = p; r = p;
	goto out;
fail:
	/* remembered as "none" for this viewport */
	x->cons_vp[x->ncons] = *vp; x->cons_var[x->ncons++] = VK_NULL_HANDLE;
out:
	pthread_mutex_unlock(&g_cons_lock);
	return r;
}

static VkPipelineCache device_cache(xp_device *d)
{
	pthread_mutex_lock(&d->lock);
	if (!d->cwe_cache && d->CreatePipelineCache) {
		VkPipelineCacheCreateInfo pc = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
		if (d->CreatePipelineCache(d->dev, &pc, NULL, &d->cwe_cache) != VK_SUCCESS) d->cwe_cache = VK_NULL_HANDLE;
	}
	VkPipelineCache c = d->cwe_cache;
	pthread_mutex_unlock(&d->lock);
	return c;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	xp_device *d = xp_dev_of(dev);
	VkGraphicsPipelineCreateInfo *c = malloc(n * sizeof(*c));
	stage_fix *f = calloc(n, sizeof(*f));
	xp_pl **pls = calloc(n, sizeof(*pls));
	VkPipelineRasterizationStateCreateInfo *rs = d->zero_one ? malloc(n * sizeof(*rs)) : NULL;
	VkPipelineRasterizationDepthClipStateCreateInfoEXT *dc = d->zero_one ? malloc(n * sizeof(*dc)) : NULL;
	VkPipelineColorBlendStateCreateInfo *cbs = NULL; VkPipelineColorBlendAttachmentState *cba = NULL;
	xp_pipe **cwe = NULL;
	VkResult r = VK_SUCCESS;
	for (uint32_t i = 0; i < n; i++) {
		c[i] = ci[i];
		if (rs && xp_zero_one_rs(d, &ci[i], &rs[i], &dc[i])) c[i].pRasterizationState = &rs[i];
		if (d->local_read && !ci[i].renderPass && !atomic_load_explicit(&d->lr_reads, memory_order_relaxed))
			for (uint32_t k = 0; k < ci[i].stageCount; k++) {
				const VkPipelineShaderStageCreateInfo *st = &ci[i].pStages[k];
				if (st->stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
				const uint32_t *code = NULL; size_t nw = 0;
				xp_module *xm = st->module ? xp_map_get(&g_modules, H(st->module)) : NULL;
				if (xm) { code = xm->code; nw = xm->n; }
				for (const VkBaseInStructure *p = st->pNext; p && !code; p = p->pNext)
					if (p->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) { code = ((const VkShaderModuleCreateInfo *)p)->pCode; nw = ((const VkShaderModuleCreateInfo *)p)->codeSize / 4; }
				if (code && xp_spv_reads_subpass(code, nw)) atomic_store(&d->lr_reads, 1);
			}
		int cdyn; uint32_t cmask, natt = xp_cwe_info(&ci[i], &cdyn, &cmask);
		if (natt && cdyn && !cwe) cwe = calloc(n, sizeof(*cwe));
		if (natt && cdyn) cwe[i] = (xp_pipe *)1;	/* variants made after the pipelines */
		if (natt && !cdyn && cmask != ~0u) {
			if (!cbs) { cbs = malloc(n * sizeof(*cbs)); cba = malloc(n * XP_CWE_MAX * sizeof(*cba)); }
			xp_cwe_blend(ci[i].pColorBlendState, cmask, &cbs[i], &cba[i * XP_CWE_MAX]); c[i].pColorBlendState = &cbs[i];
		}
		pls[i] = ci[i].layout ? xp_map_get(&g_pls, H(ci[i].layout)) : NULL;
		VkPrimitiveTopology topo = ci[i].pInputAssemblyState ? ci[i].pInputAssemblyState->topology : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		int k = fix_stages(d, ci[i].pStages, &c[i].stageCount, pls[i], &f[i], topo);
		if (k < 0) { r = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
		if (k) c[i].pStages = f[i].st;
	}
	/* the variants differ in blend state only: through a pipeline cache the driver reuses the compiled shaders
	 * (measured: pipeline + variant 5.7 ms, the same as the pipeline alone, instead of 11.8 ms). Without the app's
	 * cache, the device's own (made once: a cache per call costs 1.5 ms) is used. */
	if (cwe && !cache) cache = device_cache(d);
	if (r == VK_SUCCESS) r = d->CreateGraphicsPipelines(dev, cache, n, c, a, out);
	if (r >= 0 && cwe)
		for (uint32_t i = 0; i < n; i++)
			cwe[i] = cwe[i] && out[i] ? cwe_variants(d, cache, &c[i], c[i].pColorBlendState->attachmentCount, a) : NULL;
	if (r >= 0 && !t_dru_inner) {
		record_pipes(out, n, pls, cwe);
		if (d->conservative)
			for (uint32_t i = 0; i < n; i++) if (out[i]) cons_record(d, &ci[i], out[i]);
		if (d->unrestricted)
			for (uint32_t i = 0; i < n; i++) {
				if (!out[i] || (cwe && cwe[i])) continue;
				xp_pipe *xq = xp_map_get(&g_pipes, H(out[i]));
				if (xq && xq->cons) continue;
				xp_dru *x = xp_dru_clone(d, &ci[i]);
				xp_pipe *xp = x ? xp_map_get(&g_pipes, H(out[i])) : NULL;
				if (xp) { xp->dru = x; xp->dru_static = xp_dru_static(x); } else xp_dru_free(x);
			}
	}
	for (uint32_t i = 0; i < n; i++) free_fix(d, &f[i]);
	free(c); free(f); free(pls); free(rs); free(dc); free(cbs); free(cba); free(cwe);
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateComputePipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	xp_device *d = xp_dev_of(dev);
	VkComputePipelineCreateInfo *c = malloc(n * sizeof(*c));
	stage_fix *f = calloc(n, sizeof(*f));
	xp_pl **pls = calloc(n, sizeof(*pls));
	VkResult r = VK_SUCCESS;
	for (uint32_t i = 0; i < n; i++) {
		c[i] = ci[i];
		pls[i] = ci[i].layout ? xp_map_get(&g_pls, H(ci[i].layout)) : NULL;
		uint32_t one = 1;
		int k = fix_stages(d, &ci[i].stage, &one, pls[i], &f[i], VK_PRIMITIVE_TOPOLOGY_POINT_LIST);
		if (k < 0) { r = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
		if (k) c[i].stage = f[i].st[0];
	}
	if (r == VK_SUCCESS) r = d->CreateComputePipelines(dev, cache, n, c, a, out);
	if (r >= 0) record_pipes(out, n, pls, NULL);
	for (uint32_t i = 0; i < n; i++) free_fix(d, &f[i]);
	free(c); free(f); free(pls);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyPipeline(VkDevice dev, VkPipeline p, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	xp_pipe *x = xp_map_del(&g_pipes, H(p));
	if (x) for (uint32_t k = 0; k < x->cwe_nvar; k++) d->DestroyPipeline(dev, x->cwe_var[k], a);
	if (x && x->cons) {
		for (int k = 0; k < x->ncons; k++) if (x->cons_var[k]) d->DestroyPipeline(dev, x->cons_var[k], NULL);
		xp_dru_free(x->cons);
	}
	if (x && x->dru) {
		uint64_t v = atomic_load(&x->dru_var);
		if (v > 1) d->DestroyPipeline(dev, (VkPipeline)v, NULL);
		xp_dru_free(x->dru);
	}
	free(x);
	d->DestroyPipeline(dev, p, a);
}

/* ================= descriptor update templates ================= */

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateDescriptorUpdateTemplate(VkDevice dev, const VkDescriptorUpdateTemplateCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->CreateDescriptorUpdateTemplate(dev, ci, a, out);
	if (r || ci->templateType != VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS) return r;
	xp_tmpl *t = malloc(sizeof(*t));
	t->type = ci->templateType; t->n = ci->descriptorUpdateEntryCount; t->layout = ci->pipelineLayout; t->set = ci->set; t->bp = ci->pipelineBindPoint;
	t->e = malloc(t->n * sizeof(*t->e)); memcpy(t->e, ci->pDescriptorUpdateEntries, t->n * sizeof(*t->e));
	xp_map_put(&g_tmpls, H(*out), t);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyDescriptorUpdateTemplate(VkDevice dev, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	xp_tmpl *x = xp_map_del(&g_tmpls, H(t));
	if (x) { free(x->e); free(x); }
	d->DestroyDescriptorUpdateTemplate(dev, t, a);
}

/* ================= command buffers ================= */

static xp_cb *cb_of(VkCommandBuffer c)
{
	unsigned g = atomic_load_explicit(&g_cb_gen, memory_order_acquire);
	if (tl_cb.k == H(c) && tl_cb.gen == g && tl_cb.v) return tl_cb.v;
	xp_cb *cb = xp_map_get(&g_cbs, H(c));
	if (cb) { tl_cb.k = H(c); tl_cb.gen = g; tl_cb.v = cb; return cb; }
	xp_device *d = xp_dev_of_cmd(c);
	if (!d) return NULL;
	cb = calloc(1, sizeof(*cb)); cb->d = d;
	xp_map_put(&g_cbs, H(c), cb);
	return cb;
}

static void cb_recycle(xp_cb *cb)
{
	xp_device *d = cb->d;
	for (int i = 0; i < cb->nowned; i++) vdsl_release(cb->owned[i].v, cb->owned[i].s);
	cb->nowned = 0;
	if (cb->chunks) {
		pthread_mutex_lock(&d->lock);
		xp_chunk *last = cb->chunks; while (last->next) last = last->next;
		last->next = d->free_chunks; d->free_chunks = cb->chunks;
		pthread_mutex_unlock(&d->lock);
	}
	cb->chunks = NULL; cb->chunk = NULL; cb->have_slot = 0; cb->chunk_off = 0;
	memset(cb->bp, 0, sizeof(cb->bp)); memset(cb->push, 0, sizeof(cb->push));
	cb->cwe_pipe = VK_NULL_HANDLE; cb->cwe_set = 0;
	cb->dru_pipe = VK_NULL_HANDLE; cb->vp_out = 0;
	cb->cons_pipe = VK_NULL_HANDLE; cb->vp0_set = 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_AllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->AllocateCommandBuffers(dev, ai, out);
	if (r == VK_SUCCESS)
		for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
			xp_map_put(&g_cmd_dev, H(out[i]), d);
			xp_cb *cb = calloc(1, sizeof(*cb)); cb->d = d; cb->pool = ai->commandPool;
			xp_cb *old = xp_map_get(&g_cbs, H(out[i]));
			if (old) { atomic_fetch_add(&g_cb_gen, 1); cb_recycle(old); free(old->owned); free(old); }
			xp_map_put(&g_cbs, H(out[i]), cb);
		}
	return r;
}

static void cb_forget(VkCommandBuffer c)
{
	xp_cb *cb = xp_map_del(&g_cbs, H(c));
	xp_map_del(&g_cmd_dev, H(c));
	atomic_fetch_add(&g_cb_gen, 1);
	if (cb) { cb_recycle(cb); free(cb->owned); free(cb); }
}

static VKAPI_ATTR void VKAPI_CALL xp_FreeCommandBuffers(VkDevice dev, VkCommandPool pool, uint32_t n, const VkCommandBuffer *c)
{
	xp_device *d = xp_dev_of(dev);
	d->FreeCommandBuffers(dev, pool, n, c);
	for (uint32_t i = 0; i < n; i++) if (c[i]) cb_forget(c[i]);
}

typedef struct { VkCommandPool pool; int destroy; } pool_walk;
static void for_pool(xp_device *d, VkCommandPool pool, int destroy)
{
	/* walk every tracked command buffer of the device; pools are reset rarely */
	for (int si = 0; si < 16; si++) {
		xp_map_shard *s = &g_cbs.s[si];
		pthread_mutex_lock(&s->lock);
		for (int bi = 0; bi < 256; bi++)
			for (xp_map_ent **pe = &s->b[bi]; *pe;) {
				xp_cb *cb = (*pe)->v;
				if (cb->d == d && cb->pool == pool) {
					cb_recycle(cb);
					if (destroy) { atomic_fetch_add(&g_cb_gen, 1); xp_map_ent *e = *pe; *pe = e->next; xp_map_del(&g_cmd_dev, e->k); free(cb->owned); free(cb); free(e); continue; }
				}
				pe = &(*pe)->next;
			}
		pthread_mutex_unlock(&s->lock);
	}
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_ResetCommandPool(VkDevice dev, VkCommandPool pool, VkCommandPoolResetFlags f)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->ResetCommandPool(dev, pool, f);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed)) for_pool(d, pool, 0);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyCommandPool(VkDevice dev, VkCommandPool pool, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	d->DestroyCommandPool(dev, pool, a);
	if (pool) for_pool(d, pool, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed) || atomic_load_explicit(&d->cwe, memory_order_relaxed) || d->unrestricted || d->conservative) { xp_cb *cb = cb_of(c); if (cb) cb_recycle(cb); }
	return d->BeginCommandBuffer(c, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_ResetCommandBuffer(VkCommandBuffer c, VkCommandBufferResetFlags f)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed) || atomic_load_explicit(&d->cwe, memory_order_relaxed) || d->unrestricted || d->conservative) { xp_cb *cb = cb_of(c); if (cb) cb_recycle(cb); }
	return d->ResetCommandBuffer(c, f);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdExecuteCommands(VkCommandBuffer c, uint32_t n, const VkCommandBuffer *s)
{
	xp_device *d = xp_dev_of_cmd(c);
	d->CmdExecuteCommands(c, n, s);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed)) {
		xp_cb *cb = cb_of(c);
		if (cb) for (int i = 0; i < 2; i++) { cb->bp[i].phys = K_NONE; cb->bp[i].pipe_kind = K_NONE; cb->bp[i].merged = VK_NULL_HANDLE; }
	}
}

/* ---- push-constant slots ---- */
static xp_chunk *chunk_get(xp_device *d)
{
	pthread_mutex_lock(&d->lock);
	xp_chunk *k = d->free_chunks;
	if (k) d->free_chunks = k->next;
	pthread_mutex_unlock(&d->lock);
	if (k) { k->next = NULL; return k; }
	k = calloc(1, sizeof(*k));
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, XP_CHUNK, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
	if (d->CreateBuffer(d->dev, &bi, NULL, &k->buf)) { free(k); return NULL; }
	VkMemoryRequirements mr; d->GetBufferMemoryRequirements(d->dev, k->buf, &mr);
	uint32_t t, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	for (t = 0; t < d->memprops.memoryTypeCount; t++) if ((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want) break;
	VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t };
	if (t == d->memprops.memoryTypeCount || d->AllocateMemory(d->dev, &ma, NULL, &k->mem) || d->BindBufferMemory(d->dev, k->buf, k->mem, 0) ||
	    d->MapMemory(d->dev, k->mem, 0, XP_CHUNK, 0, (void **)&k->map)) { d->DestroyBuffer(d->dev, k->buf, NULL); free(k); return NULL; }
	return k;
}

/* A new slot with the current push data. Returns 1 if the chunk changed (merged sets must be refilled). */
static int push_slot(xp_cb *cb)
{
	xp_device *d = cb->d;
	uint32_t sz = XP_PUSH_SLOT;
	int changed = 0;
	if (!cb->chunk || cb->chunk_off + sz > XP_CHUNK) {
		xp_chunk *k = chunk_get(d);
		if (!k) return 0;
		k->next = cb->chunks; cb->chunks = k; cb->chunk = k; cb->chunk_off = 0; changed = 1;
	}
	cb->slot = cb->chunk_off; cb->chunk_off += sz;
	memcpy(cb->chunk->map + cb->slot, cb->push, XP_MAX_PUSH);
	cb->have_slot = 1;
	return changed;
}

/* ---- set 3 ---- */
static void own(xp_cb *cb, xp_vdsl *v, VkDescriptorSet s)
{
	if (cb->nowned == cb->capowned) { cb->capowned = cb->capowned ? cb->capowned * 2 : 16; cb->owned = realloc(cb->owned, cb->capowned * sizeof(*cb->owned)); }
	cb->owned[cb->nowned].v = v; cb->owned[cb->nowned].s = s; cb->nowned++;
}

static VkPipelineLayout handle_of(xp_pl *pl);

/* the current push slot, as the native push constant of pl's driver layout */
static void push_index(xp_cb *cb, VkCommandBuffer c, xp_pl *pl)
{
	if (!cb->have_slot) return;
	uint32_t idx = cb->slot / XP_PUSH_SLOT;
	cb->d->CmdPushConstants(c, handle_of(pl), pl->push_stages, 0, 4, &idx);
}

static void materialize(xp_cb *cb, VkCommandBuffer c, int bpi, xp_pl *pl)
{
	xp_device *d = cb->d; xp_bp *b = &cb->bp[bpi];
	if (!pl || !pl->virt) {
		/* native: bind the app's set 3 (if any) with the layout it was bound with */
		if (b->set[XP_VSET] && b->native_layout)
			d->CmdBindDescriptorSets(c, bp_of(bpi), b->native_layout, XP_VSET, 1, &b->set[XP_VSET], b->ndyn[XP_VSET], b->dyn[XP_VSET]);
		b->phys = K_NATIVE;
		return;
	}
	xp_vdsl *v = pl->v;
	if (v->push && !cb->have_slot) push_slot(cb);
	VkDescriptorSet m = vdsl_alloc(d, v);
	if (!m) return;
	own(cb, v, m);
	/* copies from the app's sets (and push-descriptor contents from the previous merged set) */
	VkCopyDescriptorSet cp[256]; uint32_t ncp = 0;
	VkWriteDescriptorSet w[1]; uint32_t nw = 0;
	VkDescriptorBufferInfo pbi;
	if (v->push && cb->chunk) {
		pbi = (VkDescriptorBufferInfo){ cb->chunk->buf, 0, XP_CHUNK };
		w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, m, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &pbi };
	}
	for (int si = 0; si < v->nsrc; si++) {
		int s = XP_VSET + si; const xp_dsl *l = v->srcd[si];
		VkDescriptorSet src = b->set[s]; uint32_t sbase = 0;
		if (l->is_push) {
			/* contents pushed earlier live in the previous merged set if it has this layout at the same index */
			src = VK_NULL_HANDLE;
			if (b->merged && b->merged_v && si < b->merged_v->nsrc && b->merged_v->src[si] == v->src[si]) { src = b->merged; sbase = b->merged_v->base[si]; }
		}
		if (!src) continue;
		uint32_t varc = (uint32_t)-1;
		if (l->var_binding >= 0 && !l->is_push) varc = (uint32_t)(uintptr_t)xp_map_get(&g_varcount, H(src));
		for (uint32_t i = 0; i < l->n; i++) {
			uint32_t cnt = merged_count(l, i);
			if ((int)i == l->var_binding && varc != (uint32_t)-1 && varc < cnt) cnt = varc;
			if (!cnt) continue;
			if (l->b[i].pImmutableSamplers && l->b[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) continue;
			if (ncp == 256) { d->UpdateDescriptorSets(d->dev, 0, NULL, ncp, cp); ncp = 0; }
			cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, src, sbase + l->b[i].binding, 0, m, v->base[si] + l->b[i].binding, 0, cnt };
		}
	}
	d->UpdateDescriptorSets(d->dev, nw, w, ncp, cp);
	b->merged = m; b->merged_v = v; b->merged_chunk = cb->chunk; b->merged_pl = pl;
	uint32_t dyn[(XP_MAX_SETS - XP_VSET) * XP_MAX_DYN], nd = 0;
	for (int s = XP_VSET; s < pl->nsets; s++)
		for (uint32_t k = 0; k < pl->ndyn[s] && k < XP_MAX_DYN; k++) dyn[nd++] = b->set[s] && k < b->ndyn[s] ? b->dyn[s][k] : 0;
	d->CmdBindDescriptorSets(c, bp_of(bpi), handle_of(pl), XP_VSET, 1, &m, nd, dyn);
	b->phys = K_VIRT;
	if (pl->push_virt) push_index(cb, c, pl);
}

/* layout handles of virtual layouts, for rebinding */
static VkPipelineLayout handle_of(xp_pl *pl) { return pl->handle; }

/* the layout that decides how set 3 must look: the bound pipeline's, else the one the app just used */
static xp_pl *authority(xp_bp *b, xp_pl *used)
{
	if (b->pipe_kind == K_VIRT) return b->pipe_pl;
	if (b->pipe_kind == K_NATIVE) return NULL;
	return used && used->virt ? used : NULL;
}

static __attribute__((noinline)) void bind_sets_slow(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n,
							   const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
	xp_device *d = xp_dev_of_cmd(c);
	int bpi = bp_index(bp);
	if (!atomic_load_explicit(&d->virt, memory_order_relaxed) || bpi < 0) { d->CmdBindDescriptorSets(c, bp, layout, first, n, sets, ndyn, dyn); return; }
	xp_cb *cb = cb_of(c); xp_pl *pl = pl_of(layout);
	if (!cb || !pl) { d->CmdBindDescriptorSets(c, bp, layout, first, n, sets, ndyn, dyn); return; }
	xp_bp *b = &cb->bp[bpi];
	/* sets below 3 go to the driver as they are */
	uint32_t lo_n = first < XP_VSET ? (first + n <= XP_VSET ? n : XP_VSET - first) : 0, lo_dyn = 0;
	for (uint32_t i = 0; i < lo_n; i++) lo_dyn += pl->ndyn[first + i];
	if (lo_n) d->CmdBindDescriptorSets(c, bp, layout, first, lo_n, sets, lo_dyn, dyn);
	if (lo_n == n) return;
	uint32_t dp = lo_dyn;
	for (uint32_t i = lo_n; i < n; i++) {
		uint32_t s = first + i;
		if (s >= XP_MAX_SETS) break;
		b->set[s] = sets[i]; b->ndyn[s] = pl->ndyn[s] < XP_MAX_DYN ? pl->ndyn[s] : XP_MAX_DYN;
		for (uint32_t k = 0; k < pl->ndyn[s]; k++, dp++) if (k < XP_MAX_DYN && dp < ndyn) b->dyn[s][k] = dyn[dp];
	}
	if (!pl->virt) b->native_layout = layout;
	materialize(cb, c, bpi, authority(b, pl));
}

/* the depth-range variant of x (made on first use, through the wrapper's own pipeline path) */
static VkPipeline dru_get(xp_device *d, xp_pipe *x)
{
	uint64_t v = atomic_load(&x->dru_var);
	if (v) return v == 1 ? VK_NULL_HANDLE : (VkPipeline)v;
	const VkPipelineShaderStageCreateInfo *fs = xp_dru_fs(x->dru);
	const uint32_t *code = NULL; size_t nw = 0;
	xp_module *xm = fs->module ? xp_map_get(&g_modules, H(fs->module)) : NULL;
	if (xm) { code = xm->code; nw = xm->n; }
	for (const VkBaseInStructure *s = fs->pNext; s && !code; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) { code = ((const VkShaderModuleCreateInfo *)s)->pCode; nw = ((const VkShaderModuleCreateInfo *)s)->codeSize / 4; }
	VkShaderModule m = VK_NULL_HANDLE; VkPipeline p = VK_NULL_HANDLE; VkResult r = VK_ERROR_UNKNOWN;
	uint32_t *nc = NULL; size_t nn = 0;
	int k = code ? xpvk_add_frag_depth(code, nw, fs->pName, &nc, &nn) : -1;
	if (k == 1) {
		VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, nn * 4, nc };
		if (xp_CreateShaderModule(d->dev, &mi, NULL, &m) != VK_SUCCESS) { m = VK_NULL_HANDLE; k = -1; }
		free(nc);
	}
	if (k >= 0) {
		xp_dru_ci vc; xp_dru_build(x->dru, m, &vc);
		t_dru_inner = 1;
		r = xp_CreateGraphicsPipelines(d->dev, device_cache(d), 1, &vc.ci, NULL, &p);
		t_dru_inner = 0;
	}
	if (m) xp_DestroyShaderModule(d->dev, m, NULL);
	uint64_t want = r == VK_SUCCESS && p ? (uint64_t)p : 1, exp = 0;
	if (g_log) xp_log("depth-range variant: shader %d, pipeline %d", k, r);
	if (!atomic_compare_exchange_strong(&x->dru_var, &exp, want)) {
		if (want > 1) d->DestroyPipeline(d->dev, p, NULL);
		want = exp;
	}
	return want == 1 ? VK_NULL_HANDLE : (VkPipeline)want;
}

static __attribute__((noinline)) void bind_pipeline_slow(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	xp_device *d = xp_dev_of_cmd(c);
	int bpi = bp_index(bp);
	if (bpi == 0 && (atomic_load_explicit(&d->cwe, memory_order_relaxed) || d->unrestricted || d->conservative)) {
		xp_cb *cb = cb_of(c); xp_pipe *x = xp_map_get(&g_pipes, H(p));
		VkPipeline use = p;
		if (cb) {
			cb->cwe_pipe = x && x->cwe_n ? p : VK_NULL_HANDLE;
			cb->dru_pipe = x && x->dru ? p : VK_NULL_HANDLE;
			if (x && x->cwe_n && cb->cwe_set) use = cwe_pick(x, p, cb->cwe_mask);
			if (x && x->dru && (x->dru_static || cb->vp_out)) { VkPipeline v = dru_get(d, x); if (v) use = v; }
			cb->cons_pipe = x && x->cons ? p : VK_NULL_HANDLE;
			if (x && x->cons && (x->cons_static || cb->vp0_set)) {
				VkPipeline v = cons_get(d, x, x->cons_static ? &x->cons_vp[0] : &cb->vp0);
				if (v) use = v;
			}
		}
		d->CmdBindPipeline(c, bp, use);
	} else d->CmdBindPipeline(c, bp, p);
	if (!atomic_load_explicit(&d->virt, memory_order_relaxed) || bpi < 0) return;
	xp_cb *cb = cb_of(c); xp_pipe *x = xp_map_get(&g_pipes, H(p));
	if (!cb || !x) return;
	xp_bp *b = &cb->bp[bpi];
	b->pipe_kind = x->kind; b->pipe_pl = x->pl;
	int have3 = 0;
	for (int s = XP_VSET; s < XP_MAX_SETS; s++) have3 |= b->set[s] != VK_NULL_HANDLE;
	if (x->kind == K_VIRT) {
		int need = b->phys != K_VIRT || b->merged_v != x->pl->v || (x->pl->v->push && b->merged_chunk != cb->chunk);
		if (need && (have3 || x->pl->v->push)) materialize(cb, c, bpi, x->pl);
		else if (!need) {
			/* push-constant compatibility follows the layouts' push ranges (stages): give this layout the index */
			if (x->pl->push_virt && b->merged_pl != x->pl) push_index(cb, c, x->pl);
			b->merged_pl = x->pl;
		}
	} else if (b->phys == K_VIRT && have3) materialize(cb, c, bpi, NULL);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetColorWriteEnableEXT(VkCommandBuffer c, uint32_t n, const VkBool32 *en)
{
	xp_device *d = xp_dev_of_cmd(c);
	xp_cb *cb = cb_of(c);
	if (d->CmdSetColorWriteEnableEXT) d->CmdSetColorWriteEnableEXT(c, n, en);
	if (!cb) return;
	uint32_t m = ~0u;
	for (uint32_t i = 0; i < n && i < 32; i++) if (!en[i]) m &= ~(1u << i);
	cb->cwe_mask = m; cb->cwe_set = 1;
	xp_pipe *x = cb->cwe_pipe ? xp_map_get(&g_pipes, H(cb->cwe_pipe)) : NULL;
	if (x) d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, cwe_pick(x, cb->cwe_pipe, m));
}

/* viewport depth ranges: crossing out of / back into [0, 1] switches the bound pipeline to / from its variant */
static int vp_bits(const VkViewport *v, uint32_t first, uint32_t n, uint32_t old, int clear_rest)
{
	uint32_t m = old;
	if (clear_rest) m = 0;
	for (uint32_t i = 0; i < n && first + i < 32; i++) {
		int o = !(v[i].minDepth >= 0.0f && v[i].minDepth <= 1.0f && v[i].maxDepth >= 0.0f && v[i].maxDepth <= 1.0f);
		m = o ? m | 1u << (first + i) : m & ~(1u << (first + i));
	}
	return m;
}
static void vp_update(xp_device *d, VkCommandBuffer c, xp_cb *cb, uint32_t m)
{
	int was = cb->vp_out != 0;
	cb->vp_out = m;
	if (was == (m != 0) || !cb->dru_pipe) return;
	xp_pipe *x = xp_map_get(&g_pipes, H(cb->dru_pipe));
	if (!x || !x->dru || x->dru_static) return;
	VkPipeline v = m ? dru_get(d, x) : VK_NULL_HANDLE;
	d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, v ? v : cb->dru_pipe);
}
/* viewport 0 for the conservative variants: a change rebinds the bound pipeline's variant */
static void vp0_update(xp_device *d, VkCommandBuffer c, xp_cb *cb, const VkViewport *v)
{
	int same = cb->vp0_set && cb->vp0.x == v->x && cb->vp0.y == v->y && cb->vp0.width == v->width && cb->vp0.height == v->height;
	cb->vp0 = *v; cb->vp0_set = 1;
	if (same || !cb->cons_pipe) return;
	xp_pipe *x = xp_map_get(&g_pipes, H(cb->cons_pipe));
	if (!x || !x->cons || x->cons_static) return;
	VkPipeline p = cons_get(d, x, v);
	d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p ? p : cb->cons_pipe);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdSetViewport(VkCommandBuffer c, uint32_t first, uint32_t n, const VkViewport *v)
{
	xp_device *d = xp_dev_of_cmd(c);
	d->CmdSetViewport(c, first, n, v);
	if (!d->unrestricted && !d->conservative) return;
	xp_cb *cb = cb_of(c);
	if (!cb) return;
	if (d->unrestricted) vp_update(d, c, cb, vp_bits(v, first, n, cb->vp_out, 0));
	if (d->conservative && first == 0 && n) vp0_update(d, c, cb, v);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdSetViewportWithCount(VkCommandBuffer c, uint32_t n, const VkViewport *v)
{
	xp_device *d = xp_dev_of_cmd(c);
	d->CmdSetViewportWithCount(c, n, v);
	if (!d->unrestricted && !d->conservative) return;
	xp_cb *cb = cb_of(c);
	if (!cb) return;
	if (d->unrestricted) vp_update(d, c, cb, vp_bits(v, 0, n, 0, 1));
	if (d->conservative && n) vp0_update(d, c, cb, v);
}

static void push_common(xp_cb *cb, VkCommandBuffer c, xp_pl *pl, VkShaderStageFlags stages, uint32_t off, uint32_t size, const void *data)
{
	if (off + size > XP_MAX_PUSH) size = off < XP_MAX_PUSH ? XP_MAX_PUSH - off : 0;
	memcpy(cb->push + off, data, size);
	int chunk_changed = push_slot(cb);
	for (int bpi = 0; bpi < 2; bpi++) {
		int want = bpi ? !!(stages & VK_SHADER_STAGE_COMPUTE_BIT) : !!(stages & ~VK_SHADER_STAGE_COMPUTE_BIT);
		if (!want) continue;
		xp_bp *b = &cb->bp[bpi];
		xp_pl *auth = authority(b, pl);
		if (!auth || !auth->push_virt) continue;
		if (b->phys == K_VIRT && b->merged_v == auth->v && !chunk_changed && b->merged_chunk == cb->chunk) push_index(cb, c, auth);
		else materialize(cb, c, bpi, auth);
	}
}

static __attribute__((noinline)) void push_constants_slow(VkCommandBuffer c, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t off, uint32_t size, const void *data)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (!atomic_load_explicit(&d->virt, memory_order_relaxed)) { d->CmdPushConstants(c, layout, stages, off, size, data); return; }
	xp_pl *pl = pl_of(layout); xp_cb *cb;
	if (!pl || !pl->push_virt || !(cb = cb_of(c))) { d->CmdPushConstants(c, layout, stages, off, size, data); return; }
	push_common(cb, c, pl, stages, off, size, data);
}

/* push descriptors on a set >= 3 of a virtual layout: written into a fresh copy of the merged set */
static void push_desc_virt(xp_cb *cb, VkCommandBuffer c, int bpi, xp_pl *pl, uint32_t set, uint32_t nw, const VkWriteDescriptorSet *w)
{
	materialize(cb, c, bpi, pl);	/* fresh merged set with everything known so far */
	xp_bp *b = &cb->bp[bpi];
	if (!b->merged) return;
	VkWriteDescriptorSet *t = malloc(nw * sizeof(*t));
	for (uint32_t i = 0; i < nw; i++) { t[i] = w[i]; t[i].dstSet = b->merged; t[i].dstBinding += pl->v->base[set - XP_VSET]; }
	cb->d->UpdateDescriptorSets(cb->d->dev, nw, t, 0, NULL);
	free(t);
	/* the set was bound before the writes: rebind so the driver sees the final contents (descriptor writes to a bound,
	 * non-update-after-bind set would otherwise invalidate the command buffer) */
	materialize(cb, c, bpi, pl);
}

static __attribute__((noinline)) void push_desc_slow(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set, uint32_t nw, const VkWriteDescriptorSet *w)
{
	xp_device *d = xp_dev_of_cmd(c);
	int bpi = bp_index(bp);
	xp_pl *pl = atomic_load_explicit(&d->virt, memory_order_relaxed) && bpi >= 0 ? pl_of(layout) : NULL; xp_cb *cb;
	if (!pl || !pl->virt || set < XP_VSET || !(cb = cb_of(c))) { d->CmdPushDescriptorSet(c, bp, layout, set, nw, w); return; }
	push_desc_virt(cb, c, bpi, pl, set, nw, w);
}

static __attribute__((noinline)) void push_desc_tmpl_slow(VkCommandBuffer c, VkDescriptorUpdateTemplate tm, VkPipelineLayout layout, uint32_t set, const void *data)
{
	xp_device *d = xp_dev_of_cmd(c);
	xp_tmpl *t = atomic_load_explicit(&d->virt, memory_order_relaxed) ? xp_map_get(&g_tmpls, H(tm)) : NULL;
	xp_pl *pl = t ? pl_of(layout) : NULL; xp_cb *cb;
	int bpi = t ? bp_index(t->bp) : -1;
	if (!pl || !pl->virt || set < XP_VSET || bpi < 0 || !(cb = cb_of(c))) { d->CmdPushDescriptorSetWithTemplate(c, tm, layout, set, data); return; }
	/* decode the template into writes */
	uint32_t total = 0;
	for (uint32_t i = 0; i < t->n; i++) total += t->e[i].descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? 1 : t->e[i].descriptorCount;
	VkWriteDescriptorSet *w = calloc(total ? total : 1, sizeof(*w));
	VkWriteDescriptorSetInlineUniformBlock *iub = calloc(t->n ? t->n : 1, sizeof(*iub));
	uint32_t k = 0;
	for (uint32_t i = 0; i < t->n; i++) {
		const VkDescriptorUpdateTemplateEntry *e = &t->e[i];
		const uint8_t *p = (const uint8_t *)data + e->offset;
		if (e->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
			iub[i] = (VkWriteDescriptorSetInlineUniformBlock){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK, NULL, e->descriptorCount, p };
			w[k++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &iub[i], 0, e->dstBinding, e->dstArrayElement, e->descriptorCount, e->descriptorType };
			continue;
		}
		for (uint32_t j = 0; j < e->descriptorCount; j++, p += e->stride) {
			VkWriteDescriptorSet x = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, 0, e->dstBinding, e->dstArrayElement + j, 1, e->descriptorType };
			switch (e->descriptorType) {
			case VK_DESCRIPTOR_TYPE_SAMPLER: case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
			case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
				x.pImageInfo = (const void *)p; break;
			case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
				x.pTexelBufferView = (const void *)p; break;
			default: x.pBufferInfo = (const void *)p; break;
			}
			w[k++] = x;
		}
	}
	push_desc_virt(cb, c, bpi, pl, set, k, w);
	free(w); free(iub);
}

/* ---- the per-draw hooks ----
 * Fast path: with one device (g_xp_one) and nothing of the device's needing command-buffer tracking, straight to the
 * driver. These compile to a few loads and a tail branch with no stack frame; anything else goes to the *_slow
 * functions above, which do the full lookup. */
#define XP_FAST(cond) xp_device *d = atomic_load_explicit(&g_xp_one, memory_order_acquire); \
	if (__builtin_expect(d && !atomic_load_explicit(&d->virt, memory_order_relaxed) && (cond), 1))

static VKAPI_ATTR void VKAPI_CALL xp_CmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n,
							   const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
	XP_FAST(1) { d->CmdBindDescriptorSets(c, bp, layout, first, n, sets, ndyn, dyn); return; }
	bind_sets_slow(c, bp, layout, first, n, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	XP_FAST(!atomic_load_explicit(&d->cwe, memory_order_relaxed) && !d->unrestricted && !d->conservative) { d->CmdBindPipeline(c, bp, p); return; }
	bind_pipeline_slow(c, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushConstants(VkCommandBuffer c, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t off, uint32_t size, const void *data)
{
	XP_FAST(1) { d->CmdPushConstants(c, layout, stages, off, size, data); return; }
	push_constants_slow(c, layout, stages, off, size, data);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set, uint32_t nw, const VkWriteDescriptorSet *w)
{
	XP_FAST(1) { d->CmdPushDescriptorSet(c, bp, layout, set, nw, w); return; }
	push_desc_slow(c, bp, layout, set, nw, w);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDescriptorSetWithTemplate(VkCommandBuffer c, VkDescriptorUpdateTemplate tm, VkPipelineLayout layout, uint32_t set, const void *data)
{
	XP_FAST(1) { d->CmdPushDescriptorSetWithTemplate(c, tm, layout, set, data); return; }
	push_desc_tmpl_slow(c, tm, layout, set, data);
}
#undef XP_FAST

/* ---- Vulkan 1.4 / maintenance6 forms ---- */
static VKAPI_ATTR void VKAPI_CALL xp_CmdBindDescriptorSets2(VkCommandBuffer c, const VkBindDescriptorSetsInfo *i)
{
	if (i->stageFlags & ~VK_SHADER_STAGE_COMPUTE_BIT)
		xp_CmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, i->layout, i->firstSet, i->descriptorSetCount, i->pDescriptorSets, i->dynamicOffsetCount, i->pDynamicOffsets);
	if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
		xp_CmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, i->layout, i->firstSet, i->descriptorSetCount, i->pDescriptorSets, i->dynamicOffsetCount, i->pDynamicOffsets);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushConstants2(VkCommandBuffer c, const VkPushConstantsInfo *i)
{
	xp_CmdPushConstants(c, i->layout, i->stageFlags, i->offset, i->size, i->pValues);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDescriptorSet2(VkCommandBuffer c, const VkPushDescriptorSetInfo *i)
{
	if (i->stageFlags & ~VK_SHADER_STAGE_COMPUTE_BIT)
		xp_CmdPushDescriptorSet(c, VK_PIPELINE_BIND_POINT_GRAPHICS, i->layout, i->set, i->descriptorWriteCount, i->pDescriptorWrites);
	if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
		xp_CmdPushDescriptorSet(c, VK_PIPELINE_BIND_POINT_COMPUTE, i->layout, i->set, i->descriptorWriteCount, i->pDescriptorWrites);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDescriptorSetWithTemplate2(VkCommandBuffer c, const VkPushDescriptorSetWithTemplateInfo *i)
{
	xp_CmdPushDescriptorSetWithTemplate(c, i->descriptorUpdateTemplate, i->layout, i->set, i->pData);
}

/* ================= device lifetime ================= */

void xp_virt_device_init(xp_device *d)
{
	(void)d;
	pthread_once(&g_once, init_maps);
}

void xp_virt_device_destroy(xp_device *d)
{
	if (d->cwe_cache) d->DestroyPipelineCache(d->dev, d->cwe_cache, NULL);
	d->cwe_cache = VK_NULL_HANDLE;
	for (xp_vdsl *v = d->vdsls, *n; v; v = n) {
		n = v->next;
		for (int i = 0; i < v->npools; i++) d->DestroyDescriptorPool(d->dev, v->pools[i], NULL);
		d->DestroyDescriptorSetLayout(d->dev, v->dsl, NULL);
		free(v->pools); free(v->free); free(v);
	}
	d->vdsls = NULL;
	for (xp_chunk *k = d->free_chunks, *n; k; k = n) { n = k->next; d->DestroyBuffer(d->dev, k->buf, NULL); d->FreeMemory(d->dev, k->mem, NULL); free(k); }
	d->free_chunks = NULL;
}

PFN_vkVoidFunction xp_virt_proc(const char *n)
{
	static const struct { const char *n; PFN_vkVoidFunction f; } tab[] = {
#define F(name, fn) { name, (PFN_vkVoidFunction)fn },
		F("vkCreateShaderModule", xp_CreateShaderModule) F("vkDestroyShaderModule", xp_DestroyShaderModule)
		F("vkCreateGraphicsPipelines", xp_CreateGraphicsPipelines) F("vkCreateComputePipelines", xp_CreateComputePipelines)
		F("vkDestroyPipeline", xp_DestroyPipeline)
		F("vkCreateDescriptorSetLayout", xp_CreateDescriptorSetLayout) F("vkDestroyDescriptorSetLayout", xp_DestroyDescriptorSetLayout)
		F("vkAllocateDescriptorSets", xp_AllocateDescriptorSets)
		F("vkCreatePipelineLayout", xp_CreatePipelineLayout) F("vkDestroyPipelineLayout", xp_DestroyPipelineLayout)
		F("vkCreateDescriptorUpdateTemplate", xp_CreateDescriptorUpdateTemplate) F("vkCreateDescriptorUpdateTemplateKHR", xp_CreateDescriptorUpdateTemplate)
		F("vkDestroyDescriptorUpdateTemplate", xp_DestroyDescriptorUpdateTemplate) F("vkDestroyDescriptorUpdateTemplateKHR", xp_DestroyDescriptorUpdateTemplate)
		F("vkAllocateCommandBuffers", xp_AllocateCommandBuffers) F("vkFreeCommandBuffers", xp_FreeCommandBuffers)
		F("vkResetCommandPool", xp_ResetCommandPool) F("vkDestroyCommandPool", xp_DestroyCommandPool)
		F("vkBeginCommandBuffer", xp_BeginCommandBuffer) F("vkResetCommandBuffer", xp_ResetCommandBuffer)
		F("vkCmdExecuteCommands", xp_CmdExecuteCommands)
		F("vkCmdBindDescriptorSets", xp_CmdBindDescriptorSets) F("vkCmdBindPipeline", xp_CmdBindPipeline)
		F("vkCmdPushConstants", xp_CmdPushConstants) F("vkCmdSetColorWriteEnableEXT", xp_CmdSetColorWriteEnableEXT)
		F("vkCmdSetViewport", xp_CmdSetViewport) F("vkCmdSetViewportWithCount", xp_CmdSetViewportWithCount)
		F("vkCmdSetViewportWithCountEXT", xp_CmdSetViewportWithCount)
		F("vkCmdPushDescriptorSet", xp_CmdPushDescriptorSet) F("vkCmdPushDescriptorSetKHR", xp_CmdPushDescriptorSet)
		F("vkCmdPushDescriptorSetWithTemplate", xp_CmdPushDescriptorSetWithTemplate) F("vkCmdPushDescriptorSetWithTemplateKHR", xp_CmdPushDescriptorSetWithTemplate)
		F("vkCmdBindDescriptorSets2", xp_CmdBindDescriptorSets2) F("vkCmdBindDescriptorSets2KHR", xp_CmdBindDescriptorSets2)
		F("vkCmdPushConstants2", xp_CmdPushConstants2) F("vkCmdPushConstants2KHR", xp_CmdPushConstants2)
		F("vkCmdPushDescriptorSet2", xp_CmdPushDescriptorSet2) F("vkCmdPushDescriptorSet2KHR", xp_CmdPushDescriptorSet2)
		F("vkCmdPushDescriptorSetWithTemplate2", xp_CmdPushDescriptorSetWithTemplate2) F("vkCmdPushDescriptorSetWithTemplate2KHR", xp_CmdPushDescriptorSetWithTemplate2)
#undef F
	};
	for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) if (!strcmp(n, tab[i].n)) return tab[i].f;
	return NULL;
}
