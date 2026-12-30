// SPDX-License-Identifier: Apache-2.0
// xpvk: storageBuffer8BitAccess for the A6xx path of the Adreno 863.1 compiler.
//
// On the A660 the blob builds 8-bit storage-buffer loads with the byte index scaled as a 32-bit index (a[i] reads byte
// 4*i) and fails every 8-bit storage-buffer store (vkCreate*Pipelines = VK_ERROR_UNKNOWN). Measured 2026-12-16 with
// glslc shaders: load-only, store-only, scalar, u8vec4, constant index. Upstream Turnip also enables 8-bit storage
// only on A7xx.
//
// This pass rewrites every load/store of 8-bit scalars or vectors (or aggregates containing them) through a
// StorageBuffer pointer into accesses of a 32-bit alias of the same descriptor (struct { uint w[]; }, same set and
// binding):
//   load  byte at off:  (w[off >> 2] >> ((off & 3) * 8)) & 0xff
//   store byte at off:  atomicAnd(w[off >> 2], ~(0xff << sh)); atomicOr(w[off >> 2], v << sh)
// The atomics keep neighbouring bytes written by other invocations intact. Tested on the A660 with 64 invocations
// storing adjacent bytes: 256/256 correct (3 runs). Where the place of the bytes in their words is known (u8vec4, structs, i * 4 + 1), one
// access does all bytes of a word: a load, a plain store of a whole word, or two atomics for a part of one (debug.vendor.xpvk.bytes, 0: always
// byte by byte). Offsets come from the Offset/ArrayStride decorations along the
// access chain. Pointers that are not an access chain on a buffer variable (variable pointers, OpPtrAccessChain,
// physical storage buffers) are left alone.
#include "spv.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
	spv_mod *m; spv_edit *e;
	uint32_t u32, u8, c0, c2, c3, cff, cscope, csem;
	struct alias { uint32_t var, alias, ptr_u32, sc; int is_array; } al[32]; int nal;
	int failed;
	/* the access being rewritten: its first byte is the known-th of a word (-1: not known), word w0 of the buffer; the words loaded, the bytes to store */
	int known; uint32_t base, w0, at[64], word[64]; int nwords; uint32_t part[64][4]; int16_t fixed[64][4];	/* fixed: its value, -1: not known */
} ctx;
int xp_bytes = 1;
/* a byte offset: that of the access + k */

static const spv_inst *def(ctx *c, uint32_t id) { return spv_def(c->m, id); }

static int is_i8(ctx *c, uint32_t t) { const spv_inst *d = def(c, t); return d && SPV_OP(*d) == SpvOpTypeInt && d->w[2] == 8; }

static int has_8bit(ctx *c, uint32_t t, int depth)
{
	const spv_inst *d = def(c, t);
	if (!d || depth > 16) return 0;
	switch (SPV_OP(*d)) {
	case SpvOpTypeInt: return d->w[2] == 8;
	case SpvOpTypeVector: return is_i8(c, d->w[2]);
	case SpvOpTypeArray: case SpvOpTypeRuntimeArray: return has_8bit(c, d->w[2], depth + 1);
	case SpvOpTypeStruct:
		for (uint32_t k = 2; k < SPV_WC(*d); k++) if (has_8bit(c, d->w[k], depth + 1)) return 1;
		return 0;
	default: return 0;
	}
}

/* Result type of a pointer-valued id. */
static uint32_t type_of(ctx *c, uint32_t id) { const spv_inst *d = def(c, id); return d ? d->w[1] : 0; }
static uint32_t pointee(ctx *c, uint32_t ptype) { const spv_inst *d = def(c, ptype); return d && SPV_OP(*d) == SpvOpTypePointer ? d->w[3] : 0; }
static uint32_t ptr_sc(ctx *c, uint32_t ptype) { const spv_inst *d = def(c, ptype); return d && SPV_OP(*d) == SpvOpTypePointer ? d->w[2] : 0; }

static int is_block(ctx *c, uint32_t st)
{
	return spv_decoration(c->m, st, SpvDecBlock, NULL) || spv_decoration(c->m, st, SpvDecBufferBlock, NULL);
}

/* Resolve an access-chain pointer to its variable and full index list. */
static int resolve(ctx *c, uint32_t ptr, uint32_t *var, uint32_t *idx, int *nidx, int *nonuniform)
{
	const spv_inst *d = def(c, ptr);
	if (!d) return 0;
	if (spv_decoration(c->m, ptr, SpvDecNonUniform, NULL)) *nonuniform = 1;
	uint32_t op = SPV_OP(*d);
	if (op == SpvOpVariable) { *var = ptr; return 1; }
	if (op == SpvOpCopyObject) return resolve(c, d->w[3], var, idx, nidx, nonuniform);
	if (op != SpvOpAccessChain && op != SpvOpInBoundsAccessChain) return 0;
	if (!resolve(c, d->w[3], var, idx, nidx, nonuniform)) return 0;
	for (uint32_t k = 4; k < SPV_WC(*d); k++) { if (*nidx >= 32) return 0; idx[(*nidx)++] = d->w[k]; }
	return 1;
}

/* The alias variable (struct { uint w[]; } at the same descriptor) for a buffer variable. */
static struct alias *alias_for(ctx *c, uint32_t var)
{
	for (int i = 0; i < c->nal; i++) if (c->al[i].var == var) return &c->al[i];
	if (c->nal == 32) return NULL;
	spv_mod *m = c->m; spv_edit *e = c->e;
	uint32_t vptype = type_of(c, var), sc = ptr_sc(c, vptype), t = pointee(c, vptype);
	const spv_inst *td = def(c, t);
	int is_array = td && (SPV_OP(*td) == SpvOpTypeArray || SPV_OP(*td) == SpvOpTypeRuntimeArray);
	uint32_t rta = spv_new_id(m), st = spv_new_id(m), top = st, ptr = spv_new_id(m), av = spv_new_id(m);
	spv_emitv(&e->globals, SpvOpTypeRuntimeArray, 2, rta, c->u32);
	spv_emitv(&e->globals, SpvOpTypeStruct, 2, st, rta);
	if (is_array) {
		top = spv_new_id(m);
		if (SPV_OP(*td) == SpvOpTypeArray) spv_emitv(&e->globals, SpvOpTypeArray, 3, top, st, td->w[3]);
		else spv_emitv(&e->globals, SpvOpTypeRuntimeArray, 2, top, st);
	}
	spv_emitv(&e->globals, SpvOpTypePointer, 3, ptr, sc, top);
	spv_emitv(&e->globals, SpvOpVariable, 3, ptr, av, sc);
	spv_emitv(&e->annots, SpvOpDecorate, 3, rta, SpvDecArrayStride, 4);
	spv_emitv(&e->annots, SpvOpMemberDecorate, 4, st, 0, SpvDecOffset, 0);
	uint32_t blockdec = sc == SpvScStorageBuffer ? SpvDecBlock : SpvDecBufferBlock;
	spv_emitv(&e->annots, SpvOpDecorate, 2, st, blockdec);
	/* copy the variable's decorations (DescriptorSet, Binding, Coherent, Volatile, Restrict, NonWritable ...) */
	for (int i = 0; i < m->first_type; i++) {
		const spv_inst *s = &m->ins[i];
		if (SPV_OP(*s) == SpvOpDecorate && s->w[1] == var) {
			uint32_t ops[8]; int n = SPV_WC(*s) - 1; if (n > 8) n = 8;
			memcpy(ops, s->w + 1, n * 4); ops[0] = av;
			spv_emit(&e->annots, SpvOpDecorate, n, ops);
		}
	}
	if (m->hdr[1] >= 0x00010400 && e->niface < 64) e->iface[e->niface++] = av;
	struct alias *a = &c->al[c->nal++];
	a->var = var; a->alias = av; a->ptr_u32 = spv_type_ptr(m, e, sc, c->u32); a->sc = sc; a->is_array = is_array;
	return a;
}

/* uint value of an index id (any integer width/signedness) */
static uint32_t as_u32(ctx *c, spv_buf *b, uint32_t id)
{
	const spv_inst *td = def(c, type_of(c, id));
	if (!td || SPV_OP(*td) != SpvOpTypeInt) { c->failed = 1; return id; }
	if (td->w[2] == 32 && td->w[3] == 0) return id;
	uint32_t r = spv_new_id(c->m);
	if (td->w[2] == 32) spv_emitv(b, SpvOpBitcast, 3, c->u32, r, id);
	else if (td->w[3]) spv_emitv(b, SpvOpSConvert, 3, c->u32, r, id);
	else spv_emitv(b, SpvOpUConvert, 3, c->u32, r, id);
	return r;
}

static uint32_t op2(ctx *c, spv_buf *b, uint32_t op, uint32_t x, uint32_t y) { uint32_t r = spv_new_id(c->m); spv_emitv(b, op, 4, c->u32, r, x, y); return r; }
static uint32_t add(ctx *c, spv_buf *b, uint32_t x, uint32_t y) { return op2(c, b, SpvOpIAdd, x, y); }
static uint32_t mul(ctx *c, spv_buf *b, uint32_t x, uint32_t y) { return op2(c, b, SpvOpIMul, x, y); }

/* the low bits of an integer that are known: returns how many (0 to 8), *r: they */
static int low_bits(ctx *c, uint32_t id, uint32_t *r, int depth)
{
	const spv_inst *d = def(c, id); uint32_t v, a = 0, b = 0; int x, y, n;
	*r = 0;
	if (!d || depth > 8) return 0;
	if (spv_const_value(c->m, id, &v)) { *r = v & 255; return 8; }
	switch (SPV_OP(*d)) {
	case SpvOpUConvert: case SpvOpSConvert: case SpvOpBitcast: case SpvOpCopyObject: {
		const spv_inst *t = def(c, type_of(c, d->w[3])), *u = def(c, d->w[1]);
		return t && u && SPV_OP(*t) == SpvOpTypeInt && SPV_OP(*u) == SpvOpTypeInt ? low_bits(c, d->w[3], r, depth + 1) : 0;
	}
	case SpvOpShiftLeftLogical:
		if (!spv_const_value(c->m, d->w[4], &v) || v > 31) return 0;
		n = low_bits(c, d->w[3], &a, depth + 1) + (int)v; *r = v < 8 ? a << v & 255 : 0; return n > 8 ? 8 : n;
	case SpvOpIAdd: case SpvOpISub: case SpvOpIMul: case SpvOpBitwiseOr: case SpvOpBitwiseAnd: break;
	default: return 0;
	}
	x = low_bits(c, d->w[3], &a, depth + 1); y = low_bits(c, d->w[4], &b, depth + 1);
	switch (SPV_OP(*d)) {
	case SpvOpIAdd: v = a + b; n = x < y ? x : y; break;
	case SpvOpISub: v = a - b; n = x < y ? x : y; break;
	case SpvOpBitwiseOr: v = a | b; n = x < y ? x : y; break;
	case SpvOpBitwiseAnd: for (n = 0; n < 8 && ((n < x && n < y) || (n < x && !(a >> n & 1)) || (n < y && !(b >> n & 1))); n++) ; v = a & b; break;
	default:	/* a times b: zeros at the end of one push the unknown bits of the other up */
		v = a * b; { int za = 0, zb = 0; while (za < x && !(a >> za & 1)) za++; while (zb < y && !(b >> zb & 1)) zb++; n = x + zb < y + za ? x + zb : y + za; if (n > 8) n = 8; }
	}
	*r = v & ((1u << n) - 1);
	return n;
}

/* Where the access chain (indices after the descriptor index) points, from the block start: c->base in bytes, or, with c->known, c->w0 in words.
 * *leaf = final type. */
static void chain_offset(ctx *c, spv_buf *b, uint32_t type, const uint32_t *idx, int nidx, uint32_t *leaf)
{
	uint32_t konst = 0, dyn = 0, rest = 0, size[32]; int bits = 8, whole = 1;
	c->known = -1; c->nwords = 0; c->base = c->w0 = c->c0;
	for (int i = 0; i < nidx; i++) {
		const spv_inst *td = def(c, type);
		if (!td) { c->failed = 1; return; }
		uint32_t op = SPV_OP(*td), cv;
		size[i] = 0;
		if (op == SpvOpTypeStruct) {
			uint32_t off = 0;
			if (!spv_const_value(c->m, idx[i], &cv) || !spv_member_decoration(c->m, type, cv, SpvDecOffset, &off)) { c->failed = 1; return; }
			konst += off; type = td->w[2 + cv];
			continue;
		} else if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray) {
			if (!spv_decoration(c->m, type, SpvDecArrayStride, &size[i])) { c->failed = 1; return; }
		} else if (op == SpvOpTypeVector) {
			const spv_inst *cd = def(c, td->w[2]);
			size[i] = cd && SPV_OP(*cd) == SpvOpTypeInt ? cd->w[2] / 8 : 4;
		} else { c->failed = 1; return; }
		type = td->w[2];
		if (spv_const_value(c->m, idx[i], &cv)) { konst += cv * size[i]; size[i] = 0; continue; }
		uint32_t r; int n = low_bits(c, idx[i], &r, 0);
		for (uint32_t z = size[i]; n < 8 && z && !(z & 1); z >>= 1) n++;
		if (n < bits) bits = n;
		rest += r * size[i]; whole &= !(size[i] & 3);
	}
	*leaf = type;
	if (xp_bytes && bits >= 2) c->known = (int)((konst + rest) & 3);
	const uint32_t unit = c->known >= 0 && whole ? 4 : 1;	/* no need to go through bytes */
	for (int i = 0; i < nidx; i++) if (size[i]) {
		uint32_t t = as_u32(c, b, idx[i]);
		if (size[i] != unit || !xp_bytes) t = mul(c, b, t, spv_const_u32(c->m, c->e, size[i] / unit));
		dyn = dyn ? add(c, b, dyn, t) : t;
	}
	uint32_t k = spv_const_u32(c->m, c->e, konst / unit), at = dyn ? (konst / unit ? add(c, b, dyn, k) : dyn) : k;
	if (unit == 4) c->w0 = at; else c->base = at;
	if (unit == 1 && c->known >= 0) c->w0 = op2(c, b, SpvOpShiftRightLogical, at, c->c2);
}

/* Pointer to the 32-bit word holding byte `off`, and the bit shift of that byte. */
static uint32_t word_ptr(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nonuniform, uint32_t off, uint32_t *sh)
{
	spv_mod *m = c->m;
	uint32_t wi = spv_new_id(m), lo = spv_new_id(m), s = spv_new_id(m), p = spv_new_id(m);
	spv_emitv(b, SpvOpShiftRightLogical, 4, c->u32, wi, off, c->c2);
	spv_emitv(b, SpvOpBitwiseAnd, 4, c->u32, lo, off, c->c3);
	spv_emitv(b, SpvOpShiftLeftLogical, 4, c->u32, s, lo, c->c3);
	if (a->is_array) spv_emitv(b, SpvOpAccessChain, 6, a->ptr_u32, p, a->alias, desc, c->c0, wi);
	else spv_emitv(b, SpvOpAccessChain, 5, a->ptr_u32, p, a->alias, c->c0, wi);
	if (nonuniform) spv_emitv(&c->e->annots, SpvOpDecorate, 2, p, SpvDecNonUniform);
	*sh = s;
	return p;
}

/* the offset of byte k of the access */
static uint32_t byte_at(ctx *c, spv_buf *b, uint32_t k) { return k ? add(c, b, c->base, spv_const_u32(c->m, c->e, k)) : c->base; }

/* with a known place: pointer to the n-th word of the access */
static uint32_t word_at(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nonuniform, uint32_t n)
{
	uint32_t p = spv_new_id(c->m), wi = n ? add(c, b, c->w0, spv_const_u32(c->m, c->e, n)) : c->w0;
	if (a->is_array) spv_emitv(b, SpvOpAccessChain, 6, a->ptr_u32, p, a->alias, desc, c->c0, wi);
	else spv_emitv(b, SpvOpAccessChain, 5, a->ptr_u32, p, a->alias, c->c0, wi);
	if (nonuniform) spv_emitv(&c->e->annots, SpvOpDecorate, 2, p, SpvDecNonUniform);
	return p;
}

static uint32_t load_byte(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nu, uint32_t k, uint32_t rtype, uint32_t rid)
{
	spv_mod *m = c->m; uint32_t v;
	if (c->known >= 0) {
		uint32_t n = (c->known + k) >> 2, sh = ((c->known + k) & 3) * 8; int i = 0;
		while (i < c->nwords && c->at[i] != n) i++;
		if (i == c->nwords) {
			if (i == 64) i = 0; else c->nwords++;
			c->at[i] = n; uint32_t p = word_at(c, b, a, desc, nu, n); c->word[i] = spv_new_id(m);
			spv_emitv(b, SpvOpLoad, 3, c->u32, c->word[i], p);
		}
		v = sh ? op2(c, b, SpvOpShiftRightLogical, c->word[i], spv_const_u32(m, c->e, sh)) : c->word[i];
	} else {
		uint32_t sh, p = word_ptr(c, b, a, desc, nu, byte_at(c, b, k), &sh), w = spv_new_id(m);
		spv_emitv(b, SpvOpLoad, 3, c->u32, w, p);
		v = op2(c, b, SpvOpShiftRightLogical, w, sh);
	}
	const spv_inst *td = def(c, rtype);
	int sign = td && td->w[3];
	uint32_t r = rid ? rid : spv_new_id(m);
	if (!sign) spv_emitv(b, SpvOpUConvert, 3, rtype, r, v);
	else { uint32_t t = spv_new_id(m); spv_emitv(b, SpvOpUConvert, 3, c->u8, t, v); spv_emitv(b, SpvOpBitcast, 3, rtype, r, t); }
	return r;
}

/* some bytes of a word: those of ones are cleared, then those of v set. A byte that is 0 or 255 for sure needs only one of the two */
static void store_part(ctx *c, spv_buf *b, uint32_t p, uint32_t zeros, uint32_t v, int zero, int ones)
{
	if (!ones) spv_emitv(b, SpvOpAtomicAnd, 6, c->u32, spv_new_id(c->m), p, c->cscope, c->csem, zeros);
	if (!zero) spv_emitv(b, SpvOpAtomicOr, 6, c->u32, spv_new_id(c->m), p, c->cscope, c->csem, v);
}

/* the bytes store_byte() kept back */
static void store_words(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nu)
{
	for (int i = 0; i < c->nwords; i++) {
		uint32_t v = 0, mask = 0, sum = 0;
		for (uint32_t k = 0; k < 4; k++) if (c->part[i][k]) {
			mask |= 255u << k * 8;
			if (c->fixed[i][k] >= 0) { sum |= (uint32_t)c->fixed[i][k] << k * 8; continue; }
			uint32_t t = k ? op2(c, b, SpvOpShiftLeftLogical, c->part[i][k], spv_const_u32(c->m, c->e, k * 8)) : c->part[i][k];
			v = v ? op2(c, b, SpvOpBitwiseOr, v, t) : t;
		}
		const int all = !v;	/* fixed */
		if (all) v = spv_const_u32(c->m, c->e, sum); else if (sum) v = op2(c, b, SpvOpBitwiseOr, v, spv_const_u32(c->m, c->e, sum));
		uint32_t p = word_at(c, b, a, desc, nu, c->at[i]);
		if (mask == ~0u) spv_emitv(b, SpvOpStore, 2, p, v); else store_part(c, b, p, spv_const_u32(c->m, c->e, ~mask), v, all && !sum, all && sum == mask);
	}
	c->nwords = 0;
}

static void store_byte(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nu, uint32_t k, uint32_t val, uint32_t vtype)
{
	spv_mod *m = c->m; uint32_t v8 = val, v32, x;
	const spv_inst *td = def(c, vtype), *vd = def(c, val); int fixed = spv_const_value(m, val, &x);
	if (vd && SPV_OP(*vd) == SpvOpConstantNull) fixed = 1, x = 0;
	if (fixed && xp_bytes) v32 = spv_const_u32(m, c->e, x &= 255);
	else {
		fixed = 0;
		if (td && td->w[3]) { v8 = spv_new_id(m); spv_emitv(b, SpvOpBitcast, 3, c->u8, v8, val); }
		v32 = spv_new_id(m); spv_emitv(b, SpvOpUConvert, 3, c->u32, v32, v8);
	}
	if (c->known >= 0) {
		uint32_t n = (c->known + k) >> 2; int i = 0;
		while (i < c->nwords && c->at[i] != n) i++;
		if (i == 64) { store_words(c, b, a, desc, nu); i = 0; }
		if (i == c->nwords) { c->nwords++; c->at[i] = n; memset(c->part[i], 0, sizeof c->part[i]); }
		c->part[i][(c->known + k) & 3] = v32; c->fixed[i][(c->known + k) & 3] = fixed ? (int16_t)x : -1;
		return;
	}
	uint32_t sh, p = word_ptr(c, b, a, desc, nu, byte_at(c, b, k), &sh), vs = op2(c, b, SpvOpShiftLeftLogical, v32, sh), mk = op2(c, b, SpvOpShiftLeftLogical, c->cff, sh), nm = spv_new_id(m);
	spv_emitv(b, SpvOpNot, 3, c->u32, nm, mk);
	store_part(c, b, p, nm, vs, fixed && !x, fixed && x == 255);
}

/* Load a value of `type` that starts at byte `off` of the access (8-bit leaves through the alias, others through original pointers). */
static uint32_t load_any(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nu, uint32_t off, uint32_t type, uint32_t rid, uint32_t optr, uint32_t sc, int depth)
{
	spv_mod *m = c->m; const spv_inst *td = def(c, type);
	if (!td || depth > 8) { c->failed = 1; return 0; }
	uint32_t op = SPV_OP(*td);
	if (!has_8bit(c, type, 0)) {	/* plain member: original pointer access */
		uint32_t r = rid ? rid : spv_new_id(m);
		spv_emitv(b, SpvOpLoad, 3, type, r, optr);
		return r;
	}
	if (op == SpvOpTypeInt) return load_byte(c, b, a, desc, nu, off, type, rid);
	uint32_t comps[64]; int nc = 0;
	if (op == SpvOpTypeVector) {
		for (uint32_t k = 0; k < td->w[3] && nc < 64; k++)
			comps[nc++] = load_byte(c, b, a, desc, nu, off + k, td->w[2], 0);
	} else if (op == SpvOpTypeStruct) {
		for (uint32_t k = 2; k < SPV_WC(*td) && nc < 64; k++) {
			uint32_t mo = 0; spv_member_decoration(m, type, k - 2, SpvDecOffset, &mo);
			uint32_t mt = td->w[k], mp = spv_new_id(m), ck = spv_const_u32(m, c->e, k - 2);
			spv_emitv(b, SpvOpAccessChain, 4, spv_type_ptr(m, c->e, sc, mt), mp, optr, ck);
			comps[nc++] = load_any(c, b, a, desc, nu, off + mo, mt, 0, mp, sc, depth + 1);
		}
	} else if (op == SpvOpTypeArray) {
		uint32_t len, stride = 0;
		if (!spv_const_value(m, td->w[3], &len) || len > 64 || !spv_decoration(m, type, SpvDecArrayStride, &stride)) { c->failed = 1; return 0; }
		for (uint32_t k = 0; k < len; k++) {
			uint32_t mp = spv_new_id(m), ck = spv_const_u32(m, c->e, k);
			spv_emitv(b, SpvOpAccessChain, 4, spv_type_ptr(m, c->e, sc, td->w[2]), mp, optr, ck);
			comps[nc++] = load_any(c, b, a, desc, nu, off + k * stride, td->w[2], 0, mp, sc, depth + 1);
		}
	} else { c->failed = 1; return 0; }
	uint32_t r = rid ? rid : spv_new_id(m);
	uint32_t ops[66]; ops[0] = type; ops[1] = r; memcpy(ops + 2, comps, nc * 4);
	spv_emit(b, SpvOpCompositeConstruct, nc + 2, ops);
	return r;
}

static void store_any(ctx *c, spv_buf *b, struct alias *a, uint32_t desc, int nu, uint32_t off, uint32_t type, uint32_t val, uint32_t optr, uint32_t sc, int depth)
{
	spv_mod *m = c->m; const spv_inst *td = def(c, type);
	if (!td || depth > 8) { c->failed = 1; return; }
	uint32_t op = SPV_OP(*td);
	if (!has_8bit(c, type, 0)) { spv_emitv(b, SpvOpStore, 2, optr, val); return; }
	if (op == SpvOpTypeInt) { store_byte(c, b, a, desc, nu, off, val, type); return; }
	if (op == SpvOpTypeVector) {
		const spv_inst *vd = def(c, val); int parts = vd && SPV_OP(*vd) == SpvOpConstantComposite;
		for (uint32_t k = 0; k < td->w[3]; k++) {
			uint32_t x = parts ? vd->w[3 + k] : spv_new_id(m); if (!parts) spv_emitv(b, SpvOpCompositeExtract, 4, td->w[2], x, val, k);
			store_byte(c, b, a, desc, nu, off + k, x, td->w[2]);
		}
	} else if (op == SpvOpTypeStruct) {
		for (uint32_t k = 2; k < SPV_WC(*td); k++) {
			uint32_t mo = 0; spv_member_decoration(m, type, k - 2, SpvDecOffset, &mo);
			uint32_t mt = td->w[k], x = spv_new_id(m), mp = spv_new_id(m), ck = spv_const_u32(m, c->e, k - 2);
			spv_emitv(b, SpvOpCompositeExtract, 4, mt, x, val, k - 2);
			spv_emitv(b, SpvOpAccessChain, 4, spv_type_ptr(m, c->e, sc, mt), mp, optr, ck);
			store_any(c, b, a, desc, nu, off + mo, mt, x, mp, sc, depth + 1);
		}
	} else if (op == SpvOpTypeArray) {
		uint32_t len, stride = 0;
		if (!spv_const_value(m, td->w[3], &len) || len > 64 || !spv_decoration(m, type, SpvDecArrayStride, &stride)) { c->failed = 1; return; }
		for (uint32_t k = 0; k < len; k++) {
			uint32_t x = spv_new_id(m), mp = spv_new_id(m), ck = spv_const_u32(m, c->e, k);
			spv_emitv(b, SpvOpCompositeExtract, 4, td->w[2], x, val, k);
			spv_emitv(b, SpvOpAccessChain, 4, spv_type_ptr(m, c->e, sc, td->w[2]), mp, optr, ck);
			store_any(c, b, a, desc, nu, off + k * stride, td->w[2], x, mp, sc, depth + 1);
		}
	} else c->failed = 1;
}

/* Rewrite one OpLoad / OpStore if it accesses 8-bit data through a buffer variable. */
static int rewrite(ctx *c, int i)
{
	spv_mod *m = c->m; const spv_inst *s = &m->ins[i];
	uint32_t op = SPV_OP(*s), ptr = op == SpvOpLoad ? s->w[3] : s->w[1];
	uint32_t pt = type_of(c, ptr), sc = ptr_sc(c, pt), t = pointee(c, pt);
	if ((sc != SpvScStorageBuffer && sc != SpvScUniform) || !has_8bit(c, t, 0)) return 0;
	uint32_t var = 0, idx[32]; int nidx = 0, nu = 0;
	if (!resolve(c, ptr, &var, idx, &nidx, &nu)) return 0;
	uint32_t vt = pointee(c, type_of(c, var));
	const spv_inst *vtd = def(c, vt);
	if (!vtd) return 0;
	int is_array = SPV_OP(*vtd) == SpvOpTypeArray || SPV_OP(*vtd) == SpvOpTypeRuntimeArray;
	uint32_t block = is_array ? vtd->w[2] : vt;
	if (!is_block(c, block)) return 0;
	if (sc == SpvScUniform && !spv_decoration(m, block, SpvDecBufferBlock, NULL)) return 0;	/* real UBO: not ours */
	if (is_array && nidx == 0) return 0;	/* load of the whole descriptor array */
	struct alias *a = alias_for(c, var);
	if (!a) return 0;
	spv_buf *b = &c->e->repl[i];
	uint32_t desc = is_array ? idx[0] : 0, leaf = 0;
	int failed0 = c->failed;
	chain_offset(c, b, block, idx + is_array, nidx - is_array, &leaf);
	if (op == SpvOpLoad) load_any(c, b, a, desc, nu, 0, s->w[1], s->w[2], ptr, sc, 0);
	else { store_any(c, b, a, desc, nu, 0, t, s->w[2], ptr, sc, 0); store_words(c, b, a, desc, nu); }
	if (c->failed && !failed0) { spv_buf_free(b); c->failed = 0; return 0; }	/* leave this access as it was */
	return 1;
}

int xpvk_lower_8bit(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn)
{
	spv_mod m;
	if (spv_parse(&m, code, nwords)) return -1;
	int any8 = 0;
	for (int i = 0; i < m.first_fn && !any8; i++) if (SPV_OP(m.ins[i]) == SpvOpTypeInt && m.ins[i].w[2] == 8) any8 = 1;
	if (!any8) { spv_free(&m); return 0; }
	spv_edit e; spv_edit_init(&e, &m);
	ctx c = { .m = &m, .e = &e };
	c.u32 = spv_type_int(&m, &e, 32, 0); c.u8 = spv_type_int(&m, &e, 8, 0);
	c.c0 = spv_const_u32(&m, &e, 0); c.c2 = spv_const_u32(&m, &e, 2); c.c3 = spv_const_u32(&m, &e, 3);
	c.cff = spv_const_u32(&m, &e, 0xff); c.cscope = spv_const_u32(&m, &e, 1 /* Device */); c.csem = spv_const_u32(&m, &e, 0);
	int has_int8 = 0;
	for (int i = 0; i < m.nins && SPV_OP(m.ins[i]) == SpvOpCapability; i++) if (m.ins[i].w[1] == 39) has_int8 = 1;
	if (!has_int8) spv_emitv(&e.caps, SpvOpCapability, 1, 39);	/* Int8: the lowered code converts 32-bit words to 8-bit values */
	int n = 0;
	for (int i = m.first_fn; i < m.nins; i++) {
		uint32_t op = SPV_OP(m.ins[i]);
		if (op == SpvOpLoad || op == SpvOpStore) n += rewrite(&c, i);
	}
	int r = 0;
	if (n) { spv_write(&m, &e, out, outn); r = 1; }
	spv_edit_free(&e, &m); spv_free(&m);
	return r;
}
