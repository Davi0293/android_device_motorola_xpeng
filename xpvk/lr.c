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
// pNext structures stay native. Everything else (and every device without the feature) passes straight through.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

typedef struct { VkFormat fmt; VkSampleCountFlagBits samples; } xp_view;

static xp_map g_images;	/* VkImage -> samples */
static xp_map g_views;	/* VkImageView -> xp_view */
static xp_map g_lrcb;	/* VkCommandBuffer -> 1 while a converted rendering is open */
static xp_map g_fbrp;	/* VkRenderPass -> its subpasses that read what they write (see "feedback" below), as bits */
static xp_map g_fbcb;	/* VkCommandBuffer -> the bits of the subpasses to come */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void init(void) { xp_map_init(&g_images); xp_map_init(&g_views); xp_map_init(&g_lrcb); xp_map_init(&g_fbrp); xp_map_init(&g_fbcb); }

/* render pass / framebuffer caches, per device */
#define LR_MAXATT 20
typedef struct lr_rp { struct lr_rp *next; uint32_t key[128]; uint32_t nkey; VkRenderPass rp; } lr_rp;
typedef struct lr_fb { struct lr_fb *next; VkRenderPass rp; VkImageView v[LR_MAXATT]; uint32_t nv, w, h, layers; VkFramebuffer fb; } lr_fb;
typedef struct { pthread_mutex_t lock; lr_rp *rps; lr_fb *fbs; } lr_dev;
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
	}
	if (d->local_read && (!d->CmdBeginRenderPass || !d->CmdEndRenderPass || !d->CreateRenderPass2 || !d->CreateFramebuffer)) d->local_read = 0;
	if (g_log && d->local_read) xp_log("dynamicRenderingLocalRead enabled: local-read renderings run as render passes");
}

void xp_lr_device_destroy(xp_device *d)
{
	pthread_once(&g_once, init);
	lr_dev *l = xp_map_del(&g_lrdev, (uint64_t)(uintptr_t)d);
	if (!l) return;
	for (lr_fb *f = l->fbs, *n; f; f = n) { n = f->next; d->DestroyFramebuffer(d->dev, f->fb, NULL); free(f); }
	for (lr_rp *r = l->rps, *n; r; r = n) { n = r->next; d->DestroyRenderPass(d->dev, r->rp, NULL); free(r); }
	free(l);
}

/* ---------------- image / view tracking (formats and sample counts for the render pass) ---------------- */

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateImage(VkDevice dev, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
	xp_device *d = xp_dev_of(dev);
	/* The driver accepts VK_IMAGE_COMPRESSION_DISABLED_EXT and compresses all the same (the descriptor's flag bit);
	 * what it never compresses are images of mutable format without a list of formats. */
	VkImageCreateInfo own;
	if (d->compctl) for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
		if (s->sType == VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT && ((const VkImageCompressionControlEXT *)s)->flags == VK_IMAGE_COMPRESSION_DISABLED_EXT) {
			own = *ci; own.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; ci = &own; break;
		}
	VkResult r = d->CreateImage(dev, ci, a, out);
	if (r == VK_SUCCESS && d->local_read) xp_map_put(&g_images, (uint64_t)*out, (void *)(uintptr_t)ci->samples);
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyImage(VkDevice dev, VkImage i, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (i && d->local_read) xp_map_del(&g_images, (uint64_t)i);
	d->DestroyImage(dev, i, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateImageView(VkDevice dev, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
	xp_device *d = xp_dev_of(dev);
	VkResult r = d->CreateImageView(dev, ci, a, out);
	if (r == VK_SUCCESS && d->local_read) {
		xp_view *v = malloc(sizeof(*v));
		uintptr_t s = (uintptr_t)xp_map_get(&g_images, (uint64_t)ci->image);
		v->fmt = ci->format; v->samples = s ? (VkSampleCountFlagBits)s : VK_SAMPLE_COUNT_1_BIT;
		xp_map_put(&g_views, (uint64_t)*out, v);
	}
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyImageView(VkDevice dev, VkImageView v, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (v && d->local_read) {
		free(xp_map_del(&g_views, (uint64_t)v));
		/* framebuffers made with the view go with it (the app may not destroy a view a pending command buffer uses) */
		lr_dev *l = lrd(d);
		pthread_mutex_lock(&l->lock);
		for (lr_fb **pp = &l->fbs; *pp;) {
			lr_fb *f = *pp; int uses = 0;
			for (uint32_t i = 0; i < f->nv; i++) uses |= f->v[i] == v;
			if (uses) { *pp = f->next; d->DestroyFramebuffer(d->dev, f->fb, NULL); free(f); } else pp = &f->next;
		}
		pthread_mutex_unlock(&l->lock);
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

static VkFramebuffer get_fb(xp_device *d, VkRenderPass rp, const VkImageView *v, uint32_t nv, uint32_t w, uint32_t h, uint32_t layers)
{
	lr_dev *l = lrd(d);
	pthread_mutex_lock(&l->lock);
	for (lr_fb *f = l->fbs; f; f = f->next)
		if (f->rp == rp && f->nv == nv && f->w == w && f->h == h && f->layers == layers && !memcmp(f->v, v, nv * sizeof(*v))) {
			pthread_mutex_unlock(&l->lock); return f->fb;
		}
	VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, nv, v, w, h, layers };
	VkFramebuffer fb = VK_NULL_HANDLE;
	if (d->CreateFramebuffer(d->dev, &ci, NULL, &fb) == VK_SUCCESS) {
		lr_fb *f = calloc(1, sizeof(*f));
		f->rp = rp; memcpy(f->v, v, nv * sizeof(*v)); f->nv = nv; f->w = w; f->h = h; f->layers = layers; f->fb = fb;
		f->next = l->fbs; l->fbs = f;
	}
	pthread_mutex_unlock(&l->lock);
	return fb;
}

#define K(x) do { if (nk < 128) key[nk++] = (uint32_t)(x); else return 0; } while (0)

/* returns 1 if the rendering was begun as a render pass */
static void settle(xp_device *d, VkCommandBuffer cb);
static int begin_as_rp(xp_device *d, VkCommandBuffer cb, const VkRenderingInfo *ri)
{
	uint32_t nc = ri->colorAttachmentCount;
	if (nc > 8) return 0;
	VkAttachmentDescription2 ad[LR_MAXATT]; VkImageView views[LR_MAXATT]; VkClearValue cv[LR_MAXATT]; uint32_t na = 0;
	VkAttachmentReference2 cref[8], rref[8], iref[8], dref, dsrref;
	VkAttachmentDescriptionStencilLayout adsl; VkAttachmentReferenceStencilLayout drsl;
	uint32_t key[128], nk = 0; int any_resolve = 0;
	K(nc); K(ri->viewMask);
	for (uint32_t i = 0; i < nc; i++) {
		const VkRenderingAttachmentInfo *c = &ri->pColorAttachments[i];
		cref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED, 0 };
		rref[i] = cref[i];
		if (!c->imageView) { K(0); continue; }
		xp_view *v = xp_map_get(&g_views, (uint64_t)c->imageView);
		if (!v || c->pNext) return 0;
		ad[na] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, v->fmt, v->samples, c->loadOp, c->storeOp,
			VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, c->imageLayout, c->imageLayout };
		views[na] = c->imageView; cv[na] = c->clearValue;
		cref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na, c->imageLayout, VK_IMAGE_ASPECT_COLOR_BIT };
		K(1); K(v->fmt); K(v->samples); K(c->loadOp); K(c->storeOp); K(c->imageLayout);
		na++;
		if (c->resolveMode != VK_RESOLVE_MODE_NONE && c->resolveImageView) {
			xp_view *rv = xp_map_get(&g_views, (uint64_t)c->resolveImageView);
			if (!rv) return 0;
			ad[na] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, rv->fmt, VK_SAMPLE_COUNT_1_BIT,
				VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
				c->resolveImageLayout, c->resolveImageLayout };
			views[na] = c->resolveImageView; memset(&cv[na], 0, sizeof(cv[na]));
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
		views[na] = x->imageView;
		cv[na].depthStencil.depth = da ? da->clearValue.depthStencil.depth : 0;
		cv[na].depthStencil.stencil = sa ? sa->clearValue.depthStencil.stencil : 0;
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
			views[na] = rv; memset(&cv[na], 0, sizeof(cv[na]));
			K(4); K(r->fmt); K(rl); K(dm); K(sm);
			na++;
		}
	}
	VkSubpassDescription2 sd = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, dsr.pDepthStencilResolveAttachment ? &dsr : NULL, 0,
		VK_PIPELINE_BIND_POINT_GRAPHICS, ri->viewMask, nc, iref, nc, cref, any_resolve ? rref : NULL, have_ds ? &dref : NULL, 0, NULL };
	const VkPipelineStageFlags fb_stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
		VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkAccessFlags fb_access = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	VkSubpassDependency2 dep = { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, 0, fb_stages, fb_stages, fb_access, fb_access,
		VK_DEPENDENCY_BY_REGION_BIT | (ri->viewMask & (ri->viewMask - 1) ? VK_DEPENDENCY_VIEW_LOCAL_BIT : 0), 0 };
	VkRenderPassCreateInfo2 rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, na, ad, 1, &sd, 1, &dep, 0, NULL };
	VkRenderPass rp = get_rp(d, key, nk, &rpci);
	if (!rp) return 0;
	uint32_t w = ri->renderArea.offset.x + ri->renderArea.extent.width, h = ri->renderArea.offset.y + ri->renderArea.extent.height;
	VkFramebuffer fb = get_fb(d, rp, views, na, w, h, ri->viewMask ? 1 : ri->layerCount);
	if (!fb) return 0;
	VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, ri->renderArea, na, cv };
	d->CmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
	settle(d, cb);
	return 1;
}

/* ---- feedback: a subpass that reads an attachment it also writes ----
 * The driver leaves the end of a tile's load or clear in the colour cache, and the shader reads the attachment past
 * that cache: the last lines of each tile show what was there before (bench3d loads, 2026-12-24: every run wrong, up to
 * 86400 pixels, when the attachment is loaded and the subpass has a self-dependency; also when it is cleared). It gets
 * this right for attachments that are only read, and an app has no reason to ask for more: nothing in the pass has
 * written the attachment. So the wrapper puts the barrier behind the load. (Not with secondary command buffers, where
 * the primary may not hold one.) */
static void settle(xp_device *d, VkCommandBuffer cb)
{
	VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
	d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &b, 0, NULL, 0, NULL);
}

static void feedback(xp_device *d, VkRenderPass rp, uint64_t bits)
{
	if (!bits) return;
	xp_map_put(&g_fbrp, (uint64_t)rp, (void *)(uintptr_t)bits);
	atomic_fetch_or(&d->feedback, bits & 1 ? 1 : 0); atomic_fetch_or(&d->feedback, bits >> 1 ? 3 : 0);
}

/* sets bit i of m when subpass i of ci reads an attachment it writes and no earlier subpass used it */
#define FEEDBACK_BITS(m, ci) do { \
	for (uint32_t i = 0; i < (ci)->subpassCount && i < 64; i++) for (uint32_t k = 0; k < (ci)->pSubpasses[i].inputAttachmentCount; k++) { \
		uint32_t a = (ci)->pSubpasses[i].pInputAttachments[k].attachment; int hit = 0, before = 0; \
		if (a == VK_ATTACHMENT_UNUSED) continue; \
		for (uint32_t j = 0; j <= i; j++) { \
			int w = (ci)->pSubpasses[j].pDepthStencilAttachment && (ci)->pSubpasses[j].pDepthStencilAttachment->attachment == a; \
			for (uint32_t n = 0; n < (ci)->pSubpasses[j].colorAttachmentCount; n++) w |= (ci)->pSubpasses[j].pColorAttachments[n].attachment == a; \
			if (j == i) hit = w; else before |= w; \
		} \
		if (hit && !before) m |= 1ull << i; \
	} \
} while (0)

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateRenderPass(VkDevice dev, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
	xp_device *d = xp_dev_of(dev); uint64_t m = 0;
	VkResult r = d->CreateRenderPass(dev, ci, a, out);
	if (r == VK_SUCCESS) { FEEDBACK_BITS(m, ci); feedback(d, *out, m); }
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateRenderPass2(VkDevice dev, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
	xp_device *d = xp_dev_of(dev); uint64_t m = 0;
	VkResult r = d->CreateRenderPass2(dev, ci, a, out);
	if (r == VK_SUCCESS) { FEEDBACK_BITS(m, ci); feedback(d, *out, m); }
	return r;
}

static VKAPI_ATTR void VKAPI_CALL xp_DestroyRenderPass(VkDevice dev, VkRenderPass rp, const VkAllocationCallbacks *a)
{
	xp_device *d = xp_dev_of(dev);
	if (rp && atomic_load_explicit(&d->feedback, memory_order_relaxed)) xp_map_del(&g_fbrp, (uint64_t)rp);
	d->DestroyRenderPass(dev, rp, a);
}

static void begun(xp_device *d, VkCommandBuffer cb, VkRenderPass rp, VkSubpassContents s)
{
	int f = atomic_load_explicit(&d->feedback, memory_order_relaxed);
	if (__builtin_expect(!f, 1)) return;
	uint64_t m = (uint64_t)(uintptr_t)xp_map_get(&g_fbrp, (uint64_t)rp);
	if ((m & 1) && s == VK_SUBPASS_CONTENTS_INLINE) settle(d, cb);
	if (f & 2) { if (m >> 1) xp_map_put(&g_fbcb, (uint64_t)(uintptr_t)cb, (void *)(uintptr_t)(m >> 1)); else xp_map_del(&g_fbcb, (uint64_t)(uintptr_t)cb); }
}

static void next(xp_device *d, VkCommandBuffer cb, VkSubpassContents s)
{
	if (__builtin_expect(!(atomic_load_explicit(&d->feedback, memory_order_relaxed) & 2), 1)) return;
	uint64_t m = (uint64_t)(uintptr_t)xp_map_get(&g_fbcb, (uint64_t)(uintptr_t)cb);
	if (!m) return;
	if ((m & 1) && s == VK_SUBPASS_CONTENTS_INLINE) settle(d, cb);
	if (m >> 1) xp_map_put(&g_fbcb, (uint64_t)(uintptr_t)cb, (void *)(uintptr_t)(m >> 1)); else xp_map_del(&g_fbcb, (uint64_t)(uintptr_t)cb);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, VkSubpassContents s)
{ xp_device *d = xp_dev_of_cmd(cb); d->CmdBeginRenderPass(cb, i, s); begun(d, cb, i->renderPass, s); }
static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, const VkSubpassBeginInfo *s)
{ xp_device *d = xp_dev_of_cmd(cb); d->CmdBeginRenderPass2(cb, i, s); begun(d, cb, i->renderPass, s->contents); }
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

/* Converted only once the app has a dynamic-rendering pipeline that reads input attachments: the input-attachment
 * references of the render pass cost the A660 30% GPU time on their own (measured: 2000 draws 3.45 -> 4.42 ms with
 * no reads), and many apps render in GENERAL layout without ever reading locally. */
static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (d->local_read && atomic_load_explicit(&d->lr_reads, memory_order_relaxed)) {
		if (!ri->pNext && !(ri->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT | VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT)) &&
		    uses_local_read(ri) && begin_as_rp(d, cb, ri)) {
			xp_map_put(&g_lrcb, (uint64_t)(uintptr_t)cb, (void *)1);
			return;
		}
		xp_map_del(&g_lrcb, (uint64_t)(uintptr_t)cb);	/* a reset command buffer may have left the mark */
	}
	d->CmdBeginRendering(cb, ri);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdEndRendering(VkCommandBuffer cb)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (d->local_read && xp_map_del(&g_lrcb, (uint64_t)(uintptr_t)cb)) { d->CmdEndRenderPass(cb); return; }
	d->CmdEndRendering(cb);
}

/* inside a converted rendering the attachment mapping is the default one; remaps are not emulated */
static VKAPI_ATTR void VKAPI_CALL xp_CmdSetRenderingAttachmentLocations(VkCommandBuffer cb, const VkRenderingAttachmentLocationInfo *li)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (d->local_read && xp_map_get(&g_lrcb, (uint64_t)(uintptr_t)cb)) return;
	d->CmdSetRenderingAttachmentLocations(cb, li);
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdSetRenderingInputAttachmentIndices(VkCommandBuffer cb, const VkRenderingInputAttachmentIndexInfo *ii)
{
	xp_device *d = xp_dev_of_cmd(cb);
	if (d->local_read && xp_map_get(&g_lrcb, (uint64_t)(uintptr_t)cb)) return;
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
		F("vkCmdNextSubpass", xp_CmdNextSubpass) F("vkCmdNextSubpass2", xp_CmdNextSubpass2) F("vkCmdNextSubpass2KHR", xp_CmdNextSubpass2)
		F("vkCmdBeginRendering", xp_CmdBeginRendering) F("vkCmdBeginRenderingKHR", xp_CmdBeginRendering)
		F("vkCmdEndRendering", xp_CmdEndRendering) F("vkCmdEndRenderingKHR", xp_CmdEndRendering)
		F("vkCmdSetRenderingAttachmentLocations", xp_CmdSetRenderingAttachmentLocations)
		F("vkCmdSetRenderingAttachmentLocationsKHR", xp_CmdSetRenderingAttachmentLocations)
		F("vkCmdSetRenderingInputAttachmentIndices", xp_CmdSetRenderingInputAttachmentIndices)
		F("vkCmdSetRenderingInputAttachmentIndicesKHR", xp_CmdSetRenderingInputAttachmentIndices)
#undef F
	};
	for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) if (!strcmp(n, tab[i].n)) return tab[i].f;
	return NULL;
}
