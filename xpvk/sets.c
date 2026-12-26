// SPDX-License-Identifier: Apache-2.0
// xpvk: descriptor sets and small buffer updates without the driver's detours (863.1 on the A660, measured 2026-12-24).
// - vkUpdateDescriptorSets, copies: the driver reads the source descriptors back from GPU memory, which the CPU does
//   not cache: 90 ns per descriptor. It keeps a copy of every set in normal memory; the source object handed to it here
//   has that copy as its memory, all else is the driver's own work.
// - Dynamic offsets: the driver copies the set to the command buffer's memory, then reads the address back from there to
//   add the offset (200 ns per bind). Here the copy is made with the offset already in it, and bound like a set without
//   dynamic buffers. Sets with dynamic storage buffers stay with the driver.
//   Input attachments: at the end of a render pass the driver writes where they were (tile memory) into the sets its
//   draws used. For each draw it noted the handle and the CPU address of the set. If that address is not the set's own it
//   is taken for such a copy and written to; if it is, the set is changed instead. So the copy's address has to be given,
//   and the handle noted has to stay the app's: our object is another set's by then. (3DMark Wild Life, 2026-12-25: a set
//   with both, no light in every frame whose offset was not 0.)
// - vkCmdUpdateBuffer: the driver makes a GPU buffer for every call (three ioctls and a mapping, 8 us). Here the data
//   goes to the command buffer's scratch memory and is copied from there.
// The offsets are those of one driver build (xp_a6xx_ok), as in pushd.c.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <stdlib.h>
#include <string.h>

enum { SET_LAYOUT = 0xf0, SET_CPU = 0x130, SET_GPU = 0x138, SET_BYTES = 0x140, SET_SHADOW = 0x160, SET_OBJ = 0x1c0,
       LAYOUT_NDYN = 0x114, LAYOUT_DYN = 0x170, LAYOUT_BINDS = 0x178, BIND_SIZE = 0x40, BIND_TYPE = 4, BIND_COUNT = 0x14, BIND_OFFSET = 0x18, SLOT = 64 };
#define AT(p, off, type) (*(type *)((char *)(p) + (off)))
#define ADDR_BITS ((1ull << 49) - 1)

/* ---- copies ---- */
#define FAKES 16
void xp_update_sets(xp_device *d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c)
{
	if (!nc || !xp_a6xx_ok) { d->UpdateDescriptorSets(d->dev, nw, w, nc, c); return; }
	_Alignas(16) char fake[FAKES][SET_OBJ]; VkDescriptorSet of[FAKES]; VkCopyDescriptorSet t[64];
	if (nw) d->UpdateDescriptorSets(d->dev, nw, w, 0, NULL);	/* writes come before copies */
	uint32_t nf = 0, nt = 0;
	for (uint32_t i = 0; i < nc; i++) {
		if (nt == 64) { d->UpdateDescriptorSets(d->dev, 0, NULL, nt, t); nt = nf = 0; }
		uint32_t k = nf;
		while (k && of[k - 1] != c[i].srcSet) k--;
		if (!k) {
			if (nf == FAKES) { d->UpdateDescriptorSets(d->dev, 0, NULL, nt, t); nt = nf = 0; }
			memcpy(fake[nf], (const void *)(uintptr_t)c[i].srcSet, SET_OBJ); of[nf] = c[i].srcSet;
			if (AT(fake[nf], SET_SHADOW, void *)) AT(fake[nf], SET_CPU, void *) = AT(fake[nf], SET_SHADOW, void *);
			k = ++nf;
		}
		t[nt] = c[i]; t[nt++].srcSet = (VkDescriptorSet)(uintptr_t)fake[k - 1];
	}
	d->UpdateDescriptorSets(d->dev, 0, NULL, nt, t);
}

static VKAPI_ATTR void VKAPI_CALL xp_UpdateDescriptorSets(VkDevice dev, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c)
{
	xp_device *d = atomic_load_explicit(&g_xp_one, memory_order_acquire);
	if (__builtin_expect(!d, 0)) d = xp_dev_of(dev);
	if (__builtin_expect(!nc, 1)) { d->UpdateDescriptorSets(dev, nw, w, 0, NULL); return; }
	xp_update_sets(d, nw, w, nc, c);
}

/* ---- dynamic offsets ---- */
typedef struct { struct { VkDescriptorSet src; _Alignas(16) char obj[SET_OBJ]; } s[2][XP_NATIVE_SETS]; } dyn_cmd;	/* per command buffer: the objects the driver was given */

void xp_dyn_forget(void *p) { dyn_cmd *x = p; for (int i = 0; x && i < 2 * XP_NATIVE_SETS; i++) x->s[0][i].src = VK_NULL_HANDLE; }

/* vkCmdBindDescriptorSets with dynamic offsets */
void xp_bind_dynamic(xp_device *d, VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
	uint32_t any = 0; VkDescriptorSet h[XP_NATIVE_SETS];
	for (uint32_t i = 0; i < ndyn; i++) any |= dyn[i];
	if (!any || !xp_a6xx_ok || first + n > XP_NATIVE_SETS || (uint32_t)bp > VK_PIPELINE_BIND_POINT_COMPUTE) goto native;
	uint32_t p = 0;
	for (uint32_t i = 0; i < n; i++) {	/* only what is handled here? */
		const void *s = (const void *)(uintptr_t)sets[i]; if (!s) continue;
		const char *l = AT(s, SET_LAYOUT, const char *); uint32_t nb = AT(l, LAYOUT_NDYN, uint32_t);
		if (!nb) continue;
		const uint32_t *list = AT(l, LAYOUT_DYN, const uint32_t *); const char *t = AT(l, LAYOUT_BINDS, const char *);
		for (uint32_t k = 0; k < nb; k++) {
			if (AT(t + list[k] * BIND_SIZE, BIND_TYPE, uint32_t) != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) goto native;
			p += AT(t + list[k] * BIND_SIZE, BIND_COUNT, uint32_t);
		}
		if (AT(s, SET_BYTES, uint64_t) > 16384 || !AT(s, SET_SHADOW, void *)) goto native;
	}
	if (p != ndyn) goto native;
	VkDescriptorSet *bound = xp_a6xx_bound_sets(c, bp); if (!bound) goto native;
	void **st = xp_cb_dyn(c);
	if (!st || (!*st && !(*st = calloc(1, sizeof(dyn_cmd))))) goto native;
	p = 0;
	for (uint32_t i = 0; i < n; i++) {
		h[i] = sets[i];
		const void *s = (const void *)(uintptr_t)sets[i]; if (!s) continue;
		const char *l = AT(s, SET_LAYOUT, const char *); uint32_t nb = AT(l, LAYOUT_NDYN, uint32_t);
		if (!nb) continue;
		uint8_t *map; uint64_t addr; uint32_t bytes = (uint32_t)AT(s, SET_BYTES, uint64_t); const uint8_t *sh = AT(s, SET_SHADOW, const uint8_t *);
		if (xp_cb_descriptors(c, bytes, &map, &addr)) goto native;
		memcpy(map, sh, bytes);
		const uint32_t *list = AT(l, LAYOUT_DYN, const uint32_t *); const char *t = AT(l, LAYOUT_BINDS, const char *);
		for (uint32_t k = 0; k < nb; k++) {
			const char *b = t + list[k] * BIND_SIZE; uint32_t o = AT(b, BIND_OFFSET, uint32_t);
			for (uint32_t e = AT(b, BIND_COUNT, uint32_t); e--; o += SLOT, p++) if (dyn[p]) {
				const uint64_t *q = (const uint64_t *)(sh + o);
				*(uint64_t *)(map + o) = (q[0] & ~ADDR_BITS) | ((q[1] + dyn[p]) & ADDR_BITS);
			}
		}
		dyn_cmd *x = *st; char *obj = x->s[bp][first + i].obj;
		if (x->s[bp][first + i].src != sets[i]) { memcpy(obj, s, SET_OBJ); x->s[bp][first + i].src = sets[i]; }
		AT(obj, SET_CPU, void *) = map; AT(obj, SET_GPU, uint64_t) = addr;
		h[i] = (VkDescriptorSet)(uintptr_t)obj;
	}
	d->CmdBindDescriptorSets(c, bp, layout, first, n, h, 0, NULL);
	for (uint32_t i = 0; i < n; i++) if (h[i] != sets[i]) bound[first + i] = sets[i];
	return;
native:
	d->CmdBindDescriptorSets(c, bp, layout, first, n, sets, ndyn, dyn);
}

/* ---- vkCmdUpdateBuffer ---- */
static VKAPI_ATTR void VKAPI_CALL xp_CmdUpdateBuffer(VkCommandBuffer c, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, const void *data)
{
	xp_device *d = xp_dev_of_cmd(c); VkBuffer b; uint32_t o; uint8_t *map;
	if (!atomic_load_explicit(&d->pushd, memory_order_relaxed)) atomic_store(&d->pushd, 1);	/* scratch memory goes back at the next reset */
	if (xp_cb_scratch_map(c, (uint32_t)size, &b, &o, &map)) { d->CmdUpdateBuffer(c, dst, off, size, data); return; }
	memcpy(map, data, size);
	VkBufferCopy r = { o, off, size };
	d->CmdCopyBuffer(c, b, dst, 1, &r);
}

PFN_vkVoidFunction xp_sets_proc(const char *n)
{
	if (!strcmp(n, "vkCmdUpdateBuffer")) return (PFN_vkVoidFunction)xp_CmdUpdateBuffer;
	if (xp_a6xx_ok && !strcmp(n, "vkUpdateDescriptorSets")) return (PFN_vkVoidFunction)xp_UpdateDescriptorSets;
	return NULL;
}
