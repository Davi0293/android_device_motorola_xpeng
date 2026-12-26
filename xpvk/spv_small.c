// SPDX-License-Identifier: Apache-2.0
// xpvk: 8 and 16-bit members of uniform buffers and push constants, and 16-bit values between shader stages:
// uniformAndStorageBuffer8BitAccess, uniformAndStorageBuffer16BitAccess, storagePushConstant8, storagePushConstant16, storageInputOutput16 (Vulkan 1.1 and 1.2).
//
// 863.1 for the A6xx fails on 16-bit uniform members and on both kinds in push constants (VK_ERROR_UNKNOWN), reads 8-bit uniform vectors as if each component had a word
// of its own, and leaves a 16-bit vertex output in half of a register while the hardware takes all of it.
//
// A block with such members is declared anew as words (struct { uvec4 w[n]; } in uniform memory, uint w[n] in push constants) under the same id, and every load from it is put
// together from these. The compiler keeps the uniforms in the constant file and does the shifting once per draw or dispatch, not per vertex or pixel, if the index is constant.
// Variables between stages get 32-bit components of the same kind and are converted at each load and store, with RelaxedPrecision on what is loaded: the interpolation then
// runs in half precision as for a mediump variable. Colour outputs stay as they are, the driver does those right.
// A module that hands pointers to such variables to a function or does anything else with them than loading and storing is left alone.
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { OP_ExtInst = 12, OP_ExtInstImport = 11, OP_SpecConstant = 50, OP_VectorShuffle = 79, OP_FConvert = 115, DEC_RowMajor = 4, DEC_MatrixStride = 7, DEC_Relaxed = 0, SC_Input = 1, SC_Output = 3, MODEL_Fragment = 4, DYN = 6 };
typedef struct { int v; uint32_t desc, type, k, ms, row, vs; int nd, nu; struct { uint32_t id, mul; } d[DYN]; } loc;	/* a place in block v: byte k + sum of id * mul. vs: distance of a vector's components, 0: packed */
typedef struct { uint32_t tn, tw, sc; } io;	/* a pointer to an in/output: its type before and now */
typedef struct { uint32_t var, sc, start; int arr; } blk;
typedef struct {
	spv_mod *m; spv_edit *e; char *moved; int bad, nl;
	uint32_t u32, v4, bound; loc **at; io *p;
	blk b[32]; int nb; struct { uint32_t from, to; } wide[128]; int nw;
} C;

static const spv_inst *def(C *c, uint32_t id) { return spv_def(c->m, id); }
static uint32_t op_of(C *c, uint32_t id) { const spv_inst *d = def(c, id); return d ? SPV_OP(*d) : 0; }

/* contains scalars of 8 bits (what & 1) or 16 bits (what & 2) */
static int small(C *c, uint32_t t, int what, int deep)
{
	const spv_inst *d = def(c, t); if (!d || deep > 16) return 0;
	switch (SPV_OP(*d)) {
	case SpvOpTypeInt: case SpvOpTypeFloat: return (what & 1 && d->w[2] == 8) || (what & 2 && d->w[2] == 16);
	case SpvOpTypeVector: case SpvOpTypeMatrix: case SpvOpTypeArray: case SpvOpTypeRuntimeArray: return small(c, d->w[2], what, deep + 1);
	case SpvOpTypeStruct: for (uint32_t k = 2; k < SPV_WC(*d); k++) if (small(c, d->w[k], what, deep + 1)) return 1; return 0;
	default: return 0;
	}
}

static uint32_t bytes(C *c, uint32_t t)	/* of a scalar */
{
	const spv_inst *d = def(c, t); uint32_t op = d ? SPV_OP(*d) : 0;
	return op == SpvOpTypeInt || op == SpvOpTypeFloat ? d->w[2] / 8 : op == SpvOpTypePointer ? 8 : 0;
}

/* ---- types that a variable's new declaration needs come before all others ---- */
static void hoist(C *c, uint32_t id)
{
	const spv_inst *s = def(c, id); if (!s) return;
	int i = (int)(s - c->m->ins); if (c->moved[i]) return;
	uint32_t op = SPV_OP(*s); c->moved[i] = 1;
	if (op == SpvOpTypeVector || op == SpvOpTypeMatrix || op == SpvOpTypeRuntimeArray) hoist(c, s->w[2]);
	else if (op == SpvOpTypeArray) { hoist(c, s->w[2]); hoist(c, s->w[3]); }
	else if (op == SpvOpTypeStruct) { for (uint32_t k = 2; k < SPV_WC(*s); k++) hoist(c, s->w[k]); }
	else if (op == SpvOpConstant || op == OP_SpecConstant) hoist(c, s->w[1]);
	else if (op == SpvOpTypePointer) hoist(c, s->w[3]);
	else if (op != SpvOpTypeInt && op != SpvOpTypeFloat && op != SpvOpTypeBool) { c->bad = 1; return; }
	spv_emit(&c->e->early, op, (int)SPV_WC(*s) - 1, s->w + 1); c->e->drop[i] = 1;
}

/* the type op w2 [w3] if there is one: in the module (moved up if it is for a declaration) or already added */
static uint32_t have(C *c, uint32_t op, uint32_t n, uint32_t a, uint32_t b, int up)
{
	for (int i = c->m->first_type; i < c->m->first_fn; i++) { const spv_inst *s = &c->m->ins[i]; if (SPV_OP(*s) == op && SPV_WC(*s) == n && s->w[2] == a && (n < 4 || s->w[3] == b)) { if (up) hoist(c, s->w[1]); return s->w[1]; } }
	for (int k = 0; k < 2; k++) { spv_buf *g = k ? &c->e->globals : &c->e->early; if (up && k) break; for (size_t p = 0; p < g->n; p += g->w[p] >> 16) if (g->w[p] == (n << 16 | op) && g->w[p + 2] == a && (n < 4 || g->w[p + 3] == b)) return g->w[p + 1]; }
	uint32_t id = spv_new_id(c->m); if (n < 4) spv_emitv(up ? &c->e->early : &c->e->globals, op, 2, id, a); else spv_emitv(up ? &c->e->early : &c->e->globals, op, 3, id, a, b);
	return id;
}
static uint32_t vec(C *c, uint32_t comp, uint32_t n, int up) { return have(c, SpvOpTypeVector, 4, comp, n, up); }

/* ---- blocks as words ---- */
static uint32_t size_of(C *c, uint32_t t, uint32_t ms, uint32_t row)	/* 0: not known */
{
	const spv_inst *d = def(c, t); uint32_t len, st = 0, n = 0; if (!d) return 0;
	switch (SPV_OP(*d)) {
	case SpvOpTypeInt: case SpvOpTypeFloat: case SpvOpTypePointer: return bytes(c, t);
	case SpvOpTypeVector: return bytes(c, d->w[2]) * d->w[3];
	case SpvOpTypeMatrix: { const spv_inst *v = def(c, d->w[2]); return v ? row ? ms * (v->w[3] - 1) + bytes(c, v->w[2]) * d->w[3] : ms * (d->w[3] - 1) + bytes(c, v->w[2]) * v->w[3] : 0; }
	case SpvOpTypeArray: { uint32_t e = size_of(c, d->w[2], ms, row); return e && spv_const_value(c->m, d->w[3], &len) && len && spv_decoration(c->m, t, SpvDecArrayStride, &st) ? st * (len - 1) + e : 0; }
	case SpvOpTypeStruct:
		for (uint32_t k = 2; k < SPV_WC(*d); k++) {
			uint32_t o = 0, m = 0, r = (uint32_t)spv_member_decoration(c->m, t, k - 2, DEC_RowMajor, NULL); spv_member_decoration(c->m, t, k - 2, SpvDecOffset, &o); spv_member_decoration(c->m, t, k - 2, DEC_MatrixStride, &m);
			uint32_t z = size_of(c, d->w[k], m, r); if (!z) return 0;
			if (o + z > n) n = o + z;
		}
		return n;
	default: return 0;
	}
}

static void declare(C *c, int i)	/* variable i of the module */
{
	const spv_inst *s = &c->m->ins[i]; uint32_t var = s->w[2], sc = s->w[3], t = def(c, s->w[1])->w[3], top = op_of(c, t); int arr = top == SpvOpTypeArray || top == SpvOpTypeRuntimeArray;
	uint32_t st = arr ? def(c, t)->w[2] : t, n = size_of(c, st, 0, 0), start = 0; const spv_inst *sd = def(c, st);
	if (sc == SpvScPushConstant) {
		if (!n) { c->bad = 1; return; }
		start = ~0u; for (uint32_t k = 2; k < SPV_WC(*sd); k++) { uint32_t o = 0; spv_member_decoration(c->m, st, k - 2, SpvDecOffset, &o); if (o < start) start = o; }
		start &= ~3u;
	} else if (!n) n = 65536;	/* an array whose length is a specialization constant */
	int w4 = sc == SpvScUniform; uint32_t el = w4 ? c->v4 : c->u32, cnt = w4 ? (n + 15) / 16 : (n - start + 3) / 4;
	spv_edit *e = c->e; uint32_t ct = spv_new_id(c->m), a = spv_new_id(c->m), ns = spv_new_id(c->m), nt = ns, p = spv_new_id(c->m); spv_buf *r = &e->repl[i];
	spv_emitv(&e->early, SpvOpConstant, 3, c->u32, ct, cnt); spv_emitv(&e->early, SpvOpTypeArray, 3, a, el, ct); spv_emitv(&e->early, SpvOpTypeStruct, 2, ns, a);
	spv_emitv(&e->annots, SpvOpDecorate, 3, a, SpvDecArrayStride, w4 ? 16 : 4); spv_emitv(&e->annots, SpvOpMemberDecorate, 4, ns, 0, SpvDecOffset, start); spv_emitv(&e->annots, SpvOpDecorate, 2, ns, SpvDecBlock);
	if (arr) { nt = spv_new_id(c->m); if (top == SpvOpTypeArray) spv_emitv(r, SpvOpTypeArray, 3, nt, ns, def(c, t)->w[3]); else spv_emitv(r, SpvOpTypeRuntimeArray, 2, nt, ns); }
	spv_emitv(r, SpvOpTypePointer, 3, p, sc, nt); spv_emitv(r, SpvOpVariable, 3, p, var, sc);
	c->b[c->nb] = (blk){ var, sc, start, arr };
	loc *l = calloc(1, sizeof *l); l->v = c->nb++; l->type = t; c->at[var] = l;
}

static void go(C *c, loc *l, uint32_t id, uint32_t cv, int isconst, uint32_t mul) { if (isconst) l->k += cv * mul; else if (l->nd == DYN) c->bad = 1; else { l->d[l->nd].id = id; l->d[l->nd++].mul = mul; } }
/* one index further. id: the index, 0: it is the number cv */
static void step(C *c, loc *l, uint32_t id, uint32_t cv)
{
	const spv_inst *d = def(c, l->type); int k = !id || spv_const_value(c->m, id, &cv); uint32_t st = 0; if (!d) { c->bad = 1; return; }
	switch (SPV_OP(*d)) {
	case SpvOpTypeStruct:
		if (!k || cv + 2 >= SPV_WC(*d) || !spv_member_decoration(c->m, l->type, cv, SpvDecOffset, &st)) { c->bad = 1; return; }
		l->k += st; l->ms = 0; spv_member_decoration(c->m, l->type, cv, DEC_MatrixStride, &l->ms); l->row = (uint32_t)spv_member_decoration(c->m, l->type, cv, DEC_RowMajor, NULL); l->vs = 0; l->type = d->w[2 + cv]; return;
	case SpvOpTypeArray: case SpvOpTypeRuntimeArray: if (!spv_decoration(c->m, l->type, SpvDecArrayStride, &st)) { c->bad = 1; return; } go(c, l, id, cv, k, st); l->type = d->w[2]; return;
	case SpvOpTypeMatrix: { uint32_t z = bytes(c, def(c, d->w[2])->w[2]); go(c, l, id, cv, k, l->row ? z : l->ms); l->vs = l->row ? l->ms : 0; l->type = d->w[2]; return; }
	case SpvOpTypeVector: go(c, l, id, cv, k, l->vs ? l->vs : bytes(c, d->w[2])); l->vs = 0; l->type = d->w[2]; return;
	default: c->bad = 1;
	}
}

static uint32_t k32(C *c, uint32_t v) { return spv_const_u32(c->m, c->e, v); }
static uint32_t two(C *c, spv_buf *b, uint32_t op, uint32_t x, uint32_t y) { uint32_t r = spv_new_id(c->m); spv_emitv(b, op, 4, c->u32, r, x, y); return r; }
static uint32_t as_u32(C *c, spv_buf *b, uint32_t id)
{
	const spv_inst *v = def(c, id), *t = v ? def(c, v->w[1]) : NULL; if (!t || SPV_OP(*t) != SpvOpTypeInt) { c->bad = 1; return id; }
	if (t->w[2] == 32 && !t->w[3]) return id;
	uint32_t r = spv_new_id(c->m); spv_emitv(b, t->w[2] == 32 ? SpvOpBitcast : t->w[3] ? SpvOpSConvert : SpvOpUConvert, 3, c->u32, r, id); return r;
}
static uint32_t unit(const loc *l) { uint32_t u = 16; for (int i = 0; i < l->nd; i++) while (l->d[i].mul % u) u /= 2; return u; }	/* all moving parts are multiples of it */
/* (k + moving parts) / by */
static uint32_t place(C *c, spv_buf *b, const loc *l, uint32_t k, uint32_t by)
{
	uint32_t s = 0; for (int i = 0; i < l->nd; i++) { uint32_t x = as_u32(c, b, l->d[i].id), f = l->d[i].mul / by; if (f != 1) x = two(c, b, SpvOpIMul, x, k32(c, f)); s = s ? two(c, b, SpvOpIAdd, s, x) : x; }
	return !s ? k32(c, k / by) : k / by ? two(c, b, SpvOpIAdd, s, k32(c, k / by)) : s;
}
static uint32_t fetch(C *c, spv_buf *b, const loc *l, uint32_t type, uint32_t i, uint32_t comp)
{
	const blk *v = &c->b[l->v]; uint32_t ops[8], n = 0, p = spv_new_id(c->m), r = spv_new_id(c->m); if (++c->nl > 4096) c->bad = 1;
	ops[n++] = spv_type_ptr(c->m, c->e, v->sc, type); ops[n++] = p; ops[n++] = v->var; if (v->arr) ops[n++] = l->desc; ops[n++] = k32(c, 0); ops[n++] = i; if (comp) ops[n++] = comp;
	spv_emit(b, SpvOpAccessChain, (int)n, ops); if (l->nu) spv_emitv(&c->e->annots, SpvOpDecorate, 2, p, SpvDecNonUniform);
	spv_emitv(b, SpvOpLoad, 3, type, r, p); return r;
}
/* the word that holds byte l->k + more; *sh: shift of that byte if its place is not known, else 0 */
static uint32_t word(C *c, spv_buf *b, const loc *l, uint32_t more, uint32_t *sh)
{
	const blk *v = &c->b[l->v]; uint32_t u = unit(l), k = l->k + more - v->start, w; int uni = v->sc == SpvScUniform; if (sh) *sh = 0;
	if (uni && u == 16) return fetch(c, b, l, c->u32, place(c, b, l, k, 16), k32(c, k / 4 % 4));
	if (u >= 4) w = place(c, b, l, k, 4);
	else {
		uint32_t y = place(c, b, l, k, 1); w = two(c, b, SpvOpShiftRightLogical, y, k32(c, 2));
		if (sh) *sh = two(c, b, SpvOpShiftLeftLogical, two(c, b, SpvOpBitwiseAnd, y, k32(c, 3)), k32(c, 3));
	}
	return uni ? fetch(c, b, l, c->u32, two(c, b, SpvOpShiftRightLogical, w, k32(c, 2)), two(c, b, SpvOpBitwiseAnd, w, k32(c, 3))) : fetch(c, b, l, c->u32, w, 0);
}

static uint32_t cast(C *c, spv_buf *b, uint32_t t, uint32_t x) { uint32_t r = spv_new_id(c->m); spv_emitv(b, SpvOpBitcast, 3, t, r, x); return r; }
static uint32_t load(C *c, spv_buf *b, loc l, int deep)
{
	const spv_inst *d = def(c, l.type); uint32_t op = d ? SPV_OP(*d) : 0, part[256], n = 0; if (c->bad || deep > 8) { c->bad = 1; return 0; }
	if (op == SpvOpTypeInt || op == SpvOpTypeFloat || op == SpvOpTypePointer) {
		uint32_t z = bytes(c, l.type), sh, w = word(c, b, &l, 0, &sh);
		if (z == 4) return l.type == c->u32 ? w : cast(c, b, l.type, w);
		if (z == 8) { uint32_t h = word(c, b, &l, 4, NULL), r = spv_new_id(c->m); spv_emitv(b, SpvOpCompositeConstruct, 4, vec(c, c->u32, 2, 0), r, w, h); return cast(c, b, l.type, r); }
		if (z != 1 && z != 2) { c->bad = 1; return 0; }
		uint32_t r = spv_new_id(c->m); if (sh) w = two(c, b, SpvOpShiftRightLogical, w, sh);
		if (z == 1) {	/* not by way of a vector: the driver then takes an unsigned byte that becomes a float for a signed one */
			uint32_t u8 = have(c, SpvOpTypeInt, 4, 8, 0, 0); if (!sh && l.k % 4) w = two(c, b, SpvOpShiftRightLogical, w, k32(c, l.k % 4 * 8));
			spv_emitv(b, SpvOpUConvert, 3, u8, r, w); return l.type == u8 ? r : cast(c, b, l.type, r);
		}
		spv_emitv(b, SpvOpCompositeExtract, 4, l.type, r, cast(c, b, vec(c, l.type, 4 / z, 0), w), sh ? 0 : l.k % 4 / z); return r;
	}
	if (op == SpvOpTypeVector) {
		uint32_t z = bytes(c, d->w[2]), m = d->w[3], in = l.k % 16;
		if (z == 4 && !l.vs && c->b[l.v].sc == SpvScUniform && in + 4 * m <= 16 && unit(&l) == 16) {	/* all of it in one uvec4 */
			uint32_t w = fetch(c, b, &l, c->v4, place(c, b, &l, l.k, 16), 0);
			if (m < 4) { uint32_t o[8] = { vec(c, c->u32, m, 0), spv_new_id(c->m), w, w }; for (uint32_t i = 0; i < m; i++) o[4 + i] = in / 4 + i; spv_emit(b, OP_VectorShuffle, (int)(4 + m), o); w = o[1]; }
			return d->w[2] == c->u32 ? w : cast(c, b, l.type, w);
		}
		n = m;
	} else if (op == SpvOpTypeMatrix) n = d->w[3];
	else if (op == SpvOpTypeStruct) n = SPV_WC(*d) - 2;
	else if (op != SpvOpTypeArray || !spv_const_value(c->m, d->w[3], &n)) c->bad = 1;
	if (n > 254 || !n) c->bad = 1;
	for (uint32_t i = 0; i < n && !c->bad; i++) { loc x = l; step(c, &x, 0, i); part[i + 2] = load(c, b, x, deep + 1); }
	if (c->bad) return 0;
	part[0] = l.type; part[1] = spv_new_id(c->m); spv_emit(b, SpvOpCompositeConstruct, (int)n + 2, part); return part[1];
}

/* ---- between stages ---- */
static uint32_t wide(C *c, uint32_t t)
{
	const spv_inst *d = def(c, t); if (!d || !small(c, t, 2, 0)) { hoist(c, t); return t; }
	for (int i = 0; i < c->nw; i++) if (c->wide[i].from == t) return c->wide[i].to;
	uint32_t op = SPV_OP(*d), r = 0;
	if (op == SpvOpTypeFloat) r = have(c, op, 3, 32, 0, 1);
	else if (op == SpvOpTypeInt) r = have(c, op, 4, 32, d->w[3], 1);
	else if (op == SpvOpTypeVector || op == SpvOpTypeMatrix) r = have(c, op, 4, wide(c, d->w[2]), d->w[3], 1);
	else if (op == SpvOpTypeArray) { uint32_t w = wide(c, d->w[2]); hoist(c, d->w[3]); r = spv_new_id(c->m); spv_emitv(&c->e->early, op, 3, r, w, d->w[3]); }
	else if (op == SpvOpTypeStruct && SPV_WC(*d) < 66) {
		uint32_t o[66], n = SPV_WC(*d); for (uint32_t k = 2; k < n; k++) o[k - 1] = wide(c, d->w[k]);
		r = o[0] = spv_new_id(c->m); spv_emit(&c->e->early, op, (int)n - 1, o);
		for (int i = 0; i < c->m->first_type; i++) { const spv_inst *s = &c->m->ins[i]; if ((SPV_OP(*s) == SpvOpDecorate || SPV_OP(*s) == SpvOpMemberDecorate) && s->w[1] == t && SPV_WC(*s) < 16) { uint32_t q[16]; memcpy(q, s->w + 1, (SPV_WC(*s) - 1) * 4); q[0] = r; spv_emit(&c->e->annots, SPV_OP(*s), (int)SPV_WC(*s) - 1, q); } }
	} else c->bad = 1;
	if (c->nw == 128) c->bad = 1; else { c->wide[c->nw].from = t; c->wide[c->nw++].to = r; }
	return r;
}
static uint32_t wide_of(C *c, uint32_t t) { for (int i = 0; i < c->nw; i++) if (c->wide[i].from == t) return c->wide[i].to; return t; }

/* x of small type t to its wide one, or back */
static uint32_t conv(C *c, spv_buf *b, uint32_t x, uint32_t t, int out)
{
	const spv_inst *d = def(c, t); uint32_t w = wide_of(c, t), op = d ? SPV_OP(*d) : 0, to = out ? w : t, r = spv_new_id(c->m), part[68], n = 0; if (w == t) return x;
	const spv_inst *s = op == SpvOpTypeVector ? def(c, d->w[2]) : d;
	if (op == SpvOpTypeVector || op == SpvOpTypeInt || op == SpvOpTypeFloat) { spv_emitv(b, SPV_OP(*s) == SpvOpTypeFloat ? OP_FConvert : s->w[3] ? SpvOpSConvert : SpvOpUConvert, 3, to, r, x); return r; }
	if (op == SpvOpTypeMatrix) n = d->w[3]; else if (op == SpvOpTypeStruct) n = SPV_WC(*d) - 2; else if (op != SpvOpTypeArray || !spv_const_value(c->m, d->w[3], &n)) c->bad = 1;
	if (n > 64) c->bad = 1;
	for (uint32_t i = 0; i < n && !c->bad; i++) {
		uint32_t et = op == SpvOpTypeStruct ? d->w[2 + i] : d->w[2], v = spv_new_id(c->m); spv_emitv(b, SpvOpCompositeExtract, 4, out ? et : wide_of(c, et), v, x, i); part[i + 2] = conv(c, b, v, et, out);
	}
	part[0] = to; part[1] = r; spv_emit(b, SpvOpCompositeConstruct, (int)n + 2, part); return r;
}

/* ---- the module ---- */
static loc *at(C *c, uint32_t id) { return id < c->bound ? c->at[id] : NULL; }
static io *stage(C *c, uint32_t id) { return id < c->bound && c->p[id].tn ? &c->p[id] : NULL; }
static int changed(const io *q) { return q && q->tn != q->tw; }
static void one(C *c, int i, uint32_t glsl)
{
	const spv_inst *s = &c->m->ins[i]; uint32_t op = SPV_OP(*s), n = SPV_WC(*s); spv_buf *b = &c->e->repl[i];
	if (op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) {
		if (at(c, s->w[3])) {
			loc *l = malloc(sizeof *l); *l = *at(c, s->w[3]); uint32_t k = 4; c->at[s->w[2]] = l; c->e->drop[i] = 1;
			if (c->b[l->v].arr && !l->desc && k < n) { l->desc = s->w[k++]; l->type = def(c, l->type)->w[2]; }
			if (spv_decoration(c->m, s->w[2], SpvDecNonUniform, NULL)) l->nu = 1;
			for (; k < n && !c->bad; k++) step(c, l, s->w[k], 0);
		} else if (stage(c, s->w[3])) {
			io q = *stage(c, s->w[3]); for (uint32_t k = 4; k < n; k++) { uint32_t cv = 0; const spv_inst *d = def(c, q.tn); if (!d) { c->bad = 1; return; } if (SPV_OP(*d) == SpvOpTypeStruct) { if (!spv_const_value(c->m, s->w[k], &cv) || cv + 2 >= SPV_WC(*d)) { c->bad = 1; return; } q.tn = d->w[2 + cv]; } else q.tn = d->w[2]; }
			q.tw = wide_of(c, q.tn); c->p[s->w[2]] = q; if (q.tw == q.tn) return;
			uint32_t o[40]; if (n > 40) { c->bad = 1; return; } memcpy(o, s->w + 1, (n - 1) * 4); o[0] = spv_type_ptr(c->m, c->e, q.sc, q.tw); spv_emit(b, op, (int)n - 1, o);
		}
	} else if (op == SpvOpLoad) {
		uint32_t r = 0; if (at(c, s->w[3])) { loc *l = at(c, s->w[3]); if (c->b[l->v].arr && !l->desc) { c->bad = 1; return; } r = load(c, b, *l, 0); }
		else if (changed(stage(c, s->w[3]))) { io *q = stage(c, s->w[3]); uint32_t t = spv_new_id(c->m); spv_emitv(b, SpvOpLoad, 3, q->tw, t, s->w[3]); if (!small(c, q->tn, 1, 0) && op_of(c, q->tn) != SpvOpTypeStruct && op_of(c, q->tn) != SpvOpTypeArray) spv_emitv(&c->e->annots, SpvOpDecorate, 2, t, DEC_Relaxed); r = conv(c, b, t, q->tn, 0); }
		if (r) spv_emitv(b, SpvOpCopyObject, 3, s->w[1], s->w[2], r);
	} else if (op == SpvOpStore) {
		io *q = stage(c, s->w[1]); if (changed(q)) { uint32_t v = conv(c, b, s->w[2], q->tn, 1); spv_emitv(b, SpvOpStore, 2, s->w[1], v); }
		if (at(c, s->w[1])) c->bad = 1;
	} else if (op == OP_ExtInst && glsl && s->w[3] == glsl && s->w[4] >= 76 && s->w[4] <= 78 && stage(c, s->w[5])) {	/* interpolateAtCentroid, Sample, Offset */
		io *q = stage(c, s->w[5]); if (q->tn == q->tw) return;
		uint32_t o[8]; memcpy(o, s->w + 1, (n - 1) * 4); o[0] = q->tw; o[1] = spv_new_id(c->m); spv_emit(b, op, (int)n - 1, o); spv_emitv(b, SpvOpCopyObject, 3, s->w[1], s->w[2], conv(c, b, o[1], q->tn, 0));
	} else switch (op) {	/* whatever else takes a pointer */
	case OP_ExtInst: case 57: case SpvOpCopyObject: case SpvOpCopyMemory: case 64: case SpvOpPtrAccessChain: case 68: case 70: case 60: case SpvOpBitcast: case 117: case 169: case 245: case 254: case 401: case 402: case 403:
		for (uint32_t k = op == SpvOpCopyMemory || op == 64 || op == 254 ? 1 : 3; k < n; k++) if ((k != 4 || op != OP_ExtInst) && (at(c, s->w[k]) || changed(stage(c, s->w[k])))) c->bad = 1;
	}
}

/* an output that some stage before the fragment shader writes */
static int before_frag(const spv_mod *m, uint32_t var)
{
	for (int i = 0; i < m->first_type; i++) {
		const spv_inst *s = &m->ins[i]; if (SPV_OP(*s) != SpvOpEntryPoint || s->w[1] == MODEL_Fragment) continue;
		for (uint32_t k = 3 + (uint32_t)strlen((const char *)&s->w[3]) / 4 + 1; k < SPV_WC(*s); k++) if (s->w[k] == var) return 1;
	}
	return 0;
}

int xpvk_lower_small(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn)
{
	spv_mod m; if (spv_parse(&m, code, nwords)) return -1;
	spv_edit e; spv_edit_init(&e, &m); int r = 0, has[3] = { 0, 0, 0 }; uint32_t glsl = 0;
	C c = { .m = &m, .e = &e, .bound = m.hdr[3] }; c.moved = calloc((size_t)m.nins + 1, 1); c.at = calloc(c.bound, sizeof *c.at); c.p = calloc(c.bound, sizeof *c.p); if (!c.moved || !c.at || !c.p) goto end;
	for (int i = 0; i < m.first_type; i++) {
		const spv_inst *s = &m.ins[i]; uint32_t op = SPV_OP(*s);
		if (op == OP_ExtInstImport && SPV_WC(*s) == 6 && !memcmp(&s->w[2], "GLSL.std.450", 13)) glsl = s->w[1];
		if (op != SpvOpCapability) continue;
		uint32_t k = s->w[1]; has[0] |= k == 39; has[1] |= k == 22; has[2] |= k == 9;
		if (k == 4434 || k == 4449) { uint32_t q = k - 1; spv_emit(&e.repl[i], SpvOpCapability, 1, &q); } else if (k == 4435 || k == 4436 || k == 4450) e.drop[i] = 1;	/* for storage buffers they stay */
	}
	c.u32 = have(&c, SpvOpTypeInt, 4, 32, 0, 1); int n = 0;
	for (int i = m.first_type; i < m.first_fn && !c.bad; i++) {
		const spv_inst *s = &m.ins[i]; if (SPV_OP(*s) != SpvOpVariable) continue;
		uint32_t sc = s->w[3], t = spv_def(&m, s->w[1])->w[3]; const spv_inst *d = spv_def(&m, t); if (!d) continue;
		uint32_t st = SPV_OP(*d) == SpvOpTypeArray || SPV_OP(*d) == SpvOpTypeRuntimeArray ? d->w[2] : t;
		if ((sc == SpvScPushConstant || (sc == SpvScUniform && spv_decoration(&m, st, SpvDecBlock, NULL))) && small(&c, t, 3, 0)) {
			if (c.nb == 32) { c.bad = 1; break; }
			if (sc == SpvScUniform && !c.v4) c.v4 = vec(&c, c.u32, 4, 1);
			declare(&c, i); n++;
		} else if ((sc == SC_Input || (sc == SC_Output && before_frag(&m, s->w[2]))) && small(&c, t, 2, 0)) {
			if (SPV_WC(*s) > 4) { c.bad = 1; break; }	/* with an initial value */
			uint32_t w = wide(&c, t), p = spv_new_id(&m); spv_emitv(&e.repl[i], SpvOpTypePointer, 3, p, sc, w); spv_emitv(&e.repl[i], SpvOpVariable, 3, p, s->w[2], sc); c.p[s->w[2]] = (io){ t, w, sc }; n++;
		}
	}
	for (int i = m.first_fn; n && i < m.nins && !c.bad; i++) one(&c, i, glsl);
	if (!n || c.bad) goto end;
	for (int i = 0; i < m.first_type; i++) { const spv_inst *s = &m.ins[i]; uint32_t op = SPV_OP(*s); if ((op == SpvOpName || op == SpvOpDecorate) && s->w[1] < c.bound && c.at[s->w[1]] && spv_def(&m, s->w[1]) && SPV_OP(*spv_def(&m, s->w[1])) != SpvOpVariable) e.drop[i] = 1; }
	if (!has[0] || !has[1] || !has[2]) for (int i = m.first_type; i < m.first_fn; i++) {	/* small values are computed with now */
		const spv_inst *s = &m.ins[i]; uint32_t op = SPV_OP(*s); int k = op == SpvOpTypeInt && s->w[2] == 8 ? 0 : op == SpvOpTypeInt && s->w[2] == 16 ? 1 : op == SpvOpTypeFloat && s->w[2] == 16 ? 2 : -1;
		if (k >= 0 && !has[k]) { has[k] = 1; spv_emitv(&e.caps, SpvOpCapability, 1, k == 0 ? 39 : k == 1 ? 22 : 9); }
	}
	spv_write(&m, &e, out, outn); r = 1;
end:
	for (uint32_t i = 0; c.at && i < c.bound; i++) free(c.at[i]);
	free(c.at); free(c.p); free(c.moved); spv_edit_free(&e, &m); spv_free(&m);
	return r;
}
