// SPDX-License-Identifier: Apache-2.0
// xpvk: images that the driver would lay out row by row although nothing asks for it. Linear images have no compression, take about twice the time to draw to
// (lr.c, plain_image) and are read with a worse cache hit rate.
// VK_IMAGE_CREATE_ALIAS_BIT (Vulkan 1.1; engines that let short-lived images share memory set it): 863.1 makes every colour image and every texture with it
// linear, block-compressed ones and 4x too, and does not compress D16. The flag promises two things: images created with the same parameters read each other's
// contents, which the driver's layouts do without it (they depend on the parameters alone), and a plane of a multi-planar image can share memory with an
// image of that plane's format. So it goes unless the format can be such a plane. Off: debug.vendor.xpvk.alias=0
// vkGetDeviceImageMemoryRequirements answers for the image that will be made.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

int xp_tile_on;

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

const VkImageCreateInfo *xp_tile_image(const VkImageCreateInfo *ci, xp_tile_own *o)
{
	if (xp_tile_on & 1 && ci->flags & VK_IMAGE_CREATE_ALIAS_BIT && !plane(ci->format) && ours(ci)) { o->ci = *ci; o->ci.flags &= ~VK_IMAGE_CREATE_ALIAS_BIT; ci = &o->ci; }
	return ci;
}

static VKAPI_ATTR void VKAPI_CALL xp_GetDeviceImageMemoryRequirements(VkDevice dev, const VkDeviceImageMemoryRequirements *i, VkMemoryRequirements2 *r)
{
	xp_tile_own o; VkDeviceImageMemoryRequirements n = *i; n.pCreateInfo = xp_tile_image(i->pCreateInfo, &o);
	xp_dev_of(dev)->GetDeviceImageMemoryRequirements(dev, &n, r);
}

PFN_vkVoidFunction xp_tile_proc(const char *n)
{
	return !strcmp(n, "vkGetDeviceImageMemoryRequirements") || !strcmp(n, "vkGetDeviceImageMemoryRequirementsKHR") ? (PFN_vkVoidFunction)xp_GetDeviceImageMemoryRequirements : NULL;
}
