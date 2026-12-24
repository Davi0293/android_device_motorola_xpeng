// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_EXT_graphics_pipeline_library on the A660 (863.1). The driver crashes on it: its A6xx pipeline builder has no
// notion of parts. Here a library is a deep copy of the state its parts use, and linking makes one complete pipeline of
// them. The driver compiles the shaders of a pipeline together, but what it finds depends on little else: a library with all
// of them (ANGLE, zink) is made into a pipeline at once, with vertex inputs and attachments after what the shaders use, and
// thrown away; linking then finds the code in the cache (extbench shaders: 0.4 instead of 7.9 ms). Without the vertex inputs
// it does not. Shaders in libraries of their own (DXVK) are compiled when a pair is linked first, later links of the pair
// with other state are fast. So graphicsPipelineLibraryFastLinking is reported false (hal.c), and
// graphicsPipelineLibraryIndependentInterpolationDecoration too: DXVK then keeps its usual path, which suits this better.
#define LOG_TAG "xpvk"
#include "xpvk.h"
#include <log/log.h>
#include <stdlib.h>
#include <string.h>

enum { VI = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, PR = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
       FS = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, FO = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, ALL = VI | PR | FS | FO };
#define NOT_FOR_LINK (VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_2_LINK_TIME_OPTIMIZATION_BIT_EXT | \
	VK_PIPELINE_CREATE_2_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT | VK_PIPELINE_CREATE_2_DERIVATIVE_BIT)
#define CALL_ONLY (VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT)

typedef struct { atomic_int refs; xp_dru *c; VkPipelineCreateFlags2 flags; int flags2; } piece;	/* the state of some parts */
typedef struct { piece *p[4]; } lib;	/* per part; one piece may serve several */

static xp_map g_libs;	/* VkPipeline -> lib */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void init(void) { xp_map_init(&g_libs); }

static const void *find(const void *chain, VkStructureType t)
{
	for (const VkBaseInStructure *s = chain; s; s = s->pNext) if (s->sType == t) return s;
	return NULL;
}
static VkPipelineCreateFlags2 flags_of(const VkGraphicsPipelineCreateInfo *ci, int *two)
{
	const VkPipelineCreateFlags2CreateInfo *f = find(ci->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO);
	*two = !!f;
	return f ? f->flags : ci->flags;
}

static void piece_put(xp_device *d, piece *p)
{
	if (!p || atomic_fetch_sub(&p->refs, 1) != 1) return;
	const VkGraphicsPipelineCreateInfo *ci = xp_clone_ci(p->c);
	for (uint32_t i = 0; i < ci->stageCount; i++) if (ci->pStages[i].module) xp_module_unref(d, ci->pStages[i].module);
	xp_dru_free(p->c); free(p);
}
static void lib_free(xp_device *d, lib *l) { for (int i = 0; i < 4; i++) piece_put(d, l->p[i]); free(l); }

/* the parts ci itself defines */
static uint32_t own_parts(const VkGraphicsPipelineCreateInfo *ci, int linking)
{
	const VkGraphicsPipelineLibraryCreateInfoEXT *g = find(ci->pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
	return g ? g->flags & ALL : linking ? 0 : ALL;
}

static piece *piece_make(xp_device *d, const VkGraphicsPipelineCreateInfo *ci, uint32_t parts)
{
	piece *p = calloc(1, sizeof(*p));
	if (!p) return NULL;
	p->c = xp_ci_clone_parts(ci, parts);
	if (!p->c) { free(p); return NULL; }
	p->flags = flags_of(ci, &p->flags2);
	const VkGraphicsPipelineCreateInfo *k = xp_clone_ci(p->c);
	for (uint32_t i = 0; i < k->stageCount; i++) if (k->pStages[i].module) xp_module_ref(d, k->pStages[i].module);
	return p;
}

/* l with the libraries of ci and its own parts; 0: ok */
static int gather(xp_device *d, const VkGraphicsPipelineCreateInfo *ci, lib *l)
{
	const VkPipelineLibraryCreateInfoKHR *in = find(ci->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
	int linking = in && in->libraryCount;
	for (uint32_t i = 0; linking && i < in->libraryCount; i++) {
		const lib *s = xp_map_get(&g_libs, (uint64_t)in->pLibraries[i]);
		for (int k = 0; s && k < 4; k++) if (s->p[k] && !l->p[k]) { l->p[k] = s->p[k]; atomic_fetch_add(&l->p[k]->refs, 1); }
	}
	uint32_t own = own_parts(ci, linking);
	if (!own) return 0;
	piece *p = piece_make(d, ci, own);
	if (!p) return -1;
	for (int k = 0; k < 4; k++) if ((own >> k & 1) && !l->p[k]) { l->p[k] = p; atomic_fetch_add(&p->refs, 1); }
	atomic_fetch_add(&p->refs, 1); piece_put(d, p);	/* frees it if no part took it */
	return 0;
}

/* the numeric type of every location the shader of a stage reads (sc 1) or writes (sc 3): 1 float, 2 int, 3 uint, 0 none; returns the last one + 1 */
static uint32_t interface(const VkGraphicsPipelineCreateInfo *ci, VkShaderStageFlagBits stage, uint32_t sc, uint8_t *num, uint32_t most)
{
	uint32_t n = 0; memset(num, 0, most);
	for (uint32_t i = 0; i < ci->stageCount; i++) {
		const VkShaderModuleCreateInfo *in = find(ci->pStages[i].pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO); const uint32_t *w; size_t nw;
		if (ci->pStages[i].stage != stage) continue;
		if (in) { w = in->pCode; nw = in->codeSize / 4; } else if (!ci->pStages[i].module || !xp_module_code(ci->pStages[i].module, &w, &nw)) continue;
		uint32_t bound = w[3], *at = calloc(bound, sizeof(*at)), *loc = calloc(bound, sizeof(*loc));	/* where an id is defined, its location + 1 */
		for (size_t k = 5; at && loc && k < nw && w[k] >> 16 && k + (w[k] >> 16) <= nw; k += w[k] >> 16) {
			uint32_t op = w[k] & 0xffff;
			if (op == 71 && w[k + 2] == 30 && w[k + 1] < bound) loc[w[k + 1]] = w[k + 3] + 1;	/* OpDecorate Location */
			else if (((op >= 19 && op <= 33) || op == 43) && w[k + (op == 43 ? 2 : 1)] < bound) at[w[k + (op == 43 ? 2 : 1)]] = (uint32_t)k;	/* OpType*, OpConstant */
			else if (op == 59 && w[k + 3] == sc && w[k + 2] < bound && loc[w[k + 2]] && w[k + 1] < bound && at[w[k + 1]]) {	/* OpVariable */
				uint32_t t = w[at[w[k + 1]] + 3], o = loc[w[k + 2]] - 1, many = 1;
				while (t < bound && at[t]) {	/* arrays and matrices take several locations */
					const uint32_t *y = w + at[t]; uint32_t q = y[0] & 0xffff;
					if (q == 24) many *= y[3]; else if (q == 28 && y[3] < bound && at[y[3]]) many *= w[at[y[3]] + 3]; else if (q != 23) break;
					t = y[2];
				}
				if (t >= bound || !at[t]) continue;
				uint8_t v = (w[at[t]] & 0xffff) != 21 ? 1 : w[at[t] + 3] ? 2 : 3;
				for (; many && o < most; many--, o++) { num[o] = v; if (o + 1 > n) n = o + 1; }
			}
		}
		free(at); free(loc);
	}
	return n;
}

/* early: parts may be missing, the pipeline is only made for what the driver compiles into the cache */
static VkResult link_all(xp_device *d, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, const lib *l, int early, const VkAllocationCallbacks *a, VkPipeline *out)
{
	const VkGraphicsPipelineCreateInfo *c[4] = { NULL };
	for (int k = 0; k < 4; k++) if (l->p[k]) c[k] = xp_clone_ci(l->p[k]->c);
	VkGraphicsPipelineCreateInfo m = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	VkPipelineShaderStageCreateInfo st[8]; VkDynamicState dyn[64]; uint32_t nd = 0;
	VkPipelineCreateFlags2 fl = 0; int two = 0;
	xp_dru *x = xp_arena();	/* owns the merged chain */
	if (!x) return VK_ERROR_OUT_OF_HOST_MEMORY;
	const void *head = NULL; VkBaseOutStructure *tail = NULL;
	uint32_t view_mask = 0;
	for (int k = 0; k < 4; k++) {
		if (!c[k]) continue;
		int seen = 0;
		for (int j = 0; j < k; j++) seen |= l->p[j] == l->p[k];
		if (c[k]->renderPass) { m.renderPass = c[k]->renderPass; m.subpass = c[k]->subpass; }
		if (c[k]->layout) m.layout = c[k]->layout;
		if (seen) continue;
		fl |= l->p[k]->flags & ~CALL_ONLY; two |= l->p[k]->flags2;
		for (uint32_t i = 0; i < c[k]->stageCount && m.stageCount < 8; i++) st[m.stageCount++] = c[k]->pStages[i];
		for (uint32_t i = 0; c[k]->pDynamicState && i < c[k]->pDynamicState->dynamicStateCount; i++) {
			uint32_t j; for (j = 0; j < nd && dyn[j] != c[k]->pDynamicState->pDynamicStates[i]; j++);
			if (j == nd && nd < 64) dyn[nd++] = c[k]->pDynamicState->pDynamicStates[i];
		}
	}
	/* the chains: each structure once. Attachment formats are the fragment output's, so that part goes first */
	static const int order[4] = { 3, 2, 1, 0 };
	for (int o = 0; o < 4; o++) {
		int k = order[o];
		if (!c[k]) continue;
		for (const VkBaseInStructure *s = c[k]->pNext; s; s = s->pNext) {
			if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) view_mask |= ((const VkPipelineRenderingCreateInfo *)s)->viewMask;
			if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO || find(head, s->sType)) continue;
			const void *n = xp_chain_one(x, s);
			if (!n) continue;
			if (tail) tail->pNext = (void *)n; else head = n;
			tail = (void *)n;
		}
	}
	VkPipelineRenderingCreateInfo *ri = (void *)find(head, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
	uint8_t num[32]; VkFormat ef[8]; VkPipelineRenderingCreateInfo er; VkPipelineColorBlendAttachmentState ea[8]; VkPipelineColorBlendStateCreateInfo eb; VkPipelineMultisampleStateCreateInfo em;
	static const VkVertexInputBindingDescription eo = { 0, 16, VK_VERTEX_INPUT_RATE_VERTEX }; VkVertexInputAttributeDescription et[32];
	VkPipelineVertexInputStateCreateInfo ev = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &eo, 0, et };
	VkPipelineInputAssemblyStateCreateInfo ei = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
	if (early) {	/* no guesses about what the driver indexes with: it reads as many attachments of the subpass as the blend state names */
		int known = !m.renderPass || xp_rp_colors(m.renderPass, m.subpass) >= 0;
		for (uint32_t i = 0; i < m.stageCount; i++) known &= st[i].stage != VK_SHADER_STAGE_GEOMETRY_BIT;	/* wants its own topology */
		if (!c[2]->pMultisampleState && !(c[3] && c[3]->pMultisampleState)) { if (m.renderPass) known = 0; em = (VkPipelineMultisampleStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT }; }
		if (!known) { xp_dru_free(x); return VK_INCOMPLETE; }
	}
	if (early && !c[3]) {
		static const VkFormat of[4] = { VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_UINT };
		uint32_t n = interface(c[2], VK_SHADER_STAGE_FRAGMENT_BIT, 3, num, 8); for (int i = 0; i < 8; i++) ef[i] = i < (int)n ? of[num[i]] : VK_FORMAT_UNDEFINED;
		for (int i = 0; i < 8; i++) ea[i] = (VkPipelineColorBlendAttachmentState){ .colorWriteMask = 15 };
		eb = (VkPipelineColorBlendStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, m.renderPass ? (uint32_t)xp_rp_colors(m.renderPass, m.subpass) : n, ea };
		if (!m.renderPass) {
			if (!ri) { er = (VkPipelineRenderingCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, head }; head = ri = &er; }
			ri->colorAttachmentCount = n; ri->pColorAttachmentFormats = ef;
			ri->depthAttachmentFormat = c[2]->pDepthStencilState && c[2]->pDepthStencilState->depthTestEnable ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
		}
	}
	if (ri) ri->viewMask = view_mask;
	int own2; fl |= flags_of(ci, &own2); two |= own2; fl &= ~(VkPipelineCreateFlags2)NOT_FOR_LINK;
	VkPipelineCreateFlags2CreateInfo f2 = { VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO, head, fl };
	if (two) head = &f2; else m.flags = (VkPipelineCreateFlags)fl;
	VkPipelineCreationFeedbackCreateInfo fb;
	const VkPipelineCreationFeedbackCreateInfo *afb = find(ci->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO);
	if (afb) { fb = *afb; fb.pipelineStageCreationFeedbackCount = 0; fb.pPipelineStageCreationFeedbacks = NULL; fb.pNext = head; head = &fb; }
	m.pNext = head; m.pStages = st; m.basePipelineIndex = -1;
	if (ci->layout) m.layout = ci->layout;
	if (c[0]) { m.pVertexInputState = c[0]->pVertexInputState; m.pInputAssemblyState = c[0]->pInputAssemblyState; }
	if (c[1]) { m.pTessellationState = c[1]->pTessellationState; m.pViewportState = c[1]->pViewportState; m.pRasterizationState = c[1]->pRasterizationState; }
	if (c[2]) { m.pDepthStencilState = c[2]->pDepthStencilState; m.pMultisampleState = c[2]->pMultisampleState; }
	if (c[3]) { m.pColorBlendState = c[3]->pColorBlendState; if (c[3]->pMultisampleState) m.pMultisampleState = c[3]->pMultisampleState; }
	if (early && !c[0]) {
		static const VkFormat vf[4] = { VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_UINT };
		uint32_t n = interface(c[1], VK_SHADER_STAGE_VERTEX_BIT, 1, num, 32);
		for (uint32_t i = 0; i < n; i++) if (num[i]) et[ev.vertexAttributeDescriptionCount++] = (VkVertexInputAttributeDescription){ i, 0, vf[num[i]], 0 };
		if (!n) ev.vertexBindingDescriptionCount = 0;
		for (uint32_t i = 0; i < m.stageCount; i++) if (st[i].stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) ei.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
		m.pVertexInputState = &ev; m.pInputAssemblyState = &ei;
	}
	if (early && !c[3]) m.pColorBlendState = &eb;
	if (early && !m.pMultisampleState) m.pMultisampleState = &em;
	VkPipelineDynamicStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, nd, dyn };
	if (nd) m.pDynamicState = &ds;
	/* without the app's cache the device's: every later link of the same shaders is then fast */
	VkResult r = xp_create_pipelines(d, cache ? cache : xp_device_cache(d), 1, &m, a, out);
	xp_dru_free(x);
	return r;
}

int xp_gpl_wanted(uint32_t n, const VkGraphicsPipelineCreateInfo *ci)
{
	for (uint32_t i = 0; i < n; i++) {
		int two;
		if ((flags_of(&ci[i], &two) & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) || find(ci[i].pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR)) return 1;
	}
	return 0;
}

VkResult xp_gpl_create(xp_device *d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
	pthread_once(&g_once, init);
	VkResult all = VK_SUCCESS;
	for (uint32_t i = 0; i < n; i++) {
		VkResult r; int two; VkPipelineCreateFlags2 fl = flags_of(&ci[i], &two);
		out[i] = VK_NULL_HANDLE;
		if (!xp_gpl_wanted(1, &ci[i])) r = xp_create_pipelines(d, cache, 1, &ci[i], a, &out[i]);
		else {
			lib *l = calloc(1, sizeof(*l));
			if (!l || gather(d, &ci[i], l)) { if (l) lib_free(d, l); r = VK_ERROR_OUT_OF_HOST_MEMORY; }
			else if (fl & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) {
				const VkPipelineCreationFeedbackCreateInfo *fb = find(ci[i].pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO);
				if (fb) *fb->pPipelineCreationFeedback = (VkPipelineCreationFeedback){ VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT, 0 };
				if (l->p[1] && l->p[2] && (own_parts(&ci[i], 1) & (PR | FS)) && !(fl & VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)) {
					VkPipeline p; if (link_all(d, cache, &ci[i], l, 1, NULL, &p) == VK_SUCCESS) xp_destroy_pipeline(d, p);
				}
				out[i] = (VkPipeline)(uintptr_t)l; xp_map_put(&g_libs, (uint64_t)out[i], l); r = VK_SUCCESS;
			} else { r = link_all(d, cache, &ci[i], l, 0, a, &out[i]); lib_free(d, l); }
		}
		if (r != VK_SUCCESS && all >= 0) all = r;
		if (r != VK_SUCCESS && (fl & VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT)) { for (uint32_t k = i + 1; k < n; k++) out[k] = VK_NULL_HANDLE; break; }
	}
	return all;
}

/* 1: p was a library, now gone */
int xp_gpl_destroy(xp_device *d, VkPipeline p)
{
	pthread_once(&g_once, init);
	lib *l = xp_map_del(&g_libs, (uint64_t)p);
	if (l) lib_free(d, l);
	return !!l;
}
