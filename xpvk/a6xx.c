// SPDX-License-Identifier: Apache-2.0
// xpvk: what the A660 can do but the 863.1 driver leaves out of its A6xx paths. The wrapper supplies it through the
// driver's own objects: words of a pipeline, and packets written into a command buffer's streams. All offsets belong to
// one build of the driver, so everything here is off unless its build id matches (xp_a6xx_ok).
//
// VK_EXT_conditional_rendering: the driver stores the condition and has the code for it, but its A6xx draws never send it
// (kgsl capture 2026-12-24: no CP_DRAW_PRED_* packet). The GPU's predicate compares 64 bits, Vulkan's condition has 32:
// the command processor copies it next to a zero word first, as Turnip does.
//
// Primitive order (GRAS_SC_CNTL.SINGLE_PRIM_MODE, always 0 in this driver): VK_EXT_rasterization_order_attachment_access
// read a stale attachment (every pixel wrong), and VK_EXT_fragment_shader_interlock lost an update in 1 of 10 runs. With
// the mode set both are exact. Costs nothing per draw: it is part of the pipeline's state.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

enum { DRV_STREAM = 0x174940, DRV_RESERVE = 0x1746e0, DRV_BUFFER_ADDR = 0x1def90,	/* functions */
	CB_INNER = 0x8, CB_STREAMS = 0xd58,	/* VkCommandBuffer -> its object -> packet streams */
	PIPE_SC_CNTL = 0x840, PIPE_RAST_BLOCK = 0x950, PIPE_RAST_DYN = 0xfd8, PIPE_STATIC = 0x2b8 };
enum { STREAM_PASS = 0, STREAM_OUTSIDE = 1 };	/* inside / outside a render pass */

static char *g_base;
int xp_a6xx_ok;

void xp_a6xx_init(void *driver_base)
{
	static const uint32_t note[8] = { 4, 16, 3, 0x00554e47, 0xdc75d383, 0x9e592829, 0x28b06f77, 0x6af6e005 };
	g_base = driver_base;
	xp_a6xx_ok = !memcmp(g_base + 0x288, note, sizeof(note));
	if (!xp_a6xx_ok) ALOGE("another driver build: no conditional rendering, no primitive order");
}

/* VkShaderModule: byte size + 1 at 0xf0, a copy of the code at 0xf8 */
int xp_module_code(VkShaderModule m, const uint32_t **code, size_t *nw)
{
	const char *o = (const char *)(uintptr_t)m;
	const uint32_t *c = *(const uint32_t *const *)(o + 0xf8);
	if (!c || c[0] != 0x07230203) return 0;
	*code = c; *nw = (*(const uint32_t *)(o + 0xf0) - 1) / 4;
	return 1;
}

static uint32_t *emit(VkCommandBuffer c, int stream, uint32_t n)
{
	char *cb = *(char **)((char *)c + CB_INNER);
	void **s = (void **)(cb + CB_STREAMS) + stream;
	if (!*s) *s = ((void *(*)(void *, uint32_t))(g_base + DRV_STREAM))(cb, stream);
	return *s ? ((uint32_t *(*)(void *, uint32_t))(g_base + DRV_RESERVE))(*s, n) : NULL;
}

static uint32_t odd(uint32_t v) { return ~__builtin_popcount(v) & 1; }
static uint32_t pkt7(uint32_t op, uint32_t n) { return 7u << 28 | odd(op) << 23 | op << 16 | odd(n) << 15 | n; }
enum { CP_WAIT_MEM_WRITES = 0x12, CP_WAIT_FOR_ME = 0x13, CP_DRAW_PRED_ENABLE_GLOBAL = 0x19, CP_DRAW_PRED_SET = 0x4e, CP_MEM_TO_MEM = 0x73 };

/* ---------------- primitive order ---------------- */

void xp_order_pipeline(VkPipeline p, int mode)
{
	if (!xp_a6xx_ok || !p) return;
	char *c = (char *)(uintptr_t)p;
	*(uint32_t *)(c + PIPE_SC_CNTL) |= (uint32_t)mode << 3;	/* used when rasterizer state is dynamic */
	uint32_t *b = *(uint32_t **)(c + PIPE_RAST_BLOCK);	/* else the block made with the pipeline */
	if (!(*(uint64_t *)(c + PIPE_RAST_DYN) & ~*(uint64_t *)(c + PIPE_STATIC)) && b && b[0] == 0x4080a001) b[1] |= (uint32_t)mode << 3;
}

int xp_order_of(const VkGraphicsPipelineCreateInfo *ci)
{
	if (ci->pColorBlendState && (ci->pColorBlendState->flags & VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT)) return XP_ORDER_FLUSH;
	if (ci->pDepthStencilState && (ci->pDepthStencilState->flags & (VK_PIPELINE_DEPTH_STENCIL_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_DEPTH_ACCESS_BIT_EXT |
	    VK_PIPELINE_DEPTH_STENCIL_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_STENCIL_ACCESS_BIT_EXT))) return XP_ORDER_FLUSH;
	return 0;
}

/* ---------------- conditional rendering ----------------
 * Hooked only for devices that enable the extension, together with every command that begins or ends a render pass. */
#define SLOTS 512	/* 64-bit predicates: one per command buffer (they may run at the same time on two queues) */

typedef struct { int active, inv, pass; uint64_t src, tmp; } cond;
static xp_map g_cond;	/* VkCommandBuffer -> cond */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static atomic_uint g_slot;
static void init(void) { xp_map_init(&g_cond); }

uint64_t xp_buffer_address(VkBuffer b, uint64_t off)
{
	return ((uint64_t (*)(void *, uint32_t, uint64_t))(g_base + DRV_BUFFER_ADDR))((void *)(uintptr_t)b, 0, off);
}

void xp_cond_device_init(xp_device *d)
{
	pthread_once(&g_once, init);
	d->cond = 0;
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, SLOTS * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
	if (!xp_a6xx_ok || d->CreateBuffer(d->dev, &bi, NULL, &d->cond_buf)) return;
	VkMemoryRequirements mr; d->GetBufferMemoryRequirements(d->dev, d->cond_buf, &mr);
	uint32_t t, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; void *p;
	for (t = 0; t < d->memprops.memoryTypeCount; t++) if ((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want) break;
	VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t };
	if (t == d->memprops.memoryTypeCount || d->AllocateMemory(d->dev, &ma, NULL, &d->cond_mem) || d->BindBufferMemory(d->dev, d->cond_buf, d->cond_mem, 0) ||
	    d->MapMemory(d->dev, d->cond_mem, 0, VK_WHOLE_SIZE, 0, &p)) return;
	memset(p, 0, SLOTS * 8);
	d->cond = 1;
}

void xp_cond_device_destroy(xp_device *d)
{
	if (d->cond_buf) d->DestroyBuffer(d->dev, d->cond_buf, NULL);
	if (d->cond_mem) d->FreeMemory(d->dev, d->cond_mem, NULL);
}

static cond *of(VkCommandBuffer c)
{
	cond *x = xp_map_get(&g_cond, (uint64_t)(uintptr_t)c);
	if (x) return x;
	xp_device *d = xp_dev_of_cmd(c);
	x = calloc(1, sizeof(*x));
	x->tmp = xp_buffer_address(d->cond_buf, atomic_fetch_add(&g_slot, 1) % SLOTS * 8);
	xp_map_put(&g_cond, (uint64_t)(uintptr_t)c, x);
	return x;
}

void xp_cond_forget(VkCommandBuffer c) { pthread_once(&g_once, init); free(xp_map_del(&g_cond, (uint64_t)(uintptr_t)c)); }
void xp_cond_begin(VkCommandBuffer c, int in_pass) { cond *x = of(c); x->active = 0; x->pass = in_pass; }

static void pred_on(VkCommandBuffer c, const cond *x)
{
	uint32_t *p = emit(c, x->pass ? STREAM_PASS : STREAM_OUTSIDE, 14);
	if (!p) return;
	*p++ = pkt7(CP_DRAW_PRED_ENABLE_GLOBAL, 1); *p++ = 1;
	*p++ = pkt7(CP_MEM_TO_MEM, 5); *p++ = 0; *p++ = x->tmp; *p++ = x->tmp >> 32; *p++ = x->src; *p++ = x->src >> 32;
	*p++ = pkt7(CP_WAIT_MEM_WRITES, 0); *p++ = pkt7(CP_WAIT_FOR_ME, 0);
	*p++ = pkt7(CP_DRAW_PRED_SET, 3); *p++ = 5 << 4 /* from memory */ | x->inv << 8 /* passes if zero */; *p++ = x->tmp; *p++ = x->tmp >> 32;
}
static void pred_off(VkCommandBuffer c, const cond *x)
{
	uint32_t *p = emit(c, x->pass ? STREAM_PASS : STREAM_OUTSIDE, 2);
	if (p) { p[0] = pkt7(CP_DRAW_PRED_ENABLE_GLOBAL, 1); p[1] = 0; }
}

static VKAPI_ATTR void VKAPI_CALL xp_CmdBeginConditionalRenderingEXT(VkCommandBuffer c, const VkConditionalRenderingBeginInfoEXT *i)
{
	if (!xp_dev_of_cmd(c)->cond) return;
	cond *x = of(c);
	x->src = xp_buffer_address(i->buffer, i->offset); x->inv = !!(i->flags & VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT);
	x->active = 1;
	pred_on(c, x);
}
static VKAPI_ATTR void VKAPI_CALL xp_CmdEndConditionalRenderingEXT(VkCommandBuffer c)
{
	if (!xp_dev_of_cmd(c)->cond) return;
	cond *x = of(c);
	if (x->active) pred_off(c, x);
	x->active = 0;
}

void xp_cond_pause(VkCommandBuffer c, int pause)
{
	cond *x = xp_dev_of_cmd(c)->cond ? of(c) : NULL;
	if (x && x->active) { if (pause) pred_off(c, x); else pred_on(c, x); }
}

/* A condition begun outside a pass covers its draws, which are another stream; the driver's own work at the pass's
 * beginning and end (loads, resolves) must not depend on it. */
static void enter(VkCommandBuffer c, cond *x) { x->pass = 1; if (x->active) pred_on(c, x); }
static void leave(VkCommandBuffer c, cond *x) { if (x->active) pred_off(c, x); }
#define PASS_BEGIN(name, args, call) static VKAPI_ATTR void VKAPI_CALL xp_c_##name args { xp_device *d = xp_dev_of_cmd(c); cond *x = of(c); leave(c, x); d->c##name call; enter(c, x); }
#define PASS_END(name, args, call) static VKAPI_ATTR void VKAPI_CALL xp_c_##name args { xp_device *d = xp_dev_of_cmd(c); cond *x = of(c); leave(c, x); d->c##name call; x->pass = 0; if (x->active) pred_on(c, x); }
PASS_BEGIN(CmdBeginRendering, (VkCommandBuffer c, const VkRenderingInfo *i), (c, i))
PASS_BEGIN(CmdBeginRenderPass, (VkCommandBuffer c, const VkRenderPassBeginInfo *i, VkSubpassContents s), (c, i, s))
PASS_BEGIN(CmdBeginRenderPass2, (VkCommandBuffer c, const VkRenderPassBeginInfo *i, const VkSubpassBeginInfo *s), (c, i, s))
PASS_BEGIN(CmdNextSubpass, (VkCommandBuffer c, VkSubpassContents s), (c, s))
PASS_BEGIN(CmdNextSubpass2, (VkCommandBuffer c, const VkSubpassBeginInfo *s, const VkSubpassEndInfo *e), (c, s, e))
PASS_END(CmdEndRendering, (VkCommandBuffer c), (c))
PASS_END(CmdEndRenderPass, (VkCommandBuffer c), (c))
PASS_END(CmdEndRenderPass2, (VkCommandBuffer c, const VkSubpassEndInfo *e), (c, e))

static const struct { const char *n; size_t next; PFN_vkVoidFunction f; } g_pass[] = {
#define P(name) { "vk" #name, offsetof(xp_device, c##name), (PFN_vkVoidFunction)xp_c_##name },
	P(CmdBeginRendering) P(CmdBeginRenderPass) P(CmdBeginRenderPass2) P(CmdNextSubpass) P(CmdNextSubpass2) P(CmdEndRendering) P(CmdEndRenderPass) P(CmdEndRenderPass2)
#undef P
};

/* next: what the device would use for name without this file (the driver's or another hook's) */
PFN_vkVoidFunction xp_cond_proc(xp_device *d, const char *name, PFN_vkVoidFunction next)
{
	if (!d->cond) return NULL;
	if (!strcmp(name, "vkCmdBeginConditionalRenderingEXT")) return (PFN_vkVoidFunction)xp_CmdBeginConditionalRenderingEXT;
	if (!strcmp(name, "vkCmdEndConditionalRenderingEXT")) return (PFN_vkVoidFunction)xp_CmdEndConditionalRenderingEXT;
	for (size_t i = 0; i < sizeof(g_pass) / sizeof(g_pass[0]); i++) {
		size_t l = strlen(g_pass[i].n);
		if (strncmp(name, g_pass[i].n, l) || (name[l] && strcmp(name + l, "KHR"))) continue;
		*(PFN_vkVoidFunction *)((char *)d + g_pass[i].next) = next;
		return g_pass[i].f;
	}
	return NULL;
}

/* vkGetInstanceProcAddr: these two have no device yet; they do nothing on a device without the extension */
PFN_vkVoidFunction xp_cond_instance_proc(const char *name)
{
	if (!xp_a6xx_ok) return NULL;
	if (!strcmp(name, "vkCmdBeginConditionalRenderingEXT")) return (PFN_vkVoidFunction)xp_CmdBeginConditionalRenderingEXT;
	if (!strcmp(name, "vkCmdEndConditionalRenderingEXT")) return (PFN_vkVoidFunction)xp_CmdEndConditionalRenderingEXT;
	return NULL;
}
