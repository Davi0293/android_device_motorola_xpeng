// SPDX-License-Identifier: Apache-2.0
// xpvk: push descriptors, faster than the driver's. Its version costs about 1.3 us per push and draw (measured
// 2026-12-24: it keeps the set in uncached GPU memory and copies the old one from there at every push), four times a set
// made in advance. Here a push descriptor layout is a normal one to the driver. The descriptors are kept in normal
// memory, where the driver's own vkUpdateDescriptorSets writes them, copied to the command buffer's GPU memory and bound
// like any set. As in dbuf.c the set objects are copies of a real one with other addresses (one driver build, xp_a6xx_ok).
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <stdlib.h>
#include <string.h>

enum { SET_CPU = 0x130, SET_GPU = 0x138, SET_BYTES = 0x140, SET_RECS = 0x148, SET_SHADOW = 0x160, SET_BUFS = 0x180, SET_OBJ = 0x1c0,
       LAYOUT_NBIND = 0x100, LAYOUT_BINDS = 0x178, BIND_SIZE = 0x40, BIND_OFFSET = 0x18, SLOT = 64, PER_SLOT = 64 + 64 + 64 + 64 };
#define AT(p, off, type) (*(type *)((char *)(p) + (off)))

struct xp_pd {	/* a kind of push descriptor set; kept until the device goes, layouts of the same kind share it */
	struct xp_pd *next;
	VkDescriptorSetLayout layout; VkDescriptorPool pool;
	uint32_t n, bytes; int immutable;
	VkDescriptorSetLayoutBinding *b;
	uint32_t *smp; int nsmp;	/* offset, size of immutable samplers without an image: the driver writes them once, when it makes a set */
	uint8_t *init;
	_Alignas(16) char obj[SET_OBJ];
};
struct pd_set { struct xp_pd *l; uint8_t *mem; uint32_t cap; _Alignas(16) char obj[SET_OBJ]; };	/* mem: the descriptors, then what the driver keeps per descriptor */
typedef struct { struct pd_set s[2][XP_NATIVE_SETS]; } pd_cmd;	/* per command buffer */

static void pd_free(xp_device *d, struct xp_pd *l)
{
	if (l->pool) d->DestroyDescriptorPool(d->dev, l->pool, NULL);
	if (l->layout) d->DestroyDescriptorSetLayout(d->dev, l->layout, NULL);
	free(l->b); free(l->smp); free(l->init); free(l);
}

static int same_shape(const struct xp_pd *x, const struct xp_pd *y)
{
	if (x->n != y->n || x->bytes != y->bytes) return 0;
	for (uint32_t i = 0; i < x->n; i++) if (x->b[i].binding != y->b[i].binding || x->b[i].descriptorType != y->b[i].descriptorType || x->b[i].descriptorCount != y->b[i].descriptorCount || x->b[i].stageFlags != y->b[i].stageFlags) return 0;
	return 1;
}

/* ci: without the push flag. NULL: the driver's own way is used, also for input attachments: it changes their descriptors
 * after the render pass (sets.c), and by then the set here holds what was pushed last. */
struct xp_pd *xp_pd_layout(xp_device *d, const VkDescriptorSetLayoutCreateInfo *ci)
{
	if (!xp_a6xx_ok || ci->flags || !ci->bindingCount) return NULL;
	for (uint32_t i = 0; i < ci->bindingCount; i++) { VkDescriptorType t = ci->pBindings[i].descriptorType; if ((uint32_t)t >= VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) return NULL; }
	struct xp_pd *l = aligned_alloc(16, (sizeof(*l) + 15) & ~15ul); VkDescriptorSet s;
	memset(l, 0, sizeof(*l));
	VkDescriptorPoolSize *ps = calloc(ci->bindingCount, sizeof(*ps)); uint32_t np = 0;
	l->n = ci->bindingCount; l->b = malloc(l->n * sizeof(*l->b)); memcpy(l->b, ci->pBindings, l->n * sizeof(*l->b));
	for (uint32_t i = 0; i < l->n; i++) {
		VkDescriptorSetLayoutBinding *b = &l->b[i];
		l->immutable |= b->pImmutableSamplers && b->descriptorCount && b->descriptorType <= VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		if (b->descriptorCount) ps[np++] = (VkDescriptorPoolSize){ b->descriptorType, b->descriptorCount };
	}
	VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, np, ps };
	int ok = np && !d->CreateDescriptorSetLayout(d->dev, ci, NULL, &l->layout) && !d->CreateDescriptorPool(d->dev, &pi, NULL, &l->pool);
	VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, l->pool, 1, &l->layout };
	ok = ok && !d->AllocateDescriptorSets(d->dev, &ai, &s);
	free(ps);
	if (ok) { memcpy(l->obj, (void *)(uintptr_t)s, SET_OBJ); l->bytes = (uint32_t)AT(l->obj, SET_BYTES, uint64_t); ok = l->bytes && l->bytes <= 16384 && !(l->bytes % SLOT); }
	if (!ok) { pd_free(d, l); return NULL; }
	l->init = calloc(1, l->bytes); l->smp = calloc(l->n, 8);
	const char *db = AT(l->layout, LAYOUT_BINDS, const char *); uint32_t dn = AT(l->layout, LAYOUT_NBIND, uint32_t);
	for (uint32_t i = 0; i < l->n; i++) {
		const VkDescriptorSetLayoutBinding *b = &l->b[i];
		if (b->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER || !b->pImmutableSamplers || !b->descriptorCount) continue;
		for (uint32_t k = 0; k < dn; k++) if (AT(db + k * BIND_SIZE, 0, uint32_t) == b->binding) {
			uint32_t *q = &l->smp[l->nsmp++ * 2]; q[0] = AT(db + k * BIND_SIZE, BIND_OFFSET, uint32_t); q[1] = b->descriptorCount * SLOT;
			memcpy(l->init + q[0], AT(l->obj, SET_CPU, uint8_t *) + q[0], q[1]);
		}
	}
	for (uint32_t i = 0; i < l->n; i++) l->b[i].pImmutableSamplers = NULL;
	pthread_mutex_lock(&d->lock);
	struct xp_pd *o = l->immutable ? NULL : d->pds;	/* samplers may be gone and another have their handle: not shared */
	while (o && (o->immutable || !same_shape(o, l))) o = o->next;
	if (!o) { l->next = d->pds; d->pds = l; }
	pthread_mutex_unlock(&d->lock);
	if (o) { pd_free(d, l); l = o; }
	atomic_store_explicit(&d->pushd, 1, memory_order_release);
	return l;
}

VkDescriptorSetLayout xp_pd_handle(const struct xp_pd *l) { return l->layout; }

void xp_pd_device_destroy(xp_device *d)
{
	for (struct xp_pd *l = d->pds, *n; l; l = n) { n = l->next; pd_free(d, l); }
	d->pds = NULL;
}

void xp_pd_cmd_free(void *p)
{
	pd_cmd *x = p;
	for (int i = 0; x && i < 2 * XP_NATIVE_SETS; i++) free(x->s[0][i].mem);
	free(x);
}

static __attribute__((noinline)) int use(struct pd_set *s, struct xp_pd *l)
{
	uint32_t slots = l->bytes / SLOT;
	int keep = s->l && same_shape(s->l, l);	/* a compatible layout: what was pushed stays */
	if (s->cap < slots * PER_SLOT) {
		free(s->mem); s->l = NULL; s->cap = 0;
		if (!(s->mem = aligned_alloc(64, slots * PER_SLOT))) return -1;
		s->cap = slots * PER_SLOT; keep = 0;
	}
	memcpy(s->obj, l->obj, SET_OBJ);
	uint8_t *m = s->mem; uint32_t b = slots * SLOT;
	AT(s->obj, SET_CPU, void *) = m; AT(s->obj, SET_SHADOW, void *) = m + b; AT(s->obj, SET_RECS, void *) = m + 2 * b; AT(s->obj, SET_BUFS, void *) = m + 3 * b;
	if (!keep) { memset(m, 0, slots * PER_SLOT); memcpy(m, l->init, l->bytes); }
	for (int i = 0; i < l->nsmp; i++) memcpy(m + l->smp[i * 2], l->init + l->smp[i * 2], l->smp[i * 2 + 1]);
	s->l = l;
	return 0;
}

/* the set to write into, NULL: out of memory */
static inline struct pd_set *begin(VkCommandBuffer c, int bpi, struct xp_pd *l, uint32_t set)
{
	void **p = xp_cb_pushd(c);
	if (__builtin_expect(!p || (!*p && !(*p = calloc(1, sizeof(pd_cmd)))), 0)) return NULL;
	struct pd_set *s = &((pd_cmd *)*p)->s[bpi][set];
	return __builtin_expect(s->l != l, 0) && use(s, l) ? NULL : s;
}
static inline void finish(xp_device *d, VkCommandBuffer c, int bpi, VkPipelineLayout layout, struct pd_set *s, uint32_t set)
{
	uint8_t *map; uint64_t addr;
	if (xp_cb_descriptors(c, s->l->bytes, &map, &addr)) return;
	memcpy(map, s->mem, s->l->bytes);
	AT(s->obj, SET_GPU, uint64_t) = addr;
	VkDescriptorSet h = (VkDescriptorSet)(uintptr_t)s->obj;
	d->CmdBindDescriptorSets(c, bpi ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, layout, set, 1, &h, 0, NULL);
}

void xp_pd_push(xp_device *d, VkCommandBuffer c, int bpi, VkPipelineLayout layout, struct xp_pd *l, uint32_t set, uint32_t nw, const VkWriteDescriptorSet *w)
{
	struct pd_set *s = begin(c, bpi, l, set); VkWriteDescriptorSet few[8], *t = few;
	if (!s || (nw > 8 && !(t = malloc(nw * sizeof(*t))))) return;
	for (uint32_t i = 0; i < nw; i++) { t[i] = w[i]; t[i].dstSet = (VkDescriptorSet)(uintptr_t)s->obj; }
	d->UpdateDescriptorSets(d->dev, nw, t, 0, NULL);
	if (t != few) free(t);
	finish(d, c, bpi, layout, s, set);
}

void xp_pd_push_template(xp_device *d, VkCommandBuffer c, int bpi, VkPipelineLayout layout, struct xp_pd *l, uint32_t set, VkDescriptorUpdateTemplate tm, const void *data)
{
	struct pd_set *s = begin(c, bpi, l, set);
	if (!s) return;
	d->UpdateDescriptorSetWithTemplate(d->dev, (VkDescriptorSet)(uintptr_t)s->obj, tm, data);
	finish(d, c, bpi, layout, s, set);
}

/* the GPU address of a uniform buffer: words 2 and 3 of its descriptor (vkGetBufferDeviceAddress needs the app's feature) */
uint64_t xp_pd_address(xp_device *d, VkBuffer buf)
{
	VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL };
	VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b };
	struct xp_pd *l = xp_pd_layout(d, &ci); struct pd_set s = { 0 }; uint64_t a = 0;
	if (!l || use(&s, l)) return 0;
	VkDescriptorBufferInfo bi = { buf, 0, 64 }; VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, (VkDescriptorSet)(uintptr_t)s.obj, 0, 0, 1, b.descriptorType, NULL, &bi };
	d->UpdateDescriptorSets(d->dev, 1, &w, 0, NULL);
	a = ((uint64_t *)s.mem)[1];
	free(s.mem);
	return a;
}
