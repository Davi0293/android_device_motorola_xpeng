//
// SPDX-License-Identifier: Apache-2.0
//
// Where the GPU's time goes in an app, for debug.vendor.xpvk.prof=1 only (hal.c; read when the app loads Vulkan): the first device
// that uses ray tracing, or with debug.vendor.xpvk.prof_all=1 the first of any kind that does not draw Android's menus. Every render pass,
// dispatch and acceleration structure build gets a time stamp before and after; every 3 seconds the log has the time per frame of
// each, the longest first, with its draws and thousands of triangles per subpass. Render passes (R1, R2, ... as created) and big images
// are logged with all they have. Pipelines with ray queries are logged with the driver's own statistics (registers, scratch memory);
// debug.vendor.xpvk.prof_all=2: all pipelines, and what each pass draws with them. debug.vendor.xpvk.direct="7,9": R7 and R9 without tiles.
// debug.vendor.xpvk.dump=1: the app's shaders and pipelines as files in its own folder on the storage (Android/data/APP/files/xpvk), to try them alone.
// A tool: one device per app, nothing is ever freed, vkGetInstanceProcAddr's functions are not seen.
//
#define LOG_TAG "xpvk"
#include <log/log.h>
#include <cutils/properties.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>
#include <sys/stat.h>
#include "xpvk.h"
#include <vulkan/vk_android_native_buffer.h>

#define LIST(X) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBeginRenderPass) X(CmdBeginRenderPass2) X(CmdEndRenderPass) X(CmdEndRenderPass2) X(CmdBeginRendering) \
	X(CmdEndRendering) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdBuildAccelerationStructuresKHR) X(CmdCopyAccelerationStructureKHR) X(CmdBindPipeline) X(CmdExecuteCommands) \
	X(CreateShaderModule) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(CreateRenderPass) X(CreateRenderPass2) X(CreateImage) X(CmdNextSubpass) X(CmdNextSubpass2) \
	X(CreateDescriptorSetLayout) X(CreatePipelineLayout) \
	X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawIndirect) X(CmdDrawIndexedIndirect)
#define X(n) PFN_vk##n n;
static struct next { LIST(X) PFN_vkQueueSignalReleaseImageANDROID release; } N;	/* the functions this one stands in front of */
#undef X

enum { NQ = 32768, BLOCK = 256, NB = NQ / BLOCK, NKEY = 512, NSUB = 4, NUSE = 1024, NIN = 192 };
typedef struct { int key, a, b; } event;
typedef struct { VkCommandBuffer c; int used, done, n, stamps; event e[BLOCK / 2]; } block;	/* the stamps of one command buffer; done: ended */
typedef struct { int pipe, sub; uint32_t draws; uint64_t tris; } use;	/* what a pipeline draws in a subpass */
typedef struct { char pipes[200]; char pass[64]; int block, start, inpass; char comp[24]; int pipe, sub, nuse, rp; use u[NIN]; } cmd;
static struct { int key; use u; } g_use[NUSE]; static int g_nuse, g_all, g_nrp; static xp_map g_rps; static char g_direct[PROPERTY_VALUE_MAX + 2];
static struct { char name[300]; double ms; uint64_t n; uint32_t flags; uint64_t draws[NSUB], tris[NSUB]; } g_key[NKEY]; static int g_nkey;
static block g_b[NB]; static xp_map g_cmds, g_mods, g_pipes; static pthread_mutex_t g_l = PTHREAD_MUTEX_INITIALIZER;
static VkQueryPool g_q; static VkDevice g_dev; static double g_ns = 1, g_since; static int g_frames, g_npipe;
static PFN_vkGetQueryPoolResults g_results; static PFN_vkResetQueryPool g_reset; static PFN_vkCmdWriteTimestamp g_stamp;
static PFN_vkGetPipelineExecutablePropertiesKHR g_props; static PFN_vkGetPipelineExecutableStatisticsKHR g_stats;
#define H(x) ((uint64_t)(uintptr_t)(x))
#define LOCK pthread_mutex_lock(&g_l)
#define UNLOCK pthread_mutex_unlock(&g_l)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int key_of(const char *s)
{
	for (int i = 0; i < g_nkey; i++) if (!strcmp(g_key[i].name, s)) return i;
	if (g_nkey == NKEY) return NKEY - 1;
	snprintf(g_key[g_nkey].name, sizeof(g_key[0].name), "%s", s); return g_nkey++;
}
static cmd *of(VkCommandBuffer c)
{
	cmd *s = xp_map_get(&g_cmds, H(c));
	if (!s) { s = calloc(1, sizeof(*s)); s->block = -1; xp_map_put(&g_cmds, H(c), s); }
	return s;
}
static int stamp(VkCommandBuffer c, cmd *s)
{
	if (s->block < 0 || g_b[s->block].stamps == BLOCK) return -1;
	int q = g_b[s->block].stamps++; g_stamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_q, s->block * BLOCK + q); return q;
}
static void event_add(cmd *s, const char *name, int a, int b)
{
	if (a < 0 || b < 0) return;
	block *k = &g_b[s->block]; if (k->n == BLOCK / 2) return;
	LOCK; k->e[k->n++] = (event){ key_of(name), a, b }; UNLOCK;
}
static void collect(void)	/* under the lock: what the GPU has finished */
{
	static uint64_t v[BLOCK * 2];
	for (int i = 0; i < NB; i++) {
		block *b = &g_b[i]; if (!b->used || !b->done) continue;
		if (b->stamps && g_results(g_dev, g_q, i * BLOCK, b->stamps, sizeof(v), v, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) < 0) continue;
		int all = 1; for (int j = 0; j < b->stamps; j++) all &= v[2 * j + 1] != 0;
		if (!all) continue;
		for (int j = 0; j < b->n; j++) { event *e = &b->e[j]; g_key[e->key].ms += (double)(v[2 * e->b] - v[2 * e->a]) * g_ns * 1e-6; g_key[e->key].n++; }
		g_reset(g_dev, g_q, i * BLOCK, BLOCK); b->used = 0;
	}
}
static void report(int frame)	/* 1: at the end of a picture; 0: apps that show none; -1: the device goes away */
{
	LOCK; if (frame) collect(); g_frames += frame > 0; double t = now(); if (!g_since) g_since = t;
	if (t - g_since >= 3 || frame < 0) {
		collect(); double f = g_frames ? g_frames : 1; ALOGI("prof: %.1f fps, %.1f ms per frame", f / (t - g_since), (t - g_since) * 1e3 / f);
		for (int r = 0; r < 24; r++) {
			int m = -1; for (int i = 0; i < g_nkey; i++) if (g_key[i].ms > 0 && (m < 0 || g_key[i].ms > g_key[m].ms)) m = i;
			if (m < 0 || g_key[m].ms / f < 0.05) break;
			char t[200] = ""; int k = 0; for (int i = 0; i < NSUB; i++) if (g_key[m].draws[i]) k += snprintf(t + k, sizeof(t) - k, "; %.0f draws %.1fk", g_key[m].draws[i] / f, g_key[m].tris[i] / f / 1e3);
			ALOGI("prof: %8.2f ms %6.1fx %s flags %x%s", g_key[m].ms / f, g_key[m].n / f, g_key[m].name, g_key[m].flags, t); g_key[m].ms = 0;
			for (int i = 0; g_all && i < g_nuse; i++) if (g_use[i].key == m) ALOGI("prof:   uses P%d in subpass %d: %.1f draws %.1fk", g_use[i].u.pipe, g_use[i].u.sub, g_use[i].u.draws / f, g_use[i].u.tris / f / 1e3);
		}
		for (int i = 0; i < g_nkey; i++) { g_key[i].ms = 0, g_key[i].n = 0; memset(g_key[i].draws, 0, sizeof(g_key[i].draws)); memset(g_key[i].tris, 0, sizeof(g_key[i].tris)); }
		g_nuse = 0;
		g_frames = 0; g_since = t;
	}
	UNLOCK;
}

static VKAPI_ATTR VkResult VKAPI_CALL pr_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *i)
{
	VkResult r = N.BeginCommandBuffer(c, i); cmd *s = of(c);
	s->pipes[0] = s->comp[0] = 0; s->inpass = s->pipe = s->sub = s->nuse = 0; s->start = -1; report(0);
	LOCK;
	if (s->block >= 0 && g_b[s->block].used && g_b[s->block].c == c) { collect(); if (g_b[s->block].used) { g_reset(g_dev, g_q, s->block * BLOCK, BLOCK); g_b[s->block].used = 0; } }
	s->block = -1;
	if (!(i->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))
		for (int k = 0; k < NB; k++) if (!g_b[k].used) { g_b[k] = (block){ .c = c, .used = 1 }; s->block = k; break; }
	UNLOCK; return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL pr_EndCommandBuffer(VkCommandBuffer c) { cmd *s = of(c); if (s->block >= 0) g_b[s->block].done = 1; return N.EndCommandBuffer(c); }

static void open_pass(VkCommandBuffer c, VkExtent2D e, uint64_t rp, const char *what) { cmd *s = of(c); s->pipes[0] = 0; s->inpass = 1; s->sub = s->nuse = 0; s->rp = strcmp(what, "pass") ? 0 : (int)(intptr_t)xp_map_get(&g_rps, rp); snprintf(s->pass, sizeof(s->pass), "%s %ux%u R%d", what, e.width, e.height, strcmp(what, "pass") ? (int)rp : s->rp); s->start = stamp(c, s); }
static void drawn(VkCommandBuffer c, uint32_t draws, uint64_t indices)
{
	cmd *s = of(c); int i = s->nuse - 1; while (i >= 0 && (s->u[i].pipe != s->pipe || s->u[i].sub != s->sub)) i--;
	if (i < 0) { if (s->nuse == NIN) return; i = s->nuse++; s->u[i] = (use){ s->pipe, s->sub, 0, 0 }; }
	s->u[i].draws += draws; s->u[i].tris += indices / 3;
}
static void sum(cmd *s, const char *name, uint32_t flags)	/* under the lock: a finished pass */
{
	int k = key_of(name); g_key[k].flags |= flags;
	for (int i = 0; i < s->nuse; i++) {
		const use *u = &s->u[i]; int b = u->sub < NSUB ? u->sub : NSUB - 1, j = 0; g_key[k].draws[b] += u->draws; g_key[k].tris[b] += u->tris;
		while (j < g_nuse && (g_use[j].key != k || g_use[j].u.pipe != u->pipe || g_use[j].u.sub != u->sub)) j++;
		if (j == g_nuse) { if (g_nuse == NUSE) continue; g_nuse++; g_use[j].key = k; g_use[j].u = (use){ u->pipe, u->sub, 0, 0 }; }
		g_use[j].u.draws += u->draws; g_use[j].u.tris += u->tris;
	}
	s->nuse = 0;
}
static int listed(int r) { char t[16]; snprintf(t, sizeof(t), ",%d,", r); return g_direct[1] && strstr(g_direct, t); }
static void close_pass(VkCommandBuffer c, uint32_t flags) { cmd *s = of(c); s->inpass = 0; LOCK; { char m[300]; snprintf(m, sizeof(m), "%s%s", s->pass, s->pipes); sum(s, m, flags); } UNLOCK; char n[300]; snprintf(n, sizeof(n), "%s%s", s->pass, s->pipes); event_add(s, n, s->start, stamp(c, s)); s->pipes[0] = 0; }
static VKAPI_ATTR void VKAPI_CALL pr_CmdBeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo *i, VkSubpassContents s) { open_pass(c, i->renderArea.extent, H(i->renderPass), "pass"); N.CmdBeginRenderPass(c, i, s); if (listed(of(c)->rp)) xp_a6xx_untile(c); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdBeginRenderPass2(VkCommandBuffer c, const VkRenderPassBeginInfo *i, const VkSubpassBeginInfo *s) { open_pass(c, i->renderArea.extent, H(i->renderPass), "pass"); N.CmdBeginRenderPass2(c, i, s); if (listed(of(c)->rp)) xp_a6xx_untile(c); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdEndRenderPass(VkCommandBuffer c) { uint32_t f = xp_a6xx_pass_flags(c); N.CmdEndRenderPass(c); close_pass(c, f); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdEndRenderPass2(VkCommandBuffer c, const VkSubpassEndInfo *e) { uint32_t f = xp_a6xx_pass_flags(c); N.CmdEndRenderPass2(c, e); close_pass(c, f); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdBeginRendering(VkCommandBuffer c, const VkRenderingInfo *i) { open_pass(c, i->renderArea.extent, i->colorAttachmentCount, "rendering"); N.CmdBeginRendering(c, i); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdEndRendering(VkCommandBuffer c) { uint32_t f = xp_a6xx_pass_flags(c); N.CmdEndRendering(c); close_pass(c, f); }

static VKAPI_ATTR void VKAPI_CALL pr_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
	N.CmdBindPipeline(c, bp, p);
	int v = (int)(intptr_t)xp_map_get(&g_pipes, H(p)); cmd *s = of(c);	/* number * 2 | has ray queries */
	if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) s->pipe = v >> 1;
	if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) snprintf(s->comp, sizeof(s->comp), " P%d%s", v >> 1, v & 1 ? " RAYS" : "");
	else if (v & 1) {
		char n[24]; snprintf(n, sizeof(n), " P%d RAYS", v >> 1);
		if (!strstr(s->pipes, n) && strlen(s->pipes) + strlen(n) < sizeof(s->pipes)) strcat(s->pipes, n);
	}
}
static VKAPI_ATTR void VKAPI_CALL pr_CmdExecuteCommands(VkCommandBuffer c, uint32_t n, const VkCommandBuffer *l)
{
	cmd *s = of(c);
	for (uint32_t i = 0; i < n; i++) { cmd *t = of(l[i]); if (t->pipes[0] && !strstr(s->pipes, t->pipes) && strlen(s->pipes) + strlen(t->pipes) < sizeof(s->pipes)) strcat(s->pipes, t->pipes);
		int was = s->pipe; for (int j = 0; j < t->nuse; j++) { s->pipe = t->u[j].pipe; drawn(c, t->u[j].draws, t->u[j].tris * 3); } s->pipe = was; }
	N.CmdExecuteCommands(c, n, l);
}
static VKAPI_ATTR void VKAPI_CALL pr_CmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z)
{
	cmd *s = of(c); int a = stamp(c, s); N.CmdDispatch(c, x, y, z); char n[100]; snprintf(n, sizeof(n), "dispatch %ux%ux%u%s", x, y, z, s->comp); event_add(s, n, a, stamp(c, s));
}
static VKAPI_ATTR void VKAPI_CALL pr_CmdDispatchIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o)
{
	cmd *s = of(c); int a = stamp(c, s); N.CmdDispatchIndirect(c, b, o); char n[100]; snprintf(n, sizeof(n), "dispatch indirect%s", s->comp); event_add(s, n, a, stamp(c, s));
}
static VKAPI_ATTR void VKAPI_CALL pr_CmdBuildAccelerationStructuresKHR(VkCommandBuffer c, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR *i, const VkAccelerationStructureBuildRangeInfoKHR *const *r)
{
	cmd *s = of(c); int a = stamp(c, s); N.CmdBuildAccelerationStructuresKHR(c, n, i, r); uint64_t p[2] = { 0 }; int k[2] = { 0 }, upd = 0;
	for (uint32_t j = 0; j < n; j++) {
		int top = i[j].type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR; k[top]++; upd += i[j].mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
		for (uint32_t g = 0; g < i[j].geometryCount; g++) p[top] += r[j][g].primitiveCount;
	}
	char t[160]; snprintf(t, sizeof(t), "build: %d bottom (%llu primitives), %d top (%llu instances), %d of them updates", k[0], (unsigned long long)p[0], k[1], (unsigned long long)p[1], upd); event_add(s, t, a, stamp(c, s));
}
static VKAPI_ATTR void VKAPI_CALL pr_CmdCopyAccelerationStructureKHR(VkCommandBuffer c, const VkCopyAccelerationStructureInfoKHR *i) { cmd *s = of(c); int a = stamp(c, s); N.CmdCopyAccelerationStructureKHR(c, i); event_add(s, "copy of a tree", a, stamp(c, s)); }
static VKAPI_ATTR VkResult VKAPI_CALL pr_release(VkQueue q, uint32_t n, const VkSemaphore *w, VkImage im, int *fd) { VkResult r = N.release(q, n, w, im, fd); report(1); return r; }

/* files for a test program: M1.spv ... and pipes.txt, one line per thing */
static FILE *g_dump; static char g_dir[300]; static xp_map g_no; static int g_nm, g_nl, g_ny;	/* handle -> its number, all kinds */
static void dump_init(void)
{
	char app[128] = ""; FILE *f = fopen("/proc/self/cmdline", "r"); if (f) { if (!fgets(app, sizeof(app), f)) app[0] = 0; fclose(f); }
	xp_map_init(&g_no); if (!app[0] || strchr(app, '/')) { snprintf(g_dir, sizeof(g_dir), "/data/local/tmp/xv/dump"); } else snprintf(g_dir, sizeof(g_dir), "/sdcard/Android/data/%s/files/xpvk", app);
	for (char *s = g_dir + 1; (s = strchr(s, '/')); s++) { *s = 0; mkdir(g_dir, 0770); *s = '/'; } mkdir(g_dir, 0770);
	char n[330]; snprintf(n, sizeof(n), "%s/pipes.txt", g_dir); g_dump = fopen(n, "w"); ALOGI("prof: files in %s: %s", g_dir, g_dump ? "yes" : "no");
}
#define P(...) fprintf(g_dump, __VA_ARGS__)
static int no_of(uint64_t h) { return h ? (int)(intptr_t)xp_map_get(&g_no, h) : 0; }
static void no_set(uint64_t h, int n) { xp_map_del(&g_no, h); xp_map_put(&g_no, h, (void *)(intptr_t)n); }
static int dump_code(const uint32_t *code, size_t bytes)
{
	int no = ++g_nm; char n[330]; snprintf(n, sizeof(n), "%s/M%d.spv", g_dir, no); FILE *f = fopen(n, "wb"); if (f) { fwrite(code, 1, bytes, f); fclose(f); } return no;
}
static void dump_stage(const VkPipelineShaderStageCreateInfo *s)
{
	int m = no_of(H(s->module)); for (const VkBaseInStructure *x = s->pNext; x && !s->module; x = x->pNext) if (x->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) m = dump_code(((const VkShaderModuleCreateInfo *)x)->pCode, ((const VkShaderModuleCreateInfo *)x)->codeSize);
	P(" stage %x M%d %s", s->stage, m, s->pName); const VkSpecializationInfo *z = s->pSpecializationInfo;
	for (uint32_t i = 0; z && i < z->mapEntryCount; i++) { uint64_t v = 0; memcpy(&v, (const char *)z->pData + z->pMapEntries[i].offset, z->pMapEntries[i].size < 8 ? z->pMapEntries[i].size : 8); P(" spec %u:%zu:%llx", z->pMapEntries[i].constantID, z->pMapEntries[i].size, (unsigned long long)v); }
}
static void dump_graphics(int no, const VkGraphicsPipelineCreateInfo *c)
{
	if (!g_dump) return;
	LOCK; P("P%d graphics Y%d R%d subpass %u", no, no_of(H(c->layout)), (int)(intptr_t)xp_map_get(&g_rps, H(c->renderPass)), c->subpass); for (uint32_t i = 0; i < c->stageCount; i++) dump_stage(&c->pStages[i]);
	const VkPipelineVertexInputStateCreateInfo *v = c->pVertexInputState; for (uint32_t i = 0; v && i < v->vertexBindingDescriptionCount; i++) P(" vb %u:%u:%d", v->pVertexBindingDescriptions[i].binding, v->pVertexBindingDescriptions[i].stride, v->pVertexBindingDescriptions[i].inputRate);
	for (uint32_t i = 0; v && i < v->vertexAttributeDescriptionCount; i++) P(" va %u:%u:%d:%u", v->pVertexAttributeDescriptions[i].location, v->pVertexAttributeDescriptions[i].binding, v->pVertexAttributeDescriptions[i].format, v->pVertexAttributeDescriptions[i].offset);
	if (c->pInputAssemblyState) P(" topology %d", c->pInputAssemblyState->topology); if (c->pRasterizationState) P(" cull %x:%d", c->pRasterizationState->cullMode, c->pRasterizationState->frontFace);
	const VkPipelineDepthStencilStateCreateInfo *z = c->pDepthStencilState; if (z) P(" depth %u:%u:%d stencil %u", z->depthTestEnable, z->depthWriteEnable, z->depthCompareOp, z->stencilTestEnable);
	const VkPipelineColorBlendStateCreateInfo *b = c->pColorBlendState; for (uint32_t i = 0; b && b->pAttachments && i < b->attachmentCount; i++) { const VkPipelineColorBlendAttachmentState *a = &b->pAttachments[i]; P(" blend %u:%d:%d:%d:%d:%d:%d:%x", a->blendEnable, a->srcColorBlendFactor, a->dstColorBlendFactor, a->colorBlendOp, a->srcAlphaBlendFactor, a->dstAlphaBlendFactor, a->alphaBlendOp, a->colorWriteMask); }
	const VkPipelineDynamicStateCreateInfo *y = c->pDynamicState; for (uint32_t i = 0; y && i < y->dynamicStateCount; i++) P(" dynamic %d", y->pDynamicStates[i]);
	P("\n"); fflush(g_dump); UNLOCK;
}
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkDescriptorSetLayout *l)
{
	VkResult r = N.CreateDescriptorSetLayout(d, i, a, l); if (!g_dump || r != VK_SUCCESS) return r;
	LOCK; no_set(H(*l), ++g_nl); P("L%d flags %x", g_nl, i->flags); for (uint32_t j = 0; j < i->bindingCount; j++) P(" b %u:%d:%u:%x:%d", i->pBindings[j].binding, i->pBindings[j].descriptorType, i->pBindings[j].descriptorCount, i->pBindings[j].stageFlags, i->pBindings[j].pImmutableSamplers != NULL); P("\n"); UNLOCK; return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkPipelineLayout *l)
{
	VkResult r = N.CreatePipelineLayout(d, i, a, l); if (!g_dump || r != VK_SUCCESS) return r;
	LOCK; no_set(H(*l), ++g_ny); P("Y%d", g_ny); for (uint32_t j = 0; j < i->setLayoutCount; j++) P(" L%d", no_of(H(i->pSetLayouts[j]))); for (uint32_t j = 0; j < i->pushConstantRangeCount; j++) P(" push %x:%u:%u", i->pPushConstantRanges[j].stageFlags, i->pPushConstantRanges[j].offset, i->pPushConstantRanges[j].size); P("\n"); UNLOCK; return r;
}

static int rays(const uint32_t *code, size_t bytes) { return code && xp_spv_has_cap(code, bytes / 4, 4472); }	/* RayQueryKHR */
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *i, const VkAllocationCallbacks *a, VkShaderModule *m)
{
	VkResult r = N.CreateShaderModule(d, i, a, m); if (r == VK_SUCCESS) { xp_map_del(&g_mods, H(*m)); if (rays(i->pCode, i->codeSize)) xp_map_put(&g_mods, H(*m), (void *)1); if (g_dump) { LOCK; no_set(H(*m), dump_code(i->pCode, i->codeSize)); UNLOCK; } } return r;
}
static int stage_rays(const VkPipelineShaderStageCreateInfo *s)
{
	if (s->module && xp_map_get(&g_mods, H(s->module))) return 1;
	for (const VkBaseInStructure *x = s->pNext; x; x = x->pNext) if (x->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO && rays(((const VkShaderModuleCreateInfo *)x)->pCode, ((const VkShaderModuleCreateInfo *)x)->codeSize)) return 1;
	return 0;
}
static const struct { const char *name, *shown; } want[] = { { "Instruction count all", "instructions" }, { "Overall register", "registers" }, { "Half precision register", "half" }, { "cratch", "scratch" },
	{ "ccupancy", "occupancy" }, { "Memory read instruction", "reads" }, { "Texture read", "textures" } };
enum { NWANT = sizeof(want) / sizeof(want[0]) };
static int made(VkPipeline p, const char *kind, int rq)
{
	int n = __atomic_add_fetch(&g_npipe, 1, __ATOMIC_RELAXED); xp_map_del(&g_pipes, H(p)); xp_map_put(&g_pipes, H(p), (void *)(intptr_t)(n * 2 + rq));
	if ((!rq && !g_all) || !g_props || !g_stats) return n;
	VkPipelineInfoKHR pi = { VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, NULL, p }; uint32_t ne = 0; g_props(g_dev, &pi, &ne, NULL); if (ne > 8) ne = 8;
	VkPipelineExecutablePropertiesKHR ep[8]; for (int i = 0; i < 8; i++) ep[i] = (VkPipelineExecutablePropertiesKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
	g_props(g_dev, &pi, &ne, ep);
	for (uint32_t e = 0; e < ne; e++) {
		VkPipelineExecutableInfoKHR ei = { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, NULL, p, e }; uint32_t ns = 0; g_stats(g_dev, &ei, &ns, NULL); if (ns > 64) ns = 64;
		VkPipelineExecutableStatisticKHR st[64]; for (int i = 0; i < 64; i++) st[i] = (VkPipelineExecutableStatisticKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
		g_stats(g_dev, &ei, &ns, st); char l[900]; int k = snprintf(l, sizeof(l), "prof: P%d %s, %s, wave %u:", n, kind, ep[e].name, ep[e].subgroupSize);
		for (uint32_t i = 0; i < ns && k < (int)sizeof(l) - 100; i++) for (int w = 0; w < NWANT; w++) if (strstr(st[i].name, want[w].name) && !strstr(st[i].name, "reamble"))
			k += st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? snprintf(l + k, sizeof(l) - k, " %s %.0f;", want[w].shown, st[i].value.f64) : snprintf(l + k, sizeof(l) - k, " %s %llu;", want[w].shown, (unsigned long long)st[i].value.u64);
		ALOGI("%s", l);
	}
	return n;
}
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateGraphicsPipelines(VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	VkGraphicsPipelineCreateInfo *c = malloc(n * sizeof(*c)); memcpy(c, ci, n * sizeof(*c)); char *rq = calloc(n, 1);
	for (uint32_t i = 0; i < n; i++) { for (uint32_t s = 0; s < c[i].stageCount && c[i].pStages; s++) rq[i] |= stage_rays(&c[i].pStages[s]); if ((rq[i] || g_all) && g_props) c[i].flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR; }
	VkResult r = N.CreateGraphicsPipelines(d, pc, n, c, a, out);
	for (uint32_t i = 0; i < n; i++) if (out[i]) dump_graphics(made(out[i], "graphics", rq[i]), &ci[i]);
	free(c); free(rq); return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateComputePipelines(VkDevice d, VkPipelineCache pc, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	VkComputePipelineCreateInfo *c = malloc(n * sizeof(*c)); memcpy(c, ci, n * sizeof(*c)); char *rq = calloc(n, 1);
	for (uint32_t i = 0; i < n; i++) if (((rq[i] = stage_rays(&c[i].stage)) || g_all) && g_props) c[i].flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
	VkResult r = N.CreateComputePipelines(d, pc, n, c, a, out);
	for (uint32_t i = 0; i < n; i++) if (out[i]) { int no = made(out[i], "compute", rq[i]); if (g_dump) { LOCK; P("P%d compute Y%d", no, no_of(H(ci[i].layout))); dump_stage(&ci[i].stage); P("\n"); fflush(g_dump); UNLOCK; } }
	free(c); free(rq); return r;
}

static VKAPI_ATTR void VKAPI_CALL pr_CmdNextSubpass(VkCommandBuffer c, VkSubpassContents s) { of(c)->sub++; N.CmdNextSubpass(c, s); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdNextSubpass2(VkCommandBuffer c, const VkSubpassBeginInfo *b, const VkSubpassEndInfo *e) { of(c)->sub++; N.CmdNextSubpass2(c, b, e); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdDraw(VkCommandBuffer c, uint32_t v, uint32_t i, uint32_t fv, uint32_t fi) { drawn(c, 1, (uint64_t)v * i); N.CmdDraw(c, v, i, fv, fi); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdDrawIndexed(VkCommandBuffer c, uint32_t n, uint32_t i, uint32_t fx, int32_t vo, uint32_t fi) { drawn(c, 1, (uint64_t)n * i); N.CmdDrawIndexed(c, n, i, fx, vo, fi); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdDrawIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) { drawn(c, n, 0); N.CmdDrawIndirect(c, b, o, n, s); }
static VKAPI_ATTR void VKAPI_CALL pr_CmdDrawIndexedIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) { drawn(c, n, 0); N.CmdDrawIndexedIndirect(c, b, o, n, s); }
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateImage(VkDevice d, const VkImageCreateInfo *i, const VkAllocationCallbacks *a, VkImage *m)
{
	VkResult r = N.CreateImage(d, i, a, m);
	if (i->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT))
		ALOGI("prof: image %ux%ux%u format %d, %u levels, %u layers, %d samples, usage %x, flags %x, tiling %d%s", i->extent.width, i->extent.height, i->extent.depth, i->format, i->mipLevels, i->arrayLayers, i->samples, i->usage, i->flags, i->tiling, i->pNext ? ", chain" : "");
	return r;
}
#define REF(what, r) do { if (r) k += snprintf(l + k, sizeof(l) - k, " %s %d/%d", what, (int)(r)->attachment, (r)->layout); } while (0)
#define DESCRIBE(ci, rp) do { \
	int no = __atomic_add_fetch(&g_nrp, 1, __ATOMIC_RELAXED); xp_map_del(&g_rps, H(rp)); xp_map_put(&g_rps, H(rp), (void *)(intptr_t)no); char l[600]; int k; \
	for (uint32_t i = 0; i < (ci)->attachmentCount; i++) { __auto_type a = &(ci)->pAttachments[i]; \
		ALOGI("prof: R%d attachment %u: format %d, %d samples, load %d store %d, stencil load %d store %d, layout %d to %d", no, i, a->format, a->samples, (int)a->loadOp, (int)a->storeOp, (int)a->stencilLoadOp, (int)a->stencilStoreOp, a->initialLayout, a->finalLayout); } \
	for (uint32_t i = 0; i < (ci)->subpassCount; i++) { __auto_type s = &(ci)->pSubpasses[i]; k = snprintf(l, sizeof(l), "prof: R%d subpass %u:", no, i); \
		for (uint32_t j = 0; j < s->colorAttachmentCount && k < 400; j++) { REF("color", &s->pColorAttachments[j]); if (s->pResolveAttachments) REF("resolved to", &s->pResolveAttachments[j]); } \
		REF("depth", s->pDepthStencilAttachment); for (uint32_t j = 0; j < s->inputAttachmentCount && k < 500; j++) REF("reads", &s->pInputAttachments[j]); \
		if (s->preserveAttachmentCount && k < 550) k += snprintf(l + k, sizeof(l) - k, " preserves %u", s->preserveAttachmentCount); ALOGI("%s", l); } \
	for (uint32_t i = 0; i < (ci)->dependencyCount; i++) { __auto_type p = &(ci)->pDependencies[i]; \
		ALOGI("prof: R%d dependency %d to %d: stages %x to %x, access %x to %x, flags %x", no, (int)p->srcSubpass, (int)p->dstSubpass, p->srcStageMask, p->dstStageMask, p->srcAccessMask, p->dstAccessMask, p->dependencyFlags); } \
	} while (0)
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *al, VkRenderPass *out) { VkResult r = N.CreateRenderPass(d, ci, al, out); if (r == VK_SUCCESS) DESCRIBE(ci, *out); return r; }
static VKAPI_ATTR VkResult VKAPI_CALL pr_CreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *al, VkRenderPass *out) { VkResult r = N.CreateRenderPass2(d, ci, al, out); if (r == VK_SUCCESS) DESCRIBE(ci, *out); return r; }

static const struct { const char *n; PFN_vkVoidFunction f; size_t next; } g_tab[] = {
#define X(n) { "vk" #n, (PFN_vkVoidFunction)pr_##n, offsetof(struct next, n) },
	LIST(X)
#undef X
	{ "vkQueueSignalReleaseImageANDROID", (PFN_vkVoidFunction)pr_release, offsetof(struct next, release) },
};
PFN_vkVoidFunction xp_prof_proc(xp_device *d, const char *name, PFN_vkVoidFunction next)
{
	if (g_dev != d->dev) return next;
	size_t l = strlen(name);
	for (size_t i = 0; i < sizeof(g_tab) / sizeof(g_tab[0]); i++) {
		size_t b = strlen(g_tab[i].n); if (strncmp(name, g_tab[i].n, b) || (l != b && strcmp(name + b, "KHR"))) continue;
		*(PFN_vkVoidFunction *)((char *)&N + g_tab[i].next) = next; return g_tab[i].f;
	}
	return next;
}
void xp_prof_device_init(xp_device *d, PFN_vkGetDeviceProcAddr gdpa, float period, int stats, int all)
{
	if (g_dev) return;
	xp_map_init(&g_cmds); xp_map_init(&g_mods); xp_map_init(&g_pipes); xp_map_init(&g_rps); if (property_get_bool("debug.vendor.xpvk.dump", 0)) dump_init(); g_ns = period; g_all = all; g_direct[0] = ','; property_get("debug.vendor.xpvk.direct", g_direct + 1, ""); { size_t n = strlen(g_direct); if (n + 1 < sizeof(g_direct)) memcpy(g_direct + n, ",", 2); }
	g_results = (PFN_vkGetQueryPoolResults)gdpa(d->dev, "vkGetQueryPoolResults"); g_reset = (PFN_vkResetQueryPool)gdpa(d->dev, "vkResetQueryPool"); g_stamp = (PFN_vkCmdWriteTimestamp)gdpa(d->dev, "vkCmdWriteTimestamp");
	if (!g_reset) g_reset = (PFN_vkResetQueryPool)gdpa(d->dev, "vkResetQueryPoolEXT");
	if (stats) { g_props = (PFN_vkGetPipelineExecutablePropertiesKHR)gdpa(d->dev, "vkGetPipelineExecutablePropertiesKHR"); g_stats = (PFN_vkGetPipelineExecutableStatisticsKHR)gdpa(d->dev, "vkGetPipelineExecutableStatisticsKHR"); }
	PFN_vkCreateQueryPool make = (PFN_vkCreateQueryPool)gdpa(d->dev, "vkCreateQueryPool"); VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, NQ };
	if (!g_reset || !g_stamp || make(d->dev, &qi, NULL, &g_q) != VK_SUCCESS) { ALOGE("prof: not possible here"); return; }
	g_reset(d->dev, g_q, 0, NQ); g_dev = d->dev; ALOGI("prof: on, statistics %d", g_props != NULL);
}
void xp_prof_gone(VkDevice d) { if (d == g_dev) { report(-1); g_dev = VK_NULL_HANDLE; } }
