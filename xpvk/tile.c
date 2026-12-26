// SPDX-License-Identifier: Apache-2.0
// xpvk: images that the driver would lay out row by row although nothing asks for it. Linear images have no compression, take about twice the time to draw to
// (lr.c, plain_image) and are read with a worse cache hit rate.
// VK_IMAGE_CREATE_ALIAS_BIT (Vulkan 1.1; engines that let short-lived images share memory set it): 863.1 makes every colour image and every texture with it
// linear, block-compressed ones and 4x too, and does not compress D16. The flag promises two things: images created with the same parameters read each other's
// contents, which the driver's layouts do without it (they depend on the parameters alone), and a plane of a multi-planar image can share memory with an
// image of that plane's format. So it goes unless the format can be such a plane. Off: debug.vendor.xpvk.alias=0
// VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT without a list of the formats (VK_KHR_image_format_list, core in 1.2): linear as well, and depth is not compressed.
// debug.vendor.xpvk.fmtlist, 0: off.
// 1: where the format leaves only few others that a view can have, the list of all of them says the same as none, and the driver takes the fast layout: depth
// (only its own format, so the flag itself goes), block-compressed formats (with and without the sRGB curve, or signed and not), four 32-bit channels.
// 2, the default: for all other formats, apps for Vulkan 1.0 and 1.1 that did not turn the extension on have no way to give a list, and nearly all want the flag
// for one thing: views of the same image with and without the sRGB curve. They get the list of these two. Left alone: storage images, where apps use views of
// another kind (R32_UINT for atomics), and the menus Android draws. Should an app make a view of yet another format, the picture would be wrong: that is logged,
// no such list is made from then on, and a mark in the app's code_cache (xpvk_formats) keeps it off at the next starts.
// vkGetDeviceImageMemoryRequirements answers for the image that will be made.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int xp_tile_on;
static xp_map g_listed; static atomic_int g_nlisted;	/* images with our list -> their format */

/* nothing in the chain that ties the layout to somebody else: other processes, the camera, the screen, the CPU */
static int ours(const VkImageCreateInfo *ci)
{
	if (ci->tiling != VK_IMAGE_TILING_OPTIMAL || ci->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_PROTECTED_BIT | VK_IMAGE_CREATE_DISJOINT_BIT)) return 0;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
		if (s->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO && s->sType != VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO && s->sType != VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT) return 0;
	return 1;
}

/* a single-plane format that a plane of a multi-planar format is compatible with, or one of those */
static int plane(VkFormat f)
{
	return f == VK_FORMAT_R8_UNORM || f == VK_FORMAT_R8G8_UNORM || f == VK_FORMAT_R16_UNORM || f == VK_FORMAT_R16G16_UNORM || f >= VK_FORMAT_G8B8G8R8_422_UNORM;
}

/* the format with the sRGB curve for one without, and the other way round; 0: none */
static VkFormat twin(VkFormat f)
{
	switch (f) {
	case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8_SRGB; case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
	case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_SRGB; case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
	case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB; case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
	case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB; case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
	case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32; case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
	default: break;
	}
	return VK_FORMAT_UNDEFINED;
}

/* every format a view of an image of format f can have, if they are few; 0: they are not */
static uint32_t all_views(VkFormat f, VkFormat *l)
{
	if (f >= VK_FORMAT_R32G32B32A32_UINT && f <= VK_FORMAT_R32G32B32A32_SFLOAT) { l[0] = VK_FORMAT_R32G32B32A32_UINT; l[1] = VK_FORMAT_R32G32B32A32_SINT; l[2] = VK_FORMAT_R32G32B32A32_SFLOAT; return 3; }
	if (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {	/* two of each kind, one after the other */
		l[0] = f - (f - VK_FORMAT_BC1_RGB_UNORM_BLOCK) % 2; l[1] = l[0] + 1; if (f < VK_FORMAT_ASTC_4x4_UNORM_BLOCK) return 2;
		l[2] = VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK + (f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2; return 3;
	}
	if (f >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && f <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK) { l[0] = f; l[1] = VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * (f - VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK); l[2] = l[1] + 1; return 3; }
	return 0;
}

static void listed_init(void) { xp_map_init(&g_listed); }

static int mark(int write)
{
	char app[128] = "", p[256]; FILE *f = fopen("/proc/self/cmdline", "r"); if (f) { if (!fgets(app, sizeof app, f)) app[0] = 0; fclose(f); }
	app[strcspn(app, ":")] = 0; if (!app[0] || strchr(app, '/') || !strchr(app, '.')) return 0;
	snprintf(p, sizeof p, "/data/user/%u/%s/code_cache/xpvk_formats", (unsigned)getuid() / 100000, app);
	if (!write) return !access(p, F_OK);
	if ((f = fopen(p, "w"))) fclose(f);
	return !!f;
}

void xp_tile_device_init(xp_device *d, const VkDeviceCreateInfo *ci)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT; if (!(xp_tile_on & 4) || d->inst->hwui || d->inst->api >= VK_API_VERSION_1_2) return;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) if (!strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) return;
	if (mark(0)) { ALOGI("this app reads images in other formats: they stay as it makes them"); xp_tile_on &= ~4; return; }
	pthread_once(&once, listed_init); d->nolist = 1;
}

const VkImageCreateInfo *xp_tile_image(const xp_device *d, const VkImageCreateInfo *ci, xp_tile_own *o)
{
	o->listed = 0;
	if (__builtin_expect(xp_tile_on & 2 && ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT && !(ci->flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) && ours(ci), 0)) {
		const VkBaseInStructure *s = ci->pNext; while (s && s->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) s = s->pNext;
		uint32_t n = 0;
		if (ci->format >= VK_FORMAT_D16_UNORM && ci->format <= VK_FORMAT_D32_SFLOAT_S8_UINT) { o->ci = *ci; o->ci.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; ci = &o->ci; }
		else if (!s && !(n = all_views(ci->format, o->f)) && d->nolist && xp_tile_on & 4 && !(ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) && ci->format < VK_FORMAT_G8B8G8R8_422_UNORM) {
			o->listed = 1; o->f[0] = ci->format; n = 1 + !!(o->f[1] = twin(ci->format));
		}
		if (n) { o->l = (VkImageFormatListCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, ci->pNext, n, o->f }; o->ci = *ci; o->ci.pNext = &o->l; ci = &o->ci; }
	}
	if (xp_tile_on & 1 && ci->flags & VK_IMAGE_CREATE_ALIAS_BIT && !plane(ci->format) && ours(ci)) { if (ci != &o->ci) o->ci = *ci; o->ci.flags &= ~VK_IMAGE_CREATE_ALIAS_BIT; ci = &o->ci; }
	return ci;
}

/* an image was made with our list, or is about to go */
void xp_tile_made(const xp_tile_own *o, VkImage i) { atomic_store(&g_nlisted, 1); xp_map_put(&g_listed, (uint64_t)i, (void *)(uintptr_t)o->f[0]); }
void xp_tile_gone(VkImage i) { if (atomic_load_explicit(&g_nlisted, memory_order_relaxed)) xp_map_del(&g_listed, (uint64_t)i); }

void xp_tile_view(const VkImageViewCreateInfo *ci)
{
	VkFormat f; if (!atomic_load_explicit(&g_nlisted, memory_order_relaxed) || !(f = (VkFormat)(uintptr_t)xp_map_get(&g_listed, (uint64_t)ci->image)) || ci->format == f || ci->format == twin(f)) return;
	ALOGE("a view of format %d of an image of format %d: images are left as the app makes them from now on%s", ci->format, f, mark(1) ? ", also after a restart" : ""); xp_tile_on &= ~4;
}

static VKAPI_ATTR void VKAPI_CALL xp_GetDeviceImageMemoryRequirements(VkDevice dev, const VkDeviceImageMemoryRequirements *i, VkMemoryRequirements2 *r)
{
	xp_tile_own o; VkDeviceImageMemoryRequirements n = *i; n.pCreateInfo = xp_tile_image(xp_dev_of(dev), i->pCreateInfo, &o);
	xp_dev_of(dev)->GetDeviceImageMemoryRequirements(dev, &n, r);
}

PFN_vkVoidFunction xp_tile_proc(const char *n)
{
	return !strcmp(n, "vkGetDeviceImageMemoryRequirements") || !strcmp(n, "vkGetDeviceImageMemoryRequirementsKHR") ? (PFN_vkVoidFunction)xp_GetDeviceImageMemoryRequirements : NULL;
}
