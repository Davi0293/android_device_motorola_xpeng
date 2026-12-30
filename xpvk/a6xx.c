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
	STREAM_PIECE = 0x1a0, PIECE_USED = 0x14,	/* -> the memory being filled: its CPU address first; words in use, the sum of two numbers */
	CB_DRAWS = 0x55c, PASS_PARTS = 0x88, PASS_PART = 0x4c4, PART_SIZE = 0x108,	/* draws so far, twice; the pass's subpasses, the one being recorded */
	CB_SETS = 0x498, CB_VT_BIND = 0x1b0, DRV_BIND_SETS = 0x2891d0,	/* -> the bound sets, graphics then compute; the function that binds them */
	CB_PASS = 0x590, PASS_FLAGS = 0x9c, PASS_DIRECT = 8,	/* -> the pass being recorded: drawn without tiles */
	PIPE_SHADERS = 0x858, SHADERS_NIN = 0x9a4,	/* -> what its shaders use: number of input attachment bindings */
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

/* where the command buffer keeps the handles of its bound sets (bp: 0 graphics, 1 compute) */
VkDescriptorSet *xp_a6xx_bound_sets(VkCommandBuffer c, int bp)
{
	char *cb = *(char **)((char *)c + CB_INNER);
	return *(char **)(*(char **)cb + CB_VT_BIND) == g_base + DRV_BIND_SETS ? ((VkDescriptorSet **)(cb + CB_SETS))[bp] : NULL;
}

int xp_a6xx_reads_pass(VkPipeline p) { const char *x = p && xp_a6xx_ok ? *(char **)((char *)(uintptr_t)p + PIPE_SHADERS) : NULL; return x && *(const uint32_t *)(x + SHADERS_NIN); }

static uint32_t odd(uint32_t v) { return ~__builtin_popcount(v) & 1; }
static uint32_t pkt7(uint32_t op, uint32_t n) { return 7u << 28 | odd(op) << 23 | op << 16 | odd(n) << 15 | n; }
enum { CP_NOP = 0x10, CP_WAIT_MEM_WRITES = 0x12, CP_WAIT_FOR_ME = 0x13, CP_DRAW_PRED_ENABLE_GLOBAL = 0x19, CP_SKIP_IB2_ENABLE_LOCAL = 0x23, CP_DRAW_INDX_OFFSET = 0x38, CP_SET_DRAW_STATE = 0x43, CP_DRAW_PRED_SET = 0x4e, CP_MEM_TO_MEM = 0x73 };

/* ---------------- a list of draws (VK_EXT_multi_draw) ----------------
 * For each draw of a list the driver puts the first vertex into a block of state of its own (group 21: two registers, in memory the command
 * processor has to fetch) and goes through all of its checks again (0.6 to 0.8 ms for 8000 draws). Nothing else changes from draw to draw, so
 * after the first ones, which show what the driver sends, the registers and the draws are written into the pass's packets directly. */

enum { VFD_INDEX_OFFSET = 0xa00e, DRAW_PARAMS = 21 };
static uint32_t pkt4(uint32_t reg, uint32_t n) { return 4u << 28 | odd(reg) << 27 | reg << 8 | odd(n) << 7 | n; }

/* the end of the packets of the pass; *before: how many words before it are in the same piece of memory */
static uint32_t *tail(const char *cb, uint32_t *before)
{
	const char *s = *(char *const *)(cb + CB_STREAMS), *m = s ? *(char *const *)(s + STREAM_PIECE) : NULL;
	*before = m ? ((const uint32_t *)(m + PIECE_USED))[0] + ((const uint32_t *)(m + PIECE_USED))[1] : 0;
	return m ? *(uint32_t *const *)m + *before : NULL;
}

/* what the driver adds up for a subpass (it chooses by that how to draw the pass): once for each draw, and for each vertex */
static const uint8_t g_perdraw[] = { 20, 28, 36, 48, 52, 56, 60 }, g_pervertex[] = { 16, 32, 64, 68 };
#define NDRAW (sizeof g_perdraw)
#define NSUMS (NDRAW + sizeof g_pervertex)
static uint32_t *sum_at(char *part, size_t i) { return (uint32_t *)(part + (i < NDRAW ? g_perdraw[i] : g_pervertex[i - NDRAW])); }

#define AT(k) ((const VkMultiDrawIndexedInfoEXT *)(list + (size_t)(k) * stride))	/* VkMultiDrawInfoEXT starts with the same two numbers */
#define BASE(k) (!indexed ? AT(k)->firstIndex : off ? (uint32_t)*off : (uint32_t)AT(k)->vertexOffset)
/* sends the first draws of the list and returns how many */
uint32_t xp_a6xx_list(xp_device *d, VkCommandBuffer c, uint32_t n, const char *list, uint32_t stride, uint32_t inst, uint32_t first, int indexed, const int32_t *off)
{
	enum { BLOCK = 48, SEEN = 8 };
	char *cb = *(char **)((char *)c + CB_INNER), *pass = *(char **)(cb + CB_PASS);
	const uint32_t w = indexed ? 8 : 4, draw = pkt7(CP_DRAW_INDX_OFFSET, w - 1), state = pkt7(CP_SET_DRAW_STATE, 3);
	uint32_t k, pk[8], sum[NSUMS], own = 0, before; int fixed = 0, moves = 0;
	if (!pass || !inst) return 0;
	char *part = *(char **)(pass + PASS_PARTS) + (size_t)PART_SIZE * *(uint32_t *)(pass + PASS_PART);
	/* through the driver, until one draw was only its packet, or that and the two registers for another first vertex */
	for (k = 0; k < n && k < SEEN && !moves && !(fixed && BASE(k) == own); k++) {
		uint32_t *a = tail(cb, &before), *b; const uint32_t was = own; own = BASE(k);
		for (size_t i = 0; i < NSUMS; i++) sum[i] = *sum_at(part, i);
		if (indexed) d->CmdDrawIndexed(c, AT(k)->indexCount, inst, AT(k)->firstIndex, (int32_t)own, first); else d->CmdDraw(c, AT(k)->indexCount, inst, own, first);
		b = tail(cb, &before);
		fixed = 0;
		if (!k || !a || !b || !AT(k)->indexCount || before < w + 4) continue;
		const uint32_t *q = b - w;
		if (q[0] != draw || q[2] != inst || q[3] != AT(k)->indexCount || (indexed && q[4] != AT(k)->firstIndex) || (q[1] & 0x3f) >= 0x1f || q[1] >> 16) continue;	/* patches, geometry shaders */
		if (q == a && own == was) fixed = 1;
		else if (q == a + 4 && a[0] == state && (a[1] & 0x1f00ffff) == (DRAW_PARAMS << 24 | 4)) fixed = moves = 1;
		if (!fixed) continue;
		memcpy(pk, q, w * 4);
		for (size_t i = 0; i < NSUMS; i++) sum[i] = *sum_at(part, i) - sum[i];
	}
	if (!fixed) return k;
	uint32_t set = own, sent = 0, ours = 0; const uint64_t v1 = (uint64_t)pk[3] * inst; uint64_t v = 0;
	while (k < n) {
		uint32_t e = k, words = 0, at = set, o = ours, *p;
		for (; e < n && e - k < BLOCK; e++, words += w) if (BASE(e) != at) { if (!moves) break; words += o ? 2 : 7; o = 1; at = BASE(e); }
		if (o && e == n) words += 3;
		if (e == k || !(p = emit(c, STREAM_PASS, words))) break;
		uint32_t *const end = p + words;
		for (; k < e; k++) {
			const uint32_t b = BASE(k), m = AT(k)->indexCount;
			if (b != set) {
				if (ours) *p++ = pkt4(VFD_INDEX_OFFSET, 1); else {	/* the driver's block goes: it would be read as late as the next draw that is seen */
					*p++ = state; *p++ = DRAW_PARAMS << 24 | 2u << 16; *p++ = 0; *p++ = 0; *p++ = pkt4(VFD_INDEX_OFFSET, 2);
				}
				*p++ = set = b; if (!ours) *p++ = first;
				ours = 1;
			}
			if (!m) continue;
			memcpy(p, pk, w * 4); p[3] = m; if (indexed) p[4] = AT(k)->firstIndex;
			p += w; v += m; sent++;
		}
		if (o && k == n) { *p++ = pkt4(VFD_INDEX_OFFSET, 2); *p++ = own; *p++ = first; }	/* what the driver believes to be set */
		if (p < end) *p = pkt7(CP_NOP, (uint32_t)(end - p) - 1);
	}
	for (int i = 0; i < 2; i++) ((uint32_t *)(cb + CB_DRAWS))[i] += sent;
	for (size_t i = 0; i < NSUMS; i++) *sum_at(part, i) += i < NDRAW ? sum[i] * sent : (uint32_t)(sum[i] / v1 * (v * inst));
	return k;
}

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
 * Hooked only for devices that enable the extension, together with every command that begins or ends a render pass.
 * What a pass holds is run once per tile, and copying a condition stops the command processor each time: 1000 conditions
 * took 8 ms. A condition cannot change inside a pass, so the copies go in front of it, each to a predicate of its own
 * (chunks of them belong to a command buffer until it is recorded again), and the pass only selects them. Commands
 * added during a pass run after it: room for as many copies as a pass has needed so far is left before it, and
 * conditions that find none are copied in place. */
#define SLOTS 512	/* 64-bit predicates copied in place: one per command buffer (they may run at the same time on two queues) */
enum { CHUNK = 64, CHUNKS = 1024, CELL = 6, SLOT_BYTES = (SLOTS + CHUNK * CHUNKS) * 8 };	/* and the chunks */

typedef struct { xp_device *d; int active, inv, pass; uint64_t src, tmp, last, own; uint32_t used; int nc, cc; uint16_t *c; uint32_t *room[CHUNKS / CHUNK], *wait; int rooms, copies; } cond;
static pthread_mutex_t g_chunk_lock = PTHREAD_MUTEX_INITIALIZER;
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
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, SLOT_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
	if (!xp_a6xx_ok || d->CreateBuffer(d->dev, &bi, NULL, &d->cond_buf)) return;
	VkMemoryRequirements mr; d->GetBufferMemoryRequirements(d->dev, d->cond_buf, &mr);
	uint32_t t, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; void *p;
	for (t = 0; t < d->memprops.memoryTypeCount; t++) if ((mr.memoryTypeBits >> t & 1) && (d->memprops.memoryTypes[t].propertyFlags & want) == want) break;
	VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t };
	if (t == d->memprops.memoryTypeCount || d->AllocateMemory(d->dev, &ma, NULL, &d->cond_mem) || d->BindBufferMemory(d->dev, d->cond_buf, d->cond_mem, 0) ||
	    d->MapMemory(d->dev, d->cond_mem, 0, VK_WHOLE_SIZE, 0, &p)) return;
	memset(p, 0, SLOT_BYTES); d->cond_map = calloc(CHUNKS / 64, 8);
	VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, 1 };
	if (d->CreateQueryPool(d->dev, &qi, NULL, &d->cond_q)) d->cond_q = VK_NULL_HANDLE;	/* never read */
	d->cond = 1;
}

void xp_cond_device_destroy(xp_device *d)
{
	if (d->cond_buf) d->DestroyBuffer(d->dev, d->cond_buf, NULL);
	if (d->cond_mem) d->FreeMemory(d->dev, d->cond_mem, NULL);
	if (d->cond_q) d->DestroyQueryPool(d->dev, d->cond_q, NULL);
	free(d->cond_map);
}

static cond *of(VkCommandBuffer c)
{
	cond *x = xp_map_get(&g_cond, (uint64_t)(uintptr_t)c);
	if (x) return x;
	xp_device *d = xp_dev_of_cmd(c);
	x = calloc(1, sizeof(*x)); x->d = d;
	x->tmp = xp_buffer_address(d->cond_buf, atomic_fetch_add(&g_slot, 1) % SLOTS * 8);
	xp_map_put(&g_cond, (uint64_t)(uintptr_t)c, x);
	return x;
}

/* the next predicate of the command buffer, 0 when there are none left */
static uint64_t own_slot(xp_device *d, cond *x)
{
	if (x->used % CHUNK == 0) {
		int i = -1;
		if (x->nc == x->cc) { uint16_t *n = realloc(x->c, (x->cc + 16) * sizeof(*n)); if (!n) return 0; x->c = n; x->cc += 16; }
		pthread_mutex_lock(&g_chunk_lock);
		for (int w = 0; w < CHUNKS / 64 && d->cond_map; w++) if (~d->cond_map[w]) { int b = __builtin_ctzll(~d->cond_map[w]); d->cond_map[w] |= 1ull << b; i = w * 64 + b; break; }
		pthread_mutex_unlock(&g_chunk_lock);
		if (i < 0) return 0;
		x->c[x->nc++] = (uint16_t)i;
	}
	return xp_buffer_address(d->cond_buf, (SLOTS + x->c[x->nc - 1] * CHUNK + x->used++ % CHUNK) * 8ull);
}
static void drop_slots(cond *x)
{
	xp_device *d = x->d;
	pthread_mutex_lock(&g_chunk_lock);
	for (int i = 0; i < x->nc && d->cond_map; i++) d->cond_map[x->c[i] / 64] &= ~(1ull << x->c[i] % 64);
	pthread_mutex_unlock(&g_chunk_lock);
	x->nc = 0; x->used = 0;
}
void xp_cond_forget(VkCommandBuffer c)
{
	pthread_once(&g_once, init);
	cond *x = xp_map_del(&g_cond, (uint64_t)(uintptr_t)c); if (!x) return;
	drop_slots(x); free(x->c); free(x);
}
void xp_cond_begin(VkCommandBuffer c, int in_pass) { cond *x = of(c); if (x->nc) drop_slots(x); x->active = x->rooms = x->copies = 0; x->last = 0; x->pass = in_pass; }

/* When a tile has nothing visible left the driver lets draws return from their stream early: the command that ends the
 * predication was skipped with the rest, and every later draw of the frame and of the frames after it stayed hidden.
 * No early return while a predicate is on. */
static void pred_on(VkCommandBuffer c, cond *x)
{
	uint32_t *p;
	if (x->pass) { if (!(p = emit(c, STREAM_PASS, 2))) return; p[0] = pkt7(CP_SKIP_IB2_ENABLE_LOCAL, 1); p[1] = 0; }
	if (x->pass) {
		if (x->last != x->src) {	/* the same condition again keeps its predicate until the pass ends */
			int n = x->copies++; uint64_t s = n < x->rooms * CHUNK ? own_slot(x->d, x) : 0; x->last = 0;
			if (s) {
				p = x->room[n / CHUNK] + n % CHUNK * CELL;
				*p++ = pkt7(CP_MEM_TO_MEM, 5); *p++ = 0; *p++ = s; *p++ = s >> 32; *p++ = x->src; *p++ = x->src >> 32;
				x->wait[0] = pkt7(CP_WAIT_MEM_WRITES, 0); x->wait[1] = pkt7(CP_WAIT_FOR_ME, 0); x->last = x->src; x->own = s;
			}
		}
		if (x->last) {
			if (!(p = emit(c, STREAM_PASS, 6))) return;
			*p++ = pkt7(CP_DRAW_PRED_ENABLE_GLOBAL, 1); *p++ = 1; *p++ = pkt7(CP_DRAW_PRED_SET, 3); *p++ = 5 << 4 | x->inv << 8; *p++ = x->own; *p++ = x->own >> 32;
			return;
		}
	}
	p = emit(c, x->pass ? STREAM_PASS : STREAM_OUTSIDE, 14);
	if (!p) return;
	*p++ = pkt7(CP_DRAW_PRED_ENABLE_GLOBAL, 1); *p++ = 1;
	*p++ = pkt7(CP_MEM_TO_MEM, 5); *p++ = 0; *p++ = x->tmp; *p++ = x->tmp >> 32; *p++ = x->src; *p++ = x->src >> 32;
	*p++ = pkt7(CP_WAIT_MEM_WRITES, 0); *p++ = pkt7(CP_WAIT_FOR_ME, 0);
	*p++ = pkt7(CP_DRAW_PRED_SET, 3); *p++ = 5 << 4 /* from memory */ | x->inv << 8 /* passes if zero */; *p++ = x->tmp; *p++ = x->tmp >> 32;
}
static void pred_off(VkCommandBuffer c, const cond *x)
{
	uint32_t *p = emit(c, x->pass ? STREAM_PASS : STREAM_OUTSIDE, x->pass ? 4 : 2); if (!p) return;
	p[0] = pkt7(CP_DRAW_PRED_ENABLE_GLOBAL, 1); p[1] = 0;
	if (x->pass) { p[2] = pkt7(CP_SKIP_IB2_ENABLE_LOCAL, 1); p[3] = 1; }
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
static void make_room(xp_device *d, VkCommandBuffer c, cond *x)
{
	int want = atomic_load_explicit(&d->cond_most, memory_order_relaxed); x->rooms = x->copies = 0; x->last = 0;
	if (!want || !d->cond_q) return;
	d->CmdResetQueryPool(c, d->cond_q, 0, 1);	/* the driver runs the outer stream after the pass when no command of its own is in it yet */
	for (; x->rooms * CHUNK < want; x->rooms++) {
		uint32_t *p = x->room[x->rooms] = emit(c, STREAM_OUTSIDE, CHUNK * CELL); if (!p) break;
		for (int i = 0; i < CHUNK; i++) p[i * CELL] = pkt7(CP_NOP, CELL - 1);
	}
	if (x->rooms && !(x->wait = emit(c, STREAM_OUTSIDE, 2))) x->rooms = 0;
	if (x->rooms) x->wait[0] = x->wait[1] = pkt7(CP_NOP, 0);
}
static void count(xp_device *d, cond *x)	/* the most conditions a pass had */
{
	int n = x->copies > CHUNKS ? CHUNKS : x->copies; x->rooms = 0;
	if (n > atomic_load_explicit(&d->cond_most, memory_order_relaxed)) atomic_store_explicit(&d->cond_most, n, memory_order_relaxed);
}
#define PASS_BEGIN(name, args, call) static VKAPI_ATTR void VKAPI_CALL xp_c_##name args { xp_device *d = xp_dev_of_cmd(c); cond *x = of(c); leave(c, x); if (!x->pass) make_room(d, c, x); d->c##name call; enter(c, x); }
#define PASS_END(name, args, call) static VKAPI_ATTR void VKAPI_CALL xp_c_##name args { xp_device *d = xp_dev_of_cmd(c); cond *x = of(c); leave(c, x); d->c##name call; x->pass = 0; count(d, x); if (x->active) pred_on(c, x); }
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

/* ---------------- layered passes ----------------
 * A layer chosen by a vertex shader (VK_EXT_shader_viewport_index_layer, Vulkan 1.2) in a pass the driver draws in tiles:
 * every layer but the first came out with its blocks in the wrong places (extbench layers, probe layers with DRAWS=300 DEPTH=1).
 * The write-back reads the layers from other places of the tile memory than the GPU puts them. With a geometry shader the
 * driver never uses tiles (Turnip: never for a layered framebuffer), so layered passes get the flag such a draw leaves.
 * It counts only before the first subpass ends. Passes with input attachments from a descriptor buffer or heap get it too (dbuf.c). */
static xp_map g_layfb;	/* VkFramebuffer with more than one layer */
static pthread_once_t g_lay_once = PTHREAD_ONCE_INIT;
static void lay_init(void) { xp_map_init(&g_layfb); }
static void direct(VkCommandBuffer c) { char *p = *(char **)(*(char **)((char *)c + CB_INNER) + CB_PASS); if (p) *(uint32_t *)(p + PASS_FLAGS) |= PASS_DIRECT; }
uint32_t xp_a6xx_pass_flags(VkCommandBuffer c) { char *p = xp_a6xx_ok ? *(char **)(*(char **)((char *)c + CB_INNER) + CB_PASS) : NULL; return p ? *(uint32_t *)(p + PASS_FLAGS) : 0; }
void xp_a6xx_untile(VkCommandBuffer c) { if (xp_a6xx_ok) direct(c); }
static int untiled(xp_device *d, VkRenderPass rp) { return atomic_load_explicit(&d->untiled, memory_order_relaxed) && xp_pass_reads(rp); }
static int layered(xp_device *d, VkFramebuffer f) { return atomic_load_explicit(&d->layfb, memory_order_relaxed) && xp_map_get(&g_layfb, (uint64_t)f); }
static VKAPI_ATTR void VKAPI_CALL xp_l_CmdBeginRendering(VkCommandBuffer c, const VkRenderingInfo *i) { xp_device *d = xp_dev_of_cmd(c); d->lCmdBeginRendering(c, i); if ((i->layerCount > 1 && !i->viewMask) || (d->local_read && atomic_load_explicit(&d->untiled, memory_order_relaxed))) direct(c); }
static VKAPI_ATTR void VKAPI_CALL xp_l_CmdBeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo *i, VkSubpassContents s) { xp_device *d = xp_dev_of_cmd(c); d->lCmdBeginRenderPass(c, i, s); if (layered(d, i->framebuffer) || untiled(d, i->renderPass)) direct(c); }
static VKAPI_ATTR void VKAPI_CALL xp_l_CmdBeginRenderPass2(VkCommandBuffer c, const VkRenderPassBeginInfo *i, const VkSubpassBeginInfo *s) { xp_device *d = xp_dev_of_cmd(c); d->lCmdBeginRenderPass2(c, i, s); if (layered(d, i->framebuffer) || untiled(d, i->renderPass)) direct(c); }
static VKAPI_ATTR VkResult VKAPI_CALL xp_l_CreateFramebuffer(VkDevice dev, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a, VkFramebuffer *out)
{
	xp_device *d = xp_dev_of(dev); VkResult r = d->CreateFramebuffer(dev, ci, a, out);
	if (r == VK_SUCCESS && ci->layers > 1) { pthread_once(&g_lay_once, lay_init); xp_map_put(&g_layfb, (uint64_t)*out, (void *)1); atomic_store(&d->layfb, 1); }
	return r;
}
static VKAPI_ATTR void VKAPI_CALL xp_l_DestroyFramebuffer(VkDevice dev, VkFramebuffer f, const VkAllocationCallbacks *a) { xp_device *d = xp_dev_of(dev); if (f && atomic_load(&d->layfb)) xp_map_del(&g_layfb, (uint64_t)f); d->DestroyFramebuffer(dev, f, a); }

PFN_vkVoidFunction xp_layers_proc(xp_device *d, const char *name, PFN_vkVoidFunction next)
{
	if (!xp_a6xx_ok) return NULL;
#define L(name) { "vk" #name, offsetof(xp_device, l##name), (PFN_vkVoidFunction)xp_l_##name },
	static const struct { const char *n; size_t next; PFN_vkVoidFunction f; } tab[] = { L(CmdBeginRendering) L(CmdBeginRenderPass) L(CmdBeginRenderPass2) };
#undef L
	for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
		size_t l = strlen(tab[i].n);
		if (strncmp(name, tab[i].n, l) || (name[l] && strcmp(name + l, "KHR"))) continue;
		*(PFN_vkVoidFunction *)((char *)d + tab[i].next) = next;
		return tab[i].f;
	}
	if (!strcmp(name, "vkCreateFramebuffer")) return (PFN_vkVoidFunction)xp_l_CreateFramebuffer;
	if (!strcmp(name, "vkDestroyFramebuffer")) return (PFN_vkVoidFunction)xp_l_DestroyFramebuffer;
	return NULL;
}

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
