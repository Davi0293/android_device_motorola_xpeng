// SPDX-License-Identifier: Apache-2.0
// xpvk: 64-bit integers (hal.c: shaderInt64). The A660 compiler gets one instruction wrong with them: OpBitcast of a
// 64-bit integer to a vector of smaller components (unpackUint2x32 and its kin) keeps the lower 16 bits of each 32-bit
// part and drops the rest (probe split64, 2026-12-24; arithmetic, shifts, conversions and the way back are right). So
// every part is taken with a shift and a conversion.
#include "spv.h"
#include <stdlib.h>

int xpvk_int64(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	spv_mod m;
	if (spv_parse(&m, code, nw)) return -1;
	spv_edit e; spv_edit_init(&e, &m); int r = 0;
	for (int k = m.first_fn; k < m.nins; k++) {
		if (SPV_OP(m.ins[k]) != SpvOpBitcast) continue;
		const uint32_t *w = m.ins[k].w; const spv_inst *t = spv_def(&m, w[1]), *s = spv_def(&m, w[3]), *st = s ? spv_def(&m, s->w[1]) : NULL;
		if (!t || !st || SPV_OP(*t) != SpvOpTypeVector) continue;
		uint32_t sn = 1, src64 = s->w[1], n = t->w[3], ct = t->w[2]; const spv_inst *c = spv_def(&m, ct);
		if (SPV_OP(*st) == SpvOpTypeVector) { sn = st->w[3]; src64 = st->w[2]; st = spv_def(&m, src64); }
		if (!st || !c || SPV_OP(*st) != SpvOpTypeInt || st->w[2] != 64 || c->w[2] >= 64 || n * c->w[2] != sn * 64 || n > 4) continue;
		uint32_t bits = c->w[2], ops[6] = { w[1], w[2] }, ut = spv_type_int(&m, &e, bits, 0), u64 = spv_type_int(&m, &e, 64, 0); spv_buf *b = &e.repl[k];
		for (uint32_t i = 0; i < n; i++) {
			uint32_t x = w[3], sh = i * bits % 64, v;
			if (sn > 1) { x = spv_new_id(&m); spv_emitv(b, SpvOpCompositeExtract, 4, src64, x, w[3], i * bits / 64); }
			if (sh) { v = spv_new_id(&m); spv_emitv(b, SpvOpShiftRightLogical, 4, u64, v, x, spv_const_u32(&m, &e, sh)); x = v; }
			v = spv_new_id(&m); spv_emitv(b, SpvOpUConvert, 3, ut, v, x);
			if (ct != ut) { x = v; v = spv_new_id(&m); spv_emitv(b, SpvOpBitcast, 3, ct, v, x); }
			ops[2 + i] = v;
		}
		spv_emit(b, SpvOpCompositeConstruct, 2 + n, ops);
		r = 1;
	}
	if (r) r = spv_write(&m, &e, out, outn) ? -1 : 1;
	spv_edit_free(&e, &m); spv_free(&m);
	return r;
}
