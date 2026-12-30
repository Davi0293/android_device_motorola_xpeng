// SPDX-License-Identifier: Apache-2.0
// xpvk: SPIR-V module editor (parse, look up definitions/decorations, emit an edited copy).
#include "spv.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static int is_type_or_global(uint32_t op)
{
	return (op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer) || (op >= 41 && op <= 52) /* consts, spec consts */ ||
	       op == SpvOpVariable || op == 322 /* OpTypePipeStorage */ || op == 327 /* OpTypeNamedBarrier */ ||
	       op == 4456 /* OpTypeAccelerationStructureKHR */ || op == 5341 || op == 4472 /* OpTypeRayQueryKHR */ ||
	       op == 4417 || op == 4418 || op == 5115 || op == 5129 /* untyped pointers, descriptor heaps (spv_heap.c) */ ||
	       op == 5281 /* OpTypeCooperativeMatrixNV */ || op == 1 /* OpUndef in global section */;
}

int spv_parse(spv_mod *m, const uint32_t *code, size_t n)
{
	memset(m, 0, sizeof(*m));
	if (n < 5 || code[0] != 0x07230203) return -1;
	memcpy(m->hdr, code, sizeof(m->hdr));
	m->first_fn = -1; m->first_type = -1;
	m->buf = malloc(n * 4);	/* instructions may be edited in place */
	if (!m->buf) return -1;
	memcpy(m->buf, code, n * 4);
	for (size_t p = 5; p < n;) {
		uint32_t wc = code[p] >> 16;
		if (!wc || p + wc > n) { spv_free(m); return -1; }
		if (m->nins == m->cap) { m->cap = m->cap ? m->cap * 2 : 1024; m->ins = realloc(m->ins, m->cap * sizeof(*m->ins)); }
		uint32_t *w = m->buf + p;
		m->ins[m->nins].w = w;
		uint32_t op = w[0] & 0xffff;
		if (op == SpvOpFunction && m->first_fn < 0) m->first_fn = m->nins;
		if (m->first_type < 0 && m->first_fn < 0 && is_type_or_global(op) && op != 1) m->first_type = m->nins;
		m->nins++; p += wc;
	}
	if (m->first_fn < 0) m->first_fn = m->nins;
	if (m->first_type < 0) m->first_type = m->first_fn;
	spv_reindex(m);
	return 0;
}

void spv_free(spv_mod *m)
{
	free(m->buf); free(m->ins); free(m->def); memset(m, 0, sizeof(*m));
}

/* Whether an instruction has a result type (word 1) and result id (word 2), or only a result id (word 1). */
static int result_pos(uint32_t op, int *has_type)
{
	*has_type = 0;
	switch (op) {
	/* result id only */
	case 7: case 11: case 73: case 248:
	case SpvOpTypeVoid: case SpvOpTypeBool: case SpvOpTypeInt: case SpvOpTypeFloat: case SpvOpTypeVector: case SpvOpTypeMatrix:
	case SpvOpTypeImage: case 26: case 27: case SpvOpTypeArray: case SpvOpTypeRuntimeArray: case SpvOpTypeStruct: case 31:
	case SpvOpTypePointer: case SpvOpTypeFunction: case 34: case 35: case 36: case 37: case 38: case 322: case 327:
	case 4456: case 4472: case 5341: case 4417: case 5115:
		return 1;
	/* no result */
	case 0: case 2: case 3: case 4: case SpvOpName: case SpvOpMemberName: case 8: case SpvOpExtension: case 14:
	case SpvOpEntryPoint: case 16: case SpvOpCapability: case SpvOpTypeForwardPointer: case 56: case SpvOpStore:
	case SpvOpCopyMemory: case 64: case SpvOpDecorate: case SpvOpMemberDecorate: case 74: case 75: case 99:
	case 218: case 219: case 220: case 221: case 224: case 225: case 228: case 246: case 247: case 249: case 250:
	case 251: case 252: case 253: case 254: case 255: case 256: case 257: case 259: case 317: case 330: case 331:
	case SpvOpDecorateId: case 4416: case 5294: case 5295: case 5299: case 5380: case 5381: case 5632: case 5633: case 5127:
		return 0;
	default:
		*has_type = 1; return 2;
	}
}

void spv_reindex(spv_mod *m)
{
	free(m->def);
	m->def_cap = m->hdr[3] + 1;
	m->def = malloc(m->def_cap * sizeof(int));
	for (uint32_t i = 0; i < m->def_cap; i++) m->def[i] = -1;
	for (int i = 0; i < m->nins; i++) {
		int ht; int rp = result_pos(SPV_OP(m->ins[i]), &ht);
		if (rp && (int)SPV_WC(m->ins[i]) > rp) { uint32_t id = m->ins[i].w[rp]; if (id < m->def_cap) m->def[id] = i; }
	}
}

uint32_t spv_new_id(spv_mod *m) { return m->hdr[3]++; }

const spv_inst *spv_def(const spv_mod *m, uint32_t id)
{
	if (id >= m->def_cap || m->def[id] < 0) return NULL;
	return &m->ins[m->def[id]];
}

int spv_decoration(const spv_mod *m, uint32_t id, uint32_t dec, uint32_t *val)
{
	for (int i = 0; i < m->first_type; i++) {
		const spv_inst *s = &m->ins[i];
		if (SPV_OP(*s) == SpvOpDecorate && SPV_WC(*s) >= 3 && s->w[1] == id && s->w[2] == dec) {
			if (val) *val = SPV_WC(*s) >= 4 ? s->w[3] : 0;
			return 1;
		}
	}
	return 0;
}

int spv_member_decoration(const spv_mod *m, uint32_t st, uint32_t member, uint32_t dec, uint32_t *val)
{
	for (int i = 0; i < m->first_type; i++) {
		const spv_inst *s = &m->ins[i];
		if (SPV_OP(*s) == SpvOpMemberDecorate && SPV_WC(*s) >= 4 && s->w[1] == st && s->w[2] == member && s->w[3] == dec) {
			if (val) *val = SPV_WC(*s) >= 5 ? s->w[4] : 0;
			return 1;
		}
	}
	return 0;
}

int spv_const_value(const spv_mod *m, uint32_t id, uint32_t *val)
{
	const spv_inst *d = spv_def(m, id);
	if (!d || SPV_OP(*d) != SpvOpConstant || SPV_WC(*d) < 4) return 0;
	*val = d->w[3];
	return 1;
}

void spv_emit(spv_buf *b, uint32_t op, int n, const uint32_t *ops)
{
	if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2 + 64; b->w = realloc(b->w, b->cap * 4); }
	b->w[b->n++] = ((uint32_t)(n + 1) << 16) | op;
	memcpy(b->w + b->n, ops, n * 4); b->n += n;
}

void spv_emitv(spv_buf *b, uint32_t op, int n, ...)
{
	uint32_t ops[32]; va_list ap; va_start(ap, n);
	for (int i = 0; i < n && i < 32; i++) ops[i] = va_arg(ap, uint32_t);
	va_end(ap);
	spv_emit(b, op, n, ops);
}

void spv_buf_free(spv_buf *b) { free(b->w); memset(b, 0, sizeof(*b)); }

void spv_edit_init(spv_edit *e, const spv_mod *m)
{
	memset(e, 0, sizeof(*e));
	e->repl = calloc(m->nins, sizeof(spv_buf));
	e->drop = calloc(m->nins, 1);
}

void spv_edit_free(spv_edit *e, const spv_mod *m)
{
	for (int i = 0; i < m->nins; i++) spv_buf_free(&e->repl[i]);
	free(e->repl); free(e->drop);
	spv_buf_free(&e->globals); spv_buf_free(&e->annots); spv_buf_free(&e->caps); spv_buf_free(&e->early);
}

static void put(uint32_t **o, size_t *n, size_t *cap, const uint32_t *w, size_t k)
{
	if (!k) return;
	if (*n + k > *cap) { *cap = (*n + k) * 2; *o = realloc(*o, *cap * 4); }
	memcpy(*o + *n, w, k * 4); *n += k;
}

int spv_write(const spv_mod *m, const spv_edit *e, uint32_t **out, size_t *outn)
{
	size_t n = 0, cap = 1024; uint32_t *o = malloc(cap * 4);
	put(&o, &n, &cap, m->hdr, 5);
	int caps_done = 0;
	for (int i = 0; i < m->nins; i++) {
		const spv_inst *s = &m->ins[i];
		uint32_t op = SPV_OP(*s);
		if (!caps_done && op != SpvOpCapability) { put(&o, &n, &cap, e->caps.w, e->caps.n); caps_done = 1; }
		if (i == m->first_type) { put(&o, &n, &cap, e->annots.w, e->annots.n); put(&o, &n, &cap, e->early.w, e->early.n); }
		if (i == m->first_fn) put(&o, &n, &cap, e->globals.w, e->globals.n);
		if (e->drop[i]) continue;
		if (e->repl[i].n) { put(&o, &n, &cap, e->repl[i].w, e->repl[i].n); continue; }
		if (op == SpvOpEntryPoint && e->niface) {
			uint32_t wc = SPV_WC(*s), nw = wc + e->niface;
			uint32_t hdr = (nw << 16) | op;
			put(&o, &n, &cap, &hdr, 1); put(&o, &n, &cap, s->w + 1, wc - 1); put(&o, &n, &cap, e->iface, e->niface);
			continue;
		}
		put(&o, &n, &cap, s->w, SPV_WC(*s));
	}
	if (m->first_fn == m->nins) put(&o, &n, &cap, e->globals.w, e->globals.n);
	o[3] = m->hdr[3];	/* id bound after new ids */
	*out = o; *outn = n;
	return 0;
}

uint32_t spv_type_int(spv_mod *m, spv_edit *e, uint32_t width, uint32_t sign)
{
	for (int i = 0; i < m->first_fn; i++)
		if (SPV_OP(m->ins[i]) == SpvOpTypeInt && m->ins[i].w[2] == width && m->ins[i].w[3] == sign) return m->ins[i].w[1];
	/* added earlier in this edit? */
	for (size_t p = 0; p < e->globals.n; p += e->globals.w[p] >> 16)
		if ((e->globals.w[p] & 0xffff) == SpvOpTypeInt && e->globals.w[p + 2] == width && e->globals.w[p + 3] == sign) return e->globals.w[p + 1];
	uint32_t id = spv_new_id(m);
	spv_emitv(&e->globals, SpvOpTypeInt, 3, id, width, sign);
	return id;
}

uint32_t spv_type_ptr(spv_mod *m, spv_edit *e, uint32_t sc, uint32_t type)
{
	for (int i = 0; i < m->first_fn; i++)
		if (SPV_OP(m->ins[i]) == SpvOpTypePointer && m->ins[i].w[2] == sc && m->ins[i].w[3] == type) return m->ins[i].w[1];
	for (size_t p = 0; p < e->globals.n; p += e->globals.w[p] >> 16)
		if ((e->globals.w[p] & 0xffff) == SpvOpTypePointer && e->globals.w[p + 2] == sc && e->globals.w[p + 3] == type) return e->globals.w[p + 1];
	uint32_t id = spv_new_id(m);
	spv_emitv(&e->globals, SpvOpTypePointer, 3, id, sc, type);
	return id;
}

uint32_t spv_const_u32(spv_mod *m, spv_edit *e, uint32_t v)
{
	uint32_t u = spv_type_int(m, e, 32, 0);
	for (size_t p = 0; p < e->globals.n; p += e->globals.w[p] >> 16)
		if ((e->globals.w[p] & 0xffff) == SpvOpConstant && e->globals.w[p + 1] == u && e->globals.w[p + 3] == v) return e->globals.w[p + 2];
	uint32_t id = spv_new_id(m);
	spv_emitv(&e->globals, SpvOpConstant, 3, u, id, v);
	return id;
}

uint32_t xpvk_caps(const uint32_t *code, size_t n)
{
	uint32_t r = 0;
	if (n < 5 || code[0] != 0x07230203) return 0;
	for (size_t i = 5; i + 1 < n && (code[i] & 0xffff) == SpvOpCapability; i += code[i] >> 16) {
		switch (code[i + 1]) {
		case 39: case 4448: r |= XPC_8BIT; break;	/* Int8, StorageBuffer8BitAccess */
		case 4449: case 4450: r |= XPC_8BIT | XPC_SMALL; break;	/* UniformAndStorageBuffer8BitAccess, StoragePushConstant8 */
		case 4434: case 4435: case 4436: r |= XPC_SMALL; break;	/* UniformAndStorageBuffer16BitAccess, StoragePushConstant16, StorageInputOutput16 */
		case 11: r |= XPC_INT64; break;	/* Int64 */
		case 12: r |= XPC_AT64; break;	/* Int64Atomics */
		case 4427: r |= XPC_DRAWPARAMS; break;	/* DrawParameters: nothing to repair, see xpvk_reads_draw_index */
		case 61: case 4423: r |= XPC_LANE; break;	/* GroupNonUniform, SubgroupBallotKHR */
		case 5629: r |= XPC_EXPECT; break;	/* ExpectAssumeKHR */
		case 4472: r |= XPC_RAYQUERY; break;	/* RayQueryKHR */
		case 5363: case 5372: case 5378: r |= XPC_INTERLOCK; break;	/* FragmentShader{Sample,ShadingRate,Pixel}InterlockEXT */
		}
		if (!(code[i] >> 16)) break;
	}
	return xpvk_frag_coord(code, n) ? r | XPC_COORD : r;
}

/* a variable or struct member is BuiltIn DrawIndex (the annotations come before the first type) */
int xpvk_reads_draw_index(const uint32_t *code, size_t n)
{
	for (size_t i = 5; i < n && code[i] >> 16; i += code[i] >> 16) {
		uint32_t op = code[i] & 0xffff, wc = code[i] >> 16;
		if (op == SpvOpDecorate && wc >= 4 && code[i + 2] == 11 /* BuiltIn */ && code[i + 3] == 4426) return 1;
		if (op == SpvOpMemberDecorate && wc >= 5 && code[i + 3] == 11 && code[i + 4] == 4426) return 1;
		if (op >= SpvOpTypeVoid && op <= SpvOpTypeFunction) return 0;
	}
	return 0;
}
