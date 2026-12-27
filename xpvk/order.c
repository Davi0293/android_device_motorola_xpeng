// SPDX-License-Identifier: Apache-2.0
// order.c: puts the instructions of finished shaders into a better order.
//
// The compiler of 863.1 leaves many empty cycles: an A6xx needs 3 instructions between a result and its use (6 before a branch, a texture read or a special function), and where nothing
// else is at hand the compiler writes nops. In Wild Life's lighting shaders 38 % of all cycles are such nops. This file takes the machine code as the compiler hands it over and writes the
// same instructions in an order with fewer of them:
//  - arrange(): a new order inside each basic block, what the rest of the block waits for longest first
//  - spread(): results that only live inside a block go to other registers, so that two uses of the same register do not hold each other up; never more registers than the shader has
//  - lift(): plain instructions from behind a branch run in the empty cycles in front of it, into registers nobody needs. They cost nothing there and are gone behind it
//
// Nothing here guesses. The code is read with a model of the hardware: which registers an instruction reads and writes and in which cycle, how long a result takes, which ones need the sync
// bits, where the A660 needs empty cycles because of a fault. The rules are those of Mesa's ir3 (ir3_delay.c, ir3_legalize.c), checked against 2,200 shaders of the compiler. A shader stays
// as it is when it holds an instruction this file does not know, when the compiler's own code breaks a rule of the model (then the model is wrong for that shader), or when the new code
// would not fit into the room of the old. The new code is read again as if it were new, has to keep every rule, and same() runs both versions on names instead of numbers: they have to store,
// discard, branch and return the same. If anything differs, the shader stays as it is.
#include "order.h"
#include <stdlib.h>
#include <string.h>

/* What an instruction touches, in half registers: hr0.x is 0, r0.x is 0 and 1 (half and full registers share their memory on A6xx), r48 and up (shared by the whole wave) follow,
 * then a0.x, a1.x, p0.x to p0.w and one for all constants */
enum { A0 = 488, P0 = 490, CONST = 494, UNITS = 512, GPRS = 384, SHARED = 384, NOWHERE = 255 };
typedef struct { uint16_t u; uint8_t n, cyc, late, half, at, off; } ref;	/* first unit, how many, the cycle after issue, read 2 cycles late (third source of a mad), as a half register;
			 * the bit where the instruction names the register (NOWHERE: it does not) and how many registers further on this one lies */
typedef struct { uint64_t w[UNITS / 64]; } set;
typedef struct {
	uint64_t w;		/* the instruction without its sync bits, jump mark and attached nops */
	uint8_t cat, rpt, nop;	/* nop: attached to it (cat2 and cat3 without repeat) */
	uint8_t ss, sy, jp;
	uint8_t flow, nopi, eq, ul, fence, mem, input, can_nop, sfu, tex, ldst, local, war, lost, half_dst, wild;	/* local: memory of the work group, whose loads need (ss) like a special function; mem: 1 reads, 2 writes memory; input: reads varyings; war: reads its sources some time after issue; wild: reads r<a0.x + n>, any register;
			 * lost: its last result is none: nobody says whether that register keeps its value, so nothing may count on it */
	uint8_t nd, ns; ref d[8], s[12];
	uint8_t keep, was;	/* was: a nop's length. keep: sync bits the compiler set and the model sees no reason for: they stay */
	int32_t to;		/* branches: the instruction they go to */
} ins;

static inline int has(const set *s, unsigned u) { return s->w[u / 64] >> (u % 64) & 1; }
static inline uint64_t bits(unsigned n) { return n < 64 ? (1ull << n) - 1 : ~0ull; }
static inline void add(set *s, unsigned u, unsigned n)
{
	for (; n && u < UNITS; ) { unsigned b = u % 64, k = 64 - b < n ? 64 - b : n; s->w[u / 64] |= bits(k) << b; u += k; n -= k; }
}
static inline void del(set *s, unsigned u, unsigned n) { for (; n--; u++) s->w[u / 64] &= ~(1ull << (u % 64)); }
static inline int any(const set *s, unsigned u, unsigned n)
{
	for (; n && u < UNITS; ) { unsigned b = u % 64, k = 64 - b < n ? 64 - b : n; if (s->w[u / 64] >> b & bits(k)) return 1; u += k; n -= k; }
	return 0;
}
static inline void clear(set *s) { memset(s, 0, sizeof *s); }
static inline int merge(set *a, const set *b) { uint64_t c = 0; for (int i = 0; i < UNITS / 64; i++) { c |= b->w[i] & ~a->w[i]; a->w[i] |= b->w[i]; } return c != 0; }

typedef struct { int s, n; int succ[2], ns; } block;	/* a basic block: first instruction, how many, where it goes */

#ifndef WHY
#define WHY(what, at, how)
#endif
#define B(l, h) ((unsigned)(w >> (l) & ((1ull << ((h) - (l) + 1)) - 1)))
#define BIT(b) ((unsigned)(w >> (b) & 1))
#define R(l) (B(l, (l) + 7) | ((l) + 1) << 12)	/* a register and where it stands */

/* a register's place; r63 is no register */
static int unit(unsigned r, int half, uint16_t *u, uint8_t *n)
{
	unsigned g = r >> 2;
	if (g == 63) return 0;
	if (g == 62) { *u = (uint16_t)(P0 + (r & 3)); *n = 1; return 1; }
	if (g == 61) { *u = (uint16_t)(A0 + (r & 1)); *n = 1; return (r & 3) < 2 ? 1 : -1; }
	if (g >= 48) { *u = (uint16_t)(2 * r); *n = 2; return 1; }	/* shared ones: a half register is taken for the whole */
	if (half) { *u = (uint16_t)r; *n = 1; } else { *u = (uint16_t)(2 * r); *n = 2; }
	return 1;
}
static void name(const ins *x, ref *f, unsigned *r) { if (*r >> 12) { f->at = (uint8_t)((*r >> 12) - 1); *r &= 0xfff; f->off = (uint8_t)(*r - (unsigned)(x->w >> f->at & 0xff)); } }
static int rd(ins *x, unsigned r, int half, unsigned comps, unsigned cyc, int late)
{
	ref f = { 0, 0, (uint8_t)cyc, (uint8_t)late, 0, NOWHERE, 0 }; name(x, &f, &r); int k = unit(r, half, &f.u, &f.n); if (k <= 0) return k == 0;
	if (x->ns == 12 || (comps > 1 && f.u >= A0) || f.u + f.n * comps > (f.u < GPRS ? GPRS : UNITS)) return 0;
	f.half = f.n == 1; f.n = (uint8_t)(f.n * comps); x->s[x->ns++] = f; return 1;
}
static int wr(ins *x, unsigned r, int half, unsigned comps, unsigned cyc)
{
	ref f = { 0, 0, (uint8_t)cyc, 0, 0, NOWHERE, 0 }; name(x, &f, &r); int k = unit(r, half, &f.u, &f.n); if (k <= 0) return k == 0;
	if (x->nd == 8 || (comps > 1 && f.u >= A0) || f.u + f.n * comps > (f.u < GPRS ? GPRS : UNITS)) return 0;
	f.half = f.n == 1; f.n = (uint8_t)(f.n * comps); x->d[x->nd++] = f; return 1;
}
/* a branch names its condition p0.x to p0.w in two bits */
static int rdp(ins *x, unsigned bit) { if (!rd(x, 62 << 2 | (unsigned)(x->w >> bit & 3), 0, 1, 0, 0)) return 0; x->s[x->ns - 1].at = (uint8_t)bit; return 1; }
static int rdc(ins *x) { for (int i = 0; i < x->ns; i++) if (x->s[i].u == CONST) return 1; if (x->ns == 12) return 0; x->s[x->ns++] = (ref){ CONST, 1, 0, 0, 0, NOWHERE, 0 }; return 1; }
/* a source with repeat: (r) steps through the registers, one a cycle */
static int rds(ins *x, unsigned r, int half, int step, int late) { for (unsigned k = 0; k <= x->rpt; k++) if (!rd(x, step ? r + k : r, half, 1, k, late)) return 0; return 1; }
static int wrs(ins *x, unsigned r, int half) { x->half_dst = (uint8_t)half; for (unsigned k = 0; k <= x->rpt; k++) if (!wr(x, r + ((r >> 2 & 63) == 63 ? 0 : k), half, 1, k)) return 0; return 1; }
/* the 16 bits of a source of cat2 and cat4 */
static int src16(ins *x, unsigned l, int half, int step)
{
	uint64_t w = x->w; unsigned v = B(l, l + 15), k = v >> 11 & 7;
	if (k == 0) return !(v & 0x300) && rds(x, R(l), half, step, 0);
	if ((k & 3) == 2) return rdc(x);
	if (k == 1) return (v & 0x400) && rd(x, 61 << 2, 0, 1, 0, 0) && rdc(x);	/* c<a0.x + n>; r<a0.x + n> could be any register */
	return k == 4 || k == 5;
}
static int src13(ins *x, unsigned l, int half, int step, int late, int alt)
{
	uint64_t w = x->w; unsigned v = B(l, l + 12), k = v >> 11 & 3;
	if (k == 0) return !(v & 0x300) && rds(x, R(l), half, step, late);
	if (k & 2) return alt || (!(k & 1) && rdc(x));
	return (v & 0x400) && rd(x, 61 << 2, 0, 1, 0, 0) && rdc(x);
}
/* The cycles an instruction counts for in the waits of others. The compiler of 863.1 counts no special function, texture read or memory access; Mesa counts one.
 * Nor does it count the 7 empty cycles behind prede (see parse()). */
static inline int len(const ins *x) { return x->sfu || x->tex || x->ldst || (x->flow && x->rpt == 6) ? 0 : x->rpt + 1; }
static int32_t target(int at, int32_t by) { int64_t to = (int64_t)at + by; return to < 0 || to > 1 << 24 ? 1 << 24 : (int32_t)to; }	/* outside: parse() gives up */
static int halftype(unsigned t) { return t == 0 || t == 2 || t == 4 || t == 6; }

/* reads one instruction; 0: not known */
static int decode(uint64_t w, int at, ins *x)
{
	memset(x, 0, sizeof *x); x->w = w & ~(3ull << 59); x->cat = (uint8_t)(w >> 61); x->jp = (uint8_t)BIT(59); x->sy = (uint8_t)BIT(60); x->to = -1;
	if (x->cat < 5 || x->cat == 7) { x->ss = (uint8_t)BIT(44); x->w &= ~(1ull << 44); }
	switch (x->cat) {
	case 0: {
		unsigned op = B(55, 58) | BIT(49) << 4; int32_t im = (int32_t)(uint32_t)w; x->rpt = 0;
		if (op == 0) { x->rpt = (uint8_t)B(40, 42); if (BIT(48)) { x->eq = 1; x->mem = 2; } else x->nopi = 1; return !(uint32_t)w; }	/* (eq)nop: pixels outside the triangle end here; textures stay on their side */
		if (BIT(48)) return 0;
		if (op == 5) { x->fence = 0; x->mem = 2; return rdp(x, 53); }	/* kill: textures and memory stay on their side of it */
		x->flow = 1;
		switch (op) {
		case 1: { unsigned t = B(37, 39); x->to = target(at, im); if (t == 3) return 1; if (t > 5) return 0; return rdp(x, 53) && (t != 1 && t != 2 ? 1 : rdp(x, 46)); }
		case 2: x->to = target(at, im); return 1;	/* jump */
		case 6: return 1;	/* end */
		case 16 + 4: case 16 + 5: x->to = target(at, im); return 1;	/* getlast, getone */
		case 16 + 13: case 16 + 14: return rd(x, 62 << 2, 0, 1, 0, 0);	/* predt, predf */
		case 16 + 15: return 1;
		} return 0; }
	case 1: {
		unsigned op = B(57, 58), st = B(50, 52), dt = B(46, 48), k = B(53, 54); int sh = halftype(st) || st == 7, dh = halftype(dt) || dt == 7; x->ul = (uint8_t)BIT(45);
		if (op == 2) {	/* swz, gat, sct: several moves, one a cycle, all sources before any result */
			unsigned sub = B(40, 41); if (BIT(42) || BIT(43) || BIT(49) || k) return 0; x->half_dst = (uint8_t)dh;
			if (sub == 0) { x->rpt = 1; return rd(x, R(0), sh, 1, 0, 0) && rd(x, R(8), sh, 1, 0, 0) && wr(x, R(32), dh, 1, 0) && wr(x, R(16), dh, 1, 1); }
			x->rpt = 3;
			if (sub == 1) { for (unsigned i = 0; i < 4; i++) if (!rd(x, R(8 * i), sh, 1, 0, 0) || !wr(x, R(32) + i, dh, 1, i)) return 0; return 1; }
			if (sub == 2) { for (unsigned i = 0; i < 4; i++) if (!rd(x, R(0) + i, sh, 1, 0, 0) || !wr(x, i ? R(8 * i) : R(32), dh, 1, i)) return 0; return 1; }
			return 0;
		}
		if (op || BIT(49)) return 0;	/* movmsk; r<a0.x + n> = */
		x->rpt = (uint8_t)B(40, 41); unsigned d = B(32, 39); if (d >> 2 == 61) dh = 0;
		if (!wrs(x, R(32), dh)) return 0;
		if (k == 2) return 1; if (k == 1) return rdc(x); if (k) return 0;
		if (BIT(31)) return 0;	/* movs */
		if (BIT(11)) { if (!BIT(10)) x->wild = (uint8_t)(1 + sh); return (BIT(10) || !x->rpt) && rd(x, 61 << 2, 0, 1, 0, 0) && (!BIT(10) || rdc(x)); }
		return !BIT(8) && !BIT(9) && rds(x, R(0), sh, (int)BIT(43), 0); }
	case 2: {
		unsigned op = B(53, 58), d = B(32, 39); int full = (int)BIT(52), r1 = (int)BIT(43), r2 = (int)BIT(51), dh = (unsigned)full == BIT(46) && d <= 0xf7 && d >> 2 != 61; x->ul = (uint8_t)BIT(45); x->rpt = (uint8_t)B(40, 41); x->can_nop = !x->rpt;
		if (!x->rpt) { x->nop = (uint8_t)(r1 | r2 << 1); x->w &= ~(1ull << 43 | 1ull << 51); r1 = r2 = 0; }
		if (op == 60 || op == 63 || op == 58) return 0;	/* setrm, msad, mgen.b: never seen */
		if (!wrs(x, R(32), dh)) return 0;
		if (op == 57) { x->input = 1; if (!src16(x, 0, !full, r1)) return 0; unsigned v = B(16, 31), k = v >> 11 & 7; return k ? src16(x, 16, !full, r2) : BIT(50) ? rds(x, R(16), !full, r2, 0) : rd(x, R(16), !full, 2, 0, 0); }	/* bary.f reads the two weights */
		if (!src16(x, 0, !full, r1)) return 0;
		if (op == 4 || op == 6 || (op >= 9 && op <= 13) || op == 26 || op == 30 || (op >= 51 && op <= 53) || op == 61) return 1;	/* one source */
		return src16(x, 16, !full, r2); }
	case 3: {
		static const uint16_t fulls = 0xaaba; unsigned op = B(55, 58), alt = BIT(13), d = B(32, 39); int full = fulls >> op & 1, r1 = (int)BIT(43), r2 = (int)BIT(15), r3 = (int)BIT(29), dh; x->ul = (uint8_t)BIT(45); x->rpt = (uint8_t)B(40, 41); x->can_nop = !x->rpt;
		if (!x->rpt) { x->nop = (uint8_t)(r1 | r2 << 1); x->w &= ~(1ull << 43 | 1ull << 15); r1 = r2 = r3 = 0; }
		if (alt) { if (op < 8 || op > 13) return 0; if (op == 13) return 0; full = (int)BIT(42); }	/* dp4acc: later */
		dh = (unsigned)full == BIT(46) && d <= 0xf7;
		int late = !alt && op <= 7;
		return wrs(x, R(32), dh) && src13(x, 0, !full, r1, 0, (int)alt) && rds(x, R(47), !full, r2, 0) && src13(x, 16, !full, r3, late, (int)alt); }
	case 4: {
		unsigned op = B(53, 58), d = B(32, 39); int full = (int)BIT(52); if (op > 11 || op == 7 || op == 8) return 0; x->ul = (uint8_t)BIT(45); x->rpt = (uint8_t)B(40, 41); x->sfu = 1; x->war = 1;
		return wrs(x, R(32), (unsigned)full == BIT(46) && d <= 0xf7) && src16(x, 0, !full, (int)BIT(43)); }
	case 5: {
		unsigned op = B(54, 58), mask = B(40, 43), ty = B(44, 46), a = BIT(49), sv = BIT(50), o = BIT(52), p = BIT(53), dim = BIT(48) ? 3 : 2, n1 = 0, n2 = 0; int half = !BIT(0), dh = halftype(ty); x->tex = 1; x->war = 1; x->mem = 1;
		if (op == 28) { x->fence = 1; return 1; }	/* tcinv */
		if (op == 0) { n1 = sv || BIT(18) ? 1 : dim + a; if (o) n2 = n1; }	/* isam; bit 18: from a buffer, one coordinate */
		else if (op == 1 || op == 4 || op == 5) { n1 = dim + a + sv + p; n2 = 1 + (o ? dim : 0); }	/* isaml, samb, saml */
		else if (op == 2) { n1 = dim + a + 1; if (o) n2 = dim; }	/* isamm: the sample comes last */
		else if (op == 3 || (op >= 16 && op <= 23)) { n1 = dim + a + sv + p; if (o) n2 = dim; }	/* sam, gather4, samgp */
		else if (op == 6) { n1 = dim * 3 + a + sv + p; if (o) n2 = dim; }	/* samgq */
		else if (op == 14 || op == 15 || op == 24 || op == 25) { n1 = mask & 8 ? 4 : mask & 4 ? 3 : mask & 2 ? 2 : 1; x->mem = 0; if (op >= 24) dh = half; }	/* dsx, dsy */
		else if (op == 10) n1 = 1;	/* getsize */
		else return 0;
		for (unsigned i = 0; i < 4; i++) if (mask >> i & 1 && !wr(x, R(32) + i, dh, 1, 0)) return 0;
		if (!rd(x, R(1), half, n1, 0, 0) || (n2 && !rd(x, R(9), half, n2, 0, 0))) return 0;
		if (BIT(51) && op != 14 && op != 15 && op != 24 && op != 25) { unsigned m = B(29, 31); if (m < 6 && !rd(x, R(21), m == 0 || m == 4, 2, 0, 0)) return 0; if ((m == 1 || m == 3 || m == 7) && !rd(x, 61 << 2 | 1, 0, 1, 0, 0)) return 0; }
		return 1; }
	case 6: {
		x->ldst = 1; x->war = 1; unsigned ty = B(49, 51), op = B(54, 58); int h = halftype(ty);
		int by = BIT(23) && B(20, 22) == 6 && B(52, 53) == 2 && BIT(8) && (B(14, 19) == 0x1d || B(14, 19) == 0x06);	/* stib.b, ldib.b with a number added to the address, in bits 4, 5 and 54 to 58 */
		if (!BIT(40) && (by || (!op && !B(4, 5)))) {	/* the bindless forms */
			unsigned k = B(14, 19), n = B(12, 13) + 1, mode = B(6, 7), dd = B(9, 10); if (mode > 2) return 0;
			if (k == 0x1e && BIT(22) && B(52, 53) == 2) { x->mem = 1; return wr(x, R(32), !((ty & 3) == 3), n, 0) && (BIT(23) || rd(x, R(24), 0, 1, 0, 0)) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }	/* ldc */
			if ((BIT(23) && !by) || B(20, 22) != 6 || !BIT(53)) return 0;
			if (k >= 0x10 && k <= 0x1a && k != 0x13 && k != 0x14) {	/* atomic.b: the operand comes in behind the register that the result goes to, a second one of cmpxchg behind that */
				unsigned d = B(32, 39), more = k == 0x15 ? 2 : 1; x->mem = 2; x->lost = 1; return !h && BIT(52) && rd(x, d + 1, 0, more, 0, 0) && wr(x, d, 0, 1, 0) && wr(x, d + 1, 0, more, 0) && rd(x, R(24), 0, dd + 1, 0, 0) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }
			if (BIT(52)) return 0;
			if (k == 0x1d) { x->mem = 2; return rd(x, R(32), h, n, 0, 0) && rd(x, R(24), 0, dd + 1, 0, 0) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }	/* stib.b */
			if (k == 0x06) { x->mem = 1; return wr(x, R(32), h, n, 0) && rd(x, R(24), 0, dd + 1, 0, 0) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }	/* ldib.b */
			return 0;
		}
		if (op == 1 && BIT(0) && BIT(23) && !BIT(22)) { x->mem = 1; x->local = 1; unsigned n = B(24, 31); return n && n < 5 && wr(x, R(32), h, n, 0) && rd(x, R(14), 0, 1, 0, 0); }	/* ldl */
		if (op == 4 && BIT(23) && BIT(40)) { x->mem = 2; x->local = 1; unsigned n = B(24, 31); return n && n < 5 && rd(x, R(1), h, n, 0, 0) && rd(x, R(41), 0, 1, 0, 0); }	/* stl */
		return 0; }
	default: x->fence = 1; return B(55, 58) < 2;	/* bar, fence */
	}
}

/* ---- the model: what an instruction has to wait for ---- */
typedef struct {
	int32_t t[UNITS];	/* the cycle in which the last plain (ALU) result of a unit was issued; FAR: long ago */
	uint8_t kind[UNITS];	/* 1: written as a half register, 2: depends on the way here */
	set ss, sy;		/* results on their way that need the sync bit */
	set sswar, stwar, lwar, war;	/* registers that a special function, a store, a load from the group's memory, or a texture read may not have read yet */
} state;
enum { FAR = -1000000, NEAR = 7 };

static void begin(state *s) { memset(s, 0, sizeof *s); for (int i = 0; i < UNITS; i++) s->t[i] = FAR; }

/* first cycle at or after now in which x may be issued as far as plain results go: 3 instructions between a result and its use, 6 where the reader is no ALU instruction, where the
 * result went to a half register and is read as part of a full one or the other way round, and for a0.x and the predicates; a mad reads its third source 2 later */
static int32_t ready(const state *s, const ins *x, int32_t now)
{
	int slow = x->cat == 0 || x->cat >= 4;
	for (int i = 0; i < x->ns; i++) {
		const ref *r = &x->s[i]; int half = r->half;
		for (unsigned u = r->u; u < (unsigned)r->u + r->n; u++) {
			if (s->t[u] < now - 12) continue;
			int d = slow || u >= SHARED || s->kind[u] != half ? 6 : 3; if (r->late && u < SHARED) d -= 2;
			int32_t t = s->t[u] + d + 1 - r->cyc; if (t > now) now = t;
		}
	}
	/* a special function, texture read or memory access that overwrites a result waits for that result as if it read it */
	if (x->sfu || x->tex || x->ldst) for (int i = 0; i < x->nd; i++) for (unsigned u = x->d[i].u; u < (unsigned)x->d[i].u + x->d[i].n; u++) if (s->t[u] + 7 > now) now = s->t[u] + 7;
	return now;
}
/* the same for code of my own, as careful as the compiler. It does not count on the late third source of a mad across the start of a block (cycle 0). And it hardly ever writes one of p0.x to
 * p0.w shortly before a branch that reads another one: nobody says that this is wrong, but nobody can say here that it is right either */
static int32_t later(const state *s, const ins *x, int32_t now)
{
	now = ready(s, x, now);
	if (x->cat == 3) for (int i = 0; i < x->ns; i++) if (x->s[i].late) for (unsigned u = x->s[i].u; u < (unsigned)x->s[i].u + x->s[i].n && u < SHARED; u++) if (s->t[u] < 0) { int32_t t = s->t[u] + (s->kind[u] != x->s[i].half ? 6 : 3) + 1 - x->s[i].cyc; if (t > now) now = t; }
	if (x->flow && x->ns) for (int u = P0; u < P0 + 4; u++) if (s->t[u] + 7 > now) now = s->t[u] + 7;
	return now;
}
/* the sync bits x needs: 1 (ss), 2 (sy) */
static int sync(const state *s, const ins *x)
{
	int f = 0;
	for (int i = 0; i < x->ns; i++) { if (any(&s->ss, x->s[i].u, x->s[i].n)) f |= 1; if (any(&s->sy, x->s[i].u, x->s[i].n)) f |= 2; }
	for (int i = 0; i < x->nd - x->lost; i++) {
		unsigned u = x->d[i].u, n = x->d[i].n; if (any(&s->ss, u, n)) f |= 1; if (any(&s->sy, u, n)) f |= 2;
		/* a register that a special function, texture read or memory access may not have read yet; those of the same kind read theirs in order */
		if ((!x->sfu && any(&s->sswar, u, n)) || (!x->lost && any(&s->stwar, u, n)) || (!(x->local && x->mem == 1) && any(&s->lwar, u, n))) f |= 1; if (!x->tex && (!x->ldst || x->local) && any(&s->war, u, n)) f |= 1;
	}
	return f;
}
static void apply(state *s, int f) { if (f & 1) { clear(&s->ss); clear(&s->sswar); clear(&s->stwar); clear(&s->lwar); clear(&s->war); } if (f & 2) clear(&s->sy); }
static void issue(state *s, const ins *x, int32_t t)
{
	int late = x->tex || (x->ldst && !x->local);
	for (int i = 0; i < x->nd - x->lost; i++) for (unsigned u = x->d[i].u; u < (unsigned)x->d[i].u + x->d[i].n; u++) {
		if (x->sfu || x->local || (!late && u >= SHARED && u < A0)) { add(&s->ss, u, 1); s->t[u] = FAR; } else if (late) { add(&s->sy, u, 1); s->t[u] = FAR; }
		else { s->t[u] = t + x->d[i].cyc; s->kind[u] = x->d[i].half; }
	}
	if (x->war) for (int i = 0; i < x->ns; i++) if (x->s[i].u < CONST) add(x->sfu ? &s->sswar : x->mem == 2 ? &s->stwar : x->local ? &s->lwar : &s->war, x->s[i].u, x->s[i].n);
}
/* carries the state at the end of a block (cycle t) over to the start of one that follows; 1: that start got worse */
static int carry(state *to, const state *from, int32_t t, uint8_t *seen)
{
	int ch = !*seen; *seen = 1; ch |= merge(&to->ss, &from->ss); ch |= merge(&to->sy, &from->sy); ch |= merge(&to->sswar, &from->sswar); ch |= merge(&to->stwar, &from->stwar); ch |= merge(&to->lwar, &from->lwar); ch |= merge(&to->war, &from->war);
	for (int u = 0; u < UNITS; u++) {
		int32_t v = from->t[u] - t; if (v < -NEAR) continue;
		uint8_t k = to->t[u] == FAR ? from->kind[u] : to->kind[u] == from->kind[u] ? to->kind[u] : 2;
		if (v > to->t[u]) { to->t[u] = v; ch = 1; } if (k != to->kind[u]) { to->kind[u] = k; ch = 1; }
	}
	return ch;
}

/* r<a0.x + n> reads one register of an array, and the code does not say where that array is. It cannot be a register that the compiler's own code writes too short before: that one is
 * left out here, all others count as read. 0: too many holes */
static int spare(ins *x, unsigned u)
{
	for (int i = 1; i < x->ns; i++) if (u >= x->s[i].u && u < (unsigned)x->s[i].u + x->s[i].n) {
		ref a = x->s[i], b = a; if (x->ns == 12) return 0; a.n = (uint8_t)(u - a.u); b.u = (uint16_t)(u + 1); b.n = (uint8_t)(x->s[i].n - a.n - 1); x->s[i] = a; x->s[x->ns++] = b; return 1;
	}
	return 1;
}

typedef struct { ins *x; block *b; int *blk; state *in; set *live, *need; uint8_t *seen; int n, first, nb; unsigned top; set out; } prog;	/* live: what the blocks behind still read, need: what this one and those behind it read from before; top: registers in use; out: those with the shader's results */
static void drop(prog *p) { free(p->x); free(p->b); free(p->blk); free(p->in); free(p->live); free(p->need); free(p->seen); memset(p, 0, sizeof *p); }

/* reads a shader and cuts it into basic blocks. What runs once per draw in front (up to shpe) is left alone. */
static int parse(prog *p, const uint64_t *c, int n)
{
	memset(p, 0, sizeof *p); p->n = n; if (n < 4 || n > 1 << 17) return 0;
	for (int i = 0; i < n; i++) if ((c[i] & 0xe782000000000000ull) == 0x0402000000000000ull) p->first = i + 1;
	int f = p->first; p->x = calloc((size_t)n + 1, sizeof(ins)); p->blk = calloc((size_t)n + 2, sizeof(int)); if (!p->x || !p->blk || f >= n) return 0;
	for (int i = f; i < n; i++) if (!decode(c[i], i, &p->x[i])) { WHY("unknown", i, 0); return 0; }
	unsigned top = 0; for (int i = f; i < n; i++) { const ins *x = &p->x[i]; for (int j = 0; j < x->nd; j++) if (x->d[j].u < GPRS && x->d[j].u + x->d[j].n > top) top = x->d[j].u + x->d[j].n; for (int j = 0; j < x->ns; j++) if (x->s[j].u < GPRS && x->s[j].u + x->s[j].n > top) top = x->s[j].u + x->s[j].n; }
	for (int i = f; i < n; i++) if (p->x[i].wild) for (unsigned u = 0; u < top; u += 240) { ins *x = &p->x[i]; if (x->ns == 12) return 0; x->s[x->ns++] = (ref){ (uint16_t)u, (uint8_t)(top - u < 240 ? top - u : 240), 0, 0, x->wild == 2, NOWHERE, 0 }; }
	/* The A660 has a fault: behind the second of a pair of predt and predf it needs 5 empty cycles, behind prede 7 (Mesa: predtf_nop_quirk, prede_nop_quirk). The compiler writes them as one nop
	 * right there. That nop counts as an instruction of its own that ends a block, so that it stays where it is and nothing gets in between; code without it is not touched, and none comes out. */
	for (int i = f, open = 0; i < n; i++) {
		const ins *x = &p->x[i]; unsigned op = (unsigned)(x->w >> 55 & 15); if (!x->flow || !(x->w >> 49 & 1) || op < 13) continue;
		int want = op == 15 ? 7 : open ? 5 : 0; open = op != 15; if (!want) continue;
		ins *y = &p->x[i + 1]; if (i + 1 >= n || !y->nopi || y->rpt + 1 < want) { WHY("no wait behind pred", i, want); return 0; } y->nopi = 0; y->flow = 1;
	}
	p->top = (top + 7) & ~7u; int *lead = p->blk; lead[f] = 1;
	for (int i = f; i < n; i++) { const ins *x = &p->x[i]; if (x->to != -1) { if (x->to < f || x->to >= n) return 0; lead[x->to] = 1; } if (x->flow) lead[i + 1] = 1; if (x->flow && (x->w >> 49 & 1) && (x->w >> 55 & 15) >= 13) lead[i] = 1; if (x->jp) lead[i] = 1; }
	for (int i = f; i < n; i++) p->nb += lead[i];
	p->b = calloc((size_t)p->nb, sizeof(block)); p->in = malloc((size_t)p->nb * sizeof(state)); p->seen = calloc((size_t)p->nb, 1); if (!p->b || !p->in || !p->seen) return 0;
	int k = -1; for (int i = f; i < n; i++) { if (lead[i]) p->b[++k].s = i; p->blk[i] = k; p->b[k].n++; }
	for (k = 0; k < p->nb; k++) {
		block *b = &p->b[k]; const ins *l = &p->x[b->s + b->n - 1]; unsigned op = (unsigned)(l->w >> 55 & 15); int hi = (int)(l->w >> 49 & 1);
		if (l->to != -1) b->succ[b->ns++] = p->blk[l->to];
		if (l->flow && hi && (op == 13 || op == 14)) {	/* predt, predf: those the condition leaves out go on behind the part, at predf or prede */
			int j = b->s + b->n; while (j < n && !(p->x[j].flow && (p->x[j].w >> 49 & 1) && (p->x[j].w >> 55 & 15) >= 13)) j++; if (j == n) return 0; b->succ[b->ns++] = p->blk[j];
		}
		if (!(l->flow && !hi && (op == 2 || op == 6))) { if (k + 1 == p->nb) return 0; b->succ[b->ns++] = k + 1; }	/* not behind jump and end */
	}
	return 1;
}

/* Which registers hold the shader's results at its end stands in a table that the compiler hands over with the code. h: the start of what it hands over (NULL: not at hand, then all). */
static void results(prog *p, const uint32_t *h)
{
	clear(&p->out); int ok = 0;
	if (h) for (unsigned i = 0; i < h[6]; i++) {
		const uint32_t *t = h + h[5] / 4 + 5 * i; if (t[0] != 3) continue; ok = t[4] == 168 && t[2] == t[3] * 168 && t[3] <= 64;	/* id, offset, size, how many, size of one */
		for (unsigned k = 0; ok && k < t[3]; k++) {	/* the first register, then which component of it x, y, z, w are in; where that number does not rise, it is one register further; 4: none */
			const uint32_t *o = h + t[1] / 4 + 42 * k + 23; unsigned g = o[0], last = 0;
			for (int c = 0; ok && c < 4; c++) { unsigned v = o[3 + c]; if (v == 4) continue; if (v > 4 || g > 40) { ok = 0; break; } if (c && v <= last) g++; last = v; if (o[1] > 7) ok = 0; else if (halftype(o[1])) add(&p->out, 4 * g + v, 1); else add(&p->out, 2 * (4 * g + v), 2); }	/* o[1]: the type, as in cat1 */
		}
	}
	if (!ok) add(&p->out, 0, GPRS);
}

/* which registers a later block may still read, by block. 0: no memory */
static int reach(prog *p)
{
	set *in = p->need = calloc((size_t)p->nb, sizeof *in); p->live = calloc((size_t)p->nb, sizeof *p->live); if (!in || !p->live) return 0;
	for (int again = 1; again;) {
		again = 0;
		for (int k = p->nb - 1; k >= 0; k--) {
			const block *b = &p->b[k]; set *o = &p->live[k]; if (!b->ns) merge(o, &p->out); for (int e = 0; e < b->ns; e++) merge(o, &in[b->succ[e]]); set l = *o;
			for (int i = b->s + b->n - 1; i >= b->s; i--) { const ins *x = &p->x[i]; for (int j = 0; j < x->nd; j++) del(&l, x->d[j].u, x->d[j].n); for (int j = 0; j < x->ns; j++) add(&l, x->s[j].u, x->s[j].n); }
			if (merge(&in[k], &l) && k) again = 1;
		}
	}
	/* The compiler writes nothing that is never read. Where a result seems unused it is one of the shader's own that the table does not name: then every register counts. */
	for (int k = 0, all = has(&p->out, GPRS - 1); k < p->nb && !all; k++) {
		const block *b = &p->b[k]; set l = p->live[k];
		for (int i = b->s + b->n - 1; i >= b->s && !all; i--) {
			const ins *x = &p->x[i]; int used = !x->nd || x->mem == 2 || x->ul; for (int j = 0; j < x->nd; j++) used |= x->d[j].u >= GPRS || any(&l, x->d[j].u, x->d[j].n);
			if (!used) { WHY("unused", i, 0); clear(&p->out); add(&p->out, 0, GPRS); free(p->live); free(in); p->live = p->need = NULL; return reach(p); }
			for (int j = 0; j < x->nd; j++) del(&l, x->d[j].u, x->d[j].n); for (int j = 0; j < x->ns; j++) add(&l, x->s[j].u, x->s[j].n);
		}
	}
	return 1;
}

static void start(prog *p)
{
	for (int k = 0; k < p->nb; k++) begin(&p->in[k]); memset(p->seen, 0, (size_t)p->nb); p->seen[0] = 1;
}

/* follows the state through all blocks until nothing changes; then, with every block's start known, whether the code keeps every rule. Notes the sync bits the model has no reason for. */
static int explain(prog *p, int note, int32_t *cycles)
{
	start(p);
	for (int pass = 0, again = 1; again; pass++) {
		if (pass == 20) return 0; again = 0;
		for (int k = 0; k < p->nb; k++) {
			if (!p->seen[k]) continue; state S = p->in[k]; int32_t t = 0; const block *b = &p->b[k];
			for (int i = b->s; i < b->s + b->n; i++) { const ins *x = &p->x[i]; apply(&S, x->ss | x->sy << 1); issue(&S, x, t); t += len(x) + x->nop; }
			for (int e = 0; e < b->ns; e++) again |= carry(&p->in[b->succ[e]], &S, t, &p->seen[b->succ[e]]) && b->succ[e] <= k;
		}
	}
	int32_t c = 0;
	for (int k = 0; k < p->nb; k++) {
		if (!p->seen[k]) continue; state S = p->in[k]; int32_t t = 0; const block *b = &p->b[k];
		for (int i = b->s; i < b->s + b->n; i++) {
			ins *x = &p->x[i]; int f = x->ss | x->sy << 1;
			if (x->wild && note) { state V = S; apply(&V, f); for (int j = 1; j < x->ns; j++) for (unsigned u = x->s[j].u; u < (unsigned)x->s[j].u + x->s[j].n; u++) { int d = V.kind[u] != x->s[j].half ? 6 : 3; if (V.t[u] + d + 1 > t || has(&V.ss, u) || has(&V.sy, u)) { if (!spare(x, u)) return 0; } } }
			if (x->nopi && f && note) {	/* a nop that waits for the next instruction, which cannot: fine; for anything else it stays */
				int j = i + 1; while (j < b->s + b->n && p->x[j].nopi) j++; int q = j < b->s + b->n ? sync(&S, &p->x[j]) : 0;
				if (f & ~q) { x->nopi = 0; x->keep = (uint8_t)f; }
			} else if (!x->nopi) { int q = sync(&S, x); if (q & ~f) { WHY("sync", i, q & ~f); return 0; } if (note) x->keep = (uint8_t)(f & ~q); }
			apply(&S, f); if (!x->nopi && ready(&S, x, t) > t) { WHY("early", i, ready(&S, x, t) - t); return 0; }
			issue(&S, x, t); t += len(x) + x->nop; c += x->rpt + 1 + x->nop;
		}
	}
	if (cycles) *cycles = c; return 1;
}

/* ---- a new order inside a block ---- */
enum { WINDOW = 96, EDGES = 24, SFU_TIME = 10, TEX_TIME = 24 };

typedef struct { int32_t to, next; int16_t d; } edge;	/* to must come after; d: how far apart it would like to be */
typedef struct { edge *e; int ne, cap; int32_t *head, *left, *prio; int32_t *lastw, *lastr; } dag;	/* lastr: chains of readers since the last write, by unit */

static int link_(dag *g, int a, int b, int d)
{
	if (g->ne == g->cap) { int c = g->cap ? g->cap * 2 : 4096; edge *e = realloc(g->e, (size_t)c * sizeof *e); if (!e) return 0; g->e = e; g->cap = c; }
	if (g->head[a] >= 0 && g->e[g->head[a]].to == b) { if (d > g->e[g->head[a]].d) g->e[g->head[a]].d = (int16_t)d; return 1; }
	g->e[g->ne] = (edge){ b, g->head[a], (int16_t)d }; g->head[a] = g->ne++; g->left[b]++; return 1;
}
/* how long until the result of a can be used by b */
static int wish(const ins *a, const ins *b, int cyc) { return a->sfu || a->local ? SFU_TIME : a->tex || a->ldst ? TEX_TIME : (b->cat == 0 || b->cat >= 4 ? 7 : 4) + cyc; }

/* Orders the instructions id[0..n) of one block (nops left out; the last one stays last if it is a jump). Greedy: of all that may come next take the one that waits least, of those the
 * one the longest chain of others hangs on. S: the state at the block's start, changed on the way. Returns the cycles, or -1. */
static int32_t arrange(const prog *p, int *id, int n, state *S, dag *g, int *out)
{
	const ins *x = p->x; g->ne = 0; for (int i = 0; i < n; i++) { g->head[i] = -1; g->left[i] = 0; } for (int u = 0; u < UNITS; u++) g->lastw[u] = -1, g->lastr[u] = -1;
	int fence = -1, store = -1, in = -1, lastfixed = x[id[n - 1]].flow;
	/* the readers of a unit since its last write, as lists */
	typedef struct { int32_t who, next; } rl; size_t units = 1; for (int j = 0; j < n; j++) for (int i = 0; i < x[id[j]].ns; i++) units += x[id[j]].s[i].n; rl *r = malloc(units * sizeof *r); int nr = 0; if (!r) return -1; int ok = 1;
	for (int j = 0; j < n && ok; j++) {
		const ins *b = &x[id[j]]; int full = b->fence || b->keep || (j == n - 1 && lastfixed);
		if (full) { for (int i = fence < 0 ? 0 : fence; i < j; i++) ok &= link_(g, i, j, 0); fence = j; } else if (fence >= 0) ok &= link_(g, fence, j, 0);
		if (b->ul) for (int k = g->lastr[A0]; k >= 0; k = r[k].next) ok &= link_(g, r[k].who, j, 0);	/* (ul): the last one to use a0.x */
		for (int i = 0; i < b->ns; i++) for (unsigned u = b->s[i].u; u < (unsigned)b->s[i].u + b->s[i].n; u++) {
			int w = g->lastw[u]; if (w >= 0) ok &= link_(g, w, j, wish(&x[id[w]], b, 0));
			if (u != CONST) { r[nr] = (rl){ j, g->lastr[u] }; g->lastr[u] = nr++; }
		}
		for (int i = 0; i < b->nd; i++) for (unsigned u = b->d[i].u; u < (unsigned)b->d[i].u + b->d[i].n; u++) {
			for (int k = g->lastr[u]; k >= 0; k = r[k].next) if (r[k].who != j) ok &= link_(g, r[k].who, j, 0);
			if (g->lastw[u] >= 0 && g->lastw[u] != j) ok &= link_(g, g->lastw[u], j, 0);
			g->lastr[u] = -1; g->lastw[u] = j;
		}
		if (b->input) { if (in >= 0) ok &= link_(g, in, j, 0); in = j; }
		if (b->mem == 2) { for (int i = store < 0 ? 0 : store; i < j; i++) if (x[id[i]].mem) ok &= link_(g, i, j, 0); store = j; } else if (b->mem && store >= 0) ok &= link_(g, store, j, 0);
	}
	free(r); if (!ok) return -1;
	for (int i = n - 1; i >= 0; i--) { int32_t m = x[id[i]].rpt + 1; for (int k = g->head[i]; k >= 0; k = g->e[k].next) { int32_t v = g->e[k].d + g->prio[g->e[k].to]; if (v > m) m = v; } g->prio[i] = m; }
	int32_t t = 0, c = 0, sfu = FAR, tex = FAR; int first = 0; uint8_t *done = calloc((size_t)n, 1); if (!done) return -1;
	for (int m = 0; m < n; m++) {
		while (done[first]) first++;
		int best = -1; int64_t bv = 0; int bf = 0; int32_t bt = 0;
		for (int i = first, seen = 0; i < n && seen < WINDOW; i++) {
			if (done[i]) continue; seen++; if (g->left[i]) continue;
			const ins *q = &x[id[i]]; int f = sync(S, q) | q->keep; int32_t w = later(S, q, t), stall = 0;
			if (f & 1 && sfu + SFU_TIME > c) stall = sfu + SFU_TIME - c; if (f & 2 && tex + TEX_TIME > c && tex + TEX_TIME - c > stall) stall = tex + TEX_TIME - c;
			int64_t v = -(int64_t)(3 * (w - t) + stall + ((f & 1) && (q->cat == 5 || q->cat == 6) && w == t ? 2 : 0)) * 100000 + g->prio[i] * 4;
			if (best < 0 || v > bv) best = i, bv = v, bf = f, bt = w;
		}
		if (best < 0) { free(done); return -1; }
		const ins *q = &x[id[best]]; c += bt - t + q->rpt + 1; if ((bf & 1) && (q->cat == 5 || q->cat == 6) && bt == t) c++; apply(S, bf); issue(S, q, bt); t = bt + len(q); if (q->sfu || q->local) sfu = c; else if (q->tex || q->ldst) tex = c;
		done[best] = 1; out[m] = id[best]; for (int k = g->head[best]; k >= 0; k = g->e[k].next) g->left[g->e[k].to]--;
	}
	free(done); return c;
}

/* ---- other registers for what lives only inside a block ---- */
/* gives a source or a result of x another register */
static void rename_(ins *x, ref *f, unsigned u)
{
	f->u = (uint16_t)u; if (x->cat == 0) { x->w = (x->w & ~(3ull << f->at)) | (uint64_t)(u - P0) << f->at; return; }
	x->w = (x->w & ~(0xffull << f->at)) | (uint64_t)((u >= P0 ? 248 + u - P0 : u / (f->half ? 1 : 2)) - f->off) << f->at;
}
typedef struct { int32_t def, end; int32_t up, ring; uint16_t u, was; } val;	/* one unit of a result: written at def, read for the last time at end (twice the position in the block; odd: behind the reads of
				 * the instruction there); up: the results it can only move with; ring: all of those, in a circle */
typedef struct { val *v; int32_t *q; int nv; } vals;
enum { NEVER = 1 << 28, FAROFF = 48 };

static int32_t top_(vals *k, int32_t v) { while (k->v[v].up != v) v = k->v[v].up = k->v[k->v[v].up].up; return v; }
static void tie(vals *k, int32_t a, int32_t b) { a = top_(k, a); b = top_(k, b); if (a == b) return; if (a > b) { int32_t t = a; a = b; b = t; } k->v[b].up = a; int32_t t = k->v[a].ring; k->v[a].ring = k->v[b].ring; k->v[b].ring = t; }

/* how bad it is to have so little between the last use of a register's old content and the next result in it */
static inline int32_t pinch(int32_t d) { d = (d + 1) / 2; return d >= FAROFF ? 0 : 4096 / (d + 2) - 4096 / (FAROFF + 2); }

/* Goes through the block in the given order and gives results that only this block uses other registers, where that puts more distance between the old content and the new one: then the
 * instructions are freer to move. Only free registers below limit are taken, so it always fits. x: the instructions, changed. out: what is still needed behind the block. 1: something changed */
static int spread(ins *x, const int *id, int n, const set *out, unsigned limit)
{
	const int G = (int)limit; int refs = 0, units = G, done = 0;	/* G: registers in use, in units */
	for (int i = 0; i < n; i++) { const ins *a = &x[id[i]]; refs += a->ns + a->nd; for (int j = 0; j < a->nd; j++) units += a->d[j].n; }
	vals k; k.nv = G; k.v = malloc(((size_t)units + 1) * sizeof *k.v); k.q = malloc(((size_t)refs + 1) * sizeof *k.q); int32_t cur[GPRS], *at = NULL, *occ[GPRS], *store = NULL; int no[GPRS]; uint8_t *fix = calloc((size_t)units + 1, 1), *full = calloc((size_t)units + 1, 1), *low = calloc((size_t)units + 1, 1);	/* fix, full: by top; low: how far below it the instruction's register is */
	store = malloc(((size_t)units * 2 + (size_t)G) * sizeof *store); if (!k.v || !k.q || !fix || !full || !low || !store) goto end;
	for (int u = 0; u < G; u++) { k.v[u] = (val){ -1, -1, u, u, (uint16_t)u, (uint16_t)u }; cur[u] = u; fix[u] = 1; }
	int r = 0;
	for (int i = 0; i < n; i++) {
		const ins *a = &x[id[i]]; int slow = a->rpt || a->cat > 4, rs = r;
		for (int j = 0; j < a->ns; j++, r++) {
			const ref *f = &a->s[j]; if (f->u >= GPRS || !f->n) { k.q[r] = -1; continue; } int32_t v = k.q[r] = cur[f->u];
			for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { k.v[cur[u]].end = 2 * i; tie(&k, v, cur[u]); if (f->at == NOWHERE) fix[cur[u]] = 1; if (!f->half) full[cur[u]] = 1; unsigned b = (unsigned)f->off * (f->half ? 1 : 2) + (u - f->u); if (b > low[cur[u]]) low[cur[u]] = (uint8_t)b; }
			for (int m = 0; m < j; m++) if (a->s[m].at == f->at && k.q[rs + m] >= 0) { tie(&k, v, k.q[rs + m]); break; }
		}
		int rd_ = r;
		for (int j = 0; j < a->nd; j++, r++) {
			const ref *f = &a->d[j]; if (f->u >= GPRS) { k.q[r] = -1; continue; } int32_t v = k.q[r] = k.nv;
			for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { int32_t c = k.nv++; k.v[c] = (val){ 2 * i + !slow, 2 * i + 1, c, c, (uint16_t)u, (uint16_t)u }; cur[u] = c; tie(&k, v, c); if (f->at == NOWHERE) fix[c] = 1; if (!f->half) full[c] = 1; low[c] = (uint8_t)(f->off * (f->half ? 1 : 2) + (u - f->u)); }
			for (int m = 0; m < j; m++) if (a->d[m].at == f->at && k.q[rd_ + m] >= 0) { tie(&k, v, k.q[rd_ + m]); break; }
		}
	}
	for (unsigned u = 0; u < limit; u++) if (has(out, u)) { fix[cur[u]] = 1; k.v[cur[u]].end = NEVER; }
	for (int32_t v = 0; v < k.nv; v++) { int32_t t = k.v[v].up = top_(&k, v); if (fix[v]) fix[t] = 1; if (full[v]) full[t] = 1; }
	/* what stands in each register, one after the other */
	for (int u = 0; u < G; u++) no[u] = 0; for (int32_t v = 0; v < k.nv; v++) if (k.v[v].end >= 0) no[k.v[v].u]++;
	{
		/* lists that can grow: every unit gets room for twice its own plus some; when one is full, nothing more moves there */
		int32_t *s = store; int spare_ = (units * 2 + G - k.nv) / (int)(limit ? limit : 1); if (spare_ < 0) spare_ = 0; int32_t *e = store + (size_t)units * 2 + (size_t)G;
		at = malloc(GPRS * sizeof *at); if (!at) goto end;
		for (unsigned u = 0; u < limit; u++) { occ[u] = s; int room = no[u] + spare_; if (s + room > e) room = (int)(e - s); at[u] = room; s += room; no[u] = 0; }
	}
	for (int32_t v = 0; v < k.nv; v++) if (k.v[v].end >= 0) occ[k.v[v].u][no[k.v[v].u]++] = v;
	for (int32_t g = G; g < k.nv; g++) {
		if (k.v[g].up != g || fix[g]) continue;
		int lo = G, hi = 0, step = full[g] ? 2 : 1; int32_t v = g; do { int u = k.v[v].u; if (u - low[v] < lo) lo = u - low[v]; if (u > hi) hi = u; v = k.v[v].ring; } while (v != g);
		int best = 0; int32_t bv = -1; int max = step == 1 && limit > 192 ? 192 : (int)limit;
		for (int s = -(lo / step) * step; hi + s < max; s += step) {
			int32_t sum = 0; int ok = 1; v = g;
			do {
				const val *a = &k.v[v]; int u = a->u + s, l = 0, h = no[u]; const int32_t *o = occ[u]; while (l < h) { int m = (l + h) / 2; if (k.v[o[m]].def < a->def) l = m + 1; else h = m; }
				int b = l - 1; while (b >= 0 && k.v[o[b]].up == g) b--; while (l < no[u] && k.v[o[l]].up == g) l++;
				if (b >= 0) { if (k.v[o[b]].end >= a->def) { ok = 0; break; } sum += pinch(a->def - k.v[o[b]].end); }
				if (l < no[u]) { if (k.v[o[l]].def <= a->end) { ok = 0; break; } sum += pinch(k.v[o[l]].def - a->end); }
				if ((s && no[u] >= at[u]) || (bv >= 0 && sum > bv)) { ok = 0; break; }
				v = a->ring;
			} while (v != g);
			if (s == 0 && !ok && bv < 0) sum = 1 << 24, ok = 1;	/* writes over its own sources, with repeat: any other place is better */
			if (ok && (bv < 0 || sum < bv || (sum == bv && s == 0))) bv = sum, best = s;
		}
		if (!best) continue; done = 1;
		v = g; do { val *a = &k.v[v]; int32_t *o = occ[a->u]; int j = 0; while (o[j] != v) j++; memmove(o + j, o + j + 1, (size_t)(--no[a->u] - j) * sizeof *o); v = a->ring; } while (v != g);
		v = g; do { val *a = &k.v[v]; a->u = (uint16_t)(a->u + best); int32_t *o = occ[a->u]; int j = no[a->u]++; while (j > 0 && k.v[o[j - 1]].def > a->def) { o[j] = o[j - 1]; j--; } o[j] = v; v = a->ring; } while (v != g);
	}
	if (done) {
		r = 0;
		for (int i = 0; i < n; i++) {
			ins *a = &x[id[i]]; for (int j = 0; j < a->ns + a->nd; j++, r++) {
				ref *f = j < a->ns ? &a->s[j] : &a->d[j - a->ns]; int32_t v = k.q[r]; if (v < 0 || k.v[v].u == k.v[v].was) continue; rename_(a, f, k.v[v].u);
			}
		}
	}
end:
	free(k.v); free(k.q); free(fix); free(full); free(low); free(store); free(at); return done;
}

/* ---- writing it down ---- */
typedef struct { int32_t i; uint8_t f, nop, jp, wait; } word;	/* the instruction it was (-1: a nop, wait: how long), its sync bits, attached nops */

/* Goes through a block in the given order from state S and puts in the waits and sync bits it needs. o: where to write (NULL: only count). Returns the cycles; *no: the words. */
static int32_t walk(const prog *p, const int *id, int n, int jp, state *S, word *o, int *no)
{
	int32_t t = 0, c = 0; int m = 0; word *prev = NULL, dummy, *z; int prevok = 0; uint8_t prevnop = 0;
	for (int i = 0; i < n; i++) {
		const ins *x = &p->x[id[i]]; int f = sync(S, x) | x->keep, w = later(S, x, t) - t, apart = (f & 1) && (x->cat == 5 || x->cat == 6);
		if (!i && jp && x->cat == 0 && x->flow && !w) w = -1;	/* a jump goes to an instruction, never to an end or a branch itself: that is how the compiler does it */
		if (w || apart) {
			int k = w < 0 ? 1 : w ? w : 1;
			if (w > 0 && w <= 3 && prevok && !prevnop && !apart) { if (o) prev->nop = (uint8_t)w; prevnop = (uint8_t)w; }
			else { z = o ? &o[m] : &dummy; *z = (word){ -1, (uint8_t)apart, 0, (uint8_t)(jp && !m), (uint8_t)k }; m++; prevok = 0; }
			c += k; if (w > 0) t += w;
		}
		apply(S, f); z = o ? &o[m] : &dummy; *z = (word){ id[i], (uint8_t)(apart ? f & 2 : f), 0, (uint8_t)(jp && !m), 0 }; m++; prev = z; prevok = x->can_nop; prevnop = 0;
		issue(S, x, t); t += len(x); c += x->rpt + 1;
	}
	if (!n) { if (o) o[m] = (word){ -1, 0, 0, (uint8_t)jp, 1 }; m++; c++; t++; }
	*no = m; for (int u = 0; u < UNITS; u++) if (S->t[u] != FAR) S->t[u] = S->t[u] < t - NEAR ? FAR : S->t[u] - t; return c;
}

/* a guess of how long the block stands still for special functions and textures, on top of that */
static int32_t stalls(const prog *p, const int *id, int n, state S)
{
	int32_t c = 0, st = 0, sfu = FAR, tex = FAR, t = 0;
	for (int i = 0; i < n; i++) {
		const ins *q = &p->x[id[i]]; int f = sync(&S, q) | q->keep; int32_t w = later(&S, q, t), k = 0; c += w - t; if (f & 1 && sfu + SFU_TIME > c) k = sfu + SFU_TIME - c; if (f & 2 && tex + TEX_TIME > c && tex + TEX_TIME - c > k) k = tex + TEX_TIME - c;
		st += k; c += k; apply(&S, f); issue(&S, q, w); t = w + len(q); c += q->rpt + 1; if (q->sfu || q->local) sfu = c; else if (q->tex || q->ldst) tex = c;
	}
	return st;
}

/* ---- work for the waits in front of a branch ---- */
/* Where the cycles before a branch are empty, plain instructions from behind it can run there: they cost nothing then, whichever way the branch goes, and are gone from the block they come
 * from. Only blocks that this branch alone leads to give any, and the results go to registers that nobody else needs. L, cnt: the instructions of every block; more: what a block hands on
 * beside p->live. Returns how many moved to block a. */
typedef struct { int **L, *cnt, *cap; uint8_t *from1, *new; set *more; int32_t *last, *lastw; int *tmp; } lists;

static int pick(const prog *g, int a, lists *l, const state *S, int i, int32_t t, int32_t w)
{
	ins *x = g->x; const block *A = &g->b[a];
	for (int e = 0; e < A->ns; e++) {
		int b = A->succ[e]; if (b == a || !l->from1[b]) continue; int *L = l->L[b], n = l->cnt[b]; set dirty; clear(&dirty);
		for (int m = 0; m < n && m < 64; m++) {
			ins *z = &x[L[m]]; if (z->flow || z->fence || z->keep) break;
			int can = z->cat >= 1 && z->cat <= 3 && !z->input && !z->ul && !z->wild && z->nd && z->rpt < w, full = 0, pred = 0; unsigned lo = UNITS, hi = 0;
			for (int j = 0; can && j < z->ns; j++) for (unsigned u = z->s[j].u; u < (unsigned)z->s[j].u + z->s[j].n; u++) if (u != CONST && (has(&dirty, u) || (u >= A0 && u < P0) || l->lastw[u] >= i)) can = 0;
			for (int j = 0; can && j < z->nd; j++) { unsigned u = z->d[j].u; if (u >= SHARED && u < P0) can = 0; pred |= u >= P0; full |= !z->d[j].half; if (u < lo) lo = u; if (u + z->d[j].n > hi) hi = u + z->d[j].n; }
			if (can) {
				/* who reads the result, until when, and what else is written meanwhile */
				set D, busy, lastd; clear(&D); clear(&busy); clear(&lastd); for (int j = 0; j < z->nd; j++) add(&D, z->d[j].u, z->d[j].n); set left = D; int free_ = 1, j; for (j = 0; j < m; j++) for (int q = 0; q < x[L[j]].nd; q++) add(&busy, x[L[j]].d[q].u, x[L[j]].d[q].n);
				for (int q = 0; q < z->nd; q++) if (z->d[q].at == NOWHERE) free_ = 0;
				for (j = m + 1; j < n; j++) {
					const ins *y = &x[L[j]]; for (int q = 0; q < y->ns; q++) { const ref *r = &y->s[q]; if (!any(&left, r->u, r->n)) continue; for (unsigned u = r->u; u < (unsigned)r->u + r->n; u++) if (!has(&left, u)) free_ = 0; if (r->at == NOWHERE) free_ = 0; for (int c = 0; c < y->ns; c++) if (y->s[c].at == r->at && !any(&left, y->s[c].u, y->s[c].n)) free_ = 0; }
					for (int q = 0; q < y->nd; q++) del(&left, y->d[q].u, y->d[q].n);
					uint64_t o = 0; for (int q = 0; q < UNITS / 64; q++) o |= left.w[q]; if (!o) { if (y->rpt || y->cat > 4) for (int q = 0; q < y->nd; q++) add(&lastd, y->d[q].u, y->d[q].n); break; }	/* read for the last time at j or before; what j writes comes after its reads, except with repeat */
					for (int q = 0; q < y->nd; q++) add(&busy, y->d[q].u, y->d[q].n);
				}
				for (unsigned u = lo; u < hi; u++) if (has(&left, u) && (has(&g->live[b], u) || has(&l->more[b], u))) free_ = 0;	/* read behind b as well: it has to stay where it is */
				int32_t bl = i; int best = 0, found = 0, step = full ? 2 : 1, from = free_ ? (pred ? (int)P0 : (int)(lo % (unsigned)step)) : (int)lo, to = free_ ? (pred ? (int)P0 + 4 : full || g->top < 192 ? (int)g->top : 192) : (int)hi;
				for (int r = from; r + (int)(hi - lo) <= to; r += step) {
					int32_t la = -1; int ok = 1; for (unsigned u = lo; ok && u < hi; u++) { if (!has(&D, u)) continue; unsigned v = u + (unsigned)r - lo; if (has(&g->live[a], v) || has(&l->more[a], v) || has(&busy, v) || (r != (int)lo && has(&lastd, v)) || l->last[v] >= i) ok = 0; else if (l->last[v] > la) la = l->last[v]; }
					if (ok && la < bl) bl = la, best = r, found = 1;
				}
				if (found) {
					ins y = *z; int d = best - (int)lo; for (int q = 0; d && q < y.nd; q++) rename_(&y, &y.d[q], (unsigned)(y.d[q].u + d));
					if (!sync(S, &y) && later(S, &y, t) + len(&y) <= t + w) {
						if (d) { left = D; for (j = m + 1; j < n; j++) { ins *q = &x[L[j]]; for (int c = 0; c < q->ns; c++) if (any(&left, q->s[c].u, q->s[c].n)) rename_(q, &q->s[c], (unsigned)(q->s[c].u + d)); for (int c = 0; c < q->nd; c++) del(&left, q->d[c].u, q->d[c].n); } }
						int id = L[m]; *z = y; for (int q = 0; q < y.nd; q++) add(&l->more[a], y.d[q].u, y.d[q].n); memmove(L + m, L + m + 1, (size_t)(n - m - 1) * sizeof *L); l->cnt[b]--; l->new[b] = 1; return id;
					}
				}
			}
			for (int j = 0; j < z->nd; j++) add(&dirty, z->d[j].u, z->d[j].n);
		}
	}
	return -1;
}
static int lift(const prog *g, int a, lists *l)
{
	const ins *x = g->x; const block *A = &g->b[a]; int n = l->cnt[a], m = 0, moved = 0; if (n < 1 || !g->seen[a]) return 0; const ins *f = &x[l->L[a][n - 1]]; unsigned op = (unsigned)(f->w >> 55 & 15), hi = (unsigned)(f->w >> 49 & 1);
	if (!f->flow || (!hi && op != 1) || (hi && op != 13 && op != 14) || !((A->ns > 0 && l->from1[A->succ[0]]) || (A->ns > 1 && l->from1[A->succ[1]]))) return 0;
	for (int u = 0; u < UNITS; u++) l->last[u] = l->lastw[u] = -1;
	for (int i = 0; i < n; i++) { const ins *q = &x[l->L[a][i]]; for (int j = 0; j < q->ns; j++) for (unsigned u = q->s[j].u; u < (unsigned)q->s[j].u + q->s[j].n; u++) l->last[u] = i; for (int j = 0; j < q->nd; j++) for (unsigned u = q->d[j].u; u < (unsigned)q->d[j].u + q->d[j].n; u++) l->last[u] = l->lastw[u] = i; }
	state S = g->in[a]; int32_t t = 0;
	for (int i = 0; i < n; i++) {
		const ins *q = &x[l->L[a][i]]; int fl = sync(&S, q) | q->keep, y; int32_t w = later(&S, q, t) - t;
		while (w > 0 && n + moved < l->cap[a] && (y = pick(g, a, l, &S, i, t, w)) >= 0) { int32_t at = later(&S, &x[y], t); issue(&S, &x[y], at); t = at + len(&x[y]); w = later(&S, q, t) - t; l->tmp[m++] = y; moved++; }
		apply(&S, fl); issue(&S, q, t + w); t += w + len(q); l->tmp[m++] = l->L[a][i];
	}
	if (moved) { memcpy(l->L[a], l->tmp, (size_t)m * sizeof(int)); l->cnt[a] = m; l->new[a] = 1; } return moved;
}

/* ---- the check ---- */
/* Both versions run on names instead of numbers: every register holds a name for the value in it, every instruction makes new names from those it reads. They do the same when all that can be
 * seen from outside is the same: stores, discards and barriers in their order, the varyings in theirs, texture reads and loads, the conditions of the branches, and what a block hands on in the
 * registers that somebody behind it reads. A block that only one other leads to goes on with that one's registers, so that instructions may have moved from it to there. */
static uint64_t mix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9e3779b97f4a7c15ull; return h ^ h >> 29; }
static uint64_t names(const ins *x) { uint64_t m = 0; for (int j = 0; j < x->ns + x->nd; j++) { const ref *f = j < x->ns ? &x->s[j] : &x->d[j - x->ns]; if (f->at != NOWHERE && (f->u < GPRS || f->u >= P0)) m |= (x->cat ? 0xffull : 3ull) << f->at; } return m; }
/* with repeat an instruction writes while it still reads: it may write over its own sources only where the old one does */
static int apart(const ins *q, const ins *old)
{
	for (int j = 0; j < q->nd; j++) for (int l = 0; l < q->ns; l++) {
		const ref *d = &q->d[j], *f = &q->s[l]; if (d->u >= f->u + f->n || f->u >= d->u + d->n) continue; if (j >= old->nd || l >= old->ns) return 0;
		if (old->d[j].u - old->s[l].u != d->u - f->u) return 0;
	}
	return 1;
}
typedef struct { uint64_t seq, in, sum; } seen_;
static int run(const prog *p, int k, uint64_t *v, const prog *old, const int32_t *from, seen_ *o)
{
	uint64_t stores = 0; *o = (seen_){ 1, 2, 3 };
	for (int i = p->b[k].s; i < p->b[k].s + p->b[k].n; i++) {
		const ins *q = &p->x[i]; int keep = q->keep; if (from) { if (from[i] >= 0) keep = old->x[from[i]].keep; else if (!q->nopi) return 0; if (keep & ~(q->ss | q->sy << 1)) return 0; } if (from ? from[i] < 0 : q->nopi) continue;
		uint64_t m = names(q), h = mix(m, q->to != -1 ? (q->w & ~m) >> 32 : q->w & ~m); int a = 0;
		for (int j = 0; j < q->ns; j++) for (unsigned u = q->s[j].u; u < (unsigned)q->s[j].u + q->s[j].n; u++) h = mix(h, v[u]);
		if (from && (q->rpt || q->cat > 4) && !apart(q, &old->x[from[i]])) return 0;
		if (q->mem) h = mix(h, (uint64_t)k << 20 | stores); if (q->mem == 1 || q->tex) o->sum += h; if (q->mem == 2 || q->fence) stores++; if (q->input) o->in = mix(o->in, h); if (q->mem == 2 || q->flow || q->fence || keep) o->seq = mix(o->seq, h + (uint64_t)keep);
		a = 0; for (int j = 0; j < q->nd; j++) for (unsigned u = q->d[j].u; u < (unsigned)q->d[j].u + q->d[j].n; u++) v[u] = mix(h, (uint64_t)++a);
	}
	return 1;
}
static int follow(const prog *a, const prog *b, const int32_t *from, const uint8_t *one, int k, int depth, const uint64_t *va, const uint64_t *vb)
{
	if (depth > 300) return 0;	/* branches in branches without end: not worth the stack */
	const block *x = &a->b[k], *y = &b->b[k]; seen_ p, q; uint64_t *w = malloc(sizeof *w * UNITS * 2); if (!w) return 0; memcpy(w, va, sizeof *w * UNITS); memcpy(w + UNITS, vb, sizeof *w * UNITS);
	int ok = x->ns == y->ns && run(a, k, w, a, NULL, &p) && run(b, k, w + UNITS, a, from, &q) && p.seq == q.seq && p.in == q.in && p.sum == q.sum; if (ok && !x->ns) for (unsigned u = 0; ok && u < UNITS; u++) if (has(&a->out, u)) ok = w[u] == w[UNITS + u];
	for (int e = 0; ok && e < x->ns; e++) { int s = x->succ[e]; if (y->succ[e] != s) ok = 0; else if (one[s] && s != k) ok = follow(a, b, from, one, s, depth + 1, w, w + UNITS); else for (unsigned u = 0; ok && u < CONST; u++) if (has(&a->need[s], u)) ok = w[u] == w[UNITS + u]; }
	free(w); return ok;
}
static int same(const prog *a, const prog *b, const int32_t *from, const uint8_t *one)
{
	if (a->nb != b->nb || b->top > a->top) return 0; uint64_t *v = malloc(sizeof *v * UNITS * 2); if (!v) return 0; int ok = 1;
	for (int k = 0; ok && k < a->nb; k++) { if (k && one[k]) continue; for (unsigned u = 0; u < UNITS; u++) v[u] = mix(7, u), v[UNITS + u] = !k || u == CONST || has(&a->need[k], u) ? v[u] : mix(8, u); ok = follow(a, b, from, one, k, 0, v, v + UNITS); }
	free(v); return ok;
}

int xpvk_order_steps = 3; enum { ROUNDS = 2, LIFTS = 3, MORE = 24 };
/* the waits and sync bits depend on what comes before, also around loops: until nothing changes */
static int settle(prog *g, const lists *l)
{
	start(g);
	for (int pass = 0, again = 1; again; pass++) {
		if (pass == 20) return 0; again = 0;
		for (int k = 0; k < g->nb; k++) { const block *b = &g->b[k]; if (!g->seen[k]) continue; int w; state S = g->in[k]; walk(g, l->L[k], l->cnt[k], g->x[b->s].jp, &S, NULL, &w); for (int e = 0; e < b->ns; e++) again |= carry(&g->in[b->succ[e]], &S, 0, &g->seen[b->succ[e]]) && b->succ[e] <= k; }
	}
	return 1;
}
/* A better order for block k, with rounds tries of other registers. S: what the blocks before it leave behind; changed to what this one does */
typedef struct { dag g; int *id, *new; ins *keep; set out; } desk;
static void improve(prog *g, int k, lists *l, desk *d, int rounds, state *S)
{
	const block *b = &g->b[k]; int m = l->cnt[k], w, *best = l->L[k], jp = g->x[b->s].jp; state T = *S; int32_t c0 = walk(g, best, m, jp, &T, NULL, &w), s0 = m > 2 ? stalls(g, best, m, *S) : 0;
	int32_t work = 0; for (int i = 0; i < m; i++) work += g->x[best[i]].rpt + 1; if (m < 3 || (c0 <= work && !s0)) { *S = T; return; }	/* nothing to gain */
	memcpy(d->id, best, (size_t)m * sizeof *d->id); for (int i = 0; i < m; i++) d->keep[i] = g->x[best[i]]; d->out = g->live[k]; merge(&d->out, &l->more[k]);
	if (!(xpvk_order_steps & 1)) rounds = 0;
	for (int round = 0; round <= rounds && (c0 > work || s0); round++) {
		if (round && !spread(g->x, d->id, m, &d->out, g->top)) break;
		state U = *S; if (arrange(g, d->id, m, &U, &d->g, d->new) < 0) break; U = *S; int32_t c1 = walk(g, d->new, m, jp, &U, NULL, &w), s1 = stalls(g, d->new, m, *S);
		if (3 * c1 + s1 < 3 * c0 + s0) { c0 = c1; s0 = s1; T = U; memcpy(best, d->new, (size_t)m * sizeof *best); for (int i = 0; i < m; i++) d->keep[i] = g->x[best[i]]; }
		memcpy(d->id, d->new, (size_t)m * sizeof *d->id);
	}
	for (int i = 0; i < m; i++) g->x[best[i]] = d->keep[i]; *S = T;
}

int xpvk_order(uint64_t *c, int n, int room, const uint32_t *table, int32_t *before, int32_t *after)
{
	prog p, q, g; int r = 0; memset(&q, 0, sizeof q); memset(&g, 0, sizeof g); int32_t was = 0, now = 0; desk d; memset(&d, 0, sizeof d); lists l; memset(&l, 0, sizeof l); int32_t *from = NULL; int *ord = NULL, *pos = NULL; word *o = NULL; uint64_t *nw = NULL; ins *mine = NULL;
	if (!parse(&p, c, n) || !explain(&p, 1, &was)) goto end;
	int32_t work = 0; for (int i = p.first; i < n; i++) if (!p.x[i].nopi) work += p.x[i].rpt + 1; if ((was - work) * 64 < was) goto end;	/* it hardly ever waits */
	results(&p, table); if (!reach(&p)) goto end;
	if (room < n) room = n; size_t most = 0; for (int k = 0; k < p.nb; k++) if ((size_t)p.b[k].n > most) most = (size_t)p.b[k].n; most += MORE; size_t N = (size_t)n, nb = (size_t)p.nb, words = 2 * N + 2 * nb + 16;
	d.id = malloc(most * 2 * sizeof(int)); d.keep = malloc(most * sizeof *d.keep); d.g.head = malloc(most * 3 * sizeof(int32_t)); d.g.lastw = malloc(sizeof(int32_t) * UNITS * 2); mine = malloc(N * sizeof *mine); ord = malloc((N + nb * MORE) * sizeof *ord); pos = malloc(nb * sizeof *pos);
	l.L = malloc(nb * sizeof *l.L); l.cnt = calloc(nb, sizeof(int)); l.cap = malloc(nb * sizeof(int)); l.from1 = calloc(nb * 2, 1); l.more = calloc(nb, sizeof *l.more); l.last = malloc(sizeof(int32_t) * UNITS * 2); l.tmp = malloc(most * sizeof(int)); o = malloc(words * sizeof *o); from = malloc((size_t)room * sizeof *from); nw = calloc((size_t)room, 8);
	if (!d.id || !d.keep || !d.g.head || !d.g.lastw || !mine || !ord || !pos || !l.L || !l.cnt || !l.cap || !l.from1 || !l.more || !l.last || !l.tmp || !o || !from || !nw) goto end;
	d.new = d.id + most; l.new = l.from1 + nb; d.g.left = d.g.head + most; d.g.prio = d.g.left + most; d.g.lastr = d.g.lastw + UNITS; l.lastw = l.last + UNITS; memcpy(mine, p.x, N * sizeof *mine); g = p; g.x = mine;	/* the same program with registers of my own */
	for (int k = 0, at = 0; k < p.nb; k++) { const block *b = &p.b[k]; l.L[k] = ord + at; l.cap[k] = b->n + MORE; at += l.cap[k]; for (int i = b->s; i < b->s + b->n; i++) if (!p.x[i].nopi) l.L[k][l.cnt[k]++] = i; for (int e = 0; e < b->ns; e++) if (l.from1[b->succ[e]] < 2) l.from1[b->succ[e]]++; }
	for (int k = 0; k < p.nb; k++) l.from1[k] = k && l.from1[k] == 1;
	/* an order for each block, with what the blocks before it leave behind */
	start(&g);
	for (int k = 0; k < p.nb; k++) { const block *b = &p.b[k]; state S = g.in[k]; improve(&g, k, &l, &d, ROUNDS, &S); for (int e = 0; e < b->ns; e++) if (b->succ[e] > k) carry(&g.in[b->succ[e]], &S, 0, &g.seen[b->succ[e]]); }
	if (!settle(&g, &l)) goto end;
	/* then work from behind the branches into the waits in front of them */
	for (int pass = 0; pass < LIFTS && xpvk_order_steps & 2; pass++) {
		int moved = 0; for (int k = p.nb - 1; k >= 0; k--) moved += lift(&g, k, &l);
		if (!moved || !settle(&g, &l)) break; for (int k = 0; k < p.nb; k++) { if (!l.new[k] || !g.seen[k]) continue; l.new[k] = 0; state S = g.in[k]; improve(&g, k, &l, &d, 1, &S); } if (!settle(&g, &l)) goto end;
	}
	int at = p.first, m = 0; for (int k = 0; k < p.nb; k++) { int w; state S = g.in[k]; if ((size_t)(m + 2 * l.cnt[k] + 2) > words) goto end; now += walk(&g, l.L[k], l.cnt[k], p.x[p.b[k].s].jp, &S, o + m, &w); pos[k] = at + m; m += w; }
	if (now < was && at + m > room) WHY("longer by", was - now, at + m - room);
	if (now >= was || at + m > room) goto end;
	for (int i = 0; i < at; i++) nw[i] = c[i], from[i] = -1;
	for (int j = 0; j < m; j++) {
		const word *w = &o[j]; uint64_t v; from[at + j] = w->i;
		if (w->i < 0) v = (uint64_t)(w->wait - 1) << 40;
		else { const ins *x = &mine[w->i]; v = x->w; if (x->to != -1) v = (v & ~0xffffffffull) | (uint32_t)(pos[p.blk[x->to]] - (at + j)); if (w->nop) v |= (uint64_t)(w->nop & 1) << 43 | (uint64_t)(w->nop >> 1) << (x->cat == 2 ? 51 : 15); }
		nw[at + j] = v | (uint64_t)(w->f & 1) << 44 | (uint64_t)w->jp << 59 | (uint64_t)(w->f >> 1) << 60;
	}
	/* read it again as if it were new */
	int32_t now2 = -1; int fine = parse(&q, nw, at + m); for (int j = 0; fine && j < m; j++) if (o[j].i >= 0 && p.x[o[j].i].wild) { memcpy(q.x[at + j].s, p.x[o[j].i].s, sizeof q.x[0].s); q.x[at + j].ns = p.x[o[j].i].ns; }	/* what spare() found out */
	if (!fine || !explain(&q, 0, &now2) || now2 != now) { WHY("the new code is not right", 0, now2); goto end; }
	if (!same(&p, &q, from, l.from1)) { WHY("the new code does something else", 0, 0); goto end; }
	memcpy(c, nw, (size_t)(at + m > n ? at + m : n) * 8); r = 1;
end:
	if (before) *before = was; if (after) *after = r ? now : was;
	free(d.id); free(d.keep); free(d.g.head); free(d.g.lastw); free(d.g.e); free(mine); free(ord); free(pos); free(l.L); free(l.cnt); free(l.cap); free(l.from1); free(l.more); free(l.last); free(l.tmp); free(o); free(from); free(nw); drop(&p); drop(&q); return r;
}
