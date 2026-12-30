// SPDX-License-Identifier: Apache-2.0
// xpvk: descriptor-set and push-constant virtualization, shader rewriting at module/pipeline creation.
//
// A pipeline layout is "virtual" when it has more than XP_NATIVE_SETS sets or a push range past XP_NATIVE_PUSH bytes.
// Its driver layout keeps app sets 0..2 and replaces sets 3..7 with one merged set (struct xp_vdsl): app set s binding b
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
	int late;	/* descriptors may be written after the set was bound: merged copies are never reused */
	int used;	/* a virtual layout refers to it: kept until the device goes */
	int dbuf; uint32_t bytes; VkDescriptorSet embedded;	/* dbuf.c */
	struct xp_pd *pd;	/* pushd.c */
} xp_dsl;

typedef struct xp_vdsl {
	struct xp_vdsl *next;
	int nsrc;
	VkDescriptorSetLayout src[XP_MAX_SETS - XP_VSET];	/* app layouts of sets 3..7 (key) */
	xp_dsl *srcd[XP_MAX_SETS - XP_VSET];
	int push;
	VkDescriptorSetLayout dsl;
	uint32_t base[XP_MAX_SETS - XP_VSET];
	VkDescriptorPoolSize sizes[24]; int nsizes;
	uint32_t inline_bindings;
	int uab, reuse;	/* reuse: a merged set may serve every bind of the same app sets in a command buffer */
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
	uint32_t bytes[XP_NATIVE_SETS]; VkDescriptorSet embedded[XP_NATIVE_SETS];	/* dbuf.c */
	struct xp_pd *pd[XP_MAX_SETS];	/* pushd.c: push descriptor sets */
	int virt;
	xp_vdsl *v;
	xp_remap remap;
	int push_virt;
	VkShaderStageFlags push_stages;
	xp_yuv yuv[4]; int nyuv;	/* yuv.c: samplers whose curve the shader applies */
	VkPipelineLayout handle;	/* driver layout (virtual layouts are rebound with it) */
} xp_pl;

/* Push-constant slots: the shader sees a 64 KiB window (XP_PUSH_SLOTS slots), a dynamic offset moves it through the buffer */
typedef struct xp_chunk { struct xp_chunk *next; VkBuffer buf; VkDeviceMemory mem; uint8_t *map; uint32_t size; uint64_t addr; } xp_chunk;

enum { K_NONE, K_NATIVE, K_VIRT };
typedef struct {
	VkDescriptorSet set[XP_MAX_SETS];	/* app sets >= XP_VSET */
	const xp_dsl *setd[XP_MAX_SETS];	/* what they were bound as */
	uint32_t ndyn[XP_MAX_SETS];
	VkPipelineLayout native_layout;	/* last layout used to bind set 3 natively */
	int pipe_kind; xp_pl *pipe_pl;
	int phys;	/* what set 3 holds now */
	VkDescriptorSet merged; xp_vdsl *merged_v; xp_chunk *merged_chunk; uint32_t merged_win; xp_pl *merged_pl;
	uint32_t dyn[XP_MAX_SETS][XP_MAX_DYN];	/* last: not cleared on reset, ndyn says what is valid */
} xp_bp;

/* a merged set of a command buffer, with what it was made from; hash chains by index + 1 */
typedef struct { xp_vdsl *v; VkDescriptorSet s, src[XP_MAX_SETS - XP_VSET]; xp_chunk *chunk; int next; } xp_own;
#define XP_HASH 64

typedef struct xp_cb {
	xp_device *d;
	struct xp_pool *pool; struct xp_cb *pnext, **pprev;	/* the pool's list */
	VkCommandBuffer handle;
	int dirty;	/* used since the last reset */
	xp_bp bp[2];
	uint8_t push[XP_MAX_PUSH];
	xp_chunk *chunk; uint32_t chunk_off, slot;	/* current push slot: chunk + slot offset */
	uint32_t win;	/* offset of the 64 KiB window the slot is in */
	int have_slot, push_late;	/* push_late: push data without a slot yet */
	xp_chunk *chunks;	/* owned, returned on reset */
	xp_own *owned; int nowned, capowned;
	int hash[XP_HASH];
	VkPipeline cwe_pipe;	/* bound graphics pipeline with color write enable variants */
	void *dbuf, *heap, *cmi, *pushd, *dyn;	/* dbuf.c, heap.c, cmi.c, pushd.c, sets.c */
	xp_chunk *scr; uint32_t scr_off;	/* xp_cb_scratch */
	uint32_t cwe_mask; int cwe_set;	/* vkCmdSetColorWriteEnableEXT state */
	VkPipeline dru_pipe;	/* bound graphics pipeline with a depth-range variant (dru.c) */
	uint32_t vp_out;	/* viewports whose depth range leaves [0, 1] (bit per viewport) */
	VkPipeline cons_pipe;	/* bound graphics pipeline with conservative variants (bary.c) */
	VkViewport vp0; int vp0_set;	/* viewport 0 as last set */
	uint8_t ds_depth_test;	/* last vkCmdSetDepthTestEnable value (0 on reset) */
	xp_settled settled;	/* lr.c's */
} xp_cb;

typedef struct xp_pool { pthread_mutex_t lock; xp_cb *head; } xp_pool;

/* a shader module's record. Normally there is none: the driver keeps the code (a6xx.c: xp_module_code) */
typedef struct { uint32_t *code; size_t n; int refs, dead, order; } xp_module;
/* cwe_n: attachments of a pipeline with dynamic color write enable; cwe_var[k] is the pipeline for enable mask
 * cwe_mask[k] (the app's pipeline is the all-enabled one). cwe_src: deep copy to make the masks from that have none, when they are met (cwe_more) */
typedef struct cwe_more { uint32_t mask; VkPipeline p; struct cwe_more *next; } cwe_more;
/* dru: deep copy for the depth-range variant (dru.c), made on first use: dru_var 0 not yet, 1 failed, else the variant */
typedef struct { int kind; xp_pl *pl; uint32_t cwe_n, cwe_nvar; uint32_t cwe_mask[4]; VkPipeline cwe_var[4]; xp_dru *cwe_src; cwe_more *_Atomic cwe_more;
	VkPipelineCache cwe_cache;	/* the app's cache it was made with, see cwe_make */
	xp_dru *dru; int dru_static; _Atomic uint64_t dru_var;
	xp_dru *cons; float cons_extra; int cons_last, cons_static, ncons; VkViewport cons_vp[8]; VkPipeline cons_var[8];
	uint8_t ds_dyn;	/* all 6 EDS1 depth/stencil states dynamic: 863.1 forgets to dirty group 11 (SP_PS_CNTL_0) on BindPipeline */
} xp_pipe;
static pthread_mutex_t g_cons_lock = PTHREAD_MUTEX_INITIALIZER, g_cwe_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { VkDescriptorUpdateTemplateType type; uint32_t n; VkDescriptorUpdateTemplateEntry *e; VkPipelineLayout layout; uint32_t set; VkPipelineBindPoint bp; } xp_tmpl;

static xp_map g_dsls, g_pls, g_modules, g_pipes, g_cbs, g_tmpls, g_varcount, g_pools;
static xp_map g_appcache;	/* VkPipelineCache of the app that cwe_make may use -> xp_device */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void init_maps(void)
{
	xp_map_init(&g_dsls); xp_map_init(&g_pls); xp_map_init(&g_modules); xp_map_init(&g_pipes); xp_map_init(&g_appcache); xp_map_init(&g_cbs);
	xp_map_init(&g_tmpls); xp_map_init(&g_varcount); xp_map_init(&g_pools);
}

#define H(x) ((uint64_t)(uintptr_t)(x))

/* Thread-local one-entry caches in front of the layout and command-buffer maps (every wrapped command looks one up;
 * the maps lock). A generation counter, bumped whenever an entry is freed, invalidates them. */
static atomic_uint g_pl_gen, g_cb_gen, g_pipe_gen, g_tmpl_gen;
typedef struct { uint64_t k; unsigned gen; void *v; } tl_ent;
static __thread tl_ent tl_pl[4], tl_cb, tl_pipe[32];
static inline unsigned slot_of(uint64_t k) { return (unsigned)((k * 0x9e3779b97f4a7c15ull) >> 40); }
static xp_pl *pl_of(VkPipelineLayout l)
{
	unsigned g = atomic_load_explicit(&g_pl_gen, memory_order_acquire);
	tl_ent *t = &tl_pl[slot_of(H(l)) & 3];
	if (t->k == H(l) && t->gen == g && t->v) return t->v;
	xp_pl *pl = xp_map_get(&g_pls, H(l));
	if (pl) { t->k = H(l); t->gen = g; t->v = pl; }
	return pl;
}
/* A pipeline's record, NULL for the ones without (native layout, no variants). That answer is cached too, so the
 * generation also moves when a record is added. */
static xp_pipe *pipe_of(VkPipeline p)
{
	unsigned g = atomic_load_explicit(&g_pipe_gen, memory_order_acquire) + 1;	/* 0: empty entry */
	tl_ent *t = &tl_pipe[slot_of(H(p)) & 31];
	if (t->k == H(p) && t->gen == g) return t->v;
	xp_pipe *x = xp_map_get(&g_pipes, H(p));
	t->k = H(p); t->gen = g; t->v = x;
	return x;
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
	int dbuf = d->dbuf && (ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT), emb = dbuf && (ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_EMBEDDED_IMMUTABLE_SAMPLERS_BIT_EXT);
	if (dbuf) {	/* a normal layout to the driver */
		mci = *ci; ci = &mci;
		mci.flags &= ~(VkDescriptorSetLayoutCreateFlags)(VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT | VK_DESCRIPTOR_SET_LAYOUT_CREATE_EMBEDDED_IMMUTABLE_SAMPLERS_BIT_EXT);
	}
	int push = !!(ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT); struct xp_pd *pd = NULL;
	if (push) {
		VkDescriptorSetLayoutCreateInfo nci = *ci; nci.flags &= ~(VkDescriptorSetLayoutCreateFlags)VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
		if ((pd = xp_pd_layout(d, &nci))) { mci = nci; ci = &mci; }
	}
	VkResult r = d->CreateDescriptorSetLayout(dev, ci, a, out);
	if (r) { free(mtmp); return r; }
	uint32_t bn = ci->bindingCount;	/* one block: the record, its bindings, their flags */
	xp_dsl *l = calloc(1, sizeof(*l) + bn * (sizeof(*l->b) + sizeof(*l->bf)));
	l->b = (void *)(l + 1); l->bf = (void *)(l->b + bn);
	l->flags = ci->flags; l->n = ci->bindingCount; l->var_binding = -1;
	l->is_push = push; l->pd = pd;
	l->uab = !!(ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT);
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
	for (uint32_t i = 0; i < l->n; i++) {
		if (l->bf[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) { l->var_binding = i; atomic_store(&d->varcount, 1); }
		l->late |= !!(l->bf[i] & (VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT));
	}
	if (l->ndyn && xp_a6xx_ok) atomic_store_explicit(&d->pushd, 1, memory_order_release);	/* sets.c uses the command buffer's scratch memory */
	if (dbuf) { l->dbuf = 1; l->bytes = xp_dbuf_layout_bytes(*out); if (emb) l->embedded = xp_dbuf_embedded(d, *out, ci); }
	free(mtmp);
	xp_map_put(&g_dsls, H(*out), l);
	return VK_SUCCESS;
}

static void dsl_free(xp_dsl *l)
{
	for (uint32_t i = 0; i < l->n; i++) free((void *)l->b[i].pImmutableSamplers);
	free(l);
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyDescriptorSetLayout(VkDevice dev, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	/* a merged layout refers to our description, not to the driver's object */
	xp_dsl *x = l ? xp_map_del(&g_dsls, H(l)) : NULL;
	if (x && !x->used) dsl_free(x);
	d->DestroyDescriptorSetLayout(dev, l, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_AllocateDescriptorSets(VkDevice dev, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->AllocateDescriptorSets(dev, ai, out);
	if (r || !atomic_load_explicit(&d->varcount, memory_order_relaxed)) return r;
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
	v->reuse = 1;
	for (int s = 0; s < nsrc; s++) {
		v->base[s] = next; next += srcd[s]->max_binding + 1; nb += srcd[s]->n;
		v->uab |= srcd[s]->uab; v->reuse &= !srcd[s]->late && !srcd[s]->is_push;
		srcd[s]->used = 1;
	}
	VkDescriptorSetLayoutBinding *b = calloc(nb ? nb : 1, sizeof(*b));
	VkDescriptorBindingFlags *bf = calloc(nb ? nb : 1, sizeof(*bf));
	uint32_t k = 0;
	/* a set with update-after-bind bindings may not have dynamic buffers: such a merged set is made per window */
	if (push) { b[k] = (VkDescriptorSetLayoutBinding){ 0, v->uab ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL }; add_size(v, b[k].descriptorType, 1); k++; }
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
		pl->ndyn[s] = pl->dsl[s] ? pl->dsl[s]->ndyn : 0; pl->pd[s] = pl->dsl[s] ? pl->dsl[s]->pd : NULL;
		if (d->degamma && pl->dsl[s]) for (uint32_t i = 0; i < pl->dsl[s]->n && pl->nyuv < 4; i++) {
			const VkDescriptorSetLayoutBinding *b = &pl->dsl[s]->b[i]; uint32_t m = b->pImmutableSamplers && b->descriptorCount ? xp_yuv_sampler(b->pImmutableSamplers[0]) : 0;
			if (m) pl->yuv[pl->nyuv++] = (xp_yuv){ s, b->binding, m };
		}
		if (s >= XP_VSET && pl->dsl[s]) pl->dsl[s]->used = 1;	/* xp_bp.setd */
		if (pl->dsl[s] && pl->dsl[s]->dbuf) {
			if (nsets > XP_NATIVE_SETS || (nsets > XP_VSET && push_virt)) { ALOGE("descriptor buffers: %d sets, %u push bytes are too many", nsets, push_end); free(pl); return VK_ERROR_INITIALIZATION_FAILED; }
			pl->bytes[s] = pl->dsl[s]->bytes; pl->embedded[s] = pl->dsl[s]->embedded;
		}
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
	VkPushConstantRange idx_range = { push_stages, 0, d->heap ? XP_NATIVE_PUSH : 4 };	/* the slot index (spv_remap.c); heap addresses and the start of the push data (spv_heap.c) */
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

void xp_layout_own_push(VkPipelineLayout l) { xp_pl *pl = pl_of(l); if (pl) pl->remap.push_binding = -1; }

void xp_layout_bytes(VkPipelineLayout l, uint32_t first, uint32_t n, uint32_t *bytes)
{
	const xp_pl *pl = pl_of(l);
	for (uint32_t i = 0; i < n; i++) bytes[i] = pl && first + i < XP_NATIVE_SETS ? pl->bytes[first + i] : 0;
}
VkDescriptorSet xp_layout_embedded(VkPipelineLayout l, uint32_t set)
{
	const xp_pl *pl = pl_of(l);
	return pl && set < XP_NATIVE_SETS ? pl->embedded[set] : VK_NULL_HANDLE;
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

int xp_lane = 1;	/* spv_lane.c; debug.vendor.xpvk.lane */
int xp_small = 1;	/* spv_small.c; debug.vendor.xpvk.small */
int xp_at64;	/* spv_at64.c; debug.vendor.xpvk.atomic64 */
int xp_matorder;

static int module_code(VkShaderModule m, const uint32_t **code, size_t *nw)
{
	if (!m) return 0;
	if (xp_a6xx_ok) return xp_module_code(m, code, nw);
	xp_module *x = xp_map_get(&g_modules, H(m));
	if (!x || !x->code) return 0;
	*code = x->code; *nw = x->n;
	return 1;
}

/* Every shader of every app comes through here: the passes run only for modules that declare what they repair, and
 * nothing is kept unless it is needed later (measured on a 15 KB shader: 60 us before, 1.3 us now, driver 1.2 us). */
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
	xp_device *d = xp_dev_of(dev);
	uint32_t caps = xpvk_caps(ci->pCode, ci->codeSize / 4); int count = XP_COUNTS(d); if (count) xp_count_shader(ci->pCode, ci->codeSize / 4);
	if ((caps & XPC_DRAWPARAMS) && d->mdraw && xpvk_reads_draw_index(ci->pCode, ci->codeSize / 4)) atomic_store(&d->draw_index, 1);
	caps &= ~(uint32_t)XPC_DRAWPARAMS; if (xp_matorder && xpvk_mat_chain(ci->pCode, ci->codeSize / 4)) caps |= XPC_MATS;
	if (!caps && xp_a6xx_ok) return d->CreateShaderModule(dev, ci, a, out);
	int order = !!(caps & XPC_INTERLOCK);	/* see spv_hints.c */
	uint32_t *lo = NULL, *hs = NULL, *b6 = NULL, *fc = NULL, *rq = NULL, *mo = NULL, *sm = NULL, *at = NULL, *la = NULL; size_t lan = 0, atn = 0, lon = 0, hsn = 0, b6n = 0, fcn = 0, rqn = 0, mon = 0, smn = 0;
	VkShaderModuleCreateInfo c = *ci;
	if (caps & XPC_RAYQUERY) { if (xpvk_ray_query(c.pCode, c.codeSize / 4, 0, &rq, &rqn) == 1) { c.pCode = rq; c.codeSize = rqn * 4; } else ALOGE("ray tracing: a shader could not be changed"); }
	if ((caps & (XPC_EXPECT | XPC_INTERLOCK)) && xpvk_strip_hints(c.pCode, c.codeSize / 4, &hs, &hsn) == 1) { c.pCode = hs; c.codeSize = hsn * 4; }
	if ((caps & XPC_SMALL) && xp_small && xpvk_lower_small(c.pCode, c.codeSize / 4, &sm, &smn) == 1) { c.pCode = sm; c.codeSize = smn * 4; }
	if ((caps & XPC_8BIT) && xpvk_lower_8bit(c.pCode, c.codeSize / 4, &lo, &lon) == 1) { c.pCode = lo; c.codeSize = lon * 4; }
	if ((caps & XPC_AT64) && xp_at64 && xpvk_atomic64(c.pCode, c.codeSize / 4, d->at64, &at, &atn) == 1) { c.pCode = at; c.codeSize = atn * 4; }
	if ((caps & XPC_INT64) && xpvk_int64(c.pCode, c.codeSize / 4, &b6, &b6n) == 1) { c.pCode = b6; c.codeSize = b6n * 4; }
	if ((caps & XPC_LANE) && xp_lane && xpvk_lane(c.pCode, c.codeSize / 4, &la, &lan) == 1) { c.pCode = la; c.codeSize = lan * 4; }
	if ((caps & XPC_COORD) && xpvk_coord(c.pCode, c.codeSize / 4, &fc, &fcn) == 1) { c.pCode = fc; c.codeSize = fcn * 4; }
	if ((caps & XPC_MATS) && xpvk_matorder(c.pCode, c.codeSize / 4, &mo, &mon) == 1) { c.pCode = mo; c.codeSize = mon * 4; }
	if (count) { if (mo) xp_count(&g_cnt.reordered, 1); if (sm) xp_count(&g_cnt.small, 1); if (at) xp_count(&g_cnt.at64, 1); }
	VkResult r = d->CreateShaderModule(dev, &c, a, out);
	if (r == VK_SUCCESS && (!xp_a6xx_ok || order)) {
		xp_module *m = calloc(1, sizeof(*m));
		if (!xp_a6xx_ok) { m->n = c.codeSize / 4; m->code = malloc(c.codeSize); memcpy(m->code, c.pCode, c.codeSize); }
		if (order) { m->order = 1; atomic_store(&d->order_mod, 1); }
		xp_map_put(&g_modules, H(*out), m);
	}
	free(lo); free(hs); free(b6); free(fc); free(rq); free(mo); free(sm); free(at); free(la);
	return r;
}

void xp_module_inherit(xp_device *d, VkShaderModule from, VkShaderModule to)
{
	xp_module *a = atomic_load_explicit(&d->order_mod, memory_order_relaxed) ? xp_map_get(&g_modules, H(from)) : NULL; if (!a || !a->order || xp_map_get(&g_modules, H(to))) return;
	xp_module *m = calloc(1, sizeof(*m)); if (m) { m->order = 1; xp_map_put(&g_modules, H(to), m); }
}

static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;	/* refs and dead */
void xp_module_ref(xp_device *d, VkShaderModule m)
{
	pthread_mutex_lock(&g_mod_lock);
	atomic_store(&d->mod_refs, 1);
	xp_module *x = xp_map_get(&g_modules, H(m));
	if (!x) { x = calloc(1, sizeof(*x)); xp_map_put(&g_modules, H(m), x); }
	x->refs++;
	pthread_mutex_unlock(&g_mod_lock);
}

static void module_free(xp_device *d, VkShaderModule m, xp_module *x, const VkAllocationCallbacks *a)
{
	if (x) { free(x->code); free(x); }
	d->DestroyShaderModule(d->dev, m, a);
}

void xp_module_unref(xp_device *d, VkShaderModule m)
{
	pthread_mutex_lock(&g_mod_lock);
	xp_module *x = xp_map_get(&g_modules, H(m));
	int gone = x && !--x->refs && x->dead;
	if (gone) xp_map_del(&g_modules, H(m));
	pthread_mutex_unlock(&g_mod_lock);
	if (gone) module_free(d, m, x, NULL);
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyShaderModule(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (!m || (xp_a6xx_ok && !atomic_load_explicit(&d->order_mod, memory_order_relaxed) && !atomic_load_explicit(&d->mod_refs, memory_order_relaxed))) { d->DestroyShaderModule(dev, m, a); return; }
	pthread_mutex_lock(&g_mod_lock);
	xp_module *x = xp_map_get(&g_modules, H(m));
	int keep = x && x->refs;
	if (keep) x->dead = 1; else xp_map_del(&g_modules, H(m));
	pthread_mutex_unlock(&g_mod_lock);
	if (!keep) module_free(d, m, x, a);
}

/* kept create infos (dru.c copies) hold on to their modules */
static void clone_ref(xp_device *d, const xp_dru *x)
{
	const VkGraphicsPipelineCreateInfo *ci = xp_clone_ci(x);
	for (uint32_t i = 0; i < ci->stageCount; i++) if (ci->pStages[i].module) xp_module_ref(d, ci->pStages[i].module);
}
static void clone_free(xp_device *d, xp_dru *x)
{
	if (!x) return;
	const VkGraphicsPipelineCreateInfo *ci = xp_clone_ci(x);
	for (uint32_t i = 0; i < ci->stageCount; i++) if (ci->pStages[i].module) xp_module_unref(d, ci->pStages[i].module);
	xp_dru_free(x);
}

/* Prepare the shader stages of one pipeline: inline module code (VkShaderModuleCreateInfo in the stage's pNext) gets
 * the 8-bit lowering; virtual layouts get the set/push remap. Rewritten code goes into a temporary module; an inline
 * create info is unlinked from the app's chain for the driver call (restored afterwards), since the driver must not
 * see both a module and inline code. */
typedef struct {
	VkPipelineShaderStageCreateInfo st[8];
	VkShaderModule tmp[8]; int ntmp;
	uint32_t *bufs[64]; int nbufs;
	int order;	/* the fragment shader wants primitive order */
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

/* vattr: the vertex attribute locations given, for shaders whose others must read (0, 0, 0, 1); NULL: as the driver does */
static int fix_stages(xp_device *d, const VkPipelineShaderStageCreateInfo *in, uint32_t *pn, xp_pl *pl, stage_fix *f, VkPrimitiveTopology topo, const uint64_t *vattr)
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
			if (atomic_load_explicit(&d->order_mod, memory_order_relaxed)) { xp_module *m = xp_map_get(&g_modules, H(in[i].module)); if (m) f->order |= m->order; }
			if (!module_code(in[i].module, &code, &nw)) continue;
			fcode[i] = code; fnw[i] = nw;
			if ((!pl || (!pl->virt && !pl->nyuv)) && !vattr) continue;
		} else if (inl) {
			code = inl->pCode; nw = inl->codeSize / 4;
			uint32_t *lo; size_t lon; uint32_t caps = xpvk_caps(code, nw); int count = XP_COUNTS(d); if (count) xp_count_shader(code, nw);
			f->order |= !!(caps & XPC_INTERLOCK);
			if ((caps & XPC_RAYQUERY) && xpvk_ray_query(code, nw, 0, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if ((caps & (XPC_EXPECT | XPC_INTERLOCK)) && xpvk_strip_hints(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if ((caps & XPC_SMALL) && xp_small && xpvk_lower_small(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; if (count) xp_count(&g_cnt.small, 1); }
			if ((caps & XPC_8BIT) && xpvk_lower_8bit(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if ((caps & XPC_AT64) && xp_at64 && xpvk_atomic64(code, nw, d->at64, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; if (count) xp_count(&g_cnt.at64, 1); }
			if ((caps & XPC_INT64) && xpvk_int64(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if ((caps & XPC_LANE) && xp_lane && xpvk_lane(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if ((caps & XPC_COORD) && xpvk_coord(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; }
			if (xp_matorder && xpvk_mat_chain(code, nw) && xpvk_matorder(code, nw, &lo, &lon) == 1) { f->bufs[f->nbufs++] = lo; code = lo; nw = lon; ch = 1; if (count) xp_count(&g_cnt.reordered, 1); }
		} else continue;
		if (vattr && in[i].stage == VK_SHADER_STAGE_VERTEX_BIT) {
			uint32_t *va; size_t van;
			if (xpvk_vattr(code, nw, *vattr, &va, &van) == 1) { f->bufs[f->nbufs++] = va; code = va; nw = van; ch = 1; }
		}
		if (pl && pl->nyuv) {
			uint32_t *yv; size_t yvn;
			if (xpvk_yuv(code, nw, pl->yuv, pl->nyuv, &yv, &yvn) == 1) { f->bufs[f->nbufs++] = yv; code = yv; nw = yvn; ch = 1; }
		}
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

static void pipe_put(xp_device *d, VkPipeline p, xp_pipe *x)
{
	atomic_fetch_add(&d->recs, 1);
	xp_map_put(&g_pipes, H(p), x);
	atomic_fetch_add(&g_pipe_gen, 1);
}

/* only pipelines with something to remember: a virtual layout or variants */
static void record_pipes(xp_device *d, VkPipeline *p, uint32_t n, xp_pl *const *pls, xp_pipe *const *cwe)
{
	for (uint32_t i = 0; i < n; i++) {
		int virt = pls[i] && pls[i]->virt;
		if (!p[i] || (!virt && !(cwe && cwe[i]))) continue;
		xp_pipe *x = cwe && cwe[i] ? cwe[i] : calloc(1, sizeof(*x));
		x->pl = virt ? pls[i] : NULL; x->kind = virt ? K_VIRT : K_NATIVE;
		pipe_put(d, p[i], x);
	}
}

/* p's record, made if it has none */
static xp_pipe *pipe_rec(xp_device *d, VkPipeline p)
{
	xp_pipe *x = xp_map_get(&g_pipes, H(p));
	if (!x) { x = calloc(1, sizeof(*x)); x->kind = K_NATIVE; pipe_put(d, p, x); }
	return x;
}

/* dynamic color write enable: the variants for enable masks other than all-enabled. Every mask for up to 2
 * attachments; with more, only all-disabled (the pattern layered drivers such as Zink use), and the others when a draw
 * wants them, from a copy of app (what the app asked for; ci is what the driver got). */
static xp_pipe *cwe_variants(xp_device *d, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *app, const VkGraphicsPipelineCreateInfo *ci, uint32_t n, const VkAllocationCallbacks *a, int order)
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
		if (order) xp_order_pipeline(v, order);
		x->cwe_mask[x->cwe_nvar] = m; x->cwe_var[x->cwe_nvar++] = v;
	}
	atomic_store(&d->cwe, 1);
	if (n > 2) {	/* the static enables may be garbage: leave them out of the copy */
		VkGraphicsPipelineCreateInfo c = *app; VkPipelineColorBlendStateCreateInfo cb = *app->pColorBlendState; const VkBaseInStructure *s = cb.pNext;
		if (s && s->sType == VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT) cb.pNext = s->pNext;
		c.pColorBlendState = &cb; x->cwe_src = xp_ci_clone(&c); if (x->cwe_src) clone_ref(d, x->cwe_src);
		if (cache != xp_device_cache(d)) { x->cwe_cache = cache; pthread_mutex_lock(&g_cwe_lock); xp_map_put(&g_appcache, H(cache), d); pthread_mutex_unlock(&g_cwe_lock); }
	}
	return x;
}

/* threads of the app that record make pipelines too (cwe_make), so its caches are never externally synchronized */
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreatePipelineCache(VkDevice dev, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *out)
{
	VkPipelineCacheCreateInfo c = *ci; c.flags &= ~(VkPipelineCacheCreateFlags)VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;
	return xp_keep_cache(xp_dev_of(dev), &c, a, out, 0);
}
static VKAPI_ATTR void VKAPI_CALL xp_DestroyPipelineCache(VkDevice dev, VkPipelineCache c, const VkAllocationCallbacks *a)
{
	if (c) { pthread_mutex_lock(&g_cwe_lock); xp_map_del(&g_appcache, H(c)); pthread_mutex_unlock(&g_cwe_lock); }
	xp_keep_gone(xp_dev_of(dev), c);
	xp_dev_of(dev)->DestroyPipelineCache(dev, c, a);
}

static __thread int t_dru_inner;	/* creating a variant: no copy, not recorded */
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out);

static VkPipeline cwe_find(const cwe_more *m, uint32_t mask) { for (; m; m = m->next) if (m->mask == mask) return m->p; return VK_NULL_HANDLE; }
static VkPipeline cwe_make(xp_device *d, xp_pipe *x, VkPipeline p, uint32_t mask)
{
	pthread_mutex_lock(&g_cwe_lock);
	VkPipeline v = cwe_find(atomic_load(&x->cwe_more), mask);
	if (!v) {
		VkGraphicsPipelineCreateInfo c = *xp_clone_ci(x->cwe_src); VkPipelineColorBlendStateCreateInfo cb; VkPipelineColorBlendAttachmentState att[XP_CWE_MAX];
		xp_cwe_blend(c.pColorBlendState, mask, &cb, att); c.pColorBlendState = &cb;
		VkPipelineDynamicStateCreateInfo dy = *c.pDynamicState; VkDynamicState st[dy.dynamicStateCount]; uint32_t k = 0;
		for (uint32_t i = 0; i < dy.dynamicStateCount; i++) if (dy.pDynamicStates[i] != VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT) st[k++] = dy.pDynamicStates[i];
		dy.dynamicStateCount = k; dy.pDynamicStates = st; c.pDynamicState = &dy;
		/* in the app's cache, while it lives, are the shaders: 0.1 ms, 7 ms without them */
		VkPipelineCache pc = x->cwe_cache && xp_map_get(&g_appcache, H(x->cwe_cache)) == d ? x->cwe_cache : xp_device_cache(d);
		t_dru_inner = 1; VkResult r = xp_CreateGraphicsPipelines(d->dev, pc, 1, &c, NULL, &v); t_dru_inner = 0;
		cwe_more *m = malloc(sizeof(*m));
		if (r != VK_SUCCESS || !v) v = p;	/* every attachment stays enabled */
		if (m) { *m = (cwe_more){ mask, v, atomic_load(&x->cwe_more) }; atomic_store(&x->cwe_more, m); }
	}
	pthread_mutex_unlock(&g_cwe_lock);
	return v;
}

static VkPipeline cwe_pick(xp_device *d, xp_pipe *x, VkPipeline p, uint32_t mask)
{
	uint32_t full = (1u << x->cwe_n) - 1;
	mask &= full;
	if (mask == full) return p;
	for (uint32_t k = 0; k < x->cwe_nvar; k++) if (x->cwe_mask[k] == mask) return x->cwe_var[k];
	VkPipeline v = cwe_find(atomic_load(&x->cwe_more), mask);
	return v ? v : x->cwe_src ? cwe_make(d, x, p, mask) : p;
}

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
	if (x && x->cwe_n) return;
	xp_dru *c = xp_ci_clone(ci);
	if (!c) return;
	clone_ref(d, c);
	x = pipe_rec(d, p);
	x->cons = c; x->cons_extra = cs->extraPrimitiveOverestimationSize; x->cons_last = last;
	const VkPipelineViewportStateCreateInfo *v = xp_clone_ci(c)->pViewportState;
	if (!dyn_vp && v && v->pViewports && v->viewportCount) { x->cons_static = 1; x->cons_vp[0] = v->pViewports[0]; }
}

static int stage_code(const VkPipelineShaderStageCreateInfo *st, const uint32_t **code, size_t *nw)
{
	if (module_code(st->module, code, nw)) return 1;
	for (const VkBaseInStructure *s = st->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
			*code = ((const VkShaderModuleCreateInfo *)s)->pCode; *nw = ((const VkShaderModuleCreateInfo *)s)->codeSize / 4;
			return 1;
		}
	return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out);
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out);
static VKAPI_ATTR void VKAPI_CALL xp_DestroyShaderModule(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks *a);

static int cons_fs_ok(const VkGraphicsPipelineCreateInfo *ci)	/* one sample and one shading rate: bary.c may change the fragment shader */
{
	const VkPipelineMultisampleStateCreateInfo *m = ci->pMultisampleState;
	if (!m || m->rasterizationSamples != VK_SAMPLE_COUNT_1_BIT) return 0;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR) return 0;
	for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++) if (ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR || ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT) return 0;
	return 1;
}
static int cons_tests(const VkGraphicsPipelineCreateInfo *ci)	/* depth or stencil: 0 not tested, 1 only tested, 2 may be written */
{
	const VkPipelineDepthStencilStateCreateInfo *z = ci->pDepthStencilState; int dt = 0, dw = 0, st = 0;
	for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++) {
		VkDynamicState d = ci->pDynamicState->pDynamicStates[i];
		dt |= d == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE; dw |= d == VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE; st |= d == VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE;
	}
	if (!z) return dt || st ? 2 : 0;
	dt |= z->depthTestEnable; st |= z->stencilTestEnable;
	return st || (dt && (dw || z->depthWriteEnable)) ? 2 : dt || z->depthBoundsTestEnable;
}
static int cons_clips(const VkPipelineRasterizationStateCreateInfo *r)
{
	for (const VkBaseInStructure *s = r->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) return ((const VkPipelineRasterizationDepthClipStateCreateInfoEXT *)s)->depthClipEnable;
	return !r->depthClampEnable;
}
static int cons_cull(const VkGraphicsPipelineCreateInfo *ci)	/* 1: what goes clockwise on the screen is culled, -1: what goes counterclockwise */
{
	VkCullModeFlags c = ci->pRasterizationState->cullMode;
	for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++) if (ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_CULL_MODE || ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_FRONT_FACE) return 0;
	if (c != VK_CULL_MODE_FRONT_BIT && c != VK_CULL_MODE_BACK_BIT) return 0;
	return (c == VK_CULL_MODE_BACK_BIT) == (ci->pRasterizationState->frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE) ? 1 : -1;
}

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
	uint32_t *gs, *nf = NULL; size_t gsn, nfn = 0; int clip = cons_clips(ci->pRasterizationState);
	if (xpvk_conservative(vc, vn, ci->pStages[vs].pName, fc, fn, ci->pStages[fs].pName, v, x->cons_extra, x->cons_last, ci->pStages[fs].module && cons_fs_ok(ci), cons_tests(ci), cons_cull(ci), &clip, &gs, &gsn, &nf, &nfn)) goto fail;
	VkShaderModule gm = VK_NULL_HANDLE, fm = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, gsn * 4, gs };
	VkResult e = xp_CreateShaderModule(d->dev, &mi, NULL, &gm);
	free(gs);
	if (e == VK_SUCCESS && nf) { mi.codeSize = nfn * 4; mi.pCode = nf; e = xp_CreateShaderModule(d->dev, &mi, NULL, &fm); }
	free(nf);
	VkPipeline p = VK_NULL_HANDLE;
	if (e == VK_SUCCESS) {
		VkGraphicsPipelineCreateInfo c = *ci; VkPipelineShaderStageCreateInfo st[3];
		memcpy(st, ci->pStages, 2 * sizeof(st[0]));
		st[2] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gm, "main", NULL };
		if (fm) st[fs].module = fm;
		VkPipelineRasterizationStateCreateInfo rs = *c.pRasterizationState; VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv;
		if (clip) {	/* the shaders do the clipping (what else is chained here means nothing to the variant) */
			rs.depthClampEnable = VK_TRUE; rs.pNext = NULL; c.pRasterizationState = &rs;
			for (const VkBaseInStructure *s = ci->pRasterizationState->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT) { pv = *(const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT *)s; pv.pNext = NULL; rs.pNext = &pv; }
		}
		c.stageCount = 3; c.pStages = st;
		t_dru_inner = 1;
		e = xp_CreateGraphicsPipelines(d->dev, xp_device_cache(d), 1, &c, NULL, &p);
		t_dru_inner = 0;
	}
	if (gm) xp_DestroyShaderModule(d->dev, gm, NULL);
	if (fm) xp_DestroyShaderModule(d->dev, fm, NULL);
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

VkPipelineCache xp_device_cache(xp_device *d)
{
	pthread_mutex_lock(&d->lock);
	if (!d->cwe_cache && d->CreatePipelineCache) {
		VkPipelineCacheCreateInfo pc = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
		if (xp_keep_cache(d, &pc, NULL, &d->cwe_cache, 1) != VK_SUCCESS) d->cwe_cache = VK_NULL_HANDLE;
	}
	VkPipelineCache c = d->cwe_cache;
	pthread_mutex_unlock(&d->lock);
	return c;
}

/* What the driver compiled for a pipeline made without a cache is lost: the same shaders with another state cost everything
 * again (5.7 ms, 0.14 ms from a cache). Those get the device's cache, the first few thousand: it never forgets. */
static VkPipelineCache cache_or(xp_device *d, VkPipelineCache c, uint32_t n)
{
	enum { MOST = 4096 };
	if (c || !xp_a6xx_ok || atomic_load_explicit(&d->ncached, memory_order_relaxed) >= MOST) return c;
	atomic_fetch_add_explicit(&d->ncached, (int)n, memory_order_relaxed); return xp_device_cache(d);
}

/* descriptor buffer pipelines are normal ones to the driver (dbuf.c). The 64-bit flags sit in the app's chain: they are
 * changed for the call; *keep gets them (0: nothing to restore) */
static VkPipelineCreateFlags2CreateInfo *dbuf_flags(const void *chain, VkPipelineCreateFlags *flags, VkPipelineCreateFlags2 *keep)
{
	*flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
	for (const VkBaseInStructure *s = chain; s; s = s->pNext) {
		VkPipelineCreateFlags2CreateInfo *f = (void *)s;
		if (s->sType != VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO || !(f->flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_BUFFER_BIT_EXT)) continue;
		*keep = f->flags; f->flags &= ~(VkPipelineCreateFlags2)VK_PIPELINE_CREATE_2_DESCRIPTOR_BUFFER_BIT_EXT;
		return f;
	}
	return NULL;
}
typedef struct { VkPipelineCreateFlags2CreateInfo *f; VkPipelineCreateFlags2 keep; } flags_fix;

/* On the A660 path of 863.1, SP_PS_CNTL_0 (0xa980) with bit 28 set is emitted in draw-state group 11 (depth/stencil)
 * instead of group 1. When all 6 EDS1 depth/stencil states are dynamic, vkCmdBindPipeline sets no bit of group 11's
 * dirty mask, so binding a new pipeline with unchanged dynamic depth/stencil state reuses the previous pipeline's
 * group 11 — leaving a stale SP_PS_CNTL_0 (wrong wave size / register footprint -> instant GPU hang). */
static int all_ds_dyn(const VkGraphicsPipelineCreateInfo *c)
{
	unsigned m = 0;
	for (uint32_t i = 0; c->pDynamicState && i < c->pDynamicState->dynamicStateCount; i++) {
		switch (c->pDynamicState->pDynamicStates[i]) {
		case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE: m |= 1; break;
		case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: m |= 2; break;
		case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP: m |= 4; break;
		case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE: m |= 8; break;
		case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE: m |= 16; break;
		case VK_DYNAMIC_STATE_STENCIL_OP: m |= 32; break;
		default: break;
		}
	}
	return m == 0x3f;
}

/* whether anything here changes, checks or remembers one of these pipelines */
static int pipelines_plain(const xp_device *d, uint32_t n, const VkGraphicsPipelineCreateInfo *ci)
{
	if (!xp_a6xx_ok || atomic_load_explicit(&d->virt, memory_order_relaxed) || atomic_load_explicit(&d->order_mod, memory_order_relaxed) || d->zero_one || d->bary ||
	    d->unrestricted || d->conservative || d->ext_cwe || d->roaa || d->vattr || d->dbuf || d->degamma || (d->local_read && !atomic_load_explicit(&d->lr_reads, memory_order_relaxed))) return 0;
	for (uint32_t i = 0; i < n; i++) {
		if (d->CmdSetDepthTestEnable && all_ds_dyn(&ci[i])) return 0;
		for (uint32_t k = 0; k < ci[i].stageCount; k++) if (!ci[i].pStages[k].module) return 0;	/* code to look at */
	}
	return 1;
}

/* the vertex attribute locations of ci; 0: not known here (dynamic vertex input) */
static int attr_locations(const VkGraphicsPipelineCreateInfo *ci, uint64_t *have)
{
	*have = 0;
	for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++) if (ci->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT) return 0;
	if (!ci->pVertexInputState) return 0;
	for (uint32_t i = 0; i < ci->pVertexInputState->vertexAttributeDescriptionCount; i++) {
		uint32_t l = ci->pVertexInputState->pVertexAttributeDescriptions[i].location; VkFormat f = ci->pVertexInputState->pVertexAttributeDescriptions[i].format;
		if (l < 64) *have |= 1ull << l;
		if (l < 63 && (f == VK_FORMAT_R64G64B64_SFLOAT || f == VK_FORMAT_R64G64B64A64_SFLOAT)) *have |= 2ull << l;
	}
	return 1;
}

/* shaders that did not come through vkCreateShaderModule may read DrawIndex too: inline code, or code not given at all */
static void note_draw_index(xp_device *d, uint32_t n, const VkGraphicsPipelineCreateInfo *ci)
{
	for (uint32_t i = 0; i < n; i++) for (uint32_t k = 0; k < ci[i].stageCount; k++) {
		if (ci[i].pStages[k].module) continue;
		const VkShaderModuleCreateInfo *inl = NULL;
		for (const VkBaseInStructure *s = ci[i].pStages[k].pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) inl = (const void *)s;
		if (!inl || xpvk_reads_draw_index(inl->pCode, inl->codeSize / 4)) atomic_store(&d->draw_index, 1);
	}
}

/* colour outputs that do not go to the attachment of the same number (dynamicRenderingLocalRead) */
static void note_remap(xp_device *d, uint32_t n, const VkGraphicsPipelineCreateInfo *ci)
{
	for (uint32_t i = 0; i < n; i++) for (const VkBaseInStructure *s = ci[i].pNext; s; s = s->pNext) {
		const VkRenderingAttachmentLocationInfo *l = (const void *)s;
		if (s->sType != VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO || !l->pColorAttachmentLocations) continue;
		for (uint32_t k = 0; k < l->colorAttachmentCount; k++) if (l->pColorAttachmentLocations[k] != k) atomic_store(&d->lr_remap, 1);
	}
}

VkResult xp_create_pipelines(xp_device *d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	VkDevice dev = d->dev;
	if (d->mdraw && !atomic_load_explicit(&d->draw_index, memory_order_relaxed)) note_draw_index(d, n, ci);
	if (d->local_read && d->passes && !atomic_load_explicit(&d->lr_remap, memory_order_relaxed)) note_remap(d, n, ci);
	if (pipelines_plain(d, n, ci)) return d->CreateGraphicsPipelines(dev, cache, n, ci, a, out);
	VkGraphicsPipelineCreateInfo *c = malloc(n * sizeof(*c));
	stage_fix *f = calloc(n, sizeof(*f));
	xp_pl **pls = calloc(n, sizeof(*pls));
	VkPipelineRasterizationStateCreateInfo *rs = d->zero_one ? malloc(n * sizeof(*rs)) : NULL;
	VkPipelineRasterizationDepthClipStateCreateInfoEXT *dc = d->zero_one ? malloc(n * sizeof(*dc)) : NULL;
	VkPipelineColorBlendStateCreateInfo *cbs = NULL; VkPipelineColorBlendAttachmentState *cba = NULL;
	xp_pipe **cwe = NULL;
	flags_fix *ff = d->dbuf ? calloc(n, sizeof(*ff)) : NULL;
	VkResult r = VK_SUCCESS;
	for (uint32_t i = 0; i < n; i++) {
		c[i] = ci[i];
		if (ff) ff[i].f = dbuf_flags(ci[i].pNext, &c[i].flags, &ff[i].keep);
		if (rs && xp_zero_one_rs(d, &ci[i], &rs[i], &dc[i])) c[i].pRasterizationState = &rs[i];
		if (d->local_read && !ci[i].renderPass && !atomic_load_explicit(&d->lr_reads, memory_order_relaxed))
			for (uint32_t k = 0; k < ci[i].stageCount; k++) {
				const VkPipelineShaderStageCreateInfo *st = &ci[i].pStages[k];
				if (st->stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
				const uint32_t *code = NULL; size_t nw = 0;
				if (stage_code(st, &code, &nw) && xp_spv_reads_subpass(code, nw)) { atomic_store(&d->lr_reads, 1); if (xp_flush) atomic_store(&d->waits, 1); }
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
		uint64_t have; int va = d->vattr && attr_locations(&ci[i], &have);
		int k = fix_stages(d, ci[i].pStages, &c[i].stageCount, pls[i], &f[i], topo, va ? &have : NULL);
		if (k < 0) { r = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
		if (k) c[i].pStages = f[i].st;
	}
	/* the variants differ in blend state only: through a pipeline cache the driver reuses the compiled shaders
	 * (measured: pipeline + variant 5.7 ms, the same as the pipeline alone, instead of 11.8 ms). Without the app's
	 * cache, the device's own (made once: a cache per call costs 1.5 ms) is used. */
	if (cwe && !cache) cache = xp_device_cache(d);
	if (r == VK_SUCCESS) r = d->CreateGraphicsPipelines(dev, cache, n, c, a, out);
	int order[n ? n : 1];
	for (uint32_t i = 0; i < n; i++) {
		order[i] = f[i].order ? XP_ORDER_FLUSH : d->roaa ? xp_order_of(&ci[i]) : XP_ORDER_NONE;
		if (r >= 0 && order[i] && out[i]) xp_order_pipeline(out[i], order[i]);
	}
	if (r >= 0 && cwe)
		for (uint32_t i = 0; i < n; i++)
			cwe[i] = cwe[i] && out[i] ? cwe_variants(d, cache, &ci[i], &c[i], c[i].pColorBlendState->attachmentCount, a, order[i]) : NULL;
	if (r >= 0 && !t_dru_inner) {
		record_pipes(d, out, n, pls, cwe);
		if (d->CmdSetDepthTestEnable)
			for (uint32_t i = 0; i < n; i++) if (out[i] && all_ds_dyn(&ci[i])) {
				pipe_rec(d, out[i])->ds_dyn = 1;
				atomic_store(&d->ds_dyn, 1);
			}
		if (d->conservative)
			for (uint32_t i = 0; i < n; i++) if (out[i]) cons_record(d, &ci[i], out[i]);
		if (d->unrestricted)
			for (uint32_t i = 0; i < n; i++) {
				if (!out[i] || (cwe && cwe[i])) continue;
				xp_pipe *xq = xp_map_get(&g_pipes, H(out[i]));
				if (xq && xq->cons) continue;
				xp_dru *x = xp_dru_clone(d, &ci[i]);
				if (!x) continue;
				clone_ref(d, x);
				xp_pipe *xp = pipe_rec(d, out[i]); xp->dru_static = xp_dru_static(x); xp->dru = x;
			}
	}
	for (uint32_t i = 0; i < n; i++) free_fix(d, &f[i]);
	for (uint32_t i = 0; ff && i < n; i++) if (ff[i].f) ff[i].f->flags = ff[i].keep;
	free(ff);
	free(c); free(f); free(pls); free(rs); free(dc); free(cbs); free(cba); free(cwe);
	return r;
}

/* What a pipeline info itself describes: the parts of a pipeline library, all of them, or nothing if it only links others. The pointers to all other state may be anything. */
static unsigned own_parts(const VkGraphicsPipelineCreateInfo *c)
{
	const VkGraphicsPipelineLibraryCreateInfoEXT *l = NULL; int linked = 0;
	for (const VkBaseInStructure *s = c->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) l = (const void *)s;
		if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) linked |= ((const VkPipelineLibraryCreateInfoKHR *)s)->libraryCount > 0;
	}
	return l ? l->flags : linked ? 0 : 15;
}
static int has_dyn(const VkGraphicsPipelineCreateInfo *c, VkDynamicState d)
{
	for (uint32_t i = 0; c->pDynamicState && i < c->pDynamicState->dynamicStateCount; i++) if (c->pDynamicState->pDynamicStates[i] == d) return 1;
	return 0;
}
static int draws_nothing(const VkGraphicsPipelineCreateInfo *c, unsigned parts)	/* rasterizer discard: the state behind it counts for nothing either */
{
	return parts & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT && c->pRasterizationState && c->pRasterizationState->rasterizerDiscardEnable && !has_dyn(c, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE);
}
/* The blend state if it counts, else NULL: with rasterizer discard or without colour attachments the app may leave the pointer unset, and 863.1 does not follow it then. */
static const VkPipelineColorBlendStateCreateInfo *blend_state(const VkGraphicsPipelineCreateInfo *c)
{
	unsigned parts = own_parts(c); if (!c->pColorBlendState || !(parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) || draws_nothing(c, parts)) return NULL;
	int n = 0; if (c->renderPass) { n = xp_rp_colors(c->renderPass, c->subpass); if (n < 0) n = xp_rp_srgb(c->renderPass, c->subpass); }
	else for (const VkBaseInStructure *s = c->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) n = (int)((const VkPipelineRenderingCreateInfo *)s)->colorAttachmentCount;
	return n > 0 ? c->pColorBlendState : NULL;
}

/* logic operations on sRGB targets (lr.c, xp_srgb_only): the colour passes through unchanged. A copy of the pipelines without them, or NULL: none is concerned */
static VkGraphicsPipelineCreateInfo *plain_srgb(uint32_t n, const VkGraphicsPipelineCreateInfo *ci)
{
	struct fix { VkPipelineColorBlendStateCreateInfo b; VkPipelineColorBlendAttachmentState a[8]; } *f = NULL; VkGraphicsPipelineCreateInfo *c = NULL;
	for (uint32_t i = 0; i < n; i++) {
		const VkPipelineColorBlendStateCreateInfo *b = blend_state(&ci[i]); if (!b || !b->logicOpEnable || b->attachmentCount > 8 || !b->pAttachments) continue;
		int hit = 0; if (ci[i].renderPass) hit = xp_rp_srgb(ci[i].renderPass, ci[i].subpass);
		else for (const VkBaseInStructure *s = ci[i].pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) { const VkPipelineRenderingCreateInfo *r = (const void *)s; hit = xp_srgb_only(r->colorAttachmentCount, r->pColorAttachmentFormats); }
		if (!hit) continue;
		if (!c) { if (!(c = malloc(n * (sizeof *c + sizeof *f)))) return NULL; memcpy(c, ci, n * sizeof *c); f = (void *)(c + n); }
		f[i].b = *b; memcpy(f[i].a, b->pAttachments, b->attachmentCount * sizeof *b->pAttachments); for (uint32_t k = 0; k < b->attachmentCount; k++) f[i].a[k].blendEnable = VK_FALSE;
		f[i].b.logicOpEnable = VK_FALSE; f[i].b.pAttachments = f[i].a; c[i].pColorBlendState = &f[i].b;
	}
	return c;
}

/* primitive restart in a pipeline: 1 on lists, 2 on strips and fans. Topology or restart set by command: 0, not known here */
static int restarts(const VkGraphicsPipelineCreateInfo *c)
{
	const VkPipelineInputAssemblyStateCreateInfo *i = c->pInputAssemblyState;
	if (!i || !(own_parts(c) & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) || !i->primitiveRestartEnable || has_dyn(c, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) || has_dyn(c, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE)) return 0;
	switch (i->topology) {
	case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return 1;
	default: return 2;
	}
}

/* the pipelines without primitive restart on lists (hal.c, list_restart_asked), or NULL: none has it */
static VkGraphicsPipelineCreateInfo *plain_restart(uint32_t n, const VkGraphicsPipelineCreateInfo *ci)
{
	VkPipelineInputAssemblyStateCreateInfo *f = NULL; VkGraphicsPipelineCreateInfo *c = NULL;
	for (uint32_t i = 0; i < n; i++) {
		if (restarts(&ci[i]) != 1) continue;
		if (!c) { if (!(c = malloc(n * (sizeof *c + sizeof *f)))) return NULL; memcpy(c, ci, n * sizeof *c); f = (void *)(c + n); }
		f[i] = *ci[i].pInputAssemblyState; f[i].primitiveRestartEnable = VK_FALSE; c[i].pInputAssemblyState = &f[i];
	}
	return c;
}

/* State that is on but changes nothing: 863.1 hands it to the GPU all the same. Off, the results are the same bits:
 * blending with source ONE, destination ZERO, ADD (for the channels that are written); stencil that always passes and keeps or may not write; bounds of 0 to 1 for a depth
 * that cannot leave them; one shader run per sample where there is one sample. debug.vendor.xpvk.plain=0: as the app says. */
int xp_plain;
static int blend_nothing(const VkPipelineColorBlendAttachmentState *a)
{
	VkColorComponentFlags m = a->colorWriteMask;
	return (!(m & 7) || (a->srcColorBlendFactor == VK_BLEND_FACTOR_ONE && a->dstColorBlendFactor == VK_BLEND_FACTOR_ZERO && a->colorBlendOp == VK_BLEND_OP_ADD)) &&
		(!(m & 8) || (a->srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE && a->dstAlphaBlendFactor == VK_BLEND_FACTOR_ZERO && a->alphaBlendOp == VK_BLEND_OP_ADD));
}
static int stencil_nothing(const VkStencilOpState *s, int dynmask) { return s->compareOp == VK_COMPARE_OP_ALWAYS && ((!dynmask && !(s->writeMask & 255)) || (s->passOp == VK_STENCIL_OP_KEEP && s->depthFailOp == VK_STENCIL_OP_KEEP)); }
static VkGraphicsPipelineCreateInfo *plain_state(const xp_device *d, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, int count)
{
	struct fix { VkPipelineColorBlendStateCreateInfo b; VkPipelineColorBlendAttachmentState a[8]; VkPipelineDepthStencilStateCreateInfo z; VkPipelineMultisampleStateCreateInfo m; } *f = NULL; VkGraphicsPipelineCreateInfo *c = NULL;
	for (uint32_t i = 0; i < n; i++) {
		unsigned parts = own_parts(&ci[i]), bl = 0; if (draws_nothing(&ci[i], parts)) continue;
		const VkPipelineColorBlendStateCreateInfo *b = blend_state(&ci[i]); if (b && (b->attachmentCount > 8 || !b->pAttachments)) b = NULL;
		for (uint32_t k = 0; b && k < b->attachmentCount; k++) if (b->pAttachments[k].blendEnable && blend_nothing(&b->pAttachments[k])) bl |= 1u << k;
		const VkPipelineDepthStencilStateCreateInfo *z = parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT ? ci[i].pDepthStencilState : NULL;
		int st = z && z->stencilTestEnable && !has_dyn(&ci[i], VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE) && !has_dyn(&ci[i], VK_DYNAMIC_STATE_STENCIL_OP), dm = st && has_dyn(&ci[i], VK_DYNAMIC_STATE_STENCIL_WRITE_MASK);
		st = st && stencil_nothing(&z->front, dm) && stencil_nothing(&z->back, dm);
		int bo = z && z->depthBoundsTestEnable && z->minDepthBounds <= 0 && z->maxDepthBounds >= 1 && !d->unrestricted && !has_dyn(&ci[i], VK_DYNAMIC_STATE_DEPTH_BOUNDS) && !has_dyn(&ci[i], VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE);
		const VkPipelineMultisampleStateCreateInfo *m = parts & (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) ? ci[i].pMultisampleState : NULL;
		int sh = m && m->sampleShadingEnable && m->rasterizationSamples == VK_SAMPLE_COUNT_1_BIT && !m->pNext;
		if (!bl && !st && !bo && !sh) continue;
		if (!c) { if (!(c = malloc(n * (sizeof *c + sizeof *f)))) return NULL; memcpy(c, ci, n * sizeof *c); f = (void *)(c + n); }
		if (bl) { f[i].b = *b; memcpy(f[i].a, b->pAttachments, b->attachmentCount * sizeof *b->pAttachments); for (uint32_t k = 0; k < b->attachmentCount; k++) if (bl >> k & 1) f[i].a[k].blendEnable = VK_FALSE; f[i].b.pAttachments = f[i].a; c[i].pColorBlendState = &f[i].b; }
		if (st || bo) { f[i].z = *z; if (st) f[i].z.stencilTestEnable = VK_FALSE; if (bo) f[i].z.depthBoundsTestEnable = VK_FALSE; c[i].pDepthStencilState = &f[i].z; }
		if (sh) { f[i].m = *m; f[i].m.sampleShadingEnable = VK_FALSE; c[i].pMultisampleState = &f[i].m; }
		if (count) { if (bl) xp_count(&g_cnt.noblend, 1); if (st) xp_count(&g_cnt.nostencil, 1); if (bo || sh) xp_count(&g_cnt.noother, 1); }
	}
	return c;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	xp_device *d = xp_dev_of(dev); if (XP_COUNTS(d)) for (uint32_t i = 0; i < n; i++) {
		if (t_dru_inner) break;
		const VkPipelineColorBlendStateCreateInfo *b = blend_state(&ci[i]); if (b && b->logicOpEnable) xp_count(&g_cnt.logicop, 1);
		xp_count(&g_cnt.pipes, 1); int re = restarts(&ci[i]); if (re) xp_count(re == 1 ? &g_cnt.relist : &g_cnt.restrip, 1); if (re == 1 && d->norestart) xp_count(&g_cnt.relist_off, 1);
	}
	VkGraphicsPipelineCreateInfo *own = d->logicop ? plain_srgb(n, ci) : NULL; if (own) ci = own;
	VkGraphicsPipelineCreateInfo *own2 = d->norestart ? plain_restart(n, ci) : NULL; if (own2) ci = own2;
	VkGraphicsPipelineCreateInfo *own3 = xp_plain ? plain_state(d, n, ci, XP_COUNTS(d) && !t_dru_inner) : NULL; if (own3) ci = own3;
	VkResult r = d->gpl && xp_gpl_wanted(n, ci) ? xp_gpl_create(d, cache, n, ci, a, out) : xp_create_pipelines(d, cache_or(d, cache, n), n, ci, a, out);
	if (d->keep) xp_keep_made(d);
	for (uint32_t i = 0; d->dbuf && r >= 0 && i < n; i++) {
		VkPipelineCreateFlags2 f = ci[i].flags;
		for (const VkBaseInStructure *s = ci[i].pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) f |= ((const VkPipelineCreateFlags2CreateInfo *)s)->flags;
		if ((f & VK_PIPELINE_CREATE_2_DESCRIPTOR_BUFFER_BIT_EXT) && !(f & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) && xp_a6xx_reads_pass(out[i])) atomic_store(&d->untiled, 1);
	}
	free(own3); free(own2); free(own);
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateComputePipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	xp_device *d = xp_dev_of(dev); if (d->keep) { cache = cache_or(d, cache, n); xp_keep_made(d); }
	int plain = xp_a6xx_ok && !atomic_load_explicit(&d->virt, memory_order_relaxed) && !d->dbuf && !d->degamma;
	for (uint32_t i = 0; plain && i < n; i++) plain = ci[i].stage.module != VK_NULL_HANDLE;
	if (plain) return d->CreateComputePipelines(dev, cache, n, ci, a, out);
	VkComputePipelineCreateInfo *c = malloc(n * sizeof(*c));
	stage_fix *f = calloc(n, sizeof(*f));
	xp_pl **pls = calloc(n, sizeof(*pls));
	flags_fix *ff = d->dbuf ? calloc(n, sizeof(*ff)) : NULL;
	VkResult r = VK_SUCCESS;
	for (uint32_t i = 0; i < n; i++) {
		c[i] = ci[i];
		if (ff) ff[i].f = dbuf_flags(ci[i].pNext, &c[i].flags, &ff[i].keep);
		pls[i] = ci[i].layout ? xp_map_get(&g_pls, H(ci[i].layout)) : NULL;
		uint32_t one = 1;
		int k = fix_stages(d, &ci[i].stage, &one, pls[i], &f[i], VK_PRIMITIVE_TOPOLOGY_POINT_LIST, NULL);
		if (k < 0) { r = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
		if (k) c[i].stage = f[i].st[0];
	}
	if (r == VK_SUCCESS) r = d->CreateComputePipelines(dev, cache, n, c, a, out);
	if (r >= 0) record_pipes(d, out, n, pls, NULL);
	for (uint32_t i = 0; i < n; i++) free_fix(d, &f[i]);
	for (uint32_t i = 0; ff && i < n; i++) if (ff[i].f) ff[i].f->flags = ff[i].keep;
	free(c); free(f); free(pls); free(ff);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyPipeline(VkDevice dev, VkPipeline p, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (d->gpl && p && xp_gpl_destroy(d, p)) return;
	if (!p || !atomic_load_explicit(&d->recs, memory_order_relaxed)) { d->DestroyPipeline(dev, p, a); return; }
	xp_pipe *x = xp_map_del(&g_pipes, H(p));
	if (x) { atomic_fetch_sub(&d->recs, 1); atomic_fetch_add(&g_pipe_gen, 1); }
	if (x) for (uint32_t k = 0; k < x->cwe_nvar; k++) d->DestroyPipeline(dev, x->cwe_var[k], a);
	for (cwe_more *m = x ? atomic_load(&x->cwe_more) : NULL, *n; m; m = n) { n = m->next; if (m->p != p) d->DestroyPipeline(dev, m->p, NULL); free(m); }
	if (x && x->cwe_src) clone_free(d, x->cwe_src);
	if (x && x->cons) {
		for (int k = 0; k < x->ncons; k++) if (x->cons_var[k]) d->DestroyPipeline(dev, x->cons_var[k], NULL);
		clone_free(d, x->cons);
	}
	if (x && x->dru) {
		uint64_t v = atomic_load(&x->dru_var);
		if (v > 1) d->DestroyPipeline(dev, (VkPipeline)v, NULL);
		clone_free(d, x->dru);
	}
	free(x);
	d->DestroyPipeline(dev, p, a);
}
void xp_destroy_pipeline(xp_device *d, VkPipeline p) { xp_DestroyPipeline(d->dev, p, NULL); }

/* ================= descriptor update templates ================= */

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateDescriptorUpdateTemplate(VkDevice dev, const VkDescriptorUpdateTemplateCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
	xp_device *d = xp_dev_of(dev);
	int push = ci->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS; VkDescriptorUpdateTemplateCreateInfo c;
	xp_pl *pl = push ? pl_of(ci->pipelineLayout) : NULL;
	if (pl && ci->set < XP_MAX_SETS && pl->pd[ci->set]) { c = *ci; ci = &c; c.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET; c.descriptorSetLayout = xp_pd_handle(pl->pd[ci->set]); }
	VkResult r = d->CreateDescriptorUpdateTemplate(dev, ci, a, out);
	if (r || !push) return r;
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
	atomic_fetch_add(&g_tmpl_gen, 1);
	d->DestroyDescriptorUpdateTemplate(dev, t, a);
}

/* ================= command buffers ================= */

static xp_cb *cb_of(VkCommandBuffer c)
{
	unsigned g = atomic_load_explicit(&g_cb_gen, memory_order_acquire);
	xp_cb *cb;
	if (tl_cb.k == H(c) && tl_cb.gen == g && tl_cb.v) cb = tl_cb.v;
	else {
		cb = xp_map_get(&g_cbs, H(c));
		if (!cb) {
			xp_device *d = xp_dev_of_cmd(c);
			if (!d) return NULL;
			cb = calloc(1, sizeof(*cb)); cb->d = d;
			xp_map_put(&g_cbs, H(c), cb);
		}
		tl_cb.k = H(c); tl_cb.gen = g; tl_cb.v = cb;
	}
	cb->dirty = 1;
	return cb;
}

void **xp_cb_cmi(VkCommandBuffer c) { xp_cb *cb = cb_of(c); return cb ? &cb->cmi : NULL; }
void **xp_cb_pushd(VkCommandBuffer c) { xp_cb *cb = cb_of(c); return cb ? &cb->pushd : NULL; }
void **xp_cb_dyn(VkCommandBuffer c) { xp_cb *cb = cb_of(c); return cb ? &cb->dyn : NULL; }
void **xp_cb_heap(VkCommandBuffer c) { xp_cb *cb = cb_of(c); return cb ? &cb->heap : NULL; }
xp_settled *xp_cb_settled(VkCommandBuffer c) { xp_cb *cb = cb_of(c); return cb ? &cb->settled : NULL; }
void **xp_cb_dbuf(VkCommandBuffer c) { xp_cb *cb = cb_of(c); return cb ? &cb->dbuf : NULL; }

static void cb_recycle(xp_cb *cb)
{
	xp_device *d = cb->d;
	if (!cb->dirty) return;
	cb->dirty = 0;
	for (int i = 0; i < cb->nowned; i++) vdsl_release(cb->owned[i].v, cb->owned[i].s);
	if (cb->nowned) memset(cb->hash, 0, sizeof(cb->hash));
	cb->nowned = 0;
	if (cb->chunks) {
		pthread_mutex_lock(&d->lock);
		for (xp_chunk *k = cb->chunks, *n; k; k = n) { xp_chunk **l = &d->free_chunks[k->size > XP_CHUNK]; n = k->next; k->next = *l; *l = k; }
		pthread_mutex_unlock(&d->lock);
	}
	cb->chunks = NULL; cb->chunk = NULL; cb->have_slot = 0; cb->chunk_off = 0; cb->win = 0;
	for (int i = 0; i < 2; i++) memset(&cb->bp[i], 0, offsetof(xp_bp, dyn));
	memset(cb->push, 0, sizeof(cb->push)); cb->push_late = 0;
	cb->cwe_pipe = VK_NULL_HANDLE; cb->cwe_set = 0;
	cb->dru_pipe = VK_NULL_HANDLE; cb->vp_out = 0;
	cb->cons_pipe = VK_NULL_HANDLE; cb->vp0_set = 0;
	cb->ds_depth_test = 0; memset(&cb->settled, 0, sizeof cb->settled);
	free(cb->cmi); cb->cmi = NULL; cb->scr = NULL;
	if (cb->dyn) xp_dyn_forget(cb->dyn);
}

/* the pool's record; it lists the pool's command buffers, so a reset touches those only */
static xp_pool *pool_of(VkCommandPool p, int make)
{
	xp_pool *x = xp_map_get(&g_pools, H(p));
	if (x || !make) return x;
	x = calloc(1, sizeof(*x)); pthread_mutex_init(&x->lock, NULL);	/* a pool is externally synchronized: no race to make it */
	xp_map_put(&g_pools, H(p), x);
	return x;
}
static void cb_unlink(xp_cb *cb)
{
	if (!cb->pool) return;
	pthread_mutex_lock(&cb->pool->lock);
	*cb->pprev = cb->pnext; if (cb->pnext) cb->pnext->pprev = cb->pprev;
	pthread_mutex_unlock(&cb->pool->lock);
	cb->pool = NULL;
}

static void cb_forget(xp_device *d, VkCommandBuffer c)
{
	xp_cb *cb = xp_map_del(&g_cbs, H(c));
	xp_map_del(&g_cmd_dev, H(c));
	atomic_fetch_add(&g_cb_gen, 1);
	if (d->cond) xp_cond_forget(c);
	if (cb) { cb_unlink(cb); cb_recycle(cb); free(cb->owned); free(cb->dbuf); free(cb->heap); xp_pd_cmd_free(cb->pushd); free(cb->dyn); free(cb); }
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_AllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->AllocateCommandBuffers(dev, ai, out);
	if (r != VK_SUCCESS) return r;
	xp_pool *p = pool_of(ai->commandPool, 1);
	for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
		if (xp_map_get(&g_cbs, H(out[i]))) cb_forget(d, out[i]);
		xp_map_put(&g_cmd_dev, H(out[i]), d);
		xp_cb *cb = calloc(1, sizeof(*cb)); cb->d = d; cb->pool = p; cb->handle = out[i];
		pthread_mutex_lock(&p->lock);
		cb->pnext = p->head; cb->pprev = &p->head; if (p->head) p->head->pprev = &cb->pnext; p->head = cb;
		pthread_mutex_unlock(&p->lock);
		xp_map_put(&g_cbs, H(out[i]), cb);
	}
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_FreeCommandBuffers(VkDevice dev, VkCommandPool pool, uint32_t n, const VkCommandBuffer *c)
{
	xp_device *d = xp_dev_of(dev);
	d->FreeCommandBuffers(dev, pool, n, c);
	for (uint32_t i = 0; i < n; i++) if (c[i]) cb_forget(d, c[i]);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_ResetCommandPool(VkDevice dev, VkCommandPool pool, VkCommandPoolResetFlags f)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->ResetCommandPool(dev, pool, f);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed) || atomic_load_explicit(&d->pushd, memory_order_relaxed) || atomic_load_explicit(&d->ds_seen, memory_order_relaxed) || atomic_load_explicit(&d->ds_dyn, memory_order_relaxed)) {
		xp_pool *p = pool_of(pool, 0);
		for (xp_cb *cb = p ? p->head : NULL; cb; cb = cb->pnext) cb_recycle(cb);
	}
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyCommandPool(VkDevice dev, VkCommandPool pool, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	xp_pool *p = pool ? xp_map_del(&g_pools, H(pool)) : NULL;
	while (p && p->head) cb_forget(d, p->head->handle);
	if (p) { pthread_mutex_destroy(&p->lock); free(p); }
	d->DestroyCommandPool(dev, pool, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed) || atomic_load_explicit(&d->pushd, memory_order_relaxed) || atomic_load_explicit(&d->cwe, memory_order_relaxed) || atomic_load_explicit(&d->ds_seen, memory_order_relaxed) || atomic_load_explicit(&d->ds_dyn, memory_order_relaxed) || atomic_load_explicit(&d->waits, memory_order_relaxed) || d->unrestricted || d->conservative || d->cmi) { xp_cb *cb = cb_of(c); if (cb) cb_recycle(cb); }
	if (d->cond) xp_cond_begin(c, !!(bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT));
	return d->BeginCommandBuffer(c, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_ResetCommandBuffer(VkCommandBuffer c, VkCommandBufferResetFlags f)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (atomic_load_explicit(&d->virt, memory_order_relaxed) || atomic_load_explicit(&d->pushd, memory_order_relaxed) || atomic_load_explicit(&d->cwe, memory_order_relaxed) || atomic_load_explicit(&d->ds_seen, memory_order_relaxed) || atomic_load_explicit(&d->ds_dyn, memory_order_relaxed) || d->unrestricted || d->conservative || d->cmi) { xp_cb *cb = cb_of(c); if (cb) cb_recycle(cb); }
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
static xp_chunk *chunk_get(xp_device *d, int large)
{
	pthread_mutex_lock(&d->lock);
	xp_chunk *k = d->free_chunks[large];
	if (k) d->free_chunks[large] = k->next;
	pthread_mutex_unlock(&d->lock);
	if (k) { k->next = NULL; return k; }
	k = calloc(1, sizeof(*k)); k->size = large ? 8 * XP_CHUNK : XP_CHUNK;
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, k->size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
	if (d->CreateBuffer(d->dev, &bi, NULL, &k->buf)) { free(k); return NULL; }
	VkMemoryRequirements mr; d->GetBufferMemoryRequirements(d->dev, k->buf, &mr);
	uint32_t t, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	for (t = 0; t < d->memprops.memoryTypeCount; t++) if ((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want) break;
	VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t };
	if (t == d->memprops.memoryTypeCount || d->AllocateMemory(d->dev, &ma, NULL, &k->mem) || d->BindBufferMemory(d->dev, k->buf, k->mem, 0) ||
	    d->MapMemory(d->dev, k->mem, 0, k->size, 0, (void **)&k->map)) { d->DestroyBuffer(d->dev, k->buf, NULL); if (k->mem) d->FreeMemory(d->dev, k->mem, NULL); free(k); return NULL; }
	return k;
}

static int scratch(xp_cb *cb, uint32_t bytes)
{
	if (!cb || bytes > XP_CHUNK) return -1;
	if (!cb->scr || cb->scr_off + bytes > cb->scr->size) {
		xp_chunk *k = chunk_get(cb->d, cb->scr != NULL);
		if (!k) return -1;
		k->next = cb->chunks; cb->chunks = k; cb->scr = k; cb->scr_off = 0;
	}
	return 0;
}
int xp_cb_scratch(VkCommandBuffer c, uint32_t bytes, VkBuffer *buf, uint32_t *off)
{
	xp_cb *cb = cb_of(c);
	if (scratch(cb, bytes)) return -1;
	*buf = cb->scr->buf; *off = cb->scr_off; cb->scr_off += (bytes + 63) & ~63u;
	return 0;
}
int xp_cb_scratch_map(VkCommandBuffer c, uint32_t bytes, VkBuffer *buf, uint32_t *off, uint8_t **map)
{
	xp_cb *cb = cb_of(c);
	if (scratch(cb, bytes)) return -1;
	*buf = cb->scr->buf; *off = cb->scr_off; *map = cb->scr->map + cb->scr_off; cb->scr_off += (bytes + 63) & ~63u;
	return 0;
}
int xp_cb_descriptors(VkCommandBuffer c, uint32_t bytes, uint8_t **map, uint64_t *addr)
{
	xp_cb *cb = cb_of(c);
	if (scratch(cb, bytes)) return -1;
	xp_chunk *k = cb->scr;
	if (__builtin_expect(!k->addr, 0) && !(k->addr = xp_pd_address(cb->d, k->buf))) return -1;
	*map = k->map + cb->scr_off; *addr = k->addr + cb->scr_off; cb->scr_off += (bytes + 63) & ~63u;
	return 0;
}

/* A new slot with the current push data. A command buffer's first buffer is one window, later ones eight. */
static void push_slot(xp_cb *cb)
{
	if (!cb->chunk || cb->chunk_off + XP_PUSH_SLOT > cb->chunk->size) {
		xp_chunk *k = chunk_get(cb->d, cb->chunk != NULL);
		if (!k) return;
		k->next = cb->chunks; cb->chunks = k; cb->chunk = k; cb->chunk_off = 0;
	}
	cb->slot = cb->chunk_off; cb->chunk_off += XP_PUSH_SLOT;
	cb->win = cb->slot & ~(uint32_t)(XP_CHUNK - 1);
	memcpy(cb->chunk->map + cb->slot, cb->push, XP_MAX_PUSH);
	cb->have_slot = 1;
}
/* whether b's merged set shows the window with the current slot */
static int win_ok(const xp_cb *cb, const xp_bp *b) { return b->merged_chunk == cb->chunk && b->merged_win == cb->win; }

/* ---- set 3 ---- */
static unsigned own_hash(const xp_vdsl *v, const VkDescriptorSet *src, const xp_chunk *k)
{
	uint64_t h = H(v) ^ H(k) * 31;
	for (int i = 0; i < v->nsrc; i++) h = (h ^ H(src[i])) * 0x9e3779b97f4a7c15ull;
	return (unsigned)(h >> 40) & (XP_HASH - 1);
}
static VkDescriptorSet own_find(const xp_cb *cb, const xp_vdsl *v, const VkDescriptorSet *src, const xp_chunk *k)
{
	for (int i = cb->hash[own_hash(v, src, k)]; i; i = cb->owned[i - 1].next) {
		const xp_own *o = &cb->owned[i - 1];
		if (o->v == v && o->chunk == k && !memcmp(o->src, src, v->nsrc * sizeof(*src))) return o->s;
	}
	return VK_NULL_HANDLE;
}
static void own(xp_cb *cb, xp_vdsl *v, VkDescriptorSet s, const VkDescriptorSet *src, xp_chunk *k)
{
	if (cb->nowned == cb->capowned) { cb->capowned = cb->capowned ? cb->capowned * 2 : 16; cb->owned = realloc(cb->owned, cb->capowned * sizeof(*cb->owned)); }
	xp_own *o = &cb->owned[cb->nowned++];
	o->v = v; o->s = s; o->chunk = k; o->next = 0;
	if (!v->reuse) return;
	memcpy(o->src, src, v->nsrc * sizeof(*src));
	int *h = &cb->hash[own_hash(v, src, k)];
	o->next = *h; *h = cb->nowned;
}

static VkPipelineLayout handle_of(xp_pl *pl);

/* the current push slot, as the native push constant of pl's driver layout */
static void push_index(xp_cb *cb, VkCommandBuffer c, xp_pl *pl)
{
	if (!cb->have_slot) return;
	uint32_t idx = (cb->slot - cb->win) / XP_PUSH_SLOT;
	cb->d->CmdPushConstants(c, handle_of(pl), pl->push_stages, 0, 4, &idx);
}

/* sets of one layout can be read as the other's */
static int dsl_same(const xp_dsl *a, const xp_dsl *b)
{
	if (a == b) return 1;
	if (!a || !b || a->n != b->n) return 0;
	for (uint32_t i = 0; i < a->n; i++)
		if (a->b[i].binding != b->b[i].binding || a->b[i].descriptorType != b->b[i].descriptorType || a->b[i].descriptorCount != b->b[i].descriptorCount) return 0;
	return 1;
}

static void materialize(xp_cb *cb, VkCommandBuffer c, int bpi, xp_pl *pl)
{
	xp_device *d = cb->d; xp_bp *b = &cb->bp[bpi];
	if (!pl || !pl->virt) {
		/* native: bind the app's set 3 (if any) with the layout it was bound with */
		if (b->set[XP_VSET] && b->native_layout)
			xp_bind_dynamic(d, c, bp_of(bpi), b->native_layout, XP_VSET, 1, &b->set[XP_VSET], b->ndyn[XP_VSET], b->dyn[XP_VSET]);
		b->phys = K_NATIVE;
		return;
	}
	xp_vdsl *v = pl->v;
	if (v->push && !cb->have_slot) push_slot(cb);
	xp_chunk *mk = v->push ? cb->chunk : NULL;
	/* sets left from another layout are not this pipeline's: the app binds its own before it draws */
	VkDescriptorSet src3[XP_MAX_SETS - XP_VSET];
	for (int i = 0; i < v->nsrc; i++) src3[i] = b->set[XP_VSET + i] && dsl_same(b->setd[XP_VSET + i], v->srcd[i]) ? b->set[XP_VSET + i] : VK_NULL_HANDLE;
	/* a bound set may not change until the command buffer is done, so the same sets make the same merged set */
	VkDescriptorSet m = v->reuse ? own_find(cb, v, src3, mk) : VK_NULL_HANDLE;
	if (m) goto bind;
	m = vdsl_alloc(d, v);
	if (!m) return;
	own(cb, v, m, src3, mk);
	/* copies from the app's sets (and push-descriptor contents from the previous merged set) */
	VkCopyDescriptorSet cp[256]; uint32_t ncp = 0;
	VkWriteDescriptorSet w[1]; uint32_t nw = 0;
	VkDescriptorBufferInfo pbi;
	if (v->push && cb->chunk) {
		pbi = (VkDescriptorBufferInfo){ cb->chunk->buf, v->uab ? cb->win : 0, XP_CHUNK };
		w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, m, 0, 0, 1, v->uab ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, &pbi };
	}
	for (int si = 0; si < v->nsrc; si++) {
		const xp_dsl *l = v->srcd[si];
		VkDescriptorSet src = src3[si]; uint32_t sbase = 0;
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
			if (ncp == 256) { xp_update_sets(d, 0, NULL, ncp, cp); ncp = 0; }
			cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, src, sbase + l->b[i].binding, 0, m, v->base[si] + l->b[i].binding, 0, cnt };
		}
	}
	xp_update_sets(d, nw, w, ncp, cp);
bind:
	b->merged = m; b->merged_v = v; b->merged_chunk = cb->chunk; b->merged_win = cb->win; b->merged_pl = pl;
	uint32_t dyn[(XP_MAX_SETS - XP_VSET) * XP_MAX_DYN + 1], nd = 0;
	if (v->push && !v->uab) dyn[nd++] = cb->win;
	for (int s = XP_VSET; s < pl->nsets; s++)
		for (uint32_t k = 0; k < pl->ndyn[s] && k < XP_MAX_DYN; k++) dyn[nd++] = src3[s - XP_VSET] && k < b->ndyn[s] ? b->dyn[s][k] : 0;
	xp_bind_dynamic(d, c, bp_of(bpi), handle_of(pl), XP_VSET, 1, &m, nd, dyn);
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
	if (!atomic_load_explicit(&d->virt, memory_order_relaxed) || bpi < 0) { xp_bind_dynamic(d, c, bp, layout, first, n, sets, ndyn, dyn); return; }
	if (first + n <= XP_VSET) { xp_bind_dynamic(d, c, bp, layout, first, n, sets, ndyn, dyn); return; }	/* the driver's own */
	xp_cb *cb = cb_of(c); xp_pl *pl = pl_of(layout);
	if (!cb || !pl) { xp_bind_dynamic(d, c, bp, layout, first, n, sets, ndyn, dyn); return; }
	xp_bp *b = &cb->bp[bpi];
	/* sets below 3 go to the driver as they are */
	uint32_t lo_n = first < XP_VSET ? (first + n <= XP_VSET ? n : XP_VSET - first) : 0, lo_dyn = 0;
	for (uint32_t i = 0; i < lo_n; i++) lo_dyn += pl->ndyn[first + i];
	if (lo_n) xp_bind_dynamic(d, c, bp, layout, first, lo_n, sets, lo_dyn, dyn);
	if (lo_n == n) return;
	uint32_t dp = lo_dyn;
	for (uint32_t i = lo_n; i < n; i++) {
		uint32_t s = first + i;
		if (s >= XP_MAX_SETS) break;
		b->set[s] = sets[i]; b->setd[s] = pl->dsl[s]; b->ndyn[s] = pl->ndyn[s] < XP_MAX_DYN ? pl->ndyn[s] : XP_MAX_DYN;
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
	if (!stage_code(fs, &code, &nw)) code = NULL;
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
		r = xp_CreateGraphicsPipelines(d->dev, xp_device_cache(d), 1, &vc.ci, NULL, &p);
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

static inline void ds_dyn_poke(xp_device *d, VkCommandBuffer c, xp_cb *cb, const xp_pipe *x)
{
	if (x && x->ds_dyn && d->CmdSetDepthTestEnable) {
		VkBool32 v = cb ? cb->ds_depth_test : 0;
		d->CmdSetDepthTestEnable(c, !v);
		d->CmdSetDepthTestEnable(c, v);
	}
}

static __attribute__((noinline)) void bind_pipeline_slow(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	xp_device *d = xp_dev_of_cmd(c);
	int bpi = bp_index(bp);
	xp_cb *cb = NULL; xp_pipe *x = NULL;
	if (bpi == 0 && atomic_load_explicit(&d->waits, memory_order_relaxed) && (cb = cb_of(c))) xp_lr_bound(d, c, &cb->settled, p);
	if (bpi == 0 && (atomic_load_explicit(&d->cwe, memory_order_relaxed) || atomic_load_explicit(&d->ds_dyn, memory_order_relaxed) || d->unrestricted || d->conservative)) {
		if (!cb) cb = cb_of(c);
		x = pipe_of(p);
		VkPipeline use = p;
		if (cb) {
			cb->cwe_pipe = x && x->cwe_n ? p : VK_NULL_HANDLE;
			cb->dru_pipe = x && x->dru ? p : VK_NULL_HANDLE;
			if (x && x->cwe_n && cb->cwe_set) use = cwe_pick(d, x, p, cb->cwe_mask);
			if (x && x->dru && (x->dru_static || cb->vp_out)) { VkPipeline v = dru_get(d, x); if (v) use = v; }
			cb->cons_pipe = x && x->cons ? p : VK_NULL_HANDLE;
			if (x && x->cons && (x->cons_static || cb->vp0_set)) {
				VkPipeline v = cons_get(d, x, x->cons_static ? &x->cons_vp[0] : &cb->vp0);
				if (v) use = v;
			}
		}
		d->CmdBindPipeline(c, bp, use);
		ds_dyn_poke(d, c, cb, x);
	} else d->CmdBindPipeline(c, bp, p);
	if (!atomic_load_explicit(&d->virt, memory_order_relaxed) || bpi < 0) return;
	if (!cb) cb = cb_of(c);
	if (!x) x = pipe_of(p);
	if (!cb) return;
	xp_bp *b = &cb->bp[bpi];
	if (cb->push_late && xp_heap_wide(d)) { cb->push_late = 0; push_slot(cb); cb->bp[0].merged_pl = cb->bp[1].merged_pl = NULL; }	/* the first pipeline that wants the slot came after the push */
	if (!x || x->kind != K_VIRT) {	/* a native layout */
		b->pipe_kind = K_NATIVE; b->pipe_pl = NULL;
		if (b->phys != K_VIRT) return;
	} else { b->pipe_kind = K_VIRT; b->pipe_pl = x->pl; }
	int have3 = 0;
	for (int s = XP_VSET; s < XP_MAX_SETS; s++) have3 |= b->set[s] != VK_NULL_HANDLE;
	if (b->pipe_kind == K_VIRT) {
		int need = b->phys != K_VIRT || b->merged_v != x->pl->v || (x->pl->v->push && !win_ok(cb, b));
		if (need && (have3 || x->pl->v->push)) materialize(cb, c, bpi, x->pl);
		else if (!need) {
			/* push-constant compatibility follows the layouts' push ranges (stages): give this layout the index */
			if (x->pl->push_virt && b->merged_pl != x->pl) push_index(cb, c, x->pl);
			b->merged_pl = x->pl;
		}
	} else if (have3) materialize(cb, c, bpi, NULL);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetColorWriteEnableEXT(VkCommandBuffer c, uint32_t n, const VkBool32 *en)
{
	xp_device *d = xp_dev_of_cmd(c);
	xp_cb *cb = cb_of(c);
	if (d->CmdSetColorWriteEnableEXT) d->CmdSetColorWriteEnableEXT(c, n, en);
	if (!cb) return;
	uint32_t m = ~0u;
	for (uint32_t i = 0; i < n && i < 32; i++) if (!en[i]) m &= ~(1u << i);
	uint32_t was = cb->cwe_set ? cb->cwe_mask : ~0u;
	cb->cwe_mask = m; cb->cwe_set = 1;
	xp_pipe *x = cb->cwe_pipe ? pipe_of(cb->cwe_pipe) : NULL;
	if (x && ((was ^ m) & ((1u << x->cwe_n) - 1))) { d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, cwe_pick(d, x, cb->cwe_pipe, m)); ds_dyn_poke(d, c, cb, x); }
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetDepthTestEnable(VkCommandBuffer c, VkBool32 en)
{
	xp_device *d = xp_dev_of_cmd(c);
	if (d->CmdSetDepthTestEnable) d->CmdSetDepthTestEnable(c, en);
	if (!atomic_load_explicit(&d->ds_seen, memory_order_relaxed)) atomic_store_explicit(&d->ds_seen, 1, memory_order_relaxed);
	xp_cb *cb = cb_of(c);
	if (cb) cb->ds_depth_test = !!en;
}

/* viewport depth ranges: going above 1 / back below it switches the bound pipeline to / from its variant */
static int vp_bits(const VkViewport *v, uint32_t first, uint32_t n, uint32_t old, int clear_rest)
{
	uint32_t m = old;
	if (clear_rest) m = 0;
	for (uint32_t i = 0; i < n && first + i < 32; i++) {
		int o = xp_dru_out(&v[i]);
		m = o ? m | 1u << (first + i) : m & ~(1u << (first + i));
	}
	return m;
}
static void vp_update(xp_device *d, VkCommandBuffer c, xp_cb *cb, uint32_t m)
{
	int was = cb->vp_out != 0;
	cb->vp_out = m;
	if (was == (m != 0) || !cb->dru_pipe) return;
	xp_pipe *x = pipe_of(cb->dru_pipe);
	if (!x || !x->dru || x->dru_static) return;
	VkPipeline v = m ? dru_get(d, x) : VK_NULL_HANDLE;
	d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, v ? v : cb->dru_pipe);
	ds_dyn_poke(d, c, cb, x);
}
/* viewport 0 for the conservative variants: a change rebinds the bound pipeline's variant */
static void vp0_update(xp_device *d, VkCommandBuffer c, xp_cb *cb, const VkViewport *v)
{
	int same = cb->vp0_set && cb->vp0.x == v->x && cb->vp0.y == v->y && cb->vp0.width == v->width && cb->vp0.height == v->height;
	cb->vp0 = *v; cb->vp0_set = 1;
	if (same || !cb->cons_pipe) return;
	xp_pipe *x = pipe_of(cb->cons_pipe);
	if (!x || !x->cons || x->cons_static) return;
	VkPipeline p = cons_get(d, x, v);
	d->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p ? p : cb->cons_pipe);
	ds_dyn_poke(d, c, cb, x);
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
	push_slot(cb);
	for (int bpi = 0; bpi < 2; bpi++) {
		int want = bpi ? !!(stages & VK_SHADER_STAGE_COMPUTE_BIT) : !!(stages & ~VK_SHADER_STAGE_COMPUTE_BIT);
		if (!want) continue;
		xp_bp *b = &cb->bp[bpi];
		xp_pl *auth = authority(b, pl);
		if (!auth || !auth->push_virt) continue;
		if (b->phys == K_VIRT && b->merged_v == auth->v && win_ok(cb, b)) push_index(cb, c, auth);
		else materialize(cb, c, bpi, auth);
	}
}

/* push data of the heaps (heap.c), l their layout. As long as every shader is content with the native part no slot is written. */
void xp_push_data(VkCommandBuffer c, VkPipelineLayout l, uint32_t off, uint32_t size, const void *data, int wide)
{
	xp_cb *cb = cb_of(c); xp_pl *pl = pl_of(l); if (!cb || !pl || off >= XP_MAX_PUSH) return;
	if (size > XP_MAX_PUSH - off) size = XP_MAX_PUSH - off;
	if (off < XP_PUSH_NEAR) cb->d->CmdPushConstants(c, l, pl->push_stages, XP_PUSH_NEAR_AT + off, size < XP_PUSH_NEAR - off ? size : XP_PUSH_NEAR - off, data);
	if (wide) { cb->push_late = 0; push_common(cb, c, pl, pl->push_stages, off, size, data); }
	else { memcpy(cb->push + off, data, size); cb->push_late = 1; }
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
	xp_pl *pl = bpi >= 0 ? pl_of(layout) : NULL; xp_cb *cb;
	if (pl && set < XP_MAX_SETS && pl->pd[set] && !(pl->virt && set >= XP_VSET)) { xp_pd_push(d, c, bpi, layout, pl->pd[set], set, nw, w); return; }
	if (!pl || !pl->virt || set < XP_VSET || !(cb = cb_of(c))) { d->CmdPushDescriptorSet(c, bp, layout, set, nw, w); return; }
	push_desc_virt(cb, c, bpi, pl, set, nw, w);
}

static __attribute__((noinline)) void push_desc_tmpl_slow(VkCommandBuffer c, VkDescriptorUpdateTemplate tm, VkPipelineLayout layout, uint32_t set, const void *data)
{
	xp_device *d = xp_dev_of_cmd(c);
	static _Thread_local tl_ent tl; unsigned g = atomic_load_explicit(&g_tmpl_gen, memory_order_acquire) + 1;
	if (tl.k != H(tm) || tl.gen != g) { tl.v = xp_map_get(&g_tmpls, H(tm)); tl.k = H(tm); tl.gen = tl.v ? g : 0; }
	xp_tmpl *t = tl.v;
	xp_pl *pl = t ? pl_of(layout) : NULL; xp_cb *cb;
	int bpi = t ? bp_index(t->bp) : -1;
	if (pl && bpi >= 0 && set < XP_MAX_SETS && pl->pd[set] && !(pl->virt && set >= XP_VSET)) { xp_pd_push_template(d, c, bpi, layout, pl->pd[set], set, tm, data); return; }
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
 * Fast path: with one or two devices (xp_dev_hot) and nothing of the device's needing command-buffer tracking, straight to the
 * driver. These compile to a few loads and a tail branch with no stack frame; anything else goes to the *_slow
 * functions above, which do the full lookup. */
#define XP_FAST(cond) xp_device *d = xp_dev_hot(c); \
	if (__builtin_expect(d && !atomic_load_explicit(&d->virt, memory_order_relaxed) && (cond), 1))

static VKAPI_ATTR void VKAPI_CALL xp_CmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n,
							   const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
	XP_FAST(!ndyn) { d->CmdBindDescriptorSets(c, bp, layout, first, n, sets, 0, NULL); return; }
	bind_sets_slow(c, bp, layout, first, n, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	XP_FAST(!atomic_load_explicit(&d->cwe, memory_order_relaxed) && !atomic_load_explicit(&d->ds_dyn, memory_order_relaxed) && !atomic_load_explicit(&d->waits, memory_order_relaxed) && !d->unrestricted && !d->conservative) { d->CmdBindPipeline(c, bp, p); return; }
	bind_pipeline_slow(c, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushConstants(VkCommandBuffer c, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t off, uint32_t size, const void *data)
{
	XP_FAST(1) { d->CmdPushConstants(c, layout, stages, off, size, data); return; }
	push_constants_slow(c, layout, stages, off, size, data);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set, uint32_t nw, const VkWriteDescriptorSet *w)
{
	XP_FAST(!atomic_load_explicit(&d->pushd, memory_order_relaxed)) { d->CmdPushDescriptorSet(c, bp, layout, set, nw, w); return; }
	push_desc_slow(c, bp, layout, set, nw, w);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdPushDescriptorSetWithTemplate(VkCommandBuffer c, VkDescriptorUpdateTemplate tm, VkPipelineLayout layout, uint32_t set, const void *data)
{
	XP_FAST(!atomic_load_explicit(&d->pushd, memory_order_relaxed)) { d->CmdPushDescriptorSetWithTemplate(c, tm, layout, set, data); return; }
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
	for (int i = 0; i < 2; i++) {
		for (xp_chunk *k = d->free_chunks[i], *n; k; k = n) { n = k->next; d->DestroyBuffer(d->dev, k->buf, NULL); d->FreeMemory(d->dev, k->mem, NULL); free(k); }
		d->free_chunks[i] = NULL;
	}
}

PFN_vkVoidFunction xp_virt_proc(const char *n)
{
	static const struct { const char *n; PFN_vkVoidFunction f; } tab[] = {
#define F(name, fn) { name, (PFN_vkVoidFunction)fn },
		F("vkCreateShaderModule", xp_CreateShaderModule) F("vkDestroyShaderModule", xp_DestroyShaderModule)
		F("vkCreateGraphicsPipelines", xp_CreateGraphicsPipelines) F("vkCreateComputePipelines", xp_CreateComputePipelines)
		F("vkDestroyPipeline", xp_DestroyPipeline)
		F("vkCreatePipelineCache", xp_CreatePipelineCache) F("vkDestroyPipelineCache", xp_DestroyPipelineCache)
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
		F("vkCmdSetDepthTestEnable", xp_CmdSetDepthTestEnable) F("vkCmdSetDepthTestEnableEXT", xp_CmdSetDepthTestEnable)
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
