// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_EXT_depth_range_unrestricted on the A660 (863.1).
// Measured 2026-12-16 (vkexttest depth_range_unrestricted, D32_SFLOAT, viewport depth [0, 2], NDC z 0.75):
//   - fixed-function depth is always clamped to [0, 1], with depth clamp on or off (stored 1.0, want 1.5);
//   - gl_FragCoord.z is not clamped, and depth written by the fragment shader is clamped to the viewport range when
//     depth clamp is on, once the driver no longer clamps that range to [0, 1] itself (blob patch vk863-zclamp,
//     blob-patches/xpeng_blob_patches.py): gl_FragDepth = gl_FragCoord.z with clamp on stores 1.5;
//   - depth clears (load op, vkCmdClearAttachments) store values outside [0, 1] as they are.
//   - (2026-12-24, probe drange / zraw) with a clamp range that starts below 0 every depth becomes that lower end, so the
//     patch leaves the lower end at 0: negative depth is stored as 0, by the variants as by the app's own pipelines.
// So a draw into float depth whose viewport depth range goes above 1 uses a variant of its pipeline: depth clamp on, clipping as
// the app had it (VkPipelineRasterizationDepthClipStateCreateInfoEXT), and the fragment shader writing
// gl_FragCoord.z to gl_FragDepth unless it writes depth itself. The variant runs late Z, so it is made (and bound)
// only when such a viewport is in use; every other draw keeps the app's pipeline. Pipelines that might need a
// variant keep a deep copy of their create info (known structures only: anything else, no variant).
#include "xpvk.h"
#include "spv.h"
#include <stdlib.h>
#include <string.h>

typedef struct blk { struct blk *next; } blk;
struct xp_dru {
	VkGraphicsPipelineCreateInfo ci;
	int fs;			/* index of the fragment stage */
	const void *fs_next_nosmci;	/* the fragment stage's pNext without inline module code */
	int static_out;		/* static viewports out of [0, 1]: the variant is always used */
	blk *mem;
	int bad;
};

static void *dup(struct xp_dru *x, const void *p, size_t n)
{
	if (!p || !n) return NULL;
	blk *b = malloc(sizeof(blk) + n);
	if (!b) { x->bad = 1; return NULL; }
	b->next = x->mem; x->mem = b;
	memcpy(b + 1, p, n);
	return b + 1;
}

/* deep copy of a pNext chain; skip_smci leaves out inline shader module code */
static const void *chain_n(struct xp_dru *x, const void *in, int skip_smci, int max)
{
	const void *head = NULL; VkBaseOutStructure **tail = (VkBaseOutStructure **)&head;
	for (const VkBaseInStructure *s = in; s && max--; s = s->pNext) {
		size_t sz;
		switch (s->sType) {
		case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: sz = sizeof(VkPipelineRenderingCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO: sz = sizeof(VkPipelineCreateFlags2CreateInfo); break;
		case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO: sz = sizeof(VkRenderingAttachmentLocationInfo); break;
		case VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO: sz = sizeof(VkRenderingInputAttachmentIndexInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO: sz = sizeof(VkPipelineRobustnessCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO: sz = sizeof(VkPipelineVertexInputDivisorStateCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO: sz = sizeof(VkPipelineTessellationDomainOriginStateCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT: sz = sizeof(VkPipelineViewportDepthClipControlCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT: sz = sizeof(VkPipelineRasterizationDepthClipStateCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO: sz = sizeof(VkPipelineRasterizationLineStateCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT: sz = sizeof(VkPipelineRasterizationProvokingVertexStateCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT: sz = sizeof(VkPipelineRasterizationStateStreamCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT: sz = sizeof(VkPipelineColorWriteCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_ADVANCED_STATE_CREATE_INFO_EXT: sz = sizeof(VkPipelineColorBlendAdvancedStateCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO: sz = sizeof(VkPipelineShaderStageRequiredSubgroupSizeCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR: sz = sizeof(VkPipelineFragmentShadingRateStateCreateInfoKHR); break;
		case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT: sz = sizeof(VkPipelineRasterizationConservativeStateCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO: if (skip_smci) continue; sz = sizeof(VkShaderModuleCreateInfo); break;
		case VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT: sz = sizeof(VkPipelineSampleLocationsStateCreateInfoEXT); break;
		case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: sz = sizeof(VkAttachmentSampleCountInfoAMD); break;
		case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO: continue;	/* output only */
		case VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT: case VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR: continue;	/* gpl.c */
		default: x->bad = 1; return NULL;
		}
		VkBaseOutStructure *c = dup(x, s, sz);
		if (!c) return NULL;
		switch (s->sType) {
		case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
			VkPipelineRenderingCreateInfo *r = (void *)c;
			r->pColorAttachmentFormats = dup(x, r->pColorAttachmentFormats, r->colorAttachmentCount * sizeof(VkFormat));
			break;
		}
		case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO: {
			VkRenderingAttachmentLocationInfo *r = (void *)c;
			r->pColorAttachmentLocations = dup(x, r->pColorAttachmentLocations, r->colorAttachmentCount * 4);
			break;
		}
		case VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO: {
			VkRenderingInputAttachmentIndexInfo *r = (void *)c;
			r->pColorAttachmentInputIndices = dup(x, r->pColorAttachmentInputIndices, r->colorAttachmentCount * 4);
			r->pDepthInputAttachmentIndex = dup(x, r->pDepthInputAttachmentIndex, 4);
			r->pStencilInputAttachmentIndex = dup(x, r->pStencilInputAttachmentIndex, 4);
			break;
		}
		case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO: {
			VkPipelineVertexInputDivisorStateCreateInfo *r = (void *)c;
			r->pVertexBindingDivisors = dup(x, r->pVertexBindingDivisors, r->vertexBindingDivisorCount * sizeof(*r->pVertexBindingDivisors));
			break;
		}
		case VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT: {
			VkPipelineColorWriteCreateInfoEXT *r = (void *)c;
			r->pColorWriteEnables = dup(x, r->pColorWriteEnables, r->attachmentCount * sizeof(VkBool32));
			break;
		}
		case VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT: {
			VkPipelineSampleLocationsStateCreateInfoEXT *r = (void *)c;
			r->sampleLocationsInfo.pSampleLocations = dup(x, r->sampleLocationsInfo.pSampleLocations, r->sampleLocationsInfo.sampleLocationsCount * sizeof(VkSampleLocationEXT));
			break;
		}
		case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: {
			VkAttachmentSampleCountInfoAMD *r = (void *)c;
			r->pColorAttachmentSamples = dup(x, r->pColorAttachmentSamples, r->colorAttachmentCount * sizeof(*r->pColorAttachmentSamples));
			break;
		}
		case VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO: {
			VkShaderModuleCreateInfo *r = (void *)c;
			r->pCode = dup(x, r->pCode, r->codeSize);
			break;
		}
		default: break;
		}
		c->pNext = NULL; *tail = c; tail = &c->pNext;
	}
	return head;
}
static const void *chain(struct xp_dru *x, const void *in, int skip_smci) { return chain_n(x, in, skip_smci, -1); }
xp_dru *xp_arena(void) { return calloc(1, sizeof(struct xp_dru)); }
const void *xp_chain_one(xp_dru *x, const VkBaseInStructure *s) { return chain_n(x, s, 0, 1); }

#define DUPS(field, type) do { if (ci->field) { type *t = dup(x, ci->field, sizeof(type)); if (t) t->pNext = chain(x, ci->field->pNext, 0); x->ci.field = t; } } while (0)

/* below 0 the hardware clamps to 0 whatever it is told, with the variant and without (drange probe): only depth above 1 needs it */
int xp_dru_out(const VkViewport *v) { return v->minDepth > 1.0f || v->maxDepth > 1.0f; }

xp_dru *xp_dru_clone(const xp_device *d, const VkGraphicsPipelineCreateInfo *ci)
{
	if (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR || !ci->pRasterizationState || ci->stageCount > 8) return NULL;
	int fs = -1, tess = 0;
	for (uint32_t i = 0; i < ci->stageCount; i++) {
		if (ci->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = i;
		tess |= ci->pStages[i].stage & (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT);
	}
	if (fs < 0) return NULL;
	int dyn_vp = 0, dyn_discard = 0;
	if (ci->pDynamicState)
		for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++) {
			VkDynamicState s = ci->pDynamicState->pDynamicStates[i];
			dyn_vp |= s == VK_DYNAMIC_STATE_VIEWPORT || s == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT;
			dyn_discard |= s == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
		}
	if (ci->pRasterizationState->rasterizerDiscardEnable && !dyn_discard) return NULL;
	/* depthClampZeroOne: a clamping pipeline clamps to [0, 1] anyway (ext.c) */
	if (d->zero_one && ci->pRasterizationState->depthClampEnable) return NULL;
	/* only float depth keeps values outside [0, 1] */
	if (ci->renderPass) { if (!xp_rp_float_depth(ci->renderPass, ci->subpass)) return NULL; }
	else {
		VkFormat df = VK_FORMAT_UNDEFINED;
		for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
			if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) df = ((const VkPipelineRenderingCreateInfo *)s)->depthAttachmentFormat;
		if (df != VK_FORMAT_D32_SFLOAT && df != VK_FORMAT_D32_SFLOAT_S8_UINT) return NULL;
	}
	if (!ci->pDepthStencilState) return NULL;
	int static_out = 0;
	if (!dyn_vp) {
		const VkPipelineViewportStateCreateInfo *v = ci->pViewportState;
		for (uint32_t i = 0; v && v->pViewports && i < v->viewportCount; i++)
			static_out |= xp_dru_out(&v->pViewports[i]);
		if (!static_out) return NULL;
	}
	(void)tess;
	xp_dru *x = xp_ci_clone(ci);
	if (x) x->static_out = static_out;
	return x;
}

/* a deep copy of a graphics pipeline's create info (known structures only, else NULL); it must have a fragment stage */
static xp_dru *clone(const VkGraphicsPipelineCreateInfo *ci, int need_fs)
{
	if (ci->stageCount > 8) return NULL;
	int fs = -1, tess = 0;
	for (uint32_t i = 0; i < ci->stageCount; i++) {
		if (ci->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = i;
		tess |= ci->pStages[i].stage & (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT);
	}
	if (fs < 0 && need_fs) return NULL;
	struct xp_dru *x = calloc(1, sizeof(*x));
	if (!x) return NULL;
	x->ci = *ci; x->fs = fs;
	x->ci.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
	x->ci.basePipelineHandle = VK_NULL_HANDLE; x->ci.basePipelineIndex = -1;
	x->ci.pNext = chain(x, ci->pNext, 0);
	VkPipelineShaderStageCreateInfo *st = dup(x, ci->pStages, ci->stageCount * sizeof(*st));
	x->ci.pStages = st;
	for (uint32_t i = 0; st && i < ci->stageCount; i++) {
		st[i].pNext = chain(x, ci->pStages[i].pNext, 0);
		if ((int)i == fs) x->fs_next_nosmci = chain(x, ci->pStages[i].pNext, 1);
		st[i].pName = dup(x, ci->pStages[i].pName, strlen(ci->pStages[i].pName) + 1);
		const VkSpecializationInfo *si = ci->pStages[i].pSpecializationInfo;
		if (si) {
			VkSpecializationInfo *s2 = dup(x, si, sizeof(*si));
			if (s2) { s2->pMapEntries = dup(x, si->pMapEntries, si->mapEntryCount * sizeof(*si->pMapEntries)); s2->pData = dup(x, si->pData, si->dataSize); }
			st[i].pSpecializationInfo = s2;
		}
	}
	if (ci->pVertexInputState) {
		VkPipelineVertexInputStateCreateInfo *t = dup(x, ci->pVertexInputState, sizeof(*t));
		if (t) {
			t->pNext = chain(x, t->pNext, 0);
			t->pVertexBindingDescriptions = dup(x, t->pVertexBindingDescriptions, t->vertexBindingDescriptionCount * sizeof(*t->pVertexBindingDescriptions));
			t->pVertexAttributeDescriptions = dup(x, t->pVertexAttributeDescriptions, t->vertexAttributeDescriptionCount * sizeof(*t->pVertexAttributeDescriptions));
		}
		x->ci.pVertexInputState = t;
	}
	DUPS(pInputAssemblyState, VkPipelineInputAssemblyStateCreateInfo);
	if (tess) DUPS(pTessellationState, VkPipelineTessellationStateCreateInfo); else x->ci.pTessellationState = NULL;
	if (ci->pViewportState) {
		VkPipelineViewportStateCreateInfo *t = dup(x, ci->pViewportState, sizeof(*t));
		if (t) {
			t->pNext = chain(x, t->pNext, 0);
			t->pViewports = dup(x, t->pViewports, t->viewportCount * sizeof(VkViewport));
			t->pScissors = dup(x, t->pScissors, t->scissorCount * sizeof(VkRect2D));
		}
		x->ci.pViewportState = t;
	}
	DUPS(pRasterizationState, VkPipelineRasterizationStateCreateInfo);
	if (ci->pMultisampleState) {
		VkPipelineMultisampleStateCreateInfo *t = dup(x, ci->pMultisampleState, sizeof(*t));
		if (t) {
			t->pNext = chain(x, t->pNext, 0);
			t->pSampleMask = dup(x, t->pSampleMask, (t->rasterizationSamples + 31) / 32 * sizeof(VkSampleMask));
		}
		x->ci.pMultisampleState = t;
	}
	DUPS(pDepthStencilState, VkPipelineDepthStencilStateCreateInfo);
	if (ci->pColorBlendState) {
		VkPipelineColorBlendStateCreateInfo *t = dup(x, ci->pColorBlendState, sizeof(*t));
		if (t) {
			t->pNext = chain(x, t->pNext, 0);
			t->pAttachments = dup(x, t->pAttachments, t->attachmentCount * sizeof(*t->pAttachments));
		}
		x->ci.pColorBlendState = t;
	}
	if (ci->pDynamicState) {
		VkPipelineDynamicStateCreateInfo *t = dup(x, ci->pDynamicState, sizeof(*t));
		if (t) { t->pNext = chain(x, t->pNext, 0); t->pDynamicStates = dup(x, t->pDynamicStates, t->dynamicStateCount * sizeof(VkDynamicState)); }
		x->ci.pDynamicState = t;
	}
	if (x->bad) { xp_dru_free(x); return NULL; }
	return x;
}
xp_dru *xp_ci_clone(const VkGraphicsPipelineCreateInfo *ci) { return clone(ci, 1); }

/* Only what the parts use: every other pointer of ci may be garbage. Dynamic states of other parts are ignored too. */
xp_dru *xp_ci_clone_parts(const VkGraphicsPipelineCreateInfo *ci, uint32_t parts)
{
	int vi = !!(parts & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT), pr = !!(parts & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT),
	    fs = !!(parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT), fo = !!(parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);
	VkGraphicsPipelineCreateInfo c = *ci; VkPipelineShaderStageCreateInfo st[8]; uint32_t n = 0;
	for (uint32_t i = 0; (pr || fs) && i < ci->stageCount; i++) {
		if (n == 8) return NULL;
		if (ci->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT ? fs : pr) st[n++] = ci->pStages[i];
	}
	c.stageCount = n; c.pStages = st;
	if (!vi) { c.pVertexInputState = NULL; c.pInputAssemblyState = NULL; }
	if (!pr) { c.pTessellationState = NULL; c.pViewportState = NULL; c.pRasterizationState = NULL; }
	if (!fs) c.pDepthStencilState = NULL;
	if (!fs && !fo) c.pMultisampleState = NULL;
	if (!fo) c.pColorBlendState = NULL;
	if (!pr && !fs) c.layout = VK_NULL_HANDLE;
	if (!pr && !fs && !fo) c.renderPass = VK_NULL_HANDLE;
	/* sample mask, viewports: read only where they are not dynamic */
	VkPipelineViewportStateCreateInfo vp; VkPipelineMultisampleStateCreateInfo ms;
	for (uint32_t i = 0; c.pDynamicState && i < c.pDynamicState->dynamicStateCount; i++) {
		VkDynamicState d = c.pDynamicState->pDynamicStates[i];
		if (c.pViewportState && (d == VK_DYNAMIC_STATE_VIEWPORT || d == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT || d == VK_DYNAMIC_STATE_SCISSOR || d == VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT)) {
			if (c.pViewportState != &vp) { vp = *c.pViewportState; c.pViewportState = &vp; }
			if (d == VK_DYNAMIC_STATE_VIEWPORT || d == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) vp.pViewports = NULL; else vp.pScissors = NULL;
		}
		if (c.pMultisampleState && d == VK_DYNAMIC_STATE_SAMPLE_MASK_EXT) { ms = *c.pMultisampleState; ms.pSampleMask = NULL; c.pMultisampleState = &ms; }
	}
	/* formats belong to the fragment output (a rendering info elsewhere gives the view mask only, its pointers may be garbage) */
	VkPipelineRenderingCreateInfo ri; VkBaseOutStructure *link = NULL, *old = NULL;
	if (!fo) {
		const VkBaseInStructure *s = ci->pNext, *prev = NULL;
		for (; s && s->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO; s = s->pNext) prev = s;
		if (s) {
			uint32_t vm = ((const VkPipelineRenderingCreateInfo *)s)->viewMask;
			ri = (VkPipelineRenderingCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, s->pNext, vm };
			if (prev) { link = (void *)prev; old = (void *)s; link->pNext = (void *)&ri; } else c.pNext = &ri;
		}
	}
	xp_dru *x = clone(&c, 0);
	if (link) link->pNext = old;
	return x;
}

void xp_dru_free(xp_dru *x)
{
	if (!x) return;
	for (blk *b = x->mem, *n; b; b = n) { n = b->next; free(b); }
	free(x);
}

int xp_dru_static(const xp_dru *x) { return x->static_out; }
const VkGraphicsPipelineCreateInfo *xp_clone_ci(const xp_dru *x) { return &x->ci; }
const void *xp_clone_fs_next(const xp_dru *x) { return x->fs_next_nosmci; }
const VkPipelineShaderStageCreateInfo *xp_dru_fs(const xp_dru *x) { return &x->ci.pStages[x->fs]; }

void xp_dru_build(const xp_dru *x, VkShaderModule fs_module, xp_dru_ci *v)
{
	v->ci = x->ci;
	memcpy(v->st, x->ci.pStages, x->ci.stageCount * sizeof(v->st[0]));
	if (fs_module) { v->st[x->fs].module = fs_module; v->st[x->fs].pNext = x->fs_next_nosmci; }
	v->ci.pStages = v->st;
	v->rs = *x->ci.pRasterizationState;
	int have_clip = 0;
	for (const VkBaseInStructure *s = v->rs.pNext; s; s = s->pNext)
		have_clip |= s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
	if (!have_clip) {	/* clipping as the app had it: on unless it clamped */
		v->dc = (VkPipelineRasterizationDepthClipStateCreateInfoEXT){ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
			v->rs.pNext, 0, !v->rs.depthClampEnable };
		v->rs.pNext = &v->dc;
	}
	v->rs.depthClampEnable = VK_TRUE;
	v->ci.pRasterizationState = &v->rs;
}

/* ---- the fragment shader pass: gl_FragDepth = gl_FragCoord.z before every return of the entry point ---- */
enum { OpEntryPoint = 15, OpExecutionMode = 16, OpTypeFloat = 22, OpTypeVector = 23, OpTypePointer = 32,
       OpFunction = 54, OpVariable = 59, OpLoad = 61, OpStore = 62, OpDecorate = 71,
       OpCompositeExtract = 81, OpReturn = 253, DecBuiltIn = 11, BuiltInFragCoord = 15, BuiltInFragDepth = 22,
       ModeDepthReplacing = 12, ModelFragment = 4, ScInput = 1, ScOutput = 3 };

typedef struct { uint32_t *w; size_t n, cap; int bad; } obuf;
static void put(obuf *o, const uint32_t *w, size_t n)
{
	if (o->n + n > o->cap) {
		size_t c = (o->cap ? o->cap * 2 : 1024) + n;
		uint32_t *t = realloc(o->w, c * 4);
		if (!t) { o->bad = 1; return; }
		o->w = t; o->cap = c;
	}
	memcpy(o->w + o->n, w, n * 4); o->n += n;
}
#define PUT(...) do { uint32_t _w[] = { __VA_ARGS__ }; put(&o, _w, sizeof(_w) / 4); } while (0)

static int is_decl(uint32_t op) { return (op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == OpVariable || op == 1 /* OpUndef */; }

int xpvk_add_frag_depth(const uint32_t *code, size_t nw, const char *entry, uint32_t **out, size_t *outn)
{
	if (nw < 5 || code[0] != 0x07230203) return -1;
	uint32_t bound = code[3];
	size_t ep = 0, last_ep = 0, first_decl = 0, first_fn = 0;
	uint32_t main_id = 0, fc = 0, f32 = 0, v4 = 0, p_in_v4 = 0, p_out_f32 = 0, fc_in_iface = 0;
	/* pass 1 */
	for (size_t i = 5; i < nw;) {
		uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
		if (!wc || i + wc > nw) return -1;
		const uint32_t *w = code + i;
		if (op == OpEntryPoint) {
			last_ep = i;
			if (w[1] == ModelFragment && !strcmp((const char *)(w + 3), entry)) { ep = i; main_id = w[2]; }
		} else if (op == OpDecorate && wc >= 4 && w[2] == DecBuiltIn) {
			if (w[3] == BuiltInFragDepth) return 0;	/* writes depth itself */
			if (w[3] == BuiltInFragCoord) fc = w[1];
		} else if (!first_decl && is_decl(op)) first_decl = i;
		if (op == OpFunction && !first_fn) first_fn = i;
		if (first_fn) { i += wc; continue; }
		if (op == OpTypeFloat && wc >= 3 && w[2] == 32 && !f32) f32 = w[1];
		else if (op == OpTypeVector && w[2] == f32 && f32 && w[3] == 4 && !v4) v4 = w[1];
		else if (op == OpTypePointer && w[2] == ScInput && w[3] == v4 && v4 && !p_in_v4) p_in_v4 = w[1];
		else if (op == OpTypePointer && w[2] == ScOutput && w[3] == f32 && f32 && !p_out_f32) p_out_f32 = w[1];
		i += wc;
	}
	if (!ep || !first_decl || !first_fn) return -1;
	/* an existing FragCoord: the vector and component types come from its declaration */
	if (fc) {
		uint32_t pt = 0;
		for (size_t i = 5; i < first_fn; i += code[i] >> 16)
			if ((code[i] & 0xffff) == OpVariable && code[i + 2] == fc) pt = code[i + 1];
		uint32_t vt = 0;
		for (size_t i = 5; i < first_fn && pt; i += code[i] >> 16)
			if ((code[i] & 0xffff) == OpTypePointer && code[i + 1] == pt) vt = code[i + 3];
		uint32_t ct = 0;
		for (size_t i = 5; i < first_fn && vt; i += code[i] >> 16)
			if ((code[i] & 0xffff) == OpTypeVector && code[i + 1] == vt) ct = code[i + 2];
		if (!vt || !ct) return -1;
		v4 = vt; f32 = ct; p_out_f32 = 0;
		for (size_t i = 5; i < first_fn; i += code[i] >> 16)
			if ((code[i] & 0xffff) == OpTypePointer && code[i + 2] == ScOutput && code[i + 3] == f32) { p_out_f32 = code[i + 1]; break; }
		uint32_t wc = code[ep] >> 16;
		size_t sl = strlen((const char *)(code + ep + 3)) / 4 + 1;
		for (size_t k = 3 + sl; k < wc; k++) fc_in_iface |= code[ep + k] == fc;
	}
	uint32_t n_f32 = 0, n_v4 = 0, n_pin = 0, n_fc = 0, n_pout = 0, fd = bound++;
	if (!f32) f32 = n_f32 = bound++;
	if (!fc) {
		if (!v4) v4 = n_v4 = bound++;
		if (!p_in_v4) p_in_v4 = n_pin = bound++;
		fc = n_fc = bound++;
	}
	if (!p_out_f32) p_out_f32 = n_pout = bound++;

	int add_fc = n_fc || !fc_in_iface;
	uint32_t cur_fn = 0;
	obuf o = { 0 };
	put(&o, code, 5);
	for (size_t i = 5; i < nw;) {
		uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
		const uint32_t *w = code + i;
		if (i == first_decl) {	/* end of the annotations */
			PUT((4u << 16) | OpDecorate, fd, DecBuiltIn, BuiltInFragDepth);
			if (n_fc) PUT((4u << 16) | OpDecorate, fc, DecBuiltIn, BuiltInFragCoord);
		}
		if (i == first_fn) {	/* new globals */
			if (n_f32) PUT((3u << 16) | OpTypeFloat, f32, 32);
			if (n_v4) PUT((4u << 16) | OpTypeVector, v4, f32, 4);
			if (n_pin) PUT((4u << 16) | OpTypePointer, p_in_v4, ScInput, v4);
			if (n_fc) PUT((4u << 16) | OpVariable, p_in_v4, fc, ScInput);
			if (n_pout) PUT((4u << 16) | OpTypePointer, p_out_f32, ScOutput, f32);
			PUT((4u << 16) | OpVariable, p_out_f32, fd, ScOutput);
		}
		if (op == OpFunction) cur_fn = w[2];
		if (i == ep) {
			uint32_t hdr = ((wc + 1 + add_fc) << 16) | OpEntryPoint;
			put(&o, &hdr, 1); put(&o, w + 1, wc - 1);
			put(&o, &fd, 1);
			if (add_fc) put(&o, &fc, 1);
		} else if (op == OpReturn && cur_fn == main_id) {
			uint32_t t = bound++, z = bound++;
			PUT((4u << 16) | OpLoad, v4, t, fc);
			PUT((5u << 16) | OpCompositeExtract, f32, z, t, 2);
			PUT((3u << 16) | OpStore, fd, z);
			put(&o, w, wc);
		} else put(&o, w, wc);
		if (i == last_ep) PUT((3u << 16) | OpExecutionMode, main_id, ModeDepthReplacing);
		i += wc;
	}
	if (o.bad) { free(o.w); return -1; }
	o.w[3] = bound;
	*out = o.w; *outn = o.n;
	return 1;
}
