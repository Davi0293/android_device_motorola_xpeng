// SPDX-License-Identifier: Apache-2.0
// xpvk: atomic operations on 64-bit integers in storage buffers, buffers by address and shared memory (Vulkan 1.2: shaderBufferInt64Atomics, shaderSharedInt64Atomics).
//
// The A6xx has none; 863.1 compiles them into compare-and-swap loops of a 64-bit instruction that never writes. Each such instruction becomes a call of a function of its own:
// - Adding, subtracting and the bit operations whose result nobody reads, in storage buffers and buffers by address: two 32-bit atomics (the carry of the lower half goes into
//   the upper one). No lock, no loop. Only if the shader has no other kind of 64-bit atomic there, since a lock does not keep these out.
// - Everything else reads, computes and writes under a lock picked by the place in memory: one of 4096 words in a buffer of the device (its address is a constant in the shader),
//   for shared memory one of 64 words in shared memory. A volatile load checks the lock before the compare-exchange; when all active lanes want the same lock, one elected lane
//   acquires it once and runs the wave's lanes in turn under it (otherwise all try in parallel on turn 0, one per wave on retries), avoiding UCHE atomic saturation across SPs.
//   The loop goes on until all lanes of the wave are through: with an end per lane 863.1 moves the locked part behind the loop, where the GPU has whoever got the lock wait for
//   the lanes that want it. TURNS ends it in any case: nothing here can hang the GPU.
// - Minimum, maximum, and, or, and relaxed-unequal compare-exchange: where the value read shows nothing would change, that is all (and no-op writes inside the lock are skipped).
// Helper pixels do nothing. A pointer that is not an access chain of a variable or an address is left alone.
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { OP_MemoryModel = 14, OP_ConstantNull = 46, OP_Phi = 245, OP_LoopMerge = 246, OP_SelectionMerge = 247, OP_Branch = 249, OP_BranchConditional = 250, OP_ReturnValue = 254, OP_FunctionEnd = 56, OP_FunctionCall = 57,
	OP_ConvertUToPtr = 120, OP_AtomicLoad = 227, OP_AtomicStore, OP_AtomicExchange, OP_AtomicCompareExchange, OP_AtomicIIncrement = 232, OP_AtomicIDecrement, OP_AtomicIAdd, OP_AtomicISub, OP_AtomicSMin, OP_AtomicUMin, OP_AtomicSMax, OP_AtomicUMax,
	OP_AtomicAnd64 = 240, OP_AtomicOr64, OP_AtomicXor, OP_MemoryBarrier = 225, OP_Select = 169, OP_IEqual = 170, OP_INotEqual = 171, OP_UGreaterThan = 172, OP_SGreaterThan = 173, OP_ULessThan = 176, OP_SLessThan = 177, OP_ISub = 130, OP_BitwiseXor = 198,
	SC_Workgroup = 4, SC_Physical = 5349, SC_Input = 1, SC_Function = 7, LOCKS = XP_AT64_LOCKS, LOCAL = 64, TURNS = 1 << 18 };
typedef struct {
	spv_mod *m; spv_edit *e; spv_buf fn; int split, frag, bad, vmm;
	uint32_t u32, bool_, u64, k0, k1, scope, locks_lo, locks_hi, ptr_lock, wg, ptr_wg, helper, ptr_helper, yes, no;
	struct { uint32_t var, alias, ptr; int arr; } al[32]; int nal;
} C;

static const spv_inst *def(C *c, uint32_t id) { return spv_def(c->m, id); }
static uint32_t id(C *c) { return spv_new_id(c->m); }
static uint32_t k32(C *c, uint32_t v) { return spv_const_u32(c->m, c->e, v); }
static uint32_t op2(C *c, spv_buf *b, uint32_t op, uint32_t t, uint32_t x, uint32_t y) { uint32_t r = id(c); spv_emitv(b, op, 4, t, r, x, y); return r; }
static uint32_t op1(C *c, spv_buf *b, uint32_t op, uint32_t t, uint32_t x) { uint32_t r = id(c); spv_emitv(b, op, 3, t, r, x); return r; }
static uint32_t find(C *c, uint32_t op, uint32_t n, uint32_t a, uint32_t b)	/* a type or constant at the end of the globals */
{
	for (int i = c->m->first_type; i < c->m->first_fn; i++) { const spv_inst *s = &c->m->ins[i]; if (SPV_OP(*s) != op || SPV_WC(*s) != n) continue; int t = op != OP_ConstantNull; if (n == 2 || (s->w[t ? 2 : 1] == a && (n < 4 || s->w[3] == b))) return s->w[t ? 1 : 2]; }
	spv_buf *g = &c->e->globals; for (size_t p = 0; p < g->n; p += g->w[p] >> 16) if (g->w[p] == (n << 16 | op) && op != OP_ConstantNull && (n == 2 || (g->w[p + 2] == a && (n < 4 || g->w[p + 3] == b)))) return g->w[p + 1];
	uint32_t r = id(c); if (op == OP_ConstantNull) spv_emitv(g, op, 2, a, r); else if (n == 2) spv_emitv(g, op, 1, r); else if (n == 3) spv_emitv(g, op, 2, r, a); else spv_emitv(g, op, 3, r, a, b);
	return r;
}
static uint32_t ptr(C *c, uint32_t sc, uint32_t t) { return spv_type_ptr(c->m, c->e, sc, t); }
static uint32_t wide_int(C *c, uint32_t t) { const spv_inst *d = def(c, t); return d && SPV_OP(*d) == SpvOpTypeInt && d->w[2] == 64; }

/* a pointer in the shader: a variable and indices */
typedef struct { uint32_t var, idx[16]; int n; } place;
static int resolve(C *c, uint32_t p, place *l)
{
	const spv_inst *d = def(c, p); if (!d) return 0;
	uint32_t op = SPV_OP(*d); if (op == SpvOpVariable) { l->var = p; return 1; }
	if (op == SpvOpCopyObject) return resolve(c, d->w[3], l);
	if ((op != SpvOpAccessChain && op != SpvOpInBoundsAccessChain) || !resolve(c, d->w[3], l)) return 0;
	for (uint32_t k = 4; k < SPV_WC(*d); k++) { if (l->n == 16) return 0; l->idx[l->n++] = d->w[k]; }
	return 1;
}

static uint32_t as_u32(C *c, spv_buf *b, uint32_t x, uint32_t t)
{
	const spv_inst *d = def(c, t); if (t == c->u32) return x;
	return op1(c, b, d->w[2] == 32 ? SpvOpBitcast : d->w[2] > 32 || !d->w[3] ? SpvOpUConvert : SpvOpSConvert, c->u32, x);
}

/* byte offset in the block (storage buffers); par: the indices as the function gets them. 0: not known */
static uint32_t offset(C *c, spv_buf *b, uint32_t type, const place *l, const uint32_t *par, int from)
{
	uint32_t k = 0, dyn = 0, cv, st;
	for (int i = from; i < l->n; i++) {
		const spv_inst *d = def(c, type); uint32_t op = d ? SPV_OP(*d) : 0, mul = 0; int con = spv_const_value(c->m, l->idx[i], &cv);
		if (op == SpvOpTypeStruct) { if (!con || !spv_member_decoration(c->m, type, cv, SpvDecOffset, &st)) return 0; k += st; type = d->w[2 + cv]; continue; }
		if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray) { if (!spv_decoration(c->m, type, SpvDecArrayStride, &mul)) return 0; } else if (op == SpvOpTypeVector) mul = 8; else return 0;
		type = d->w[2]; if (con) { k += cv * mul; continue; }
		uint32_t x = op2(c, b, SpvOpIMul, c->u32, as_u32(c, b, par[i], def(c, l->idx[i])->w[1]), k32(c, mul)); dyn = dyn ? op2(c, b, SpvOpIAdd, c->u32, dyn, x) : x;
	}
	return dyn ? k ? op2(c, b, SpvOpIAdd, c->u32, dyn, k32(c, k)) : dyn : k32(c, k);
}

/* struct { uint w[]; } at the descriptor of a buffer variable */
static int alias(C *c, uint32_t var)
{
	for (int i = 0; i < c->nal; i++) if (c->al[i].var == var) return i;
	if (c->nal == 32) return -1;
	const spv_inst *v = def(c, var); uint32_t sc = v->w[3], t = def(c, v->w[1])->w[3]; const spv_inst *td = def(c, t); int arr = SPV_OP(*td) == SpvOpTypeArray || SPV_OP(*td) == SpvOpTypeRuntimeArray; spv_edit *e = c->e;
	uint32_t ra = id(c), st = id(c), top = st, p = id(c), av = id(c); spv_emitv(&e->globals, SpvOpTypeRuntimeArray, 2, ra, c->u32); spv_emitv(&e->globals, SpvOpTypeStruct, 2, st, ra);
	if (arr) { top = id(c); if (SPV_OP(*td) == SpvOpTypeArray) spv_emitv(&e->globals, SpvOpTypeArray, 3, top, st, td->w[3]); else spv_emitv(&e->globals, SpvOpTypeRuntimeArray, 2, top, st); }
	spv_emitv(&e->globals, SpvOpTypePointer, 3, p, sc, top); spv_emitv(&e->globals, SpvOpVariable, 3, p, av, sc); spv_emitv(&e->annots, SpvOpDecorate, 3, ra, SpvDecArrayStride, 4); spv_emitv(&e->annots, SpvOpMemberDecorate, 4, st, 0, SpvDecOffset, 0);
	spv_emitv(&e->annots, SpvOpDecorate, 2, st, sc == SpvScStorageBuffer ? SpvDecBlock : SpvDecBufferBlock);
	for (int i = 0; i < c->m->first_type; i++) { const spv_inst *s = &c->m->ins[i]; if (SPV_OP(*s) == SpvOpDecorate && s->w[1] == var && SPV_WC(*s) < 9) { uint32_t o[8]; memcpy(o, s->w + 1, (SPV_WC(*s) - 1) * 4); o[0] = av; spv_emit(&e->annots, SpvOpDecorate, (int)SPV_WC(*s) - 1, o); } }
	if (c->m->hdr[1] >= 0x00010400 && e->niface < 64) e->iface[e->niface++] = av;
	c->al[c->nal].var = var; c->al[c->nal].alias = av; c->al[c->nal].arr = arr; c->al[c->nal].ptr = ptr(c, sc, c->u32); return c->nal++;
}

static int no_result(C *c, int at)	/* nobody reads the result */
{
	uint32_t r = c->m->ins[at].w[2]; for (int i = c->m->first_fn; i < c->m->nins; i++) if (i != at) { const spv_inst *s = &c->m->ins[i]; for (uint32_t k = 1; k < SPV_WC(*s); k++) if (s->w[k] == r) return 0; }
	return 1;
}
static int splits(uint32_t op) { return (op >= OP_AtomicIIncrement && op <= OP_AtomicISub) || (op >= OP_AtomicAnd64 && op <= OP_AtomicXor); }

static int atomic64(C *c, const spv_inst *s, uint32_t *p, uint32_t *t)
{
	uint32_t op = SPV_OP(*s); if (op < OP_AtomicLoad || op > OP_AtomicXor || op == 231) return 0;
	*p = s->w[op == OP_AtomicStore ? 1 : 3]; if (op == OP_AtomicStore) { const spv_inst *v = def(c, s->w[4]); *t = v ? v->w[1] : 0; } else *t = s->w[1];
	return *t && wide_int(c, *t);
}

/* instruction i as a function and a call of it */
static void rewrite(C *c, int i, uint32_t p, uint32_t t)
{
	const spv_inst *s = &c->m->ins[i]; uint32_t op = SPV_OP(*s), pt = def(c, p)->w[1], sc = def(c, pt)->w[2], par[24], ptype[24], arg[24]; int np = 0; spv_edit *e = c->e; spv_buf *b = &c->fn;
	place l = { 0 }; int known = resolve(c, p, &l); if (!known && sc != SC_Physical) return;
	if (sc != SC_Physical && sc != SC_Workgroup && sc != SpvScStorageBuffer && sc != SpvScUniform) return;
	uint32_t in[16]; if (sc == SC_Physical) { arg[np] = p; ptype[np++] = pt; }
	else for (int k = 0; k < l.n; k++) { const spv_inst *d = def(c, l.idx[k]); uint32_t o = SPV_OP(*d); if (o == SpvOpConstant || o == 50 || o == 52) { in[k] = l.idx[k]; continue; } in[k] = 0x80000000u | (uint32_t)np; arg[np] = l.idx[k]; ptype[np++] = d->w[1]; }
	int vat = -1, cat = -1; uint32_t v = 0, cmp = 0;
	if (op == OP_AtomicStore || op == OP_AtomicExchange || op >= OP_AtomicIAdd) { v = s->w[op == OP_AtomicStore ? 4 : 6]; vat = np; arg[np] = v; ptype[np++] = t; }
	if (op == OP_AtomicCompareExchange) { vat = np; arg[np] = s->w[7]; ptype[np++] = t; cat = np; arg[np] = s->w[8]; ptype[np++] = t; }
	uint32_t ft[26], f = id(c), fty = id(c), u = c->u64; ft[0] = fty; ft[1] = t; memcpy(ft + 2, ptype, (size_t)np * 4); spv_emit(&e->globals, SpvOpTypeFunction, np + 2, ft);	/* the same type twice is not allowed: gone again if there is one */
	spv_buf *g = &e->globals; for (size_t q = 0; q < g->n; q += g->w[q] >> 16) if (g->w[q + 1] != fty && g->w[q] == ((uint32_t)(np + 3) << 16 | SpvOpTypeFunction) && !memcmp(&g->w[q + 2], ft + 1, (size_t)(np + 1) * 4)) { g->n -= (size_t)np + 3; fty = g->w[q + 1]; break; }
	for (int q = c->m->first_type; q < c->m->first_fn; q++) if (c->m->ins[q].w[0] == ((uint32_t)(np + 3) << 16 | SpvOpTypeFunction) && !memcmp(&c->m->ins[q].w[2], ft + 1, (size_t)(np + 1) * 4)) { if (fty == ft[0]) g->n -= (size_t)np + 3; fty = c->m->ins[q].w[1]; break; }
	spv_emitv(b, SpvOpFunction, 4, t, f, 0, fty); for (int k = 0; k < np; k++) { par[k] = id(c); spv_emitv(b, SpvOpFunctionParameter, 2, ptype[k], par[k]); if (sc == SC_Physical && !k) spv_emitv(&e->annots, SpvOpDecorate, 2, par[k], 20 /* Aliased */); }
	for (int k = 0; sc != SC_Physical && k < l.n; k++) if (in[k] & 0x80000000u) in[k] = par[in[k] & 0xff];
	uint32_t entry = id(c), val = vat >= 0 ? par[vat] : 0; if (cat >= 0) cmp = par[cat];
	spv_emitv(b, SpvOpLabel, 1, entry);
	if (op == OP_AtomicIIncrement || op == OP_AtomicIDecrement) { val = op1(c, b, SpvOpUConvert, u, c->k1); if (t != u) val = op1(c, b, SpvOpBitcast, t, val); }
	uint32_t block = 0, arr = 0; if (sc != SC_Physical) { uint32_t vt = def(c, def(c, l.var)->w[1])->w[3]; const spv_inst *d = def(c, vt); arr = sc != SC_Workgroup && (SPV_OP(*d) == SpvOpTypeArray || SPV_OP(*d) == SpvOpTypeRuntimeArray); block = arr ? d->w[2] : vt; }
	if (c->split && sc != SC_Workgroup) {
		uint32_t lo, hi, plo, phi, uv = t == u ? val : op1(c, b, SpvOpBitcast, u, val); int sub = op == OP_AtomicISub || op == OP_AtomicIDecrement;
		if (sub) uv = op2(c, b, OP_ISub, u, find(c, OP_ConstantNull, 3, u, 0), uv);
		lo = op1(c, b, SpvOpUConvert, c->u32, uv); hi = op1(c, b, SpvOpUConvert, c->u32, op2(c, b, SpvOpShiftRightLogical, u, uv, k32(c, 32)));
		if (sc == SC_Physical) {
			uint32_t a = op1(c, b, 117 /* ConvertPtrToU */, u, par[0]), pu = ptr(c, sc, c->u32), four = op1(c, b, SpvOpUConvert, u, k32(c, 4)); plo = op1(c, b, OP_ConvertUToPtr, pu, a); phi = op1(c, b, OP_ConvertUToPtr, pu, op2(c, b, SpvOpIAdd, u, a, four));
		} else {
			int q = alias(c, l.var); uint32_t o = offset(c, b, block, &l, in, (int)arr); if (q < 0 || !o) { c->bad = 1; return; }
			uint32_t w = op2(c, b, SpvOpShiftRightLogical, c->u32, o, k32(c, 2)), w1 = op2(c, b, SpvOpIAdd, c->u32, w, c->k1); plo = id(c); phi = id(c);
			if (arr) { spv_emitv(b, SpvOpAccessChain, 6, c->al[q].ptr, plo, c->al[q].alias, in[0], c->k0, w); spv_emitv(b, SpvOpAccessChain, 6, c->al[q].ptr, phi, c->al[q].alias, in[0], c->k0, w1); }
			else { spv_emitv(b, SpvOpAccessChain, 5, c->al[q].ptr, plo, c->al[q].alias, c->k0, w); spv_emitv(b, SpvOpAccessChain, 5, c->al[q].ptr, phi, c->al[q].alias, c->k0, w1); }
		}
		uint32_t o32 = op >= OP_AtomicAnd64 ? op : OP_AtomicIAdd, a = id(c), h = id(c); spv_emitv(b, o32, 6, c->u32, a, plo, c->scope, c->k0, lo);
		if (o32 == OP_AtomicIAdd) { uint32_t y = id(c); spv_emitv(b, OP_Select, 5, c->u32, y, op2(c, b, OP_ULessThan, c->bool_, op2(c, b, SpvOpIAdd, c->u32, a, lo), a), c->k1, c->k0); hi = op2(c, b, SpvOpIAdd, c->u32, hi, y); }
		spv_emitv(b, o32, 6, c->u32, h, phi, c->scope, c->k0, hi); spv_emitv(b, OP_ReturnValue, 1, find(c, OP_ConstantNull, 3, t, 0)); spv_emitv(b, OP_FunctionEnd, 0);
	} else {
		uint32_t q = par[0], lk = id(c), hash, zero = find(c, OP_ConstantNull, 3, t, 0), vol = (sc == SC_Physical ? 3 : 1) | (c->vmm ? 0x20 : 0), al = sc == SC_Physical;	/* Volatile, Aligned, NonPrivate */
		if (sc != SC_Physical) { uint32_t o[20] = { pt, id(c), l.var }; memcpy(o + 3, in, (size_t)l.n * 4); q = l.var; if (l.n) { spv_emit(b, SpvOpAccessChain, l.n + 3, o); q = o[1]; } }
		if (sc == SC_Workgroup) {
			hash = 0; for (int k = 0; k < l.n; k++) { uint32_t x = as_u32(c, b, in[k], def(c, l.idx[k])->w[1]); hash = hash ? op2(c, b, SpvOpIAdd, c->u32, op2(c, b, SpvOpIMul, c->u32, hash, k32(c, 5)), x) : x; }
			hash = hash ? op2(c, b, SpvOpBitwiseAnd, c->u32, hash, k32(c, LOCAL - 1)) : c->k0; spv_emitv(b, SpvOpAccessChain, 4, c->ptr_wg, lk, c->wg, hash);
		} else {
			hash = sc == SC_Physical ? op1(c, b, SpvOpUConvert, c->u32, op1(c, b, 117, u, par[0])) : offset(c, b, block, &l, in, (int)arr); if (!hash) hash = c->k0;
			hash = op2(c, b, SpvOpBitwiseAnd, c->u32, op2(c, b, SpvOpShiftRightLogical, c->u32, hash, k32(c, 1)), k32(c, (LOCKS - 1) * 4));	/* 8 bytes a value, 4 a lock */
			uint32_t base = op2(c, b, SpvOpBitwiseOr, u, op1(c, b, SpvOpUConvert, u, k32(c, c->locks_lo)), op2(c, b, SpvOpShiftLeftLogical, u, op1(c, b, SpvOpUConvert, u, k32(c, c->locks_hi)), k32(c, 32)));
			spv_emitv(b, OP_ConvertUToPtr, 3, c->ptr_lock, lk, op2(c, b, SpvOpIAdd, u, base, op1(c, b, SpvOpUConvert, u, hash)));
		}
		uint32_t head = id(c), body = id(c), try_ = id(c), take = 0, peek = id(c), cas = id(c), nope = id(c), lost = id(c), crit_in = id(c), bhead = id(c), bbody = id(c), btry = id(c), crit = id(c), bsin = id(c), bskip = id(c), bcont = id(c), bmerge = id(c), unlock = id(c), crit_out = id(c), after = id(c), seen = 0, skip = id(c), cont = id(c), merge = id(c), out = id(c), from = entry, snap = 0;
#define LOAD(r) do { if (al) spv_emitv(b, SpvOpLoad, 5, t, r, q, vol, 8); else spv_emitv(b, SpvOpLoad, 4, t, r, q, vol); } while (0)
		uint32_t less = op == OP_AtomicSMin ? OP_SLessThan : op == OP_AtomicUMin ? OP_ULessThan : op == OP_AtomicSMax ? OP_SGreaterThan : op == OP_AtomicUMax ? OP_UGreaterThan : 0, usem = 0;
		int cas_look = op == OP_AtomicCompareExchange && spv_const_value(c->m, s->w[6], &usem) && !(usem & 0x1a), look = less || op == OP_AtomicAnd64 || op == OP_AtomicOr64 || cas_look;
		if (c->helper) { uint32_t hp = op1(c, b, SpvOpLoad, c->bool_, c->helper), go = id(c); spv_emitv(b, OP_SelectionMerge, 2, out, 0); spv_emitv(b, OP_BranchConditional, 3, hp, out, go); spv_emitv(b, SpvOpLabel, 1, go); from = go; }
		uint32_t n = id(c), n1 = id(c), done = id(c), done1 = id(c), was = id(c), res = id(c), got = id(c), old = id(c), scope = sc == SC_Workgroup ? k32(c, 2) : c->scope, mem = k32(c, (sc == SC_Workgroup ? 0x108 : 0x48) | (c->vmm ? 0x6000 : 0));	/* AcquireRelease and the memory: shared, or buffers */
		spv_emitv(b, OP_Branch, 1, head); spv_emitv(b, SpvOpLabel, 1, head); spv_emitv(b, OP_Phi, 6, c->u32, n, c->k0, from, n1, cont); spv_emitv(b, OP_Phi, 6, c->bool_, done, c->no, from, done1, cont); spv_emitv(b, OP_Phi, 6, t, was, zero, from, res, cont);
		spv_emitv(b, OP_LoopMerge, 3, merge, cont, 0); spv_emitv(b, OP_Branch, 1, body); spv_emitv(b, SpvOpLabel, 1, body); spv_emitv(b, OP_SelectionMerge, 2, skip, 0); spv_emitv(b, OP_BranchConditional, 3, done, skip, try_); spv_emitv(b, SpvOpLabel, 1, try_);
		if (look) {	/* without the lock: is there anything to do? In every turn, since others change it meanwhile: of n lanes with random values about ln n write */
			snap = id(c); take = id(c); seen = id(c); LOAD(snap);
			uint32_t some = less ? op2(c, b, less, c->bool_, val, snap) : cas_look ? op2(c, b, OP_IEqual, c->bool_, snap, cmp) : op2(c, b, OP_INotEqual, c->bool_, op2(c, b, op == OP_AtomicOr64 ? SpvOpBitwiseOr : SpvOpBitwiseAnd, t, snap, val), snap);
			spv_emitv(b, OP_SelectionMerge, 2, seen, 0); spv_emitv(b, OP_BranchConditional, 3, some, take, seen); spv_emitv(b, SpvOpLabel, 1, take);
		}
		uint32_t same = op2(c, b, 336 /* GroupNonUniformAllEqual */, c->bool_, k32(c, 3), hash);
		uint32_t el = id(c); spv_emitv(b, 333 /* GroupNonUniformElect */, 3, c->bool_, el, k32(c, 3));
		uint32_t go_try = op2(c, b, 166 /* LogicalOr */, c->bool_, el, op2(c, b, 167 /* LogicalAnd */, c->bool_, op2(c, b, OP_IEqual, c->bool_, n, c->k0), op1(c, b, 168 /* LogicalNot */, c->bool_, same)));
		spv_emitv(b, OP_SelectionMerge, 2, lost, 0); spv_emitv(b, OP_BranchConditional, 3, go_try, peek, lost);
		spv_emitv(b, SpvOpLabel, 1, peek);
		uint32_t lv = id(c), lvol = (sc == SC_Workgroup ? 1 : 3) | (c->vmm ? 0x20 : 0);
		if (sc == SC_Workgroup) spv_emitv(b, SpvOpLoad, 4, c->u32, lv, lk, lvol); else spv_emitv(b, SpvOpLoad, 5, c->u32, lv, lk, lvol, 4);
		uint32_t free = op2(c, b, OP_IEqual, c->bool_, lv, c->k0); spv_emitv(b, OP_SelectionMerge, 2, nope, 0); spv_emitv(b, OP_BranchConditional, 3, free, cas, nope);
		spv_emitv(b, SpvOpLabel, 1, cas);
		spv_emitv(b, OP_AtomicCompareExchange, 8, c->u32, got, lk, scope, c->k0, c->k0, c->k1, c->k0); uint32_t mine = op2(c, b, OP_IEqual, c->bool_, got, c->k0); spv_emitv(b, OP_Branch, 1, nope);
		uint32_t m_peek = id(c), m_lost = id(c); spv_emitv(b, SpvOpLabel, 1, nope); spv_emitv(b, OP_Phi, 6, c->bool_, m_peek, mine, cas, c->no, peek); spv_emitv(b, OP_Branch, 1, lost);
		spv_emitv(b, SpvOpLabel, 1, lost); spv_emitv(b, OP_Phi, 6, c->bool_, m_lost, m_peek, nope, c->no, look ? take : try_);
		uint32_t batch = op2(c, b, 167 /* LogicalAnd */, c->bool_, same, op2(c, b, 335 /* GroupNonUniformAny */, c->bool_, k32(c, 3), m_lost));
		uint32_t enter = op2(c, b, 166 /* LogicalOr */, c->bool_, m_lost, batch);
		spv_emitv(b, OP_SelectionMerge, 2, after, 0); spv_emitv(b, OP_BranchConditional, 3, enter, crit_in, after);
		spv_emitv(b, SpvOpLabel, 1, crit_in); spv_emitv(b, OP_MemoryBarrier, 2, scope, mem); spv_emitv(b, OP_Branch, 1, bhead);
		uint32_t bdone = id(c), bdone1 = id(c), bres = id(c), bres1 = id(c), br_in = id(c), bd_in = id(c);
		spv_emitv(b, SpvOpLabel, 1, bhead); spv_emitv(b, OP_Phi, 6, c->bool_, bdone, c->no, crit_in, bdone1, bcont); spv_emitv(b, OP_Phi, 6, t, bres, zero, crit_in, bres1, bcont);
		spv_emitv(b, OP_LoopMerge, 3, bmerge, bcont, 0); spv_emitv(b, OP_Branch, 1, bbody); spv_emitv(b, SpvOpLabel, 1, bbody); spv_emitv(b, OP_SelectionMerge, 2, bskip, 0); spv_emitv(b, OP_BranchConditional, 3, bdone, bskip, btry);
		spv_emitv(b, SpvOpLabel, 1, btry);
		uint32_t bel = id(c); spv_emitv(b, 333 /* GroupNonUniformElect */, 3, c->bool_, bel, k32(c, 3));
		uint32_t turn = op2(c, b, 166 /* LogicalOr */, c->bool_, op1(c, b, 168 /* LogicalNot */, c->bool_, batch), bel);
		spv_emitv(b, OP_SelectionMerge, 2, bsin, 0); spv_emitv(b, OP_BranchConditional, 3, turn, crit, bsin);
		spv_emitv(b, SpvOpLabel, 1, crit); LOAD(old);
		uint32_t nv = val, y, crit_end = crit;
		if (less || op == OP_AtomicCompareExchange) {
			y = less ? op2(c, b, less, c->bool_, val, old) : op2(c, b, OP_IEqual, c->bool_, old, cmp);
			uint32_t dost = id(c), nost = id(c); spv_emitv(b, OP_SelectionMerge, 2, nost, 0); spv_emitv(b, OP_BranchConditional, 3, y, dost, nost);
			spv_emitv(b, SpvOpLabel, 1, dost); if (al) spv_emitv(b, SpvOpStore, 4, q, val, vol, 8); else spv_emitv(b, SpvOpStore, 3, q, val, vol); spv_emitv(b, OP_MemoryBarrier, 2, scope, mem); spv_emitv(b, OP_Branch, 1, nost);
			spv_emitv(b, SpvOpLabel, 1, nost); crit_end = nost;
		} else {
			if (op == OP_AtomicIAdd || op == OP_AtomicIIncrement) nv = op2(c, b, SpvOpIAdd, t, old, val);
			else if (op == OP_AtomicISub || op == OP_AtomicIDecrement) nv = op2(c, b, OP_ISub, t, old, val);
			else if (op >= OP_AtomicAnd64) nv = op2(c, b, op == OP_AtomicAnd64 ? SpvOpBitwiseAnd : op == OP_AtomicOr64 ? SpvOpBitwiseOr : OP_BitwiseXor, t, old, val);
			if (op != OP_AtomicLoad) { if (al) spv_emitv(b, SpvOpStore, 4, q, nv, vol, 8); else spv_emitv(b, SpvOpStore, 3, q, nv, vol); spv_emitv(b, OP_MemoryBarrier, 2, scope, mem); }
		}
		spv_emitv(b, OP_Branch, 1, bsin);
		spv_emitv(b, SpvOpLabel, 1, bsin); spv_emitv(b, OP_Phi, 6, t, br_in, old, crit_end, zero, btry); spv_emitv(b, OP_Phi, 6, c->bool_, bd_in, c->yes, crit_end, c->no, btry); spv_emitv(b, OP_Branch, 1, bskip);
		spv_emitv(b, SpvOpLabel, 1, bskip); spv_emitv(b, OP_Phi, 6, t, bres1, br_in, bsin, bres, bbody); spv_emitv(b, OP_Phi, 6, c->bool_, bdone1, bd_in, bsin, c->yes, bbody); spv_emitv(b, OP_Branch, 1, bcont);
		spv_emitv(b, SpvOpLabel, 1, bcont); uint32_t ball = op2(c, b, 334 /* GroupNonUniformAll */, c->bool_, k32(c, 3), bdone1); spv_emitv(b, OP_BranchConditional, 3, ball, bmerge, bhead);
		spv_emitv(b, SpvOpLabel, 1, bmerge); spv_emitv(b, OP_MemoryBarrier, 2, scope, mem); spv_emitv(b, OP_SelectionMerge, 2, crit_out, 0); spv_emitv(b, OP_BranchConditional, 3, m_lost, unlock, crit_out);
		spv_emitv(b, SpvOpLabel, 1, unlock); spv_emitv(b, OP_AtomicStore, 4, lk, scope, c->k0, c->k0); spv_emitv(b, OP_Branch, 1, crit_out);
		spv_emitv(b, SpvOpLabel, 1, crit_out); spv_emitv(b, OP_Branch, 1, after);
		uint32_t r1 = id(c), d1 = id(c), at = after; spv_emitv(b, SpvOpLabel, 1, after); spv_emitv(b, OP_Phi, 6, t, r1, bres1, crit_out, zero, lost); spv_emitv(b, OP_Phi, 6, c->bool_, d1, c->yes, crit_out, c->no, lost);
		if (look) { uint32_t r2 = id(c), d2 = id(c); at = seen; spv_emitv(b, OP_Branch, 1, seen); spv_emitv(b, SpvOpLabel, 1, seen); spv_emitv(b, OP_Phi, 6, t, r2, r1, after, snap, try_); spv_emitv(b, OP_Phi, 6, c->bool_, d2, d1, after, c->yes, try_); r1 = r2; d1 = d2; }
		spv_emitv(b, OP_Branch, 1, skip); spv_emitv(b, SpvOpLabel, 1, skip); spv_emitv(b, OP_Phi, 6, t, res, r1, at, was, body); spv_emitv(b, OP_Phi, 6, c->bool_, done1, d1, at, c->yes, body);
		spv_emitv(b, OP_Branch, 1, cont); spv_emitv(b, SpvOpLabel, 1, cont); spv_emitv(b, SpvOpIAdd, 4, c->u32, n1, n, c->k1);
		uint32_t all = op2(c, b, 334 /* GroupNonUniformAll */, c->bool_, k32(c, 3), done1), stop = op2(c, b, 166 /* LogicalOr */, c->bool_, all, op2(c, b, 174 /* UGreaterThanEqual */, c->bool_, n1, k32(c, TURNS)));
		spv_emitv(b, OP_BranchConditional, 3, stop, merge, head); spv_emitv(b, SpvOpLabel, 1, merge);
		if (c->helper) { uint32_t r2 = id(c); spv_emitv(b, OP_Branch, 1, out); spv_emitv(b, SpvOpLabel, 1, out); spv_emitv(b, OP_Phi, 6, t, r2, res, merge, zero, entry); res = r2; }
		spv_emitv(b, OP_ReturnValue, 1, res); spv_emitv(b, OP_FunctionEnd, 0);
	}
	uint32_t call[28] = { t, op == OP_AtomicStore ? id(c) : s->w[2], f }; memcpy(call + 3, arg, (size_t)np * 4); spv_emit(&e->repl[i], OP_FunctionCall, np + 3, call);
}

/* locks: GPU address of LOCKS words that start as 0 (0: none; what needs them stays as it is) */
int xpvk_atomic64(const uint32_t *code, size_t nwords, uint64_t locks, uint32_t **out, size_t *outn)
{
	spv_mod m; if (spv_parse(&m, code, nwords)) return -1;
	spv_edit e; spv_edit_init(&e, &m); C c = { .m = &m, .e = &e, .split = 1, .locks_lo = (uint32_t)locks, .locks_hi = (uint32_t)(locks >> 32) }; int n = 0, r = 0, buf = 0, wg = 0, model = -1, phys = 0, ext = 0; uint32_t p, t;
	for (int i = m.first_fn; i < m.nins; i++) if (atomic64(&c, &m.ins[i], &p, &t)) {
		const spv_inst *pd = spv_def(&m, p), *ty = pd ? spv_def(&m, pd->w[1]) : NULL; if (!ty || SPV_OP(*ty) != SpvOpTypePointer) continue;
		n++; if (ty->w[2] == SC_Workgroup) wg = 1; else { buf = 1; if (!splits(SPV_OP(m.ins[i])) || !no_result(&c, i)) c.split = 0; }
	}
	if (!n || (buf && !c.split && !locks)) goto end;
	for (int i = 0; i < m.first_type; i++) {
		const spv_inst *s = &m.ins[i]; uint32_t op = SPV_OP(*s); if (op == OP_MemoryModel) model = i; if (op == SpvOpEntryPoint) c.frag |= s->w[1] == 4;
		if (op == SpvOpCapability) { phys |= s->w[1] == 5347; if (s->w[1] == 12) e.drop[i] = 1; }	/* Int64Atomics */
		if (op == SpvOpExtension) ext |= !strncmp((const char *)&s->w[1], "SPV_KHR_physical_storage_buffer", 31);
	}
	c.u32 = spv_type_int(&m, &e, 32, 0); c.u64 = spv_type_int(&m, &e, 64, 0); c.bool_ = find(&c, SpvOpTypeBool, 2, 0, 0); c.k0 = k32(&c, 0); c.k1 = k32(&c, 1); c.vmm = model >= 0 && m.ins[model].w[2] == 3; c.scope = c.vmm ? k32(&c, 5) : c.k1;	/* the Vulkan memory model wants its own scope and words */
	if (wg || !c.split) {
		int gbasic = 0, vote = 0; for (int i = 0; i < m.first_type; i++) if (SPV_OP(m.ins[i]) == SpvOpCapability) { gbasic |= m.ins[i].w[1] == 61; vote |= m.ins[i].w[1] == 62; }
		if (!gbasic) spv_emitv(&e.caps, SpvOpCapability, 1, 61);	/* GroupNonUniform */
		if (!vote) spv_emitv(&e.caps, SpvOpCapability, 1, 62);	/* GroupNonUniformVote */
		if (m.hdr[1] < 0x00010300) m.hdr[1] = 0x00010300; c.yes = id(&c); c.no = id(&c); spv_emitv(&e.globals, 41 /* ConstantTrue */, 2, c.bool_, c.yes); spv_emitv(&e.globals, 42, 2, c.bool_, c.no);
	}
	if (buf && !c.split) {
		c.ptr_lock = ptr(&c, SC_Physical, c.u32);
		if (!phys) {
			spv_emitv(&e.caps, SpvOpCapability, 1, 5347); if (!ext && m.hdr[1] < 0x00010500) { uint32_t o[8] = { 0 }; memcpy(o, "SPV_KHR_physical_storage_buffer", 31); spv_emit(&e.caps, SpvOpExtension, 8, o); }
			if (model >= 0) spv_emitv(&e.repl[model], OP_MemoryModel, 2, 5348, m.ins[model].w[2]);
		}
	}
	if (wg) { uint32_t a = id(&c), n64 = k32(&c, LOCAL); spv_emitv(&e.globals, SpvOpTypeArray, 3, a, c.u32, n64); uint32_t pa = ptr(&c, SC_Workgroup, a), z = find(&c, OP_ConstantNull, 3, a, 0); c.wg = id(&c); spv_emitv(&e.globals, SpvOpVariable, 4, pa, c.wg, SC_Workgroup, z); c.ptr_wg = ptr(&c, SC_Workgroup, c.u32); if (m.hdr[1] >= 0x00010400 && e.niface < 64) e.iface[e.niface++] = c.wg; }
	if (c.frag && buf && !c.split) for (int i = 0; i < m.first_type; i++) { const spv_inst *s = &m.ins[i]; if (SPV_OP(*s) == SpvOpDecorate && SPV_WC(*s) == 4 && s->w[2] == 11 && s->w[3] == 23) c.helper = s->w[1]; }
	if (c.frag && buf && !c.split && !c.helper) { c.ptr_helper = ptr(&c, SC_Input, c.bool_); c.helper = id(&c); spv_emitv(&e.globals, SpvOpVariable, 3, c.ptr_helper, c.helper, SC_Input); spv_emitv(&e.annots, SpvOpDecorate, 3, c.helper, 11, 23 /* HelperInvocation */); if (e.niface < 64) e.iface[e.niface++] = c.helper; }
	for (int i = m.first_fn; i < m.nins && !c.bad; i++) if (atomic64(&c, &m.ins[i], &p, &t) && spv_def(&m, p)) rewrite(&c, i, p, t);
	if (!c.bad) { int z = m.nins - 1; spv_emit(&e.repl[z], SPV_OP(m.ins[z]), (int)SPV_WC(m.ins[z]) - 1, m.ins[z].w + 1); spv_buf *b = &e.repl[z]; b->w = realloc(b->w, (b->n + c.fn.n) * 4); memcpy(b->w + b->n, c.fn.w, c.fn.n * 4); b->n = b->cap = b->n + c.fn.n; spv_write(&m, &e, out, outn); r = 1; }
end:
	spv_buf_free(&c.fn); spv_edit_free(&e, &m); spv_free(&m); return r;
}
