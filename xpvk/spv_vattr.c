// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_EXT_vertex_attribute_robustness. A vertex shader input without a vertex attribute reads (0, 0, 0, 0) on this
// driver, the extension wants (0, 0, 0, 1). Such inputs become private variables that hold that value.
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { ScInput = 1, ScPrivate = 6, DecBuiltIn = 11, DecLocation = 30, DecComponent = 31, OpConstantComposite = 44, OpConstantNull = 46, OpFunctionCall = 57 };

static uint32_t locations(const spv_mod *m, uint32_t t)
{
	const spv_inst *i = spv_def(m, t); uint32_t n, r = 0;
	if (!i) return 1;
	switch (SPV_OP(*i)) {
	case SpvOpTypeMatrix: return i->w[3];
	case SpvOpTypeArray: return spv_const_value(m, i->w[3], &n) ? n * locations(m, i->w[2]) : 1;
	case SpvOpTypeStruct: for (uint32_t k = 2; k < SPV_WC(*i); k++) r += locations(m, i->w[k]); return r;
	default: return 1;
	}
}

/* the value (0, 0, 0, 1) for type t: a vec4's own, everything else is all zero */
static uint32_t value(spv_mod *m, spv_edit *e, uint32_t t)
{
	const spv_inst *i = spv_def(m, t); uint32_t id;
	if (i && SPV_OP(*i) == SpvOpTypeVector && i->w[3] == 4) {
		const spv_inst *c = spv_def(m, i->w[2]);
		if (c && (SPV_OP(*c) == SpvOpTypeInt || SPV_OP(*c) == SpvOpTypeFloat) && c->w[2] <= 32) {
			uint32_t one = SPV_OP(*c) == SpvOpTypeInt ? 1 : c->w[2] == 16 ? 0x3c00 : 0x3f800000, zero = spv_new_id(m), o = spv_new_id(m);
			spv_emitv(&e->globals, OpConstantNull, 2, i->w[2], zero);
			spv_emitv(&e->globals, SpvOpConstant, 3, i->w[2], o, one);
			id = spv_new_id(m);
			spv_emitv(&e->globals, OpConstantComposite, 6, t, id, zero, zero, zero, o);
			return id;
		}
	}
	id = spv_new_id(m);
	spv_emitv(&e->globals, OpConstantNull, 2, t, id);
	return id;
}

/* have: bit per location that has an attribute (locations from 64 on count as given). 1: changed, 0: nothing to do, <0 error */
int xpvk_vattr(const uint32_t *code, size_t nw, uint64_t have, uint32_t **out, size_t *outn)
{
	spv_mod m;
	if (spv_parse(&m, code, nw)) return -1;
	spv_edit e; spv_edit_init(&e, &m);
	uint32_t n0 = m.hdr[3], found = 0;
	char *priv = calloc(n0, 1);	/* ids that point into a converted input */
	uint32_t *drop = calloc(m.nins ? m.nins : 1, 4), ndrop = 0; int r = 0;
	for (int k = 0; priv && drop && k < m.first_fn; k++) {
		const uint32_t *w = m.ins[k].w; uint32_t loc, b;
		if (SPV_OP(m.ins[k]) != SpvOpVariable || w[3] != ScInput || spv_decoration(&m, w[2], DecBuiltIn, &b) || !spv_decoration(&m, w[2], DecLocation, &loc)) continue;
		const spv_inst *pt = spv_def(&m, w[1]);
		if (!pt || SPV_OP(*pt) != SpvOpTypePointer) continue;
		uint32_t t = pt->w[3], n = locations(&m, t), given = 0;
		for (uint32_t l = loc; l < loc + n; l++) given |= l >= 64 || (have >> l & 1);
		if (given) continue;
		uint32_t init = value(&m, &e, t), ptr = spv_type_ptr(&m, &e, ScPrivate, t);
		spv_emitv(&e.globals, SpvOpVariable, 4, ptr, w[2], ScPrivate, init);	/* after the types it needs */
		e.drop[k] = 1; priv[w[2]] = 1; drop[ndrop++] = w[2]; found = 1;
	}
	if (!found) goto done;
	for (int k = 0; k < m.nins; k++) {
		const uint32_t *w = m.ins[k].w; uint32_t op = SPV_OP(m.ins[k]), wc = SPV_WC(m.ins[k]);
		if (k < m.first_fn && (op == SpvOpDecorate) && w[1] < n0 && priv[w[1]]) e.drop[k] = 1;	/* Location, Component, interpolation */
		else if (op == SpvOpEntryPoint && m.hdr[1] < 0x00010400) {	/* before SPIR-V 1.4 the interface lists inputs and outputs only */
			uint32_t *v = malloc(wc * 4), c = 0, i = 3;
			if (!v) { r = -1; goto done; }
			while (i < wc && w[i] >> 24 && (w[i] >> 16 & 255) && (w[i] >> 8 & 255) && (w[i] & 255)) i++;	/* the name */
			i++;
			memcpy(v, w + 1, (i - 1) * 4); c = i - 1;
			for (; i < wc; i++) if (!(w[i] < n0 && priv[w[i]])) v[c++] = w[i];
			spv_emit(&e.repl[k], op, c, v); free(v);
		} else if (k >= m.first_fn && (op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain || op == SpvOpCopyObject) && w[3] < n0 && priv[w[3]]) {
			const spv_inst *pt = spv_def(&m, w[1]);
			if (!pt || SPV_OP(*pt) != SpvOpTypePointer) { r = -1; goto done; }
			uint32_t v[64]; if (wc > 64) { r = -1; goto done; }
			memcpy(v, w + 1, (wc - 1) * 4); v[0] = spv_type_ptr(&m, &e, ScPrivate, pt->w[3]); priv[w[2]] = 1;
			spv_emit(&e.repl[k], op, wc - 1, v);
		} else if (op == OpFunctionCall) for (uint32_t i = 4; i < wc; i++) if (w[i] < n0 && priv[w[i]]) { r = -1; goto done; }	/* passed on as a pointer to an input */
	}
	r = spv_write(&m, &e, out, outn) ? -1 : 1;
done:
	free(priv); free(drop); spv_edit_free(&e, &m); spv_free(&m);
	return r;
}
