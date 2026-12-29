// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_KHR_dynamic_rendering_local_read (Vulkan 1.4 core).
//
// The 863.1 driver advertises dynamicRenderingLocalRead, but on the A660 an input attachment read in dynamic
// rendering returns 0: within one rendering, across an in-rendering barrier, and even after splitting the rendering in
// two (measured 2026-12-16; explicit VkRenderingInputAttachmentIndexInfo makes no difference). The same shaders work
// in a core render pass: a single subpass whose colour attachments are also its input attachments, with a
// self-dependency, gives exactly the local-read semantics, and the driver accepts pipelines created for dynamic
// rendering inside it (also measured), with attachments in VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR.
//
// So on a device that enabled the feature, a vkCmdBeginRendering with an attachment in a layout local reads allow
// (RENDERING_LOCAL_READ or GENERAL) becomes
// vkCmdBeginRenderPass on a cached equivalent render pass (colour i = input attachment i, the default mapping) and
// framebuffer; vkCmdEndRendering ends it. Renderings that suspend/resume, use secondary command buffers or carry
// pNext structures stay native.
//
// All other renderings run as render passes too, without the input attachments, because the driver's own way is slow:
// for every vkCmdBeginRendering it makes a render pass and a framebuffer and drops them again, among them a 66 KB block
// that is just too large for the allocator's caches and comes from mmap (measured 2026-12-24: 25 us of CPU per pass, a
// render pass that exists already 1.7 us). Here both are made once per set of attachments.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

typedef struct { VkFormat fmt; VkSampleCountFlagBits samples; atomic_int used; } xp_view;	/* used: a pass was made with it */

int xp_flush;
static xp_map g_images;	/* VkImage -> samples */
static xp_map g_views;	/* VkImageView -> xp_view */
static xp_map g_fdrp;	/* VkRenderPass -> its subpasses with float depth, as bits (the last bit: every one from there on); only with unrestricted depth */
static xp_map g_fbrp;	/* VkRenderPass -> its subpasses that read what they write (see "feedback" below), as bits */
static xp_map g_fbcb;	/* VkCommandBuffer -> the bits of the subpasses to come */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static xp_map g_rpcol;	/* where asked for (KEEPS_COLORS): VkRenderPass -> colour attachments of the first 15 subpasses, 4 bits each */
static xp_map g_sbrp;	/* with logic operations: VkRenderPass -> its subpasses that draw to sRGB targets, as bits */
static xp_map g_inrp;	/* render passes with input attachments, for devices with descriptor buffers */
int xp_pass_reads(VkRenderPass rp) { return xp_map_get(&g_inrp, (uint64_t)rp) != NULL; }
static void init(void) { xp_map_init(&g_inrp); xp_map_init(&g_sbrp); xp_map_init(&g_rpcol); xp_map_init(&g_images); xp_map_init(&g_views); xp_map_init(&g_fbrp); xp_map_init(&g_fdrp); xp_map_init(&g_fbcb); }

/* command buffers with a converted rendering open: the handle, bit 0 set. Two places each; if both are taken the
 * rendering stays the driver's. A mark left by a reset is taken over by the same command buffer's next rendering. */
#define OPEN 1024
static _Atomic(uintptr_t) g_open[OPEN];
static inline unsigned open_at(VkCommandBuffer c) { uintptr_t k = (uintptr_t)c >> 4; return (unsigned)((k * 0x9e3779b97f4a7c15ull) >> 54) & (OPEN - 1); }
static int open_set(VkCommandBuffer c)
{
	unsigned h = open_at(c); uintptr_t k = (uintptr_t)c | 1;
	for (int i = 0; i < 2; i++) {
		uintptr_t o = atomic_load_explicit(&g_open[(h + i) & (OPEN - 1)], memory_order_relaxed);
		if (o == k || (!o && atomic_compare_exchange_strong(&g_open[(h + i) & (OPEN - 1)], &o, k))) return 1;
	}
	return 0;
}
static inline int is_open(VkCommandBuffer c)
{
	unsigned h = open_at(c); uintptr_t k = (uintptr_t)c | 1;
	return atomic_load_explicit(&g_open[h], memory_order_relaxed) == k || atomic_load_explicit(&g_open[(h + 1) & (OPEN - 1)], memory_order_relaxed) == k;
}
static inline int open_clear(VkCommandBuffer c)
{
	unsigned h = open_at(c); uintptr_t k = (uintptr_t)c | 1; int r = 0;
	for (int i = 0; i < 2; i++) if (atomic_load_explicit(&g_open[(h + i) & (OPEN - 1)], memory_order_relaxed) == k) { atomic_store_explicit(&g_open[(h + i) & (OPEN - 1)], 0, memory_order_relaxed); r = 1; }
	return r;
}

/* render passes and framebuffers, per device. A pass is found by all of the rendering's words, views included. */
#define LR_MAXATT 20
#define PASSES 256
typedef struct lr_rp { struct lr_rp *next; uint32_t key[128]; uint32_t nkey; VkRenderPass rp; } lr_rp;
typedef struct lr_pass {
	struct lr_pass *next; uint32_t hash, nk; VkRenderPass rp; VkFramebuffer fb;
	uint32_t na; uint8_t clear[LR_MAXATT];	/* where the clear value of attachment i is: colour 0-7, 8 depth/stencil, 9 none */
	uint32_t nv; VkImageView v[LR_MAXATT]; uint32_t key[];
} lr_pass;
typedef struct { pthread_mutex_t lock; lr_rp *rps; lr_pass *p[PASSES]; uint32_t n; } lr_dev;
static xp_map g_lrdev;	/* xp_device -> lr_dev */

static lr_dev *lrd(xp_device *d)
{
	lr_dev *l = xp_map_get(&g_lrdev, (uint64_t)(uintptr_t)d);
	if (l) return l;
	pthread_mutex_lock(&d->lock);
	l = xp_map_get(&g_lrdev, (uint64_t)(uintptr_t)d);
	if (!l) { l = calloc(1, sizeof(*l)); pthread_mutex_init(&l->lock, NULL); xp_map_put(&g_lrdev, (uint64_t)(uintptr_t)d, l); }
	pthread_mutex_unlock(&d->lock);
	return l;
}

void xp_lr_device_init(xp_device *d, const VkDeviceCreateInfo *ci)
{
	pthread_once(&g_once, init);
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES && ((const VkPhysicalDeviceVulkan14Features *)s)->dynamicRenderingLocalRead)
			d->local_read = 1;
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR &&
		    ((const VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *)s)->dynamicRenderingLocalRead)
			d->local_read = 1;
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES && ((const VkPhysicalDeviceVulkan13Features *)s)->dynamicRendering)
			d->passes = 1;
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES && ((const VkPhysicalDeviceDynamicRenderingFeatures *)s)->dynamicRendering)
			d->passes = 1;
	}
	if (!d->CmdBeginRenderPass || !d->CmdEndRenderPass || !d->CreateRenderPass2 || !d->CreateFramebuffer || !d->CmdEndRendering) d->passes = 0;
	if (d->local_read && (!d->CmdBeginRenderPass || !d->CmdEndRenderPass || !d->CreateRenderPass2 || !d->CreateFramebuffer)) d->local_read = 0;
	if (g_log && d->local_read) xp_log("dynamicRenderingLocalRead enabled: local-read renderings run as render passes");
}

void xp_lr_device_destroy(xp_device *d)
{
	pthread_once(&g_once, init);
	lr_dev *l = xp_map_del(&g_lrdev, (uint64_t)(uintptr_t)d);
	if (!l) return;
	for (int i = 0; i < PASSES; i++) for (lr_pass *f = l->p[i], *n; f; f = n) { n = f->next; d->DestroyFramebuffer(d->dev, f->fb, NULL); free(f); }
	for (lr_rp *r = l->rps, *n; r; r = n) { n = r->next; d->DestroyRenderPass(d->dev, r->rp, NULL); free(r); }
	free(l);
}

/* ---------------- image / view tracking (formats and sample counts for the render pass) ---------------- */

/* An image without compression. The driver accepts VK_IMAGE_COMPRESSION_DISABLED_EXT and compresses all the same (the
 * descriptor's flag bit). It does not compress images of mutable format whose list has formats that compress differently:
 * those stay tiled. Mutable without a list is uncompressed too, but linear, which takes twice the time to draw to
 * (measured 2026-12-24, probe fmtlist: what the driver makes of every pair). Returns the format to add to the list,
 * 0: the driver never compresses this format, -1: no such format, linear is all there is. */
static int plain_partner(VkFormat f)
{
	switch (f) {
	case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_SNORM;
	case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_SNORM;
	case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_UINT_PACK32: case VK_FORMAT_A8B8G8R8_SINT_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_R8G8B8A8_SNORM;
	case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UINT;
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return VK_FORMAT_A2R10G10B10_UINT_PACK32;
	case VK_FORMAT_A2R10G10B10_UINT_PACK32: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
	case VK_FORMAT_A2B10G10R10_UINT_PACK32: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT: return VK_FORMAT_R16G16_SNORM;
	case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT: return VK_FORMAT_R16G16B16A16_SNORM;
	case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: return VK_FORMAT_R32_SFLOAT;
	case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_SFLOAT;
	case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_A8B8G8R8_SNORM_PACK32: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16B16A16_SNORM:
	case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 0;
	default: return f < VK_FORMAT_R8G8B8_UNORM || (f >= VK_FORMAT_R16_UNORM && f <= VK_FORMAT_R16_SFLOAT) ? 0 : -1;	/* 1 and 2 bytes */
	}
}

#define VIEWS 16
typedef struct { VkImageCreateInfo ci; VkImageFormatListCreateInfo l; VkImageCompressionControlEXT cc; VkImageStencilUsageCreateInfo su; VkFormat f[VIEWS + 1]; } plain_ci;
/* ci of the same image without compression, or ci itself when it is made that way already or by somebody else */
static const VkImageCreateInfo *plain_image(const xp_device *d, const VkImageCreateInfo *ci, plain_ci *o)
{
	int want = (d->ilock && (ci->usage & VK_IMAGE_USAGE_STORAGE_BIT)) || (d->floop && (ci->usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) && (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
	const VkImageFormatListCreateInfo *fl = NULL; const VkBaseInStructure *last = NULL;	/* the app's list, and the last struct up to it */
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) switch ((int)s->sType) {
	case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT: want |= d->compctl && ((const VkImageCompressionControlEXT *)s)->flags == VK_IMAGE_COMPRESSION_DISABLED_EXT; break;
	case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO: fl = (const void *)s; last = s; break;
	case VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO: break;
	default: return ci;	/* memory from elsewhere: its layout is not ours to choose */
	}
	int p = want && ci->tiling == VK_IMAGE_TILING_OPTIMAL ? plain_partner(ci->format) : 0, mut = !!(ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
	if (!p || (mut && (!fl || !fl->viewFormatCount)) || (fl && fl->viewFormatCount > VIEWS)) return ci;
	o->ci = *ci; o->ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
	if (p < 0) { if (fl) return ci; return &o->ci; }
	/* our list takes the place of the app's: copy what comes before it */
	uint32_t n = 0;
	if (mut) { memcpy(o->f, fl->pViewFormats, fl->viewFormatCount * sizeof(*o->f)); n = fl->viewFormatCount; } else o->f[n++] = ci->format;
	o->f[n++] = (VkFormat)p;
	o->l = (VkImageFormatListCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, fl ? fl->pNext : ci->pNext, n, o->f };
	o->ci.pNext = &o->l;
	if (last) for (const VkBaseInStructure *s = ci->pNext; s != last; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT) { memcpy(&o->cc, s, sizeof(o->cc)); o->cc.pNext = o->ci.pNext; o->ci.pNext = &o->cc; }
		else { memcpy(&o->su, s, sizeof(o->su)); o->su.pNext = o->ci.pNext; o->ci.pNext = &o->su; }
	}
	return &o->ci;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateImage(VkDevice dev, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
	xp_device *d = xp_dev_of(dev); plain_ci own; xp_tile_own tiled; const VkImageCreateInfo *app = ci; ci = xp_tile_image(d, ci, &tiled); if (XP_COUNTS(d)) xp_count_image(app, ci);
	if (d->compctl || d->ilock || d->floop) ci = plain_image(d, ci, &own);
	VkResult r = d->CreateImage(dev, ci, a, out);
	if (r == VK_SUCCESS && tiled.listed) xp_tile_made(&tiled, *out);
	if (r == VK_SUCCESS && ci->samples != VK_SAMPLE_COUNT_1_BIT && (d->local_read || d->passes)) xp_map_put(&g_images, (uint64_t)*out, (void *)(uintptr_t)ci->samples);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyImage(VkDevice dev, VkImage i, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (i && (d->local_read || d->passes)) xp_map_del(&g_images, (uint64_t)i);
	if (i && d->nolist) xp_tile_gone(i);
	d->DestroyImage(dev, i, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateImageView(VkDevice dev, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->CreateImageView(dev, ci, a, out);
	if (r == VK_SUCCESS && d->nolist) xp_tile_view(ci);
	if (r == VK_SUCCESS && d->degamma) xp_yuv_view(ci, *out);
	/* only what can be an attachment */
	if (r == VK_SUCCESS && (d->local_read || d->passes) && (ci->viewType == VK_IMAGE_VIEW_TYPE_2D || ci->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY) && ci->format < VK_FORMAT_BC1_RGB_UNORM_BLOCK) {
		xp_view *v = calloc(1, sizeof(*v)); if (!v) return r;
		uintptr_t s = (uintptr_t)xp_map_get(&g_images, (uint64_t)ci->image);
		v->fmt = ci->format; v->samples = s ? (VkSampleCountFlagBits)s : VK_SAMPLE_COUNT_1_BIT;
		xp_map_put(&g_views, (uint64_t)*out, v);
	}
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyImageView(VkDevice dev, VkImageView v, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (v && (d->local_read || d->passes)) {
		xp_view *x = xp_map_del(&g_views, (uint64_t)v);
		/* framebuffers made with the view go with it (the app may not destroy a view a pending command buffer uses) */
		if (x && atomic_load_explicit(&x->used, memory_order_acquire)) {
			lr_dev *l = lrd(d);
			pthread_mutex_lock(&l->lock);
			for (int b = 0; b < PASSES; b++) for (lr_pass **pp = &l->p[b]; *pp;) {
				lr_pass *f = *pp; int uses = 0;
				for (uint32_t i = 0; i < f->nv; i++) uses |= f->v[i] == v;
				if (uses) { *pp = f->next; l->n--; d->DestroyFramebuffer(d->dev, f->fb, NULL); free(f); } else pp = &f->next;
			}
			pthread_mutex_unlock(&l->lock);
		}
		free(x);
	}
	d->DestroyImageView(dev, v, a);
}

/* ---------------- rendering -> render pass ---------------- */

/* local reads need the attachment in RENDERING_LOCAL_READ or GENERAL layout */
static int lr_layout(const VkRenderingAttachmentInfo *a)
{
	return a && a->imageView && (a->imageLayout == VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR || a->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
}

static int uses_local_read(const VkRenderingInfo *ri)
{
	for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) if (lr_layout(&ri->pColorAttachments[i])) return 1;
	return lr_layout(ri->pDepthAttachment) || lr_layout(ri->pStencilAttachment);
}

static VkRenderPass get_rp(xp_device *d, const uint32_t *key, uint32_t nkey, const VkRenderPassCreateInfo2 *ci)
{
	lr_dev *l = lrd(d);
	pthread_mutex_lock(&l->lock);
	for (lr_rp *r = l->rps; r; r = r->next)
		if (r->nkey == nkey && !memcmp(r->key, key, nkey * 4)) { pthread_mutex_unlock(&l->lock); return r->rp; }
	VkRenderPass rp = VK_NULL_HANDLE;
	if (d->CreateRenderPass2(d->dev, ci, NULL, &rp) == VK_SUCCESS) {
		lr_rp *r = calloc(1, sizeof(*r));
		memcpy(r->key, key, nkey * 4); r->nkey = nkey; r->rp = rp; r->next = l->rps; l->rps = r;
	}
	pthread_mutex_unlock(&l->lock);
	return rp;
}

/* the rendering's words; 0: more than we handle */
#define KEYS 128
static uint32_t pass_key(const VkRenderingInfo *ri, int reads, uint32_t *k)
{
	uint32_t n = 0;
	k[n++] = ri->colorAttachmentCount | (uint32_t)reads << 8; k[n++] = ri->viewMask; k[n++] = ri->layerCount;
	k[n++] = ri->renderArea.offset.x + ri->renderArea.extent.width; k[n++] = ri->renderArea.offset.y + ri->renderArea.extent.height;
	const VkRenderingAttachmentInfo *a = ri->pColorAttachments;
	for (uint32_t i = 0; i < ri->colorAttachmentCount + 2; i++) {
		const VkRenderingAttachmentInfo *c = i < ri->colorAttachmentCount ? &a[i] : i == ri->colorAttachmentCount ? ri->pDepthAttachment : ri->pStencilAttachment;
		if (!c || !c->imageView) { k[n++] = ~0u; continue; }
		if (c->pNext) return 0;
		uint64_t v = (uint64_t)c->imageView, r = c->resolveMode ? (uint64_t)c->resolveImageView : 0;
		k[n++] = (uint32_t)v; k[n++] = v >> 32; k[n++] = c->imageLayout; k[n++] = c->loadOp ^ c->storeOp << 16;
		if (!r) { k[n++] = 0; continue; }
		k[n++] = c->resolveMode; k[n++] = (uint32_t)r; k[n++] = r >> 32; k[n++] = c->resolveImageLayout;
	}
	return n;
}
static inline uint32_t hash(const uint32_t *k, uint32_t n) { uint64_t h = n; for (uint32_t i = 0; i < n; i++) h = (h ^ k[i]) * 0x9e3779b97f4a7c15ull, h ^= h >> 29; return (uint32_t)(h >> 16); }

/* both aspects are in the format: the one the rendering does not name must keep its contents */
static int two_aspects(VkFormat f) { return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }

#define K(x) do { if (nk < 128) key[nk++] = (uint32_t)(x); else return 0; } while (0)

/* makes the render pass and framebuffer for a rendering; reads: its attachments are input attachments too.
 * Returns with the lock held, or NULL: the driver does it. */
static __attribute__((noinline)) lr_pass *make_pass(xp_device *d, lr_dev *l, const VkRenderingInfo *ri, int reads, const uint32_t *pk, uint32_t npk, uint32_t h)
{
	uint32_t nc = ri->colorAttachmentCount;
	VkAttachmentDescription2 ad[LR_MAXATT]; VkImageView views[LR_MAXATT]; uint8_t cv[LR_MAXATT]; uint32_t na = 0; xp_view *used[LR_MAXATT];
	VkAttachmentReference2 cref[8], rref[8], iref[8], dref, dsrref;
	VkAttachmentDescriptionStencilLayout adsl; VkAttachmentReferenceStencilLayout drsl;
	uint32_t key[128], nk = 0; int any_resolve = 0;
	K(nc | (uint32_t)reads << 8); K(ri->viewMask);
	for (uint32_t i = 0; i < nc; i++) {
		const VkRenderingAttachmentInfo *c = &ri->pColorAttachments[i];
		cref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED, 0 };
		rref[i] = cref[i];
		if (!c->imageView) { K(0); continue; }
		xp_view *v = xp_map_get(&g_views, (uint64_t)c->imageView);
		if (!v || c->pNext) return 0;
		ad[na] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, v->fmt, v->samples, c->loadOp, c->storeOp,
			VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, c->imageLayout, c->imageLayout };
		views[na] = c->imageView; used[na] = v; cv[na] = i;
		cref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na, c->imageLayout, VK_IMAGE_ASPECT_COLOR_BIT };
		K(1); K(v->fmt); K(v->samples); K(c->loadOp); K(c->storeOp); K(c->imageLayout);
		na++;
		if (c->resolveMode != VK_RESOLVE_MODE_NONE && c->resolveImageView) {
			xp_view *rv = xp_map_get(&g_views, (uint64_t)c->resolveImageView);
			if (!rv) return 0;
			ad[na] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, rv->fmt, VK_SAMPLE_COUNT_1_BIT,
				VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
				c->resolveImageLayout, c->resolveImageLayout };
			views[na] = c->resolveImageView; used[na] = rv; cv[na] = 9;
			rref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na, c->resolveImageLayout, VK_IMAGE_ASPECT_COLOR_BIT };
			K(2); K(rv->fmt); K(c->resolveImageLayout);
			na++; any_resolve = 1;
		}
		/* the default local-read mapping: input attachment index i is colour attachment i */
		iref[i] = cref[i];
	}
	for (uint32_t i = 0; i < nc; i++) if (cref[i].attachment == VK_ATTACHMENT_UNUSED) iref[i] = cref[i];
	const VkRenderingAttachmentInfo *da = ri->pDepthAttachment && ri->pDepthAttachment->imageView ? ri->pDepthAttachment : NULL;
	const VkRenderingAttachmentInfo *sa = ri->pStencilAttachment && ri->pStencilAttachment->imageView ? ri->pStencilAttachment : NULL;
	int have_ds = da || sa;
	VkSubpassDescriptionDepthStencilResolve dsr = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE };
	if (have_ds) {
		const VkRenderingAttachmentInfo *x = da ? da : sa;
		if ((da && da->pNext) || (sa && sa->pNext) || (da && sa && da->imageView != sa->imageView)) return 0;
		xp_view *v = xp_map_get(&g_views, (uint64_t)x->imageView);
		if (!v || na >= LR_MAXATT - 1) return 0;
		VkImageLayout dl = da ? da->imageLayout : sa->imageLayout, sl = sa ? sa->imageLayout : dl;
		ad[na] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, v->fmt, v->samples,
			da ? da->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE, da ? da->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE,
			sa ? sa->loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE, sa ? sa->storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE, dl, dl };
		dref = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na, dl, 0 };
		if (sl != dl) {
			adsl = (VkAttachmentDescriptionStencilLayout){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT, NULL, sl, sl };
			drsl = (VkAttachmentReferenceStencilLayout){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT, NULL, sl };
			ad[na].pNext = &adsl; dref.pNext = &drsl;
		}
		if (two_aspects(v->fmt)) {
			if (!da) { ad[na].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ad[na].storeOp = VK_ATTACHMENT_STORE_OP_STORE; }
			if (!sa) { ad[na].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ad[na].stencilStoreOp = ad[na].storeOp == VK_ATTACHMENT_STORE_OP_NONE ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE; }
		}
		views[na] = x->imageView; used[na] = v; cv[na] = 8;
		K(3); K(v->fmt); K(v->samples); K(ad[na].loadOp); K(ad[na].storeOp); K(ad[na].stencilLoadOp); K(ad[na].stencilStoreOp); K(dl); K(sl);
		na++;
		VkResolveModeFlagBits dm = da ? da->resolveMode : VK_RESOLVE_MODE_NONE, sm = sa ? sa->resolveMode : VK_RESOLVE_MODE_NONE;
		VkImageView rv = da && da->resolveImageView ? da->resolveImageView : sa ? sa->resolveImageView : VK_NULL_HANDLE;
		if ((dm || sm) && rv) {
			xp_view *r = xp_map_get(&g_views, (uint64_t)rv);
			if (!r) return 0;
			VkImageLayout rl = da && da->resolveImageView ? da->resolveImageLayout : sa->resolveImageLayout;
			ad[na] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, r->fmt, VK_SAMPLE_COUNT_1_BIT,
				VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, rl, rl };
			dsrref = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na, rl, 0 };
			dsr.depthResolveMode = dm; dsr.stencilResolveMode = sm; dsr.pDepthStencilResolveAttachment = &dsrref;
			views[na] = rv; used[na] = r; cv[na] = 9;
			K(4); K(r->fmt); K(rl); K(dm); K(sm);
			na++;
		}
	}
	VkSubpassDescription2 sd = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, dsr.pDepthStencilResolveAttachment ? &dsr : NULL, 0,
		VK_PIPELINE_BIND_POINT_GRAPHICS, ri->viewMask, reads ? nc : 0, reads ? iref : NULL, nc, cref, any_resolve ? rref : NULL, have_ds ? &dref : NULL, 0, NULL };
	const VkPipelineStageFlags fb_stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
		VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkAccessFlags fb_access = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	VkSubpassDependency2 dep = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, 0, fb_stages, fb_stages, xp_flush ? 0 : fb_access, fb_access,	/* see own_deps */
		VK_DEPENDENCY_BY_REGION_BIT | (ri->viewMask & (ri->viewMask - 1) ? VK_DEPENDENCY_VIEW_LOCAL_BIT : 0), 0 };
	VkRenderPassCreateInfo2 rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, na, ad, 1, &sd, reads, &dep, 0, NULL };
	VkRenderPass rp = get_rp(d, key, nk, &rpci);
	if (!rp) return 0;
	lr_pass *p = malloc(sizeof(*p) + npk * 4);
	if (!p) return 0;
	VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, na, views, pk[3], pk[4], ri->viewMask ? 1 : ri->layerCount };
	*p = (lr_pass){ NULL, h, npk, rp, VK_NULL_HANDLE, na };
	if (d->CreateFramebuffer(d->dev, &ci, NULL, &p->fb) != VK_SUCCESS) { free(p); return 0; }
	memcpy(p->clear, cv, na); memcpy(p->v, views, na * sizeof(*views)); p->nv = na; memcpy(p->key, pk, npk * 4);
	for (uint32_t i = 0; i < na; i++) atomic_store_explicit(&used[i]->used, 1, memory_order_release);
	pthread_mutex_lock(&l->lock);	/* two threads may have made the same one: harmless */
	p->next = l->p[h % PASSES]; l->p[h % PASSES] = p; l->n++;
	return p;
}

static void settle(xp_device *d, VkCommandBuffer cb, int depth);
/* returns 1 if the rendering was begun as a render pass */
static int begin_as_rp(xp_device *d, VkCommandBuffer cb, const VkRenderingInfo *ri, int reads)
{
	uint32_t k[KEYS], nk;
	if (ri->colorAttachmentCount > 8 || !(nk = pass_key(ri, reads, k)) || !open_set(cb)) return 0;
	uint32_t h = hash(k, nk); lr_dev *l = d->lr ? d->lr : (d->lr = lrd(d));
	pthread_mutex_lock(&l->lock);
	lr_pass *p = l->p[h % PASSES];
	while (p && (p->hash != h || p->nk != nk || memcmp(p->key, k, nk * 4))) p = p->next;
	if (__builtin_expect(!p, 0)) {
		int full = l->n > 8192;
		pthread_mutex_unlock(&l->lock);
		if (full || !(p = make_pass(d, l, ri, reads, k, nk, h))) { open_clear(cb); return 0; }
	}
	VkClearValue cv[LR_MAXATT];
	VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, p->rp, p->fb, ri->renderArea, p->na, cv };
	for (uint32_t i = 0; i < p->na; i++) {
		if (p->clear[i] < 8) cv[i] = ri->pColorAttachments[p->clear[i]].clearValue;
		else if (p->clear[i] == 8) {
			cv[i].depthStencil.depth = ri->pDepthAttachment ? ri->pDepthAttachment->clearValue.depthStencil.depth : 0;
			cv[i].depthStencil.stencil = ri->pStencilAttachment ? ri->pStencilAttachment->clearValue.depthStencil.stencil : 0;
		} else memset(&cv[i], 0, sizeof(cv[i]));
	}
	pthread_mutex_unlock(&l->lock);
	d->CmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
	if (reads) settle(d, cb, lr_layout(ri->pDepthAttachment) || lr_layout(ri->pStencilAttachment));
	return 1;
}

/* ---- feedback: a subpass that reads an attachment it also writes ----
 * The driver leaves the end of a tile's load or clear in the colour cache, and the shader reads the attachment past
 * that cache: the last lines of each tile show what was there before (bench3d loads, 2026-12-24: every run wrong, up to
 * 86400 pixels, when the attachment is loaded and the subpass has a self-dependency; also when it is cleared). It gets
 * this right for attachments that are only read, and an app has no reason to ask for more: nothing in the pass has
 * written the attachment. So the wrapper puts the barrier behind the load. (Not with secondary command buffers, where
 * the primary may not hold one.) */
static void flush(xp_device *d, VkCommandBuffer cb)
{
	VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
	d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &b, 0, NULL, 0, NULL);
}

/* That barrier runs in every tile and flushes all caches. So it waits until a pipeline that reads the attachments is bound, and does not come at all
 * if the app has one for the same before that (debug.vendor.xpvk.flush, 0: always at once). It cannot be left out for good: it also makes the driver
 * keep the depth of draws that read the attachments out of its low-resolution depth buffer, or pixels that they read would be rejected as hidden. */
static void settle(xp_device *d, VkCommandBuffer cb, int depth)
{
	xp_settled *s = xp_flush ? xp_cb_settled(cb) : NULL;
	if (s && !s->reader) s->need = depth ? 3 : 1; else flush(d, cb);
}
void xp_lr_bound(xp_device *d, VkCommandBuffer cb, xp_settled *s, VkPipeline p)
{
	s->reader = xp_a6xx_reads_pass(p);
	if (s->reader && s->need) { s->need = 0; flush(d, cb); }
}
static inline xp_settled *settled(xp_device *d, VkCommandBuffer cb)
{
	xp_settled *s = __builtin_expect(atomic_load_explicit(&d->waits, memory_order_relaxed), 0) ? xp_cb_settled(cb) : NULL;
	return s && s->need ? s : NULL;
}
static inline void forget(xp_device *d, VkCommandBuffer cb) { xp_settled *s = settled(d, cb); if (s) s->need = 0; }

/* what a barrier covers: 1 colour written, then read as input attachment by fragment shaders, 2 the same for depth */
static uint32_t covers(uint64_t from, uint64_t w, uint64_t to, uint64_t r)
{
	const uint64_t all = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	if (!(to & (VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | all)) || !(r & VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT)) return 0;
	return ((from & (VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | all)) && (w & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) ? 1 : 0) |
		((from & (VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | all)) && (w & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) ? 2 : 0);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m,
							uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *i)
{
	xp_device *d = xp_dev_of_cmd(cb); xp_settled *s = settled(d, cb);
	if (s) { uint32_t k = 0; for (uint32_t j = 0; j < nm; j++) k |= covers(from, m[j].srcAccessMask, to, m[j].dstAccessMask); if ((k & s->need) == s->need) s->need = 0; }
	d->CmdPipelineBarrier(cb, from, to, f, nm, m, nb, b, ni, i);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *i)
{
	xp_device *d = xp_dev_of_cmd(cb); xp_settled *s = settled(d, cb);
	if (s) { uint32_t k = 0; for (uint32_t j = 0; j < i->memoryBarrierCount; j++) { const VkMemoryBarrier2 *m = &i->pMemoryBarriers[j]; k |= covers(m->srcStageMask, m->srcAccessMask, m->dstStageMask, m->dstAccessMask); } if ((k & s->need) == s->need) s->need = 0; }
	d->CmdPipelineBarrier2(cb, i);
}

#define LATER(m) ((m) >> 1 & 0x7fffffff7fffffffull)	/* the bits of the subpasses after this one */
static void feedback(xp_device *d, VkRenderPass rp, uint64_t bits)
{
	if (!bits) return;
	xp_map_put(&g_fbrp, (uint64_t)rp, (void *)(uintptr_t)bits);
	if (xp_flush) atomic_store(&d->waits, 1);
	atomic_fetch_or(&d->feedback, bits & 1 ? 1 : 0); atomic_fetch_or(&d->feedback, LATER(bits) ? 3 : 0);
}

/* sets bit i of m when subpass i of ci reads an attachment it writes and no earlier subpass used it, and bit 32 + i when that is depth */
#define FEEDBACK_BITS(m, ci) do { \
	for (uint32_t i = 0; i < (ci)->subpassCount && i < 32; i++) for (uint32_t k = 0; k < (ci)->pSubpasses[i].inputAttachmentCount; k++) { \
		uint32_t a = (ci)->pSubpasses[i].pInputAttachments[k].attachment; int hit = 0, before = 0, z = 0; \
		if (a == VK_ATTACHMENT_UNUSED) continue; \
		for (uint32_t j = 0; j <= i; j++) { \
			int w = (ci)->pSubpasses[j].pDepthStencilAttachment && (ci)->pSubpasses[j].pDepthStencilAttachment->attachment == a; \
			z = w; for (uint32_t n = 0; n < (ci)->pSubpasses[j].colorAttachmentCount; n++) w |= (ci)->pSubpasses[j].pColorAttachments[n].attachment == a; \
			if (j == i) hit = w; else before |= w; \
		} \
		if (hit && !before) m |= 1ull << i | (uint64_t)z << (32 + i); \
	} \
} while (0)

#define DEPTH_BITS(m, ci) do { for (uint32_t i = 0; i < (ci)->subpassCount; i++) { \
	uint32_t z = (ci)->pSubpasses[i].pDepthStencilAttachment ? (ci)->pSubpasses[i].pDepthStencilAttachment->attachment : VK_ATTACHMENT_UNUSED; \
	if (z < (ci)->attachmentCount && ((ci)->pAttachments[z].format == VK_FORMAT_D32_SFLOAT || (ci)->pAttachments[z].format == VK_FORMAT_D32_SFLOAT_S8_UINT)) m |= 1ull << (i < 63 ? i : 63); } } while (0)
int xp_rp_float_depth(VkRenderPass rp, uint32_t sub) { return (uint64_t)(uintptr_t)xp_map_get(&g_fdrp, (uint64_t)rp) >> (sub < 63 ? sub : 63) & 1; }

/* how many colour attachments a subpass has, -1: not known */
#define KEEPS_COLORS(d) ((d)->gpl || (d)->logicop || xp_plain || XP_COUNTS(d))
int xp_rp_colors(VkRenderPass rp, uint32_t sub)
{
	uint64_t m = (uint64_t)(uintptr_t)xp_map_get(&g_rpcol, (uint64_t)rp);
	return !m || sub > 14 || (m >> sub * 4 & 15) > 8 ? -1 : (int)(m >> sub * 4 & 15);
}
#define COLOR_COUNTS(ci) do { uint64_t q = 1ull << 60; for (uint32_t i = 0; i < 15; i++) q |= (uint64_t)(i >= (ci)->subpassCount || (ci)->pSubpasses[i].colorAttachmentCount > 8 ? 15 : (ci)->pSubpasses[i].colorAttachmentCount) << i * 4; \
	xp_map_put(&g_rpcol, (uint64_t)*out, (void *)(uintptr_t)q); } while (0)

/* Depth that a pass only reads, but loads and stores: the driver writes the tile memory back over the same values (Adreno 660: 0.3 ms
 * for 2560 x 1440). Store op NONE says that nothing changed. Only if every use of the attachment has a read-only layout, never for aliased
 * attachments or passes with extensions this code does not know (depth resolve). A format with stencil keeps both or neither. */
static int reads_only(VkImageLayout l) { return l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL; }
static int depth_format(VkFormat f) { return f >= VK_FORMAT_D16_UNORM && f <= VK_FORMAT_D32_SFLOAT_S8_UINT && f != VK_FORMAT_S8_UINT; }
static int keeps(VkAttachmentLoadOp l, VkAttachmentStoreOp s) { return l == VK_ATTACHMENT_LOAD_OP_LOAD && s == VK_ATTACHMENT_STORE_OP_STORE; }
#define USED(r, a, bad, n) do { if ((r) && (r)->attachment == (a)) { n++; if (!reads_only((r)->layout) || PNEXT(r)) bad = 1; } } while (0)
#define STORE_NONE(ci, at, max) ({ uint32_t hits = 0; \
	if (d->store_none && (ci)->attachmentCount <= (max)) for (uint32_t a = 0; a < (ci)->attachmentCount; a++) { \
		const __typeof__(*(ci)->pAttachments) *t = &(ci)->pAttachments[a]; int two = two_aspects(t->format), bad = 0, n = 0; \
		if (!depth_format(t->format) || !keeps(t->loadOp, t->storeOp) || t->flags || PNEXT(t) || !reads_only(t->initialLayout) || !reads_only(t->finalLayout)) continue; \
		if (two && t->stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE && t->stencilLoadOp != VK_ATTACHMENT_LOAD_OP_LOAD) continue; \
		for (uint32_t i = 0; i < (ci)->subpassCount && !bad; i++) { const __typeof__(*(ci)->pSubpasses) *u = &(ci)->pSubpasses[i]; if (PNEXT(u)) { bad = 1; break; } \
			USED(u->pDepthStencilAttachment, a, bad, n); for (uint32_t k = 0; k < u->inputAttachmentCount; k++) USED(&u->pInputAttachments[k], a, bad, n); } \
		if (bad || !n) continue; \
		if (!hits++) memcpy(at, (ci)->pAttachments, (ci)->attachmentCount * sizeof *t); \
		(at)[a].storeOp = VK_ATTACHMENT_STORE_OP_NONE; if (two && t->stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE) (at)[a].stencilStoreOp = VK_ATTACHMENT_STORE_OP_NONE; \
	} hits; })

/* logic operations do not apply to float and sRGB targets. The driver leaves only the float ones out. 1: all of these targets are of the two kinds and at least one is sRGB */
int xp_srgb_only(uint32_t n, const VkFormat *f)
{
	int any = 0;
	for (uint32_t i = 0; i < n; i++) switch (f[i]) {
	case VK_FORMAT_R8_SRGB: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: any = 1; break;
	case VK_FORMAT_UNDEFINED: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: break;
	default: return 0;
	}
	return any;
}
#define SRGB_BITS(m, ci) for (uint32_t i = 0; i < (ci)->subpassCount && i < 64; i++) { \
		const __typeof__(*(ci)->pSubpasses) *u = &(ci)->pSubpasses[i]; VkFormat f[8]; uint32_t n = 0; \
		for (uint32_t k = 0; k < u->colorAttachmentCount && k < 8; k++) if (u->pColorAttachments[k].attachment != VK_ATTACHMENT_UNUSED) f[n++] = (ci)->pAttachments[u->pColorAttachments[k].attachment].format; \
		if (xp_srgb_only(n, f)) m |= 1ull << i; }

/* A dependency of a subpass on itself allows barriers inside it, and by what it reads the driver knows what to do about hidden pixels behind such a
 * barrier (see settle). But the driver also flushes what it writes at the end of every tile, where nothing is left to be read, so it gets it without
 * the writes. A subpass that reads what it writes in rasterization order needs no dependency; it gets one, or its barrier would do only half. */
#define OWN_DEPS 32
#define SELF(p) ((p)->srcSubpass == (p)->dstSubpass && (p)->srcSubpass != VK_SUBPASS_EXTERNAL)
#define own_deps(d, ci, bits, to, first) ({ uint32_t n = (ci)->dependencyCount, own = 0; uint32_t left = (d)->roaa ? (uint32_t)(bits) : 0; if (xp_flush && n <= OWN_DEPS) { \
	for (uint32_t i = 0; i < n; i++) { __typeof__(*(to)) *p = &(to)[i]; *p = (ci)->pDependencies[i]; if (SELF(p)) { own = 1; p->srcAccessMask = 0; if (p->srcSubpass < 32) left &= ~(1u << p->srcSubpass); } } \
	for (; left; left &= left - 1) { __typeof__(*(to)) *p = &(to)[n++]; *p = (first); p->srcSubpass = p->dstSubpass = (uint32_t)__builtin_ctz(left); own = 1; } } \
	own ? (int)n : -1; })
#define OWN_DEP VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT
int xp_rp_srgb(VkRenderPass rp, uint32_t sub) { return sub < 64 && (uint64_t)(uintptr_t)xp_map_get(&g_sbrp, (uint64_t)rp) >> sub & 1; }

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateRenderPass(VkDevice dev, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
	xp_device *d = xp_dev_of(dev); uint64_t m = 0, fb = 0; VkRenderPassCreateInfo c2 = *ci; VkAttachmentDescription at[LR_MAXATT]; VkSubpassDependency dp[OWN_DEPS + 32];
	FEEDBACK_BITS(fb, ci);
	int nd = own_deps(d, ci, fb, dp, ((VkSubpassDependency){ 0, 0, OWN_DEP }));
	if (nd >= 0) { c2.pDependencies = dp; c2.dependencyCount = (uint32_t)nd; ci = &c2; }
#define PNEXT(x) 0
	if (STORE_NONE(ci, at, LR_MAXATT)) { c2.pAttachments = at; ci = &c2; }
#undef PNEXT
	VkResult r = d->CreateRenderPass(dev, ci, a, out);
	if (r == VK_SUCCESS && KEEPS_COLORS(d)) COLOR_COUNTS(ci);
	if (r == VK_SUCCESS && d->dbuf) for (uint32_t i = 0; i < ci->subpassCount; i++) if (ci->pSubpasses[i].inputAttachmentCount) { xp_map_put(&g_inrp, (uint64_t)*out, (void *)1); break; }
	if (r == VK_SUCCESS) feedback(d, *out, fb);
	if (r == VK_SUCCESS && d->logicop) { m = 0; SRGB_BITS(m, ci); if (m) xp_map_put(&g_sbrp, (uint64_t)*out, (void *)(uintptr_t)m); }
	if (r == VK_SUCCESS && d->unrestricted) { m = 0; DEPTH_BITS(m, ci); if (m) xp_map_put(&g_fdrp, (uint64_t)*out, (void *)(uintptr_t)m); }
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateRenderPass2(VkDevice dev, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
	xp_device *d = xp_dev_of(dev); uint64_t m = 0, fb = 0; VkRenderPassCreateInfo2 c2 = *ci; VkAttachmentDescription2 at[LR_MAXATT]; VkSubpassDependency2 dp[OWN_DEPS + 32]; VkMemoryBarrier2 mb[OWN_DEPS];
	FEEDBACK_BITS(fb, ci);
	int nd = own_deps(d, ci, fb, dp, ((VkSubpassDependency2){ VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, 0, OWN_DEP, 0 }));
	for (int i = 0; i < nd && i < OWN_DEPS; i++) if (SELF(&dp[i]) && dp[i].pNext && ((const VkBaseInStructure *)dp[i].pNext)->sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER_2) { mb[i] = *(const VkMemoryBarrier2 *)dp[i].pNext; mb[i].srcAccessMask = 0; dp[i].pNext = &mb[i]; }
	if (nd >= 0) { c2.pDependencies = dp; c2.dependencyCount = (uint32_t)nd; ci = &c2; }
#define PNEXT(x) ((x)->pNext != NULL)
	if (STORE_NONE(ci, at, LR_MAXATT)) { c2.pAttachments = at; ci = &c2; }
#undef PNEXT
	VkResult r = d->CreateRenderPass2(dev, ci, a, out);
	if (r == VK_SUCCESS && KEEPS_COLORS(d)) COLOR_COUNTS(ci);
	if (r == VK_SUCCESS && d->dbuf) for (uint32_t i = 0; i < ci->subpassCount; i++) if (ci->pSubpasses[i].inputAttachmentCount) { xp_map_put(&g_inrp, (uint64_t)*out, (void *)1); break; }
	if (r == VK_SUCCESS) feedback(d, *out, fb);
	if (r == VK_SUCCESS && d->logicop) { m = 0; SRGB_BITS(m, ci); if (m) xp_map_put(&g_sbrp, (uint64_t)*out, (void *)(uintptr_t)m); }
	if (r == VK_SUCCESS && d->unrestricted) { m = 0; DEPTH_BITS(m, ci); if (m) xp_map_put(&g_fdrp, (uint64_t)*out, (void *)(uintptr_t)m); }
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyRenderPass(VkDevice dev, VkRenderPass rp, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (rp && atomic_load_explicit(&d->feedback, memory_order_relaxed)) xp_map_del(&g_fbrp, (uint64_t)rp);
	if (rp && d->unrestricted) xp_map_del(&g_fdrp, (uint64_t)rp);
	if (rp && d->logicop) xp_map_del(&g_sbrp, (uint64_t)rp);
	if (rp && KEEPS_COLORS(d)) xp_map_del(&g_rpcol, (uint64_t)rp);
	if (rp && d->dbuf) xp_map_del(&g_inrp, (uint64_t)rp);
	d->DestroyRenderPass(dev, rp, a);
}

static void begun(xp_device *d, VkCommandBuffer cb, VkRenderPass rp, VkSubpassContents s)
{
	int f = atomic_load_explicit(&d->feedback, memory_order_relaxed);
	forget(d, cb);
	if (__builtin_expect(!f, 1)) return;
	uint64_t m = (uint64_t)(uintptr_t)xp_map_get(&g_fbrp, (uint64_t)rp);
	if ((m & 1) && s == VK_SUBPASS_CONTENTS_INLINE) settle(d, cb, m >> 32 & 1);
	if (f & 2) { if (LATER(m)) xp_map_put(&g_fbcb, (uint64_t)(uintptr_t)cb, (void *)(uintptr_t)LATER(m)); else xp_map_del(&g_fbcb, (uint64_t)(uintptr_t)cb); }
}

static void next(xp_device *d, VkCommandBuffer cb, VkSubpassContents s)
{
	forget(d, cb);
	if (__builtin_expect(!(atomic_load_explicit(&d->feedback, memory_order_relaxed) & 2), 1)) return;
	uint64_t m = (uint64_t)(uintptr_t)xp_map_get(&g_fbcb, (uint64_t)(uintptr_t)cb);
	if (!m) return;
	if ((m & 1) && s == VK_SUBPASS_CONTENTS_INLINE) settle(d, cb, m >> 32 & 1);
	if (LATER(m)) xp_map_put(&g_fbcb, (uint64_t)(uintptr_t)cb, (void *)(uintptr_t)LATER(m)); else xp_map_del(&g_fbcb, (uint64_t)(uintptr_t)cb);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, VkSubpassContents s)
{ xp_device *d = xp_dev_of_cmd(cb); d->CmdBeginRenderPass(cb, i, s); begun(d, cb, i->renderPass, s); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, const VkSubpassBeginInfo *s)
{ xp_device *d = xp_dev_of_cmd(cb); d->CmdBeginRenderPass2(cb, i, s); begun(d, cb, i->renderPass, s->contents); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdEndRenderPass(VkCommandBuffer cb) { xp_device *d = xp_dev_of_cmd(cb); forget(d, cb); d->CmdEndRenderPass(cb); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo *e) { xp_device *d = xp_dev_of_cmd(cb); forget(d, cb); d->CmdEndRenderPass2(cb, e); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdNextSubpass(VkCommandBuffer cb, VkSubpassContents s)
{ xp_device *d = xp_dev_of_cmd(cb); d->CmdNextSubpass(cb, s); next(d, cb, s); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdNextSubpass2(VkCommandBuffer cb, const VkSubpassBeginInfo *s, const VkSubpassEndInfo *e)
{ xp_device *d = xp_dev_of_cmd(cb); d->CmdNextSubpass2(cb, s, e); next(d, cb, s->contents); }

int xp_spv_reads_subpass(const uint32_t *code, size_t n)
{
	for (size_t i = 5; i < n;) {
		uint32_t op = code[i] & 0xffff, wc = code[i] >> 16;
		if (!wc) return 0;
		if (op == 25 /* OpTypeImage */ && wc >= 4 && i + 3 < n && code[i + 3] == 6 /* SubpassData */) return 1;
		if (op == 54 /* OpFunction: past the declarations */) return 0;
		i += wc;
	}
	return 0;
}

/* With input attachments only once the app has a dynamic-rendering pipeline that reads them: these
 * references cost the A660 30% GPU time on their own (measured: 2000 draws 3.45 -> 4.42 ms with
 * no reads), and many apps render in GENERAL layout without ever reading locally. */
static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
	xp_device *d = xp_dev_of_cmd(cb); const VkRenderingAttachmentInfo *z = ri->pDepthAttachment, *t = ri->pStencilAttachment; VkRenderingInfo r2; VkRenderingAttachmentInfo z2, t2;
	forget(d, cb);
	if (z && z->imageView && keeps(z->loadOp, z->storeOp) && d->store_none && reads_only(z->imageLayout) && !z->pNext && !z->resolveMode && !(ri->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))
	    && (!t || !t->imageView || (reads_only(t->imageLayout) && !t->pNext && !t->resolveMode && (keeps(t->loadOp, t->storeOp) || t->storeOp != VK_ATTACHMENT_STORE_OP_STORE)))) {
		r2 = *ri; z2 = *z; z2.storeOp = VK_ATTACHMENT_STORE_OP_NONE; r2.pDepthAttachment = &z2; ri = &r2;	/* as in a render pass, see STORE_NONE */
		if (t && t->imageView && t->storeOp == VK_ATTACHMENT_STORE_OP_STORE) { t2 = *t; t2.storeOp = VK_ATTACHMENT_STORE_OP_NONE; r2.pStencilAttachment = &t2; }
	}
	if ((d->passes || d->local_read) && !ri->pNext && !ri->flags) {
		int reads = d->local_read && atomic_load_explicit(&d->lr_reads, memory_order_relaxed) && uses_local_read(ri);
		if ((reads || (d->passes && !atomic_load_explicit(&d->lr_remap, memory_order_relaxed))) && begin_as_rp(d, cb, ri, reads)) return;
	}
	open_clear(cb);	/* a reset command buffer may have left the mark */
	d->CmdBeginRendering(cb, ri);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdEndRendering(VkCommandBuffer cb)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (open_clear(cb)) { forget(d, cb); d->CmdEndRenderPass(cb); return; }
	d->CmdEndRendering(cb);
}

/* inside a converted rendering the attachment mapping is the default one; remaps are not emulated */
static VKAPI_ATTR void VKAPI_CALL xp_CmdSetRenderingAttachmentLocations(VkCommandBuffer cb, const VkRenderingAttachmentLocationInfo *li)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (is_open(cb)) return;
	d->CmdSetRenderingAttachmentLocations(cb, li);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetRenderingInputAttachmentIndices(VkCommandBuffer cb, const VkRenderingInputAttachmentIndexInfo *ii)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (is_open(cb)) return;
	d->CmdSetRenderingInputAttachmentIndices(cb, ii);
}

PFN_vkVoidFunction xp_lr_proc(const char *n)
{
	static const struct { const char *n; PFN_vkVoidFunction f; } tab[] = {
#define F(name, fn) { name, (PFN_vkVoidFunction)fn },
		F("vkCreateImage", xp_CreateImage) F("vkDestroyImage", xp_DestroyImage)
		F("vkCreateImageView", xp_CreateImageView) F("vkDestroyImageView", xp_DestroyImageView)
		F("vkCreateRenderPass", xp_CreateRenderPass) F("vkCreateRenderPass2", xp_CreateRenderPass2) F("vkCreateRenderPass2KHR", xp_CreateRenderPass2) F("vkDestroyRenderPass", xp_DestroyRenderPass)
		F("vkCmdBeginRenderPass", xp_CmdBeginRenderPass) F("vkCmdBeginRenderPass2", xp_CmdBeginRenderPass2) F("vkCmdBeginRenderPass2KHR", xp_CmdBeginRenderPass2)
		F("vkCmdEndRenderPass", xp_CmdEndRenderPass) F("vkCmdEndRenderPass2", xp_CmdEndRenderPass2) F("vkCmdEndRenderPass2KHR", xp_CmdEndRenderPass2)
		F("vkCmdNextSubpass", xp_CmdNextSubpass) F("vkCmdNextSubpass2", xp_CmdNextSubpass2) F("vkCmdNextSubpass2KHR", xp_CmdNextSubpass2)
		F("vkCmdBeginRendering", xp_CmdBeginRendering) F("vkCmdBeginRenderingKHR", xp_CmdBeginRendering)
		F("vkCmdEndRendering", xp_CmdEndRendering) F("vkCmdEndRenderingKHR", xp_CmdEndRendering)
		F("vkCmdPipelineBarrier", xp_CmdPipelineBarrier) F("vkCmdPipelineBarrier2", xp_CmdPipelineBarrier2) F("vkCmdPipelineBarrier2KHR", xp_CmdPipelineBarrier2)
		F("vkCmdSetRenderingAttachmentLocations", xp_CmdSetRenderingAttachmentLocations)
		F("vkCmdSetRenderingAttachmentLocationsKHR", xp_CmdSetRenderingAttachmentLocations)
		F("vkCmdSetRenderingInputAttachmentIndices", xp_CmdSetRenderingInputAttachmentIndices)
		F("vkCmdSetRenderingInputAttachmentIndicesKHR", xp_CmdSetRenderingInputAttachmentIndices)
#undef F
	};
	for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) if (!strcmp(n, tab[i].n)) return tab[i].f;
	return NULL;
}
