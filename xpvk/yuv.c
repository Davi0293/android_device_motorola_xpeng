// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_QCOM_ycbcr_degamma on the A660. The 863.1 driver reports the feature and ignores the flags (probe degamma,
// 2026-12-24: same descriptor, same picture). The curve itself is in the hardware: SRGB in word 0 of the texture
// descriptor puts it on every component before the filter, so
//   - luma and chroma together: that bit in the image view, from where every way of writing a descriptor takes it;
//   - luma or chroma alone: no bit does that, so the shader puts the curve on the component after the sample. The
//     conversion is undone for that component only: out = rgb + column * (curve(raw) - raw). With a linear filter the
//     curve comes after the filter here, not before it.
// Nothing here runs for devices without the extension.
#include "xpvk.h"
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { YUV_ON = 1, YUV_Y = 2, YUV_C = 4, YUV_MODEL = 8 /* 3 bits */, YUV_NARROW = 64, YUV_SHADER = 128 };
enum { VIEW_DESC = 0x330, TEX_SRGB = 4 };	/* driver build of xp_a6xx_ok */
static xp_map g_conv, g_samp;	/* conversion / sampler -> the bits above */
__attribute__((constructor)) static void init(void) { xp_map_init(&g_conv); xp_map_init(&g_samp); }

static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateSamplerYcbcrConversion(VkDevice dev, const VkSamplerYcbcrConversionCreateInfo *ci, const VkAllocationCallbacks *a, VkSamplerYcbcrConversion *out)
{
	xp_device *d = xp_dev_of(dev); VkResult r = d->CreateSamplerYcbcrConversion(dev, ci, a, out);
	if (r) return r;
	uintptr_t m = 0;
	for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_YCBCR_DEGAMMA_CREATE_INFO_QCOM) {
		const VkSamplerYcbcrConversionYcbcrDegammaCreateInfoQCOM *g = (const void *)s;
		m = (g->enableYDegamma ? YUV_Y : 0) | (g->enableCbCrDegamma ? YUV_C : 0);
	}
	if (m) {
		m |= YUV_ON | (uintptr_t)ci->ycbcrModel * YUV_MODEL | (ci->ycbcrRange == VK_SAMPLER_YCBCR_RANGE_ITU_NARROW ? YUV_NARROW : 0);
		if (!xp_a6xx_ok || (m & (YUV_Y | YUV_C)) != (YUV_Y | YUV_C)) m |= YUV_SHADER;
		xp_map_put(&g_conv, (uint64_t)*out, (void *)m);
	}
	return r;
}
static VKAPI_ATTR void VKAPI_CALL xp_DestroySamplerYcbcrConversion(VkDevice dev, VkSamplerYcbcrConversion c, const VkAllocationCallbacks *a) { if (c) xp_map_del(&g_conv, (uint64_t)c); xp_dev_of(dev)->DestroySamplerYcbcrConversion(dev, c, a); }

static uintptr_t mode_of(const void *next)
{
	for (const VkBaseInStructure *s = next; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO)
		return (uintptr_t)xp_map_get(&g_conv, (uint64_t)((const VkSamplerYcbcrConversionInfo *)s)->conversion);
	return 0;
}
static VKAPI_ATTR VkResult VKAPI_CALL xp_CreateSampler(VkDevice dev, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *out)
{
	xp_device *d = xp_dev_of(dev); VkResult r = d->CreateSampler(dev, ci, a, out); uintptr_t m = r ? 0 : mode_of(ci->pNext);
	if (m) xp_map_put(&g_samp, (uint64_t)*out, (void *)m);
	return r;
}
static VKAPI_ATTR void VKAPI_CALL xp_DestroySampler(VkDevice dev, VkSampler s, const VkAllocationCallbacks *a) { if (s) xp_map_del(&g_samp, (uint64_t)s); xp_dev_of(dev)->DestroySampler(dev, s, a); }

void xp_yuv_view(const VkImageViewCreateInfo *ci, VkImageView v)
{
	uintptr_t m = mode_of(ci->pNext);
	if (m && !(m & YUV_SHADER)) *(uint32_t *)((char *)(uintptr_t)v + VIEW_DESC) |= TEX_SRGB;
}
uint32_t xp_yuv_sampler(VkSampler s) { uintptr_t m = (uintptr_t)xp_map_get(&g_samp, (uint64_t)s); return m & YUV_SHADER ? (uint32_t)m : 0; }

PFN_vkVoidFunction xp_yuv_proc(const char *n)
{
	if (!strcmp(n, "vkCreateSamplerYcbcrConversion") || !strcmp(n, "vkCreateSamplerYcbcrConversionKHR")) return (PFN_vkVoidFunction)xp_CreateSamplerYcbcrConversion;
	if (!strcmp(n, "vkDestroySamplerYcbcrConversion") || !strcmp(n, "vkDestroySamplerYcbcrConversionKHR")) return (PFN_vkVoidFunction)xp_DestroySamplerYcbcrConversion;
	if (!strcmp(n, "vkCreateSampler")) return (PFN_vkVoidFunction)xp_CreateSampler;
	if (!strcmp(n, "vkDestroySampler")) return (PFN_vkVoidFunction)xp_DestroySampler;
	return NULL;
}

/* ---------------- the shader ---------------- */

enum { OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpFunctionCall = 57, OpSample = 87, OpSampleLod = 88, OpFAdd = 129, OpFSub = 131, OpFMul = 133, OpSelect = 169,
       OpFOrdLessThanEqual = 188, OpFunctionEnd = 56, OpVectorTimesScalar = 142, OpDot = 148, OpVectorShuffle = 79, OpConstantComposite = 44, GlslPow = 26 };

/* raw component k (0 Y, 1 Cb, 2 Cr) = dot(a[k], rgb) + b[k]; column c[k] = how rgb moves with it */
static void model(uint32_t m, float a[3][3], float b[3], float c[3][3])
{
	static const float kr[] = { 0, 0, .2126f, .299f, .2627f }, kb[] = { 0, 0, .0722f, .114f, .0593f };
	uint32_t id = m / YUV_MODEL & 7; int narrow = m & YUV_NARROW;
	float ys = narrow ? 219 / 255.f : 1, cs = narrow ? 224 / 255.f : 1, yo = narrow ? 16 / 255.f : 0, co = 128 / 255.f;
	memset(a, 0, 36); memset(c, 0, 36);
	if (id < 2 || id > 4) {	/* identity: G is Y, B is Cb, R is Cr; the first one leaves the range alone too */
		static const int at[3] = { 1, 2, 0 };
		for (int k = 0; k < 3; k++) { float s = !id ? 1 : k ? cs : ys; a[k][at[k]] = s; c[k][at[k]] = 1 / s; b[k] = !id ? 0 : k ? co : yo; }
		return;
	}
	float R = kr[id], B = kb[id], G = 1 - R - B, y[3] = { R, G, B };
	for (int i = 0; i < 3; i++) {
		a[0][i] = y[i] * ys; a[1][i] = ((i == 2) - y[i]) / (2 * (1 - B)) * cs; a[2][i] = ((i == 0) - y[i]) / (2 * (1 - R)) * cs;
		c[0][i] = 1 / ys;
	}
	c[1][1] = -2 * B * (1 - B) / G / cs; c[1][2] = 2 * (1 - B) / cs; c[2][0] = 2 * (1 - R) / cs; c[2][1] = -2 * R * (1 - R) / G / cs;
	b[0] = yo; b[1] = b[2] = co;
}

/* the entry of t whose image a pointer or sampled image comes from, -1 if none or unclear */
static int source(const spv_mod *m, uint32_t id, const xp_yuv *t, int n, int depth)
{
	const spv_inst *i = spv_def(m, id); if (!i || depth > 8) return -1;
	uint32_t op = SPV_OP(*i);
	if (op == SpvOpLoad || op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain || op == SpvOpCopyObject) return source(m, i->w[3], t, n, depth + 1);
	if (op == SpvOpVariable) {
		uint32_t s, b; if (!spv_decoration(m, id, SpvDecDescriptorSet, &s) || !spv_decoration(m, id, SpvDecBinding, &b)) return -1;
		for (int k = 0; k < n; k++) if (t[k].set == s && t[k].binding == b) return k;
	}
	if (op == SpvOpFunctionParameter) {	/* what every call passes */
		int at = i - m->ins, par = 0, r = -2; while (SPV_OP(m->ins[--at]) != SpvOpFunction) par += SPV_OP(m->ins[at]) == SpvOpFunctionParameter;
		for (int k = m->first_fn; k < m->nins; k++) if (SPV_OP(m->ins[k]) == OpFunctionCall && m->ins[k].w[3] == m->ins[at].w[2]) { int q = source(m, m->ins[k].w[4 + par], t, n, depth + 1); if (r != -2 && q != r) return -1; r = q; }
		return r < 0 ? -1 : r;
	}
	return -1;
}

static uint32_t constant(spv_mod *m, spv_edit *e, uint32_t f32, float v) { uint32_t id = spv_new_id(m), w; memcpy(&w, &v, 4); spv_emitv(&e->globals, SpvOpConstant, 3, f32, id, w); return id; }
static uint32_t global_type(spv_mod *m, spv_edit *e, uint32_t op, uint32_t a, uint32_t b)
{
	for (int i = m->first_type; i < m->first_fn; i++) { const uint32_t *w = m->ins[i].w; if (SPV_OP(m->ins[i]) == op && (op == SpvOpTypeBool || w[2] == a) && (op != SpvOpTypeVector || w[3] == b)) return w[1]; }
	uint32_t id = spv_new_id(m); spv_emitv(&e->globals, op, op == SpvOpTypeBool ? 1 : 3, id, a, b); return id;
}

int xpvk_yuv(const uint32_t *code, size_t nw, const xp_yuv *t, int n, uint32_t **out, size_t *outn)
{
	spv_mod m; if (spv_parse(&m, code, nw)) return -1;
	spv_edit e; spv_edit_init(&e, &m); int found = 0, end = m.nins;
	uint32_t f32 = 0, v3 = 0, boolt = 0, glsl = 0, c0 = 0, c1 = 0, c2 = 0, c3 = 0, c4 = 0;
	for (int i = m.first_fn; i < end; i++) {
		uint32_t op = SPV_OP(m.ins[i]), *w = m.ins[i].w; int k;
		if ((op != OpSample && op != OpSampleLod) || (k = source(&m, w[3], t, n, 0)) < 0) continue;
		const spv_inst *vt = spv_def(&m, w[1]), *ft = vt && SPV_OP(*vt) == SpvOpTypeVector ? spv_def(&m, vt->w[2]) : NULL;
		if (!ft || SPV_OP(*ft) != SpvOpTypeFloat || ft->w[2] != 32) continue;
		if (!found++) {
			f32 = ft->w[1]; v3 = global_type(&m, &e, SpvOpTypeVector, f32, 3); boolt = global_type(&m, &e, SpvOpTypeBool, 0, 0);
			c0 = constant(&m, &e, f32, .04045f); c1 = constant(&m, &e, f32, 1 / 12.92f); c2 = constant(&m, &e, f32, 1 / 1.055f); c3 = constant(&m, &e, f32, .055f / 1.055f); c4 = constant(&m, &e, f32, 2.4f);
			for (int j = 0; j < m.first_type; j++) {
				if (SPV_OP(m.ins[j]) == OpExtInstImport && !strncmp((const char *)(m.ins[j].w + 2), "GLSL.std.450", 13)) glsl = m.ins[j].w[1];
				if (SPV_OP(m.ins[j]) == OpMemoryModel && !glsl) {
					uint32_t s[5] = { glsl = spv_new_id(&m) }; memcpy(s + 1, "GLSL.std.450\0\0\0", 16);
					spv_emit(&e.repl[j], OpExtInstImport, 5, s); spv_emitv(&e.repl[j], OpMemoryModel, 2, m.ins[j].w[1], m.ins[j].w[2]);
				}
			}
		}
		float A[3][3], b[3], C[3][3]; model(t[k].mode, A, b, C);
		spv_buf *o = &e.repl[i]; uint32_t v4 = w[1], res = w[2], raw = spv_new_id(&m), rgb = spv_new_id(&m), sum = rgb;
#define N (id = spv_new_id(&m))
		uint32_t id; w[2] = raw; spv_emit(o, op, SPV_WC(m.ins[i]) - 1, w + 1);
		spv_emitv(o, OpVectorShuffle, 7, v3, rgb, raw, raw, 0, 1, 2);
		for (int q = 0; q < 3; q++) {
			if (!(t[k].mode & (q ? YUV_C : YUV_Y))) continue;
			uint32_t row[5] = { v3, spv_new_id(&m), constant(&m, &e, f32, A[q][0]), constant(&m, &e, f32, A[q][1]), constant(&m, &e, f32, A[q][2]) };
			uint32_t col[5] = { v3, spv_new_id(&m), constant(&m, &e, f32, C[q][0]), constant(&m, &e, f32, C[q][1]), constant(&m, &e, f32, C[q][2]) };
			spv_emit(&e.globals, OpConstantComposite, 5, row); spv_emit(&e.globals, OpConstantComposite, 5, col);
			uint32_t x, lo, hi, z;
			spv_emitv(o, OpDot, 4, f32, N, rgb, row[1]); x = id; spv_emitv(o, OpFAdd, 4, f32, N, x, constant(&m, &e, f32, b[q])); x = id;
			spv_emitv(o, OpFMul, 4, f32, N, x, c1); lo = id;
			spv_emitv(o, OpFMul, 4, f32, N, x, c2); hi = id; spv_emitv(o, OpFAdd, 4, f32, N, hi, c3); hi = id; spv_emitv(o, OpExtInst, 6, f32, N, glsl, GlslPow, hi, c4); hi = id;
			spv_emitv(o, OpFOrdLessThanEqual, 4, boolt, N, x, c0); z = id; spv_emitv(o, OpSelect, 5, f32, N, z, lo, hi); z = id;
			spv_emitv(o, OpFSub, 4, f32, N, z, x); z = id; spv_emitv(o, OpVectorTimesScalar, 4, v3, N, col[1], z); z = id;
			spv_emitv(o, OpFAdd, 4, v3, N, sum, z); sum = id;
		}
#undef N
		spv_emitv(o, OpVectorShuffle, 8, v4, res, sum, raw, 0, 1, 2, 6);
	}
	int r = !found ? 0 : spv_write(&m, &e, out, outn) ? -1 : 1;
	spv_edit_free(&e, &m); spv_free(&m); return r;
}
