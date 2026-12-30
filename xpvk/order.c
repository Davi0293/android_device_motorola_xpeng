// SPDX-License-Identifier: Apache-2.0
// order.c: puts the instructions of finished shaders into a better order.
//
// The compiler of 863.1 leaves many empty cycles: an A6xx needs 3 instructions between a result and its use (6 before a branch, a texture read or a special function), and where nothing
// else is at hand the compiler writes nops. In Wild Life's lighting shaders 38 % of all cycles are such nops. This file takes the machine code as the compiler hands it over, drops the few
// instructions that nobody needs and writes the others in an order with fewer nops:
//  - addresses(), moves(), unused(): the address register is not loaded again with what it holds, copies are read where they come from, and what nobody reads any more is gone
//  - arrange(): a new order inside each basic block, what the rest of the block waits for longest first
//  - spread(): results that only live inside a block go to other registers, so that two uses of the same register do not hold each other up; never more registers than the shader has
//  - lift(): plain instructions from behind a branch run in the empty cycles in front of it, into registers nobody needs. They cost nothing there and are gone behind it.
//    The same with work from behind the place where several ways meet, loops included
//  - weave(): order and registers chosen together, where that comes out better
//  - fewer(): how many waves run at once depends on how many registers each of them gets: 6 with up to 21, only 4 with 22. A shader that is just above such a limit is written with fewer
//    registers first, and ordered then. It stays that way if it hardly takes longer: while one wave waits for a texture or for memory, more others have work.
//    sink() and bunch() let work that only one side of a branch needs run there, and afresh() makes a cheap number again where it is read instead of holding it all the way
// A wait in the middle of a group of texture reads costs more than the empty cycles it fills: waits() counts them, and no block gets more than it had.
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
	uint8_t flow, nopi, eq, ul, fence, mem, input, can_nop, sfu, tex, ldst, local, war, lost, half_dst, wild, into, sure, fixed;	/* local: memory of the work group, whose loads need (ss) like a special function; mem: 1 reads, 2 writes memory; input: reads varyings; war: reads its sources some time after issue; wild: reads r<a0.x + n>, any register; into: writes it; sure: below() knows which ones that can be;
			 * fixed: reads memory that nobody writes; lost: its last result is none: nobody says whether that register keeps its value, so nothing may count on it */
	uint8_t nd, ns; ref d[8], s[12];
	uint8_t keep, was;	/* was: a nop's length. keep: sync bits the compiler set and the model sees no reason for: they stay */
	int32_t to;		/* branches: the instruction they go to */
} ins;

static inline int has(const set *s, unsigned u) { return s->w[u / 64] >> (u % 64) & 1; }
static inline uint64_t bits(unsigned n) { return n < 64 ? (1ull << n) - 1 : ~0ull; }
static inline void add(set *s, unsigned u, unsigned n)
{
	if (n - 1 < 63 && u % 64 + n <= 64 && u < UNITS) { s->w[u / 64] |= ((1ull << n) - 1) << u % 64; return; }	/* nearly always */
	for (; n && u < UNITS; ) { unsigned b = u % 64, k = 64 - b < n ? 64 - b : n; s->w[u / 64] |= bits(k) << b; u += k; n -= k; }
}
static inline void del(set *s, unsigned u, unsigned n)
{
	if (n - 1 < 63 && u % 64 + n <= 64) { s->w[u / 64] &= ~(((1ull << n) - 1) << u % 64); return; }
	for (; n--; u++) s->w[u / 64] &= ~(1ull << (u % 64));
}
static inline int any(const set *s, unsigned u, unsigned n)
{
	if (n - 1 < 63 && u % 64 + n <= 64 && u < UNITS) return (s->w[u / 64] >> u % 64 & ((1ull << n) - 1)) != 0;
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
 * Nor does it count the 7 empty cycles behind prede (see parse()), nor a move into the registers that all threads of a wave share (r48 to r55), however many it writes: behind
 * "p0.y = ..., (rpt3)mov r48.w, 0" there are always 6 empty cycles before the branch. With them counted, the 660 branched on the old p0.y (sort.comp, 2026-12-30). */
static inline int to_shared(const ins *x) { const unsigned d = (unsigned)(x->w >> 32 & 255); return x->cat == 1 && !(x->w >> 57 & 3) && !(x->w >> 49 & 1) && d >= 48 << 2 && d < 56 << 2; }
static inline int len(const ins *x) { return to_shared(x) || x->sfu || x->tex || x->ldst || (x->flow && x->rpt == 6) ? 0 : x->rpt + 1; }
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
		if (op == 0) { x->rpt = (uint8_t)B(40, 42); if (BIT(48)) { x->eq = 1; x->fence = 1; x->mem = 2; } else x->nopi = 1; return !(uint32_t)w; }	/* (eq)nop: helper lanes end here; nothing may cross it */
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
		if (op) { x->rpt = (uint8_t)B(40, 41); x->sfu = x->fence = 1; x->mem = 2; return !(uint32_t)w && st == 3 && dt == 3 && !k && !BIT(42) && !BIT(43) && !BIT(49) && B(32, 39) >= 48 << 2 && wrs(x, R(32), 0); }	/* movmsk: who is here. That hangs on the place, so nothing passes it; its readers need (ss) */
		x->rpt = (uint8_t)B(40, 41); unsigned d = B(32, 39);
		if (BIT(49)) { if (x->rpt || BIT(11) || BIT(31) || d >= GPRS / 2 || !rd(x, 61 << 2, 0, 1, 0, 0)) return 0; x->into = (uint8_t)(1 + dh); x->half_dst = (uint8_t)dh; }	/* r<a0.x + n> = */
		else { if (d >> 2 == 61) dh = 0; if (!wrs(x, R(32), dh)) return 0; }
		if (k == 2) return 1; if (k == 1) return rdc(x); if (k) return 0;
		if (BIT(31)) return 0;	/* movs */
		if (BIT(11)) { if (!BIT(10)) x->wild = (uint8_t)(1 + sh); return (BIT(10) || !x->rpt) && rd(x, 61 << 2, 0, 1, 0, 0) && (!BIT(10) || rdc(x)); }
		return !BIT(8) && !BIT(9) && rds(x, R(0), sh, (int)BIT(43), 0); }
	case 2: {
		unsigned op = B(53, 58), d = B(32, 39); int full = (int)BIT(52), r1 = (int)BIT(43), r2 = (int)BIT(51), dh = (unsigned)full == BIT(46) && d <= 0xf7 && d >> 2 != 61; x->ul = (uint8_t)BIT(45); x->rpt = (uint8_t)B(40, 41); x->can_nop = !x->rpt;
		if (!x->rpt) { x->nop = (uint8_t)(r1 | r2 << 1); x->w &= ~(1ull << 43 | 1ull << 51); r1 = r2 = 0; }
		if (op == 63) return 0;	/* msad: never seen */
		if (!wrs(x, R(32), dh)) return 0;
		if (op == 57) { x->input = 1; if (!src16(x, 0, !full, r1)) return 0; unsigned v = B(16, 31), k = v >> 11 & 7; return k ? src16(x, 16, !full, r2) : BIT(50) ? rds(x, R(16), !full, r2, 0) : rd(x, R(16), !full, 2, 0, 0); }	/* bary.f reads the two weights */
		if (!src16(x, 0, !full, r1)) return 0;
		if (op == 4 || op == 6 || (op >= 9 && op <= 13) || op == 26 || op == 30 || (op >= 51 && op <= 53) || op == 60 || op == 61) return 1;	/* one source; 60 finds the lowest bit that is set (Mesa's name for it, setrm, is wrong), 58 makes a mask */
		return src16(x, 16, !full, r2); }
	case 3: {
		static const uint16_t fulls = 0xaaba; unsigned op = B(55, 58), alt = BIT(13), d = B(32, 39); int full = fulls >> op & 1, r1 = (int)BIT(43), r2 = (int)BIT(15), r3 = (int)BIT(29), dh; x->ul = (uint8_t)BIT(45); x->rpt = (uint8_t)B(40, 41); x->can_nop = !x->rpt;
		if (!x->rpt) { x->nop = (uint8_t)(r1 | r2 << 1); x->w &= ~(1ull << 43 | 1ull << 15); r1 = r2 = r3 = 0; }
		if (alt && !op) {	/* one of three that make the upper half of a product: Mesa has no name for it. Three full registers, the last one read late, like a mad */
			if (x->rpt || BIT(11) || BIT(12) || BIT(27) || BIT(28) || BIT(42) || BIT(46) || d > 0xbf) return 0; return wrs(x, R(32), 0) && src13(x, 0, 0, 0, 0, 0) && rds(x, R(47), 0, 0, 0) && src13(x, 16, 0, 0, 1, 0); }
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
		else if (op == 14 || op == 15 || op == 24 || op == 25) { n1 = mask & 8 ? 4 : mask & 4 ? 3 : mask & 2 ? 2 : 1; if (op >= 24) dh = half; }	/* dsx, dsy: keep mem=1 so they stay before (eq)nop and kill */
		else if (op == 10) n1 = 1;	/* getsize */
		else return 0;
		for (unsigned i = 0; i < 4; i++) if (mask >> i & 1 && !wr(x, R(32) + i, dh, 1, 0)) return 0;
		if (!rd(x, R(1), half, n1, 0, 0) || (n2 && !rd(x, R(9), half, n2, 0, 0))) return 0;
		if (BIT(51) && op != 14 && op != 15 && op != 24 && op != 25) { unsigned m = B(29, 31); if (m < 6 && !rd(x, R(21), m == 0 || m == 4, op == 0 && m != 0 && m != 4 ? 1 : 2, 0, 0)) return 0; if ((m == 1 || m == 3 || m == 7) && !rd(x, 61 << 2 | 1, 0, 1, 0, 0)) return 0; }
		return 1; }	/* isam needs no sampler: the compiler leaves that one of the two registers as it is */
	case 6: {
		x->ldst = 1; x->war = 1; unsigned ty = B(49, 51), op = B(54, 58); int h = halftype(ty);
		int by = BIT(23) && B(20, 22) == 6 && B(52, 53) == 2 && BIT(8) && (B(14, 19) == 0x1d || B(14, 19) == 0x06);	/* stib.b, ldib.b with a number added to the address, in bits 4, 5 and 54 to 58 */
		if (!op && BIT(0) && BIT(23) && !BIT(22) && !BIT(40) && !BIT(52) && !BIT(53)) { x->mem = 1; unsigned n = B(24, 31); return n && n < 5 && wr(x, R(32), h, n, 0) && rd(x, R(14), 0, 2, 0, 0); }	/* ldg: from an address in two registers */
		if (!BIT(40) && (by || (!op && !B(4, 5)))) {	/* the bindless forms */
			unsigned k = B(14, 19), n = B(12, 13) + 1, mode = B(6, 7), dd = B(9, 10); if (mode > 2) return 0;
			if (k == 0x1e && BIT(22) && B(52, 53) == 2) { x->mem = 1; x->fixed = 1; return wr(x, R(32), !((ty & 3) == 3), n, 0) && (BIT(23) || rd(x, R(24), 0, 1, 0, 0)) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }	/* ldc */
			if ((BIT(23) && !by) || B(20, 22) != 6 || !BIT(53)) return 0;
			if (k >= 0x10 && k <= 0x1a && k != 0x13 && k != 0x14) {	/* atomic.b: the operand comes in behind the register that the result goes to, a second one of cmpxchg behind that */
				unsigned d = B(32, 39), more = k == 0x15 ? 2 : 1; x->mem = 2; x->lost = 1; return !h && BIT(52) && rd(x, d + 1, 0, more, 0, 0) && wr(x, d, 0, 1, 0) && wr(x, d + 1, 0, more, 0) && rd(x, R(24), 0, dd + 1, 0, 0) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }
			if (BIT(52)) return 0;
			if (k == 0x1d) { x->mem = 2; return rd(x, R(32), h, n, 0, 0) && rd(x, R(24), 0, dd + 1, 0, 0) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }	/* stib.b */
			if (k == 0x06) { x->mem = 1; return wr(x, R(32), h, n, 0) && rd(x, R(24), 0, dd + 1, 0, 0) && (!mode || rd(x, R(41), 0, 1, 0, 0)); }	/* ldib.b */
			return 0;
		}
		if ((op == 1 || op == 2) && BIT(0) && BIT(23) && !BIT(22)) { x->mem = 1; x->local = op == 1; unsigned n = B(24, 31); return n && n < 5 && wr(x, R(32), h, n, 0) && rd(x, R(14), 0, 1, 0, 0); }	/* ldl, ldp */
		if (op == 3 && !BIT(0) && BIT(23) && !BIT(22) && BIT(40) && !BIT(52) && !BIT(53) && !B(14, 21)) { x->mem = 2; unsigned n = B(24, 31); return n && n < 5 && rd(x, R(1), h, n, 0, 0) && rd(x, R(41), 0, 2, 0, 0); }	/* stg: to an address in two registers */
		if (op >= 16 && op <= 26 && op != 21 && BIT(0) && !B(9, 13) && !BIT(22) && !BIT(23) && !BIT(40) && !B(41, 48) && !BIT(53)) {	/* atomics in global memory (an address in two registers) and in the group's, plus a number of bytes (bits 1 to 8), not cmpxchg. inc and dec name a second source, but it means nothing */
			x->mem = 2; x->local = !BIT(52); return !h && wr(x, R(32), 0, 1, 0) && rd(x, R(14), 0, x->local ? 1 : 2, 0, 0) && (op == 19 || op == 20 || rd(x, R(24), 0, 1, 0, 0)); }
		if ((op == 4 || op == 5) && BIT(23) && BIT(40)) { x->mem = 2; x->local = op == 4; unsigned n = B(24, 31); return n && n < 5 && rd(x, R(1), h, n, 0, 0) && rd(x, R(41), 0, 1, 0, 0); }	/* stl, stp */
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
	set hot;		/* where t is not FAR, and maybe some more */
	uint8_t on;		/* 1: one of those that (ss) clears holds something, 2: sy does */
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
	int f = 0; if (!s->on) return 0;
	for (int i = 0; i < x->ns; i++) {
		const unsigned u = x->s[i].u, n = x->s[i].n, c = u / 64; if (u >= UNITS || !n) continue; const uint64_t m = bits(n) << u % 64;	/* nearly always all in one word */
		if (s->ss.w[c] & m || (u % 64 + n > 64 && any(&s->ss, u, n))) f |= 1; if (s->sy.w[c] & m || (u % 64 + n > 64 && any(&s->sy, u, n))) f |= 2;
	}
	for (int i = 0; i < x->nd - x->lost; i++) {
		const unsigned u = x->d[i].u, n = x->d[i].n, c = u / 64; if (u >= UNITS || !n) continue; const uint64_t m = bits(n) << u % 64;
		if (u % 64 + n <= 64 && !((s->ss.w[c] | s->sy.w[c] | s->sswar.w[c] | s->stwar.w[c] | s->lwar.w[c] | s->war.w[c]) & m)) continue; if (any(&s->ss, u, n)) f |= 1; if (any(&s->sy, u, n)) f |= 2;
		/* a register that a special function, texture read or memory access may not have read yet; those of the same kind read theirs in order */
		if ((!x->sfu && any(&s->sswar, u, n)) || (!x->lost && any(&s->stwar, u, n)) || (!(x->local && x->mem == 1) && any(&s->lwar, u, n))) f |= 1; if (!x->tex && (!x->ldst || x->local) && any(&s->war, u, n)) f |= 1;
	}
	return f;
}
/* the compiler lets a load or an atomic in global memory overwrite what a store reads without waiting: they go the same way, one after the other. Taken as it is in its code, never made here */
static int inline_(const state *s, const ins *x) { if (!x->ldst || x->local || !(s->on & 1)) return 0; state *t = (state *)s; const set keep = t->stwar; clear(&t->stwar); const int f = sync(t, x); t->stwar = keep; return !(f & 1); }
static void apply(state *s, int f) { if (!(f & s->on)) return; s->on &= (uint8_t)~f; if (f & 1) { clear(&s->ss); clear(&s->sswar); clear(&s->stwar); clear(&s->lwar); clear(&s->war); } if (f & 2) clear(&s->sy); }
static void issue(state *s, const ins *x, int32_t t)
{
	int late = x->tex || (x->ldst && !x->local);
	for (int i = 0; i < x->nd - x->lost; i++) for (unsigned u = x->d[i].u; u < (unsigned)x->d[i].u + x->d[i].n; u++) {
		if (x->sfu || x->local || (!late && u >= SHARED && u < A0)) { add(&s->ss, u, 1); s->on |= 1; s->t[u] = FAR; } else if (late) { add(&s->sy, u, 1); s->on |= 2; s->t[u] = FAR; }
		else { s->t[u] = t + x->d[i].cyc; s->kind[u] = x->d[i].half; add(&s->hot, u, 1); }
	}
	if (x->war) for (int i = 0; i < x->ns; i++) if (x->s[i].u < CONST) s->on |= 1, add(x->sfu ? &s->sswar : x->mem == 2 ? &s->stwar : x->local ? &s->lwar : &s->war, x->s[i].u, x->s[i].n);
}
/* the block ends in cycle t: the next one counts from there. What was long ago no longer matters */
static void cool(state *s, int32_t t)
{
	for (int i = 0; i < UNITS / 64; i++) for (uint64_t h = s->hot.w[i]; h; h &= h - 1) { const int u = i * 64 + __builtin_ctzll(h); if (s->t[u] < t - NEAR) s->t[u] = FAR, s->hot.w[i] &= ~(h & -h); else s->t[u] -= t; }
}
/* carries the state at the end of a block (cycle t) over to the start of one that follows; 1: that start got worse */
static int carry(state *to, const state *from, int32_t t, uint8_t *seen)
{
	int ch = !*seen; *seen = 1; to->on |= from->on; ch |= merge(&to->ss, &from->ss); ch |= merge(&to->sy, &from->sy); ch |= merge(&to->sswar, &from->sswar); ch |= merge(&to->stwar, &from->stwar); ch |= merge(&to->lwar, &from->lwar); ch |= merge(&to->war, &from->war);
	for (int i = 0; i < UNITS / 64; i++) for (uint64_t h = from->hot.w[i]; h; h &= h - 1) {
		const int u = i * 64 + __builtin_ctzll(h); const int32_t v = from->t[u] - t; if (v < -NEAR) continue;
		const uint8_t k = to->t[u] == FAR ? from->kind[u] : to->kind[u] == from->kind[u] ? to->kind[u] : 2; to->hot.w[i] |= h & -h;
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

typedef struct { ins *x; block *b; int *blk; state *in; set *live, *need; uint8_t *seen; int n, first, nb, open; unsigned top, ftop, htop; set out; } prog;	/* live: what the blocks behind still read, need: what this one and those behind it read from before; top/ftop/htop: registers in use (overall, full, half); out: those with the shader's results; open: it writes to an array nobody knows the size of */
static void drop(prog *p) { free(p->x); free(p->b); free(p->blk); free(p->in); free(p->live); free(p->need); free(p->seen); memset(p, 0, sizeof *p); }

/* An array in registers is read and written as r<a0.x + n>, and the code does not say where it ends. But where only a part of an array is in registers, or the index could be too large, the
 * code asks first whether that is below some number, and only then goes there. That number is what this looks for: how many registers instruction i can choose from, 0: not known.
 * It goes back from i over the blocks that every way comes through, then follows the values from there: root: which value a register holds or was made from by nothing but a change of its
 * size; NARROW: some upper bits may be gone. A number below K is the same in every size. */
static unsigned below(const prog *p, int i)
{
	enum { STEPS = 16, NARROW = 1 << 30 }; int way[STEPS], yes[STEPS], len_ = 0, k = p->blk[i];	/* yes: on the way to that block the condition of the branch before it is true: 1 + which one */
	for (way[len_] = k, yes[len_++] = 0; len_ < STEPS;) {
		int from = -1, num = 0; for (int j = 0; j < p->nb; j++) for (int e = 0; e < p->b[j].ns; e++) if (p->b[j].succ[e] == k) num += from != j, from = j; if (num != 1 || from >= k) break;
		const ins *l = &p->x[p->b[from].s + p->b[from].n - 1]; unsigned op = (unsigned)(l->w >> 55 & 15), hi = (unsigned)(l->w >> 49 & 1); int c = 0;
		if (l->flow && hi && op == 13) c = k == from + 1;	/* predt: into the part for those with p0.x */
		else if (l->flow && !hi && op == 1 && !(l->w >> 37 & 7) && l->to != from + 1 && p->blk[l->to] != from + 1) c = (p->blk[l->to] == k) != (int)(l->w >> 52 & 1) ? 1 + (int)(l->w >> 53 & 3) : 0;	/* br p0.c, br !p0.c */
		yes[len_ - 1] = c; way[len_] = k = from; yes[len_++] = 0;
	}
	uint32_t root[UNITS], num = 0, id[STEPS]; unsigned most[STEPS]; int nb = 0; struct { uint32_t id; unsigned k; } pred[4] = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 } }; for (int u = 0; u < UNITS; u++) root[u] = ++num;
	for (int j = len_ - 1; j >= 0; j--) {
		const block *b = &p->b[way[j]]; if (j < len_ - 1 && yes[j] && pred[yes[j] - 1].k) id[nb] = pred[yes[j] - 1].id, most[nb++] = pred[yes[j] - 1].k;
		for (int q = b->s; q < b->s + b->n; q++) {
			if (q == i) { for (int z = nb - 1; z >= 0; z--) if ((root[A0] & ~(uint32_t)NARROW) == id[z]) return most[z]; return 0; }
			const ins *x = &p->x[q]; const uint64_t w = x->w; uint32_t v = 0; if (x->into) { for (int u = 0; u < GPRS; u++) root[u] = ++num; continue; }
			if (x->cat == 1 && !B(57, 58) && !x->rpt && !BIT(49) && !B(53, 54) && !BIT(11) && !BIT(31) && x->ns == 1 && x->nd == 1 && B(50, 52) >= 2 && B(50, 52) <= 5 && B(46, 48) >= 2 && B(46, 48) <= 5) {	/* a move between whole numbers of 16 and 32 bits */
				const ref *f = &x->s[0]; v = root[f->u]; if (f->n == 2 && root[f->u + 1] != v) v = 0; if (v && f->n == 2 && (x->d[0].n == 1)) v |= NARROW; }
			else if (x->cat == 2 && B(53, 58) == 20 && !B(48, 50) && x->nd == 1 && x->d[0].u >= P0 && x->ns == 1 && !x->rpt) {	/* p0.c = r < number, both without a sign */
				const ref *f = &x->s[0]; const unsigned c = x->d[0].u - P0, l = B(16, 31), a = B(0, 15); v = root[f->u]; pred[c].k = 0;
				if (l >> 11 == 4 && !(a >> 11) && !(v & NARROW) && (f->n == 1 || root[f->u + 1] == v) && (l & 0x7ff) && (l & 0x7ff) <= 96) pred[c].id = v, pred[c].k = l & 0x7ff; root[x->d[0].u] = ++num; continue; }
			for (int d = 0; d < x->nd; d++) { const ref *f = &x->d[d]; for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { root[u] = v ? v : ++num; if (u >= P0 && u < P0 + 4) pred[u - P0].k = 0; } if (!v && f->n == 2) root[f->u + 1] = root[f->u]; }
		}
	}
	return 0;
}

/* reads a shader and cuts it into basic blocks. What runs once per draw in front (up to shpe) is left alone. */
static int parse(prog *p, const uint64_t *c, int n)
{
	memset(p, 0, sizeof *p); p->n = n; if (n < 1 || n > 1 << 17) return 0;
	for (int i = 0; i < n; i++) if ((c[i] & 0xe782000000000000ull) == 0x0402000000000000ull) p->first = i + 1;
	int f = p->first; p->x = calloc((size_t)n + 1, sizeof(ins)); p->blk = calloc((size_t)n + 2, sizeof(int)); if (!p->x || !p->blk || f >= n) return 0;
	for (int i = f; i < n; i++) if (!decode(c[i], i, &p->x[i])) { WHY("unknown", i, 0); return 0; }
	unsigned top = 0, ftop = 0, htop = 0; for (int i = f; i < n; i++) { const ins *x = &p->x[i]; for (int j = 0; j < x->nd; j++) if (x->d[j].u < GPRS) { unsigned e = x->d[j].u + x->d[j].n; if (e > top) top = e; if (x->d[j].half) { if (e > htop) htop = e; } else if (e > ftop) ftop = e; } for (int j = 0; j < x->ns; j++) if (x->s[j].u < GPRS) { unsigned e = x->s[j].u + x->s[j].n; if (e > top) top = e; if (x->s[j].half) { if (e > htop) htop = e; } else if (e > ftop) ftop = e; } }
	/* The A660 has a fault: behind the second of a pair of predt and predf it needs 5 empty cycles, behind prede 7 (Mesa: predtf_nop_quirk, prede_nop_quirk). The compiler writes them as one nop
	 * right there. That nop counts as an instruction of its own that ends a block, so that it stays where it is and nothing gets in between; code without it is not touched, and none comes out. */
	for (int i = f, open = 0; i < n; i++) {
		const ins *x = &p->x[i]; unsigned op = (unsigned)(x->w >> 55 & 15); if (!x->flow || !(x->w >> 49 & 1) || op < 13) continue;
		int want = op == 15 ? 7 : open ? 5 : 0; open = op != 15; if (!want) continue;
		ins *y = &p->x[i + 1]; if (i + 1 >= n || !y->nopi || y->rpt + 1 < want) { WHY("no wait behind pred", i, want); return 0; } y->nopi = 0; y->flow = 1;
	}
	p->ftop = (ftop + 7) & ~7u; p->htop = (htop + 3) & ~3u; p->top = p->ftop > p->htop ? p->ftop : p->htop; int *lead = p->blk; lead[f] = 1;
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
	/* Two parts behind each other, predf ... predt ... prede: who was in the first is not in the second. So the first goes on behind both, and only what stood in front of it leads to the second:
	 * that way they do not wait for each other. If p0.x stays as it is, that is */
	for (int i = f, one = -1; i < n; i++) {
		const ins *x = &p->x[i]; if (!x->flow || !(x->w >> 49 & 1) || (x->w >> 55 & 15) < 13) continue; if ((x->w >> 55 & 15) == 15) { one = -1; continue; } if (one < 0) { one = i; continue; }
		int j = i + 1, fine = (p->x[one].w ^ x->w) >> 55 & 3; while (j < n && !(p->x[j].flow && (p->x[j].w >> 49 & 1) && (p->x[j].w >> 55 & 15) >= 13)) j++; if (j == n || (p->x[j].w >> 55 & 15) != 15) continue;
		for (int q = one + 1; q < i; q++) { for (int d = 0; d < p->x[q].nd; d++) if (p->x[q].d[d].u + p->x[q].d[d].n > P0) fine = 0; }
		for (k = p->blk[one] + 1; fine && k < p->blk[i]; k++) for (int e = 0; e < p->b[k].ns; e++) if (p->b[k].succ[e] < p->blk[one] + 1 || p->b[k].succ[e] > p->blk[i]) fine = 0;
		for (k = 0; fine && k < p->nb; k++) for (int e = 0; e < p->b[k].ns; e++) if (p->b[k].succ[e] == p->blk[i] && k < p->blk[one]) fine = 0; else if (p->b[k].succ[e] == p->blk[i] && k > p->blk[i]) fine = 0;
		for (k = p->blk[one] + 1; fine && k < p->blk[i]; k++) for (int e = 0; e < p->b[k].ns; e++) if (p->b[k].succ[e] == p->blk[i]) p->b[k].succ[e] = p->blk[j];
	}
	/* r<a0.x + n>: the registers it can be, or else, if it only reads, all */
	for (int i = f; i < n; i++) if (p->x[i].wild || p->x[i].into) {
		ins *x = &p->x[i]; const int half = (x->wild ? x->wild : x->into) == 2, into = x->into; unsigned first = into ? (unsigned)(x->w >> 32 & 255) : (unsigned)(x->w & 1023), many = first < GPRS / 2 ? below(p, i) : 0, z = half ? 1 : 2;
		if (many && (first + many) * z <= top) { ref a = { (uint16_t)(first * z), (uint8_t)(many * z), 0, 0, (uint8_t)half, NOWHERE, 0 }; if (x->ns == 12) return 0; x->s[x->ns++] = a; if (into) x->d[x->nd++] = a; x->sure = 1; continue; }	/* the others in it keep what they hold: as if it read them all */
		if (into) { p->open = 1; WHY("array", i, first); continue; }
		for (unsigned u = 0; u < top; u += 240) { if (x->ns == 12) return 0; x->s[x->ns++] = (ref){ (uint16_t)u, (uint8_t)(top - u < 240 ? top - u : 240), 0, 0, (uint8_t)half, NOWHERE, 0 }; }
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

/* which registers a later block may still read, by block. gone: instructions that no longer count (NULL: none). 0: no memory */
static int flow(prog *p, const uint8_t *gone)
{
	set *in = p->need = calloc((size_t)p->nb, sizeof *in); p->live = calloc((size_t)p->nb, sizeof *p->live); if (!in || !p->live) return 0;
	for (int again = 1; again;) {
		again = 0;
		for (int k = p->nb - 1; k >= 0; k--) {
			const block *b = &p->b[k]; set *o = &p->live[k]; if (!b->ns) merge(o, &p->out); for (int e = 0; e < b->ns; e++) merge(o, &in[b->succ[e]]); set l = *o;
			for (int i = b->s + b->n - 1; i >= b->s; i--) { if (gone && gone[i]) continue; const ins *x = &p->x[i]; for (int j = 0; j < x->nd; j++) del(&l, x->d[j].u, x->d[j].n); for (int j = 0; j < x->ns; j++) add(&l, x->s[j].u, x->s[j].n); }
			if (merge(&in[k], &l) && k) again = 1;
		}
	}
	return 1;
}
static int reach(prog *p)
{
	if (!flow(p, NULL)) return 0;
	/* The compiler writes nothing that is never read. Where a result seems unused it is one of the shader's own that the table does not name: then every register counts. */
	for (int k = 0, all = has(&p->out, GPRS - 1); k < p->nb && !all; k++) {
		const block *b = &p->b[k]; set l = p->live[k];
		for (int i = b->s + b->n - 1; i >= b->s && !all; i--) {
			const ins *x = &p->x[i]; int used = !x->nd || x->mem == 2 || x->ul; for (int j = 0; j < x->nd; j++) used |= x->d[j].u >= GPRS || any(&l, x->d[j].u, x->d[j].n);
			if (!used) { WHY("unused", i, 0); clear(&p->out); add(&p->out, 0, GPRS); free(p->live); free(p->need); p->live = p->need = NULL; return flow(p, NULL); }
			for (int j = 0; j < x->nd; j++) del(&l, x->d[j].u, x->d[j].n); for (int j = 0; j < x->ns; j++) add(&l, x->s[j].u, x->s[j].n);
		}
	}
	return 1;
}

/* ---- names for values ---- */
/* Every value has a name: registers with the same name hold the same. A copy keeps the name of what it copies, a constant has the same one wherever it is read from. A number that was
 * added on stands beside the name, so that the addresses of a[i].x and a[i].y are known to be so and so far apart. */
typedef struct { uint64_t r; int32_t o; uint8_t z; } nm;	/* the value is that of r plus o; z: how many of r's lower bits are known to be 0 */
static uint64_t mix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9e3779b97f4a7c15ull; return h ^ h >> 29; }
static uint64_t pack(nm a) { return a.o ? mix(a.r, (uint32_t)a.o) : a.r; }
static int equal(nm a, nm b) { return a.r == b.r && a.o == b.o; }
/* the bits that name registers */
static uint64_t names(const ins *x) { uint64_t m = 0; for (int j = 0; j < x->ns + x->nd; j++) { const ref *f = j < x->ns ? &x->s[j] : &x->d[j - x->ns]; if (f->at != NOWHERE && (f->u < GPRS || f->u >= P0)) m |= (x->cat ? 0xffull : 3ull) << f->at; } return m; }
/* what stands at bit l of an instruction where something else than a register may stand */
enum { REG, CONSTANT, NEXT, NUMBER, ARRAY };	/* r1.x, c1.x, c<a0.x + 1>, 1, r<a0.x + 1> */
static int kind(const ins *x, unsigned l)
{
	uint64_t w = x->w; unsigned k;
	if (x->cat == 1) { k = B(53, 54); return k == 2 ? NUMBER : k == 1 ? CONSTANT : !BIT(11) ? REG : BIT(10) ? NEXT : ARRAY; }
	if (x->cat == 3) { k = B(l + 11, l + 12); return !k ? REG : k == 1 ? BIT(l + 10) ? NEXT : ARRAY : BIT(13) ? NUMBER : CONSTANT; }
	k = B(l + 11, l + 13); return !k ? REG : k == 1 ? BIT(l + 10) ? NEXT : ARRAY : (k & 3) == 2 ? CONSTANT : NUMBER;
}
static int places(const ins *x) { return x->cat == 1 ? (x->w >> 57 & 3) == 0 : x->cat == 2 || x->cat == 3 ? 2 : x->cat == 4; }	/* at bit 0, at bit 16 */
static int32_t away(uint64_t w, unsigned l) { return (int32_t)(B(l, l + 9) ^ 512) - 512; }	/* the number behind a0.x */
static int reads_half(const ins *x) { uint64_t w = x->w; return x->cat == 1 ? halftype(B(50, 52)) || B(50, 52) == 7 : x->cat == 3 ? (BIT(13) ? !BIT(42) : !(0xaaba >> B(55, 58) & 1)) : !BIT(52); }
static nm constant(unsigned c, int half) { return (nm){ mix(half ? 0xc1 : 0xc0, c), 0, 0 }; }
static nm upper(nm a) { return (nm){ mix(a.r, 1), a.o, 0 }; }
static const nm ZERO = { 0x2e40, 0, 32 };
/* a move that changes nothing: how many registers it copies, one after the other */
static int copies(const ins *x)
{
	uint64_t w = x->w; if (x->cat != 1 || B(50, 52) != B(46, 48)) return 0; if (B(57, 58) == 2) return x->nd;
	if (B(57, 58) || kind(x, 0) != REG || x->ns != x->nd) return 0; for (int j = 0; j < x->nd; j++) for (int i = j + 1; i < x->ns; i++) if (x->s[i].u < x->d[j].u + x->d[j].n && x->d[j].u < x->s[i].u + x->s[i].n) return 0; return x->nd;
}
static int steps_on_itself(const ins *x) { for (int j = 0; j < x->nd; j++) for (int i = 0; i < x->ns; i++) if (x->s[i].cyc > j && x->s[i].u < x->d[j].u + x->d[j].n && x->d[j].u < x->s[i].u + x->s[i].n) return 1; return 0; }
/* the source at bit l in round j of a repeat, if it is a register, a constant or a number */
static int source(const ins *x, unsigned l, int j, int half, const nm *v, nm *a)
{
	uint64_t w = x->w; int k = kind(x, l), step = x->rpt && BIT(l ? 51 : 43); if (B(l + 14, l + 15)) return 0;
	if (k == REG) { for (int i = 0, z = 0; i < x->ns; i++) if (x->s[i].at == l && z++ == j) { *a = v[x->s[i].u]; return x->s[i].n < 2 || equal(v[x->s[i].u + 1], upper(*a)); } return 0; }
	if (k == CONSTANT) { *a = constant(B(l, l + 10) + (step ? (unsigned)j : 0), half); return 1; } if (k != NUMBER || step || B(l + 11, l + 13) != 4) return 0; *a = (nm){ ZERO.r, (int32_t)(B(l, l + 10) ^ 1024) - 1024, 32 }; return 1;
}
/* gives the results of x their names; v: the names in all registers. Returns one for what x does, with all it reads */
static uint64_t meaning(const ins *x, nm *v, uint64_t more)
{
	uint64_t w = x->w; if (x->cat && x->cat < 5) w &= ~(1ull << 45); uint64_t m = names(x), h = 0; int half = x->cat && x->cat < 5 && reads_half(x), n = x->cat && x->cat < 5 ? places(x) : 0; nm a[2] = { { 0, 0, 0 }, { 0, 0, 0 } };
	for (int j = 0; j < x->ns; j++) {
		const ref *f = &x->s[j]; if (f->u == CONST || (f->u == A0 && n)) continue;
		if (f->at == NOWHERE) { for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) h += mix(mix(98, u), pack(v[u])); continue; }
		uint64_t g = mix(99, (uint64_t)f->at << 8 | f->off); for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) g = mix(g, pack(v[u])); h += g;
	}
	for (int i = 0; i < n; i++) {
		unsigned l = 16 * (unsigned)i; int k = kind(x, l);
		if (k == REG) { for (int j = 0; j < x->ns; j++) if (x->s[j].at == l && !x->s[j].off) a[i] = v[x->s[j].u]; }
		else if (k == NEXT || k == ARRAY) { nm e = v[A0]; e.o = (int16_t)(e.o + away(w, l)); m |= 0x3ffull << l; h += mix(mix(97, l), pack(e)); a[i] = (nm){ mix(half ? 0xc3 : 0xc2, pack(e)), 0, 0 }; }
		else if (k == CONSTANT) { a[i] = constant(B(l, l + 10), half); if (!x->rpt && x->cat < 4) { uint64_t g = mix(mix(99, (uint64_t)l << 8), pack(a[i])); h += half ? g : mix(g, pack(upper(a[i]))); m |= x->cat == 1 ? 0x7ffull | 3ull << 53 : (x->cat == 2 ? 0x3fffull : 0x1fffull) << l; } }
		else if (x->cat == 1) a[i] = (nm){ ZERO.r, (int32_t)(uint32_t)w, 32 };
	}
	h = mix(mix(h, (x->to != -1 ? w >> 32 & ~(m >> 32) : w & ~m)), more);
	/* copies, constants, and sums with a number: their results have names already */
	unsigned st = B(50, 52), dt = B(46, 48), op = B(53, 58); int c = copies(x), k = n ? kind(x, 0) : REG, known = 0; nm r = { 0, 0, 0 };
	if (c) { nm t[8]; int z = 0; for (int j = 0; j < c; j++) for (unsigned u = 0; u < x->d[j].n; u++) t[z++ & 7] = v[x->s[j].u + u]; z = 0; for (int j = 0; j < c; j++) for (unsigned u = 0; u < x->d[j].n; u++) v[x->d[j].u + u] = t[z++ & 7]; return h; }
	if (x->into) k = ARRAY;	/* no copy: it only goes to one of those it names */
	if (x->cat == 1 && !B(57, 58) && st == dt && (k == NUMBER || (!x->rpt && (k == CONSTANT || k == NEXT)))) known = 1, r = a[0];
	else if (x->cat == 1 && !B(57, 58) && !x->into && !x->rpt && k == REG && (st == 3 || st == 5) && (dt == 2 || dt == 4)) known = 1, r = a[0];	/* the lower half of a number */
	else if (x->cat == 2 && (op == 16 || op == 17 || op == 29 || op == 54 || op == 55) && !BIT(42) && x->half_dst >= half && x->nd == x->rpt + 1 && !steps_on_itself(x)) {
		nm t[4]; for (int j = 0; j < x->nd; j++) {
			nm f, g; if (!source(x, 0, j, half, v, &f) || !source(x, 16, j, half, v, &g)) break;
			if (op < 29) { if (f.r == ZERO.r) t[j] = g, t[j].o = g.o + f.o; else if (g.r == ZERO.r) t[j] = f, t[j].o = f.o + g.o; else break; }	/* a sum */
			else if (g.r != ZERO.r || g.o < 0) break;
			else if (op == 29) { if (f.z > 30 || (uint32_t)g.o >> f.z || f.o & g.o) break; t[j] = f; t[j].o = f.o + g.o; }	/* or: a sum where nothing overlaps */
			else if (g.o > 15) break;
			else if (op == 54) t[j] = f.r == ZERO.r ? f : (nm){ mix(mix(96, (uint64_t)g.o), f.r), 0, (uint8_t)(f.z + g.o < 32 ? f.z + g.o : 31) }, t[j].o = (int32_t)((uint32_t)f.o << g.o);
			else { if (f.r == ZERO.r || f.z < g.o || f.o < 0 || f.o & ((1 << g.o) - 1)) break; t[j] = (nm){ mix(mix(95, (uint64_t)g.o), f.r), f.o >> g.o, (uint8_t)(f.z - g.o) }; }	/* nothing falls off */
			known = j + 1;
		}
		if (known == x->nd) { for (int j = 0; j < x->nd; j++) { nm q = t[j]; unsigned at = x->d[j].u; if (x->half_dst) q.o = (int16_t)q.o; v[at] = q; if (!x->half_dst) v[at + 1] = upper(q); } return h; } known = 0;
	}
	uint64_t e = 0;
	for (int j = 0; j < x->nd; j++) for (unsigned u = 0; u < x->d[j].n; u += 2) {
		nm q = known ? r : (nm){ mix(h, ++e), 0, 0 }; unsigned at = x->d[j].u + u; if (x->d[j].half || at >= A0) { q.o = (int16_t)q.o; v[at] = q; if (u + 1 < x->d[j].n) v[at + 1] = (nm){ mix(h, ++e), 0, 0 }; } else { v[at] = q; v[at + 1] = upper(q); }
	}
	return h;
}
static nm unknown(uint64_t why, unsigned u) { return u < GPRS && u & 1 ? upper((nm){ mix(why, u - 1), 0, 0 }) : (nm){ mix(why, u), 0, 0 }; }

/* ---- less work ---- */
/* What the compiler leaves over: it loads a0.x again for every group of constants that it reads with it, 7 cycles each time, also where it holds that number already or one that is only so
 * and so much more; it copies registers and constants that could be read where they are. Everything here happens inside a block. gone: the instructions that are no longer needed */
/* gives a source or a result of x another register */
static void rename_(ins *x, ref *f, unsigned u)
{
	f->u = (uint16_t)u; if (x->cat == 0) { x->w = (x->w & ~(3ull << f->at)) | (uint64_t)(u - P0) << f->at; return; }
	x->w = (x->w & ~(0xffull << f->at)) | (uint64_t)((u >= P0 ? 248 + u - P0 : u / (f->half ? 1 : 2)) - f->off) << f->at;
}
static int clash(const ref *a, const ref *b) { return a->u < b->u + b->n && b->u < a->u + a->n; }
static int touches(const ref *f, int n, const ref *r) { for (int j = 0; j < n; j++) if (clash(&f[j], r)) return 1; return 0; }
static int addresses(prog *g, const uint8_t *one, uint8_t *gone)
{
	int num = 0, less = 0; for (int i = g->first; i < g->n; i++) num += !g->x[i].nopi && g->x[i].nd && g->x[i].d[0].u == A0; if (num < 2 || g->nb > 4096) return 0;
	nm *end = malloc((size_t)g->nb * UNITS * sizeof *end); if (!end) return 0;
	for (int k = 0; k < g->nb; k++) {
		const block *b = &g->b[k]; nm *v = end + (size_t)k * UNITS; int from = -1; if (one[k]) for (int j = 0; j < k; j++) for (int e = 0; e < g->b[j].ns; e++) if (g->b[j].succ[e] == k) from = j;
		if (from >= 0) memcpy(v, end + (size_t)from * UNITS, UNITS * sizeof *v); else for (unsigned u = 0; u < UNITS; u++) v[u] = unknown(mix(5, (uint64_t)k), u);
		int have = 0;
		for (int i = b->s; i < b->s + b->n; i++) {
			ins *x = &g->x[i]; if (x->nopi) continue; nm was = v[A0]; meaning(x, v, (uint64_t)i); if (!x->nd || x->d[0].u != A0) continue;
			int32_t by = v[A0].o - was.o; if (!have || v[A0].r != was.r || x->keep) { have = 1; continue; }
			int fine = 1; for (int pass = 0; pass < 2 && fine; pass++) {	/* the compiler writes 0 to 511 behind a0.x, never less than 0 */
				for (int j = i + 1; fine && j < b->s + b->n; j++) {
					ins *y = &g->x[j]; if (y->nopi) continue; if (y->nd && y->d[0].u == A0) break; if (!touches(y->s, y->ns, &(ref){ A0, 1, 0, 0, 0, 0, 0 })) continue; int n = y->cat && y->cat < 5 ? places(y) : 0, hit = 0;
					for (int l = 0; l < n; l++) { int q = kind(y, 16 * (unsigned)l); if (q != NEXT && q != ARRAY) continue; hit = 1; int32_t a = away(y->w, 16 * (unsigned)l) + by; if (a < 0 || a + y->rpt > 511) fine = 0; else if (pass) y->w = (y->w & ~(0x3ffull << 16 * l)) | (uint64_t)(a & 0x3ff) << 16 * l; }
					if (!hit) fine = 0;
				}
			}
			if (fine) { gone[i] = 1; x->nopi = 1; less++; v[A0] = was; }
		}
	}
	free(end); return less;
}
/* reads x the register f as one plain number, so that another register can stand there? */
static int plain(const ins *x, const ref *f) { return x->cat && x->cat < 5 && !x->rpt && f->at != NOWHERE && !f->off && !(x->cat == 1 && (x->w >> 57 & 3)); }
/* whether a constant (or c<a0.x + n>) can stand at bit l: only next to what the compiler itself puts there */
static int may(const ins *x, unsigned l, int k)
{
	if (x->rpt || (x->cat != 2 && x->cat != 3) || (l != 0 && l != 16) || (x->cat == 3 && x->w >> 13 & 1)) return 0; int o = kind(x, 16 - l);
	if (x->cat == 2) { unsigned op = (unsigned)(x->w >> 53 & 63); return op != 57 && x->ns == 2 && o == REG; } return o == REG || (o == CONSTANT && k == CONSTANT);
}
static int moves(prog *g, uint8_t *gone)
{
	int less = 0;
	for (int k = 0; k < g->nb; k++) {
		const block *b = &g->b[k]; int e = b->s + b->n;
		for (int i = b->s; i < e; i++) {
			ins *x = &g->x[i]; if (x->nopi || x->cat != 1 || x->rpt || x->into || x->nd != 1 || x->d[0].u >= GPRS || x->keep || (x->w >> 50 & 7) != (x->w >> 46 & 7) || (x->w >> 57 & 3)) continue;
			int what = kind(x, 0); if (what != CONSTANT && what != NEXT && !(what == REG && copies(x) == 1 && x->s[0].u < GPRS)) continue; ref d = x->d[0]; const ref a0 = { A0, 1, 0, 0, 0, 0, 0 }, s = what == REG ? x->s[0] : a0;
			/* forward: whoever reads the copy reads the original */
			int ok = 1, over = 0, lost = 0, uses = 0;
			for (int j = i + 1; ok && j < e; j++) {
				const ins *y = &g->x[j]; if (y->nopi) continue;
				for (int q = 0; q < y->ns; q++) { const ref *f = &y->s[q]; if (!clash(f, &d)) continue; uses++; ok &= f->u == d.u && f->n == d.n && f->half == d.half && plain(y, f) && !lost && (what == REG || may(y, f->at, what)); for (int z = 0; what != REG && z < y->ns; z++) ok &= z == q || !clash(&y->s[z], &d); }
				if (touches(y->d, y->nd, &d)) { over = 1; break; } if (what != CONSTANT && touches(y->d, y->nd, &s)) lost = 1;
			}
			if (ok && uses && (over || !any(&g->live[k], d.u, d.n))) {
				for (int j = i + 1; j < e; j++) {
					ins *y = &g->x[j]; if (y->nopi) continue;
					for (int q = 0; q < y->ns; q++) {
						ref *f = &y->s[q]; if (!clash(f, &d)) continue; if (what == REG) { rename_(y, f, s.u); continue; }
						unsigned l = f->at; uint64_t c = x->w & 0x7ff; if (y->cat == 2) y->w = (y->w & ~(0x3fffull << l)) | (what == NEXT ? (c & 0x7ff) | 1ull << 11 : c | 2ull << 11) << l; else y->w = (y->w & ~(0x1fffull << l)) | (what == NEXT ? (c & 0x7ff) | 1ull << 11 : c | 2ull << 11) << l;
						int has_c = 0; for (int z = 0; z < y->ns; z++) has_c |= y->s[z].u == CONST; if (what == NEXT) { *f = (ref){ A0, 1, 0, 0, 1, NOWHERE, 0 }; if (!has_c) y->s[y->ns++] = (ref){ CONST, 1, 0, 0, 0, NOWHERE, 0 }; } else if (!has_c) *f = (ref){ CONST, 1, 0, 0, 0, NOWHERE, 0 }; else { *f = y->s[--y->ns]; q--; }
					}
					if (touches(y->d, y->nd, &d)) break;
				}
				gone[i] = 1; x->nopi = 1; less++; continue;
			}
			if (what != REG) continue;
			/* backward: whoever makes the original makes it in the place of the copy */
			int m = i - 1, after = 0; for (; m >= b->s; m--) if (!g->x[m].nopi && touches(g->x[m].d, g->x[m].nd, &s)) break; if (m < b->s) continue; ins *z = &g->x[m];
			if (z->nd != 1 || z->rpt || !z->cat || z->cat > 4 || (z->cat == 1 && (z->w >> 57 & 3)) || z->d[0].u != s.u || z->d[0].n != s.n || z->d[0].half != s.half || z->d[0].at == NOWHERE || z->keep) continue;
			ok = 1; for (int j = m + 1; ok && j < i; j++) { const ins *y = &g->x[j]; if (y->nopi) continue; if (touches(y->s, y->ns, &d) || touches(y->d, y->nd, &d)) ok = 0; for (int q = 0; q < y->ns; q++) if (clash(&y->s[q], &s) && !(y->s[q].u == s.u && y->s[q].n == s.n && plain(y, &y->s[q]))) ok = 0; }
			for (int j = i + 1; ok && j < e; j++) { const ins *y = &g->x[j]; if (y->nopi) continue; if (touches(y->s, y->ns, &s)) ok = 0; else if (touches(y->d, y->nd, &s)) { after = 1; int cover = 0; for (int q = 0; q < y->nd; q++) cover |= y->d[q].u <= s.u && y->d[q].u + y->d[q].n >= s.u + s.n; ok = cover; break; } }
			if (!ok || (!after && any(&g->live[k], s.u, s.n))) continue;
			rename_(z, &z->d[0], d.u); for (int j = m + 1; j < i; j++) { ins *y = &g->x[j]; if (y->nopi) continue; for (int q = 0; q < y->ns; q++) if (clash(&y->s[q], &s)) rename_(y, &y->s[q], d.u); }
			gone[i] = 1; x->nopi = 1; less++;
		}
	}
	return less;
}
/* what nobody reads */
static int unused(prog *g, uint8_t *gone)
{
	int less = 0;
	for (int k = 0; k < g->nb; k++) {
		const block *b = &g->b[k]; set l = g->live[k];
		for (int i = b->s + b->n - 1; i >= b->s; i--) {
			ins *x = &g->x[i]; if (x->nopi) continue; int used = !x->nd || !x->cat || x->cat > 4 || x->input || x->keep; for (int j = 0; j < x->nd; j++) used |= (x->d[j].u >= SHARED && x->d[j].u < A0) || any(&l, x->d[j].u, x->d[j].n);
			if (!used) { gone[i] = 1; x->nopi = 1; less++; continue; } for (int j = 0; j < x->nd; j++) del(&l, x->d[j].u, x->d[j].n); for (int j = 0; j < x->ns; j++) add(&l, x->s[j].u, x->s[j].n);
		}
	}
	return less;
}

static void start(prog *p)
{
	for (int k = 0; k < p->nb; k++) begin(&p->in[k]); memset(p->seen, 0, (size_t)p->nb); p->seen[0] = 1;
}

/* how far x moves the clock. For its own waits between plain instructions the compiler does count a move into the shared registers, only not between p0 and a branch; so in its code (note)
 * the clock goes on and the predicates are as if written later. The order made here never counts it (len()) */
static int32_t passed(state *s, const ins *x, int note)
{
	if (!note || !to_shared(x)) return len(x) + x->nop; for (int u = P0; u < P0 + 4; u++) if (s->t[u] != FAR) s->t[u] += x->rpt + 1; return x->rpt + 1 + x->nop;
}
/* follows the state through all blocks until nothing changes; then, with every block's start known, whether the code keeps every rule. Notes the sync bits the model has no reason for. */
static int explain(prog *p, int note, int32_t *cycles)
{
	start(p);
	for (int pass = 0, again = 1; again; pass++) {
		if (pass == 20) return 0; again = 0;
		for (int k = 0; k < p->nb; k++) {
			if (!p->seen[k]) continue; state S = p->in[k]; int32_t t = 0; const block *b = &p->b[k];
			for (int i = b->s; i < b->s + b->n; i++) { const ins *x = &p->x[i]; apply(&S, x->ss | x->sy << 1); issue(&S, x, t); t += passed(&S, x, note); }
			for (int e = 0; e < b->ns; e++) again |= carry(&p->in[b->succ[e]], &S, t, &p->seen[b->succ[e]]) && b->succ[e] <= k;
		}
	}
	int32_t c = 0;
	for (int k = 0; k < p->nb; k++) {
		if (!p->seen[k]) continue; state S = p->in[k]; int32_t t = 0; const block *b = &p->b[k]; int let = 0;	/* let: a0.x was given up with (ul) */
		for (int i = b->s; i < b->s + b->n; i++) {
			ins *x = &p->x[i]; int f = x->ss | x->sy << 1; for (int j = 0; let && j < x->ns; j++) if (x->s[j].u == A0) { WHY("a0.x after (ul)", i, 0); return 0; } if (x->ul) let = 1; if (x->nd && x->d[0].u == A0) let = 0;
			if (x->wild && !x->sure && note) { state V = S; apply(&V, f); for (int j = 1; j < x->ns; j++) for (unsigned u = x->s[j].u; u < (unsigned)x->s[j].u + x->s[j].n; u++) { int d = V.kind[u] != x->s[j].half ? 6 : 3; if (V.t[u] + d + 1 > t || has(&V.ss, u) || has(&V.sy, u)) { if (!spare(x, u)) return 0; } } }
			if (x->nopi && f && note) {	/* a nop that waits for the next instruction, which cannot: fine; for anything else it stays */
				int j = i + 1; while (j < b->s + b->n && p->x[j].nopi) j++; int q = j < b->s + b->n ? sync(&S, &p->x[j]) : 0;
				if (f & ~q) { x->nopi = 0; x->keep = (uint8_t)f; }
			} else if (!x->nopi) { int q = sync(&S, x); if (note && (q & ~f) == 1 && inline_(&S, x)) q &= ~1; if (q & ~f) { WHY("sync", i, q & ~f); return 0; } if (note) x->keep = (uint8_t)(f & ~q); }
			apply(&S, f); if (!x->nopi && ready(&S, x, t) > t) { WHY("early", i, ready(&S, x, t) - t); return 0; }
			issue(&S, x, t); t += passed(&S, x, note); c += x->rpt + 1 + x->nop;
		}
	}
	if (cycles) *cycles = c; return 1;
}

/* ---- a new order inside a block ---- */
enum { WINDOW = 96, EDGES = 24, SFU_TIME = 10, TEX_TIME = 24, CUT = 96, NEVER = 1 << 28, CLOSE = 12 };

typedef struct { int32_t to, next; int16_t d; } edge;	/* to must come after; d: how far apart it would like to be */
typedef struct { edge *e; int ne, cap; int32_t *head, *left, *prio; int32_t *lastw, *lastr, *list, *when; uint8_t *need; int care; } dag;	/* lastr: chains of readers since the last write, by unit; list: what may come next, when, need: from which cycle on and with which sync bits; care: look after texture reads, see waits() */

static int link_(dag *g, int a, int b, int d)
{
	if (g->ne == g->cap) { int c = g->cap ? g->cap * 2 : 4096; edge *e = realloc(g->e, (size_t)c * sizeof *e); if (!e) return 0; g->e = e; g->cap = c; }
	if (g->head[a] >= 0 && g->e[g->head[a]].to == b) { if (d > g->e[g->head[a]].d) g->e[g->head[a]].d = (int16_t)d; return 1; }
	g->e[g->ne] = (edge){ b, g->head[a], (int16_t)d }; g->head[a] = g->ne++; g->left[b]++; return 1;
}
/* Texture reads (and other memory) that are sent off one after the other overlap, and other waves run until the results are there. A wait between them cuts them in two groups: an (sy) waits
 * for all results, an (ss) until all reads so far have picked up their coordinates, and during that no other wave seems to run either. On the phone such a wait cost more than all the
 * empty cycles that were filled: Solar Bay's SharpenFilter, nine reads, took 12 % fewer cycles and 12 % more time with one (ss) between them, and a model with these rules says 10 % more.
 * So an order never has more such waits than the one before it, and the reads stay in the compiler's order, since neighbours in the picture come from the cache. This counts the waits. */
static inline int some(const set *s) { uint64_t o = 0; for (int i = 0; i < UNITS / 64; i++) o |= s->w[i]; return !!o; }
static inline int reads(const ins *x) { return x->tex || (x->ldst && !x->local && x->mem == 1); }
/* What an order costs. t: cycles as the waits for results count them; c: cycles, every instruction once; s: a guess of how long the block stands still for special functions and textures on
 * top of that, at, sfu, tex: the time with it, and when the last of each was issued; v: waits that cut groups of reads */
typedef struct { int32_t t, c, s, at, sfu, tex, v; } tally;
static const tally START = { 0, 0, 0, 0, FAR, FAR, 0 };
static inline int alone(const ins *x, int f) { return (f & 1) && (x->cat == 5 || x->cat == 6); }
/* x is issued next, in cycle now with the sync bits f */
static inline void step(tally *k, state *S, const ins *x, int f, int32_t now)
{
	int32_t w = now - k->t, st = 0; k->c += (w ? w : alone(x, f)) + x->rpt + 1; k->at += w;
	if (f) {
		if (S->on & 2 && (f & 2 || some(&S->war))) k->v++;
		if (f & 1 && k->sfu + SFU_TIME > k->at) st = k->sfu + SFU_TIME - k->at; if (f & 2 && k->tex + TEX_TIME > k->at && k->tex + TEX_TIME - k->at > st) st = k->tex + TEX_TIME - k->at;
		k->s += st; k->at += st; apply(S, f);
	}
	k->at += x->rpt + 1; if (x->sfu || x->local) k->sfu = k->at; else if (x->tex || x->ldst) k->tex = k->at;
	issue(S, x, now); k->t = now + len(x);
}
/* behind the last one: S as the next block finds it */
static void leave(tally *k, state *S) { k->v += S->on >> 1 & 1; cool(S, k->t); }
static tally judge(const prog *p, const int *id, int n, int jp, state *S)
{
	tally k = START; for (int i = 0; i < n; i++) { const ins *x = &p->x[id[i]]; int f = sync(S, x) | x->keep; int32_t now = later(S, x, k.t); if (!i && jp && x->cat == 0 && x->flow && now == k.t) k.c++; step(&k, S, x, f, now); }
	if (!n) k.c++, k.t++; leave(&k, S); return k;
}
/* no order of these instructions, in whatever registers, takes fewer cycles: each one waits for what it reads */
static int32_t least(const prog *p, const int *id, int n, state S)
{
	int32_t work = 0, none = 0, end = 0; for (int i = 0; i < n; i++) {
		ins x = p->x[id[i]]; const int nd = x.nd - x.lost, l = len(&x); work += x.rpt + 1; none += x.rpt + 1 - l; if (x.cat >= 4) x.nd = 0; int32_t w = later(&S, &x, 0); if (w + l > end) end = w + l;
		for (int j = 0; j < nd; j++) for (unsigned u = x.d[j].u; u < (unsigned)x.d[j].u + x.d[j].n; u++) if (x.sfu || x.local || x.tex || x.ldst || (u >= SHARED && u < A0)) S.t[u] = FAR; else S.t[u] = w + x.d[j].cyc, S.kind[u] = x.d[j].half;
	}
	return none + end > work ? none + end : work;
}
/* what it costs to put an instruction with the sync bits f next. more: how many reads are still to come in this block */
static inline int32_t cut(const state *S, int f, int more) { return !some(&S->sy) ? 0 : f & 2 ? (more ? CUT : 0) : some(&S->war) ? CUT : 0; }
/* how long until the result of a can be used by b */
static int wish(const ins *a, const ins *b, int cyc) { return a->sfu || a->local ? SFU_TIME : a->tex || a->ldst ? TEX_TIME : (b->cat == 0 || b->cat >= 4 ? 7 : 4) + cyc; }

/* Orders the instructions id[0..n) of one block (nops left out; the last one stays last if it is a jump). Greedy: of all that may come next take the one that waits least, of those the
 * one the longest chain of others hangs on. S: the state at the block's start, changed on the way. k: what that order costs. 0: it did not work, or loses as much as lose to waits:
 * three times the empty cycles and once the stalls, or cuts more groups of reads than cuts */
static int arrange(const prog *p, int *id, int n, state *S, dag *g, int *out, tally *k, int32_t lose, int32_t cuts)
{
	const ins *x = p->x; g->ne = 0; for (int i = 0; i < n; i++) { g->head[i] = -1; g->left[i] = 0; } memset(g->lastw, -1, UNITS * 2 * sizeof *g->lastw);	/* lastr follows */
	int fence = -1, store = -1, in = -1, lastfixed = x[id[n - 1]].flow, read = -1, more = 0;
	/* the readers of a unit since its last write, as lists */
	typedef struct { int32_t who, next; } rl; size_t units = 1; for (int j = 0; j < n; j++) for (int i = 0; i < x[id[j]].ns; i++) units += x[id[j]].s[i].n; rl *r = malloc(units * sizeof *r); int nr = 0; if (!r) return 0; int ok = 1;
	for (int j = 0; j < n && ok; j++) {
		const ins *b = &x[id[j]]; int full = b->fence || b->keep || (j == n - 1 && lastfixed);
		if (full) { for (int i = fence < 0 ? 0 : fence; i < j; i++) ok &= link_(g, i, j, 0); fence = j; } else if (fence >= 0) ok &= link_(g, fence, j, 0);
		if (b->ul) for (int e = g->lastr[A0]; e >= 0; e = r[e].next) ok &= link_(g, r[e].who, j, 0);	/* (ul): the last one to use a0.x */
		for (int i = 0; i < b->ns; i++) for (unsigned u = b->s[i].u; u < (unsigned)b->s[i].u + b->s[i].n; u++) {
			int w = g->lastw[u]; if (w >= 0) ok &= link_(g, w, j, wish(&x[id[w]], b, 0));
			if (u != CONST) { r[nr] = (rl){ j, g->lastr[u] }; g->lastr[u] = nr++; }
		}
		for (int i = 0; i < b->nd; i++) for (unsigned u = b->d[i].u; u < (unsigned)b->d[i].u + b->d[i].n; u++) {
			for (int e = g->lastr[u]; e >= 0; e = r[e].next) if (r[e].who != j) ok &= link_(g, r[e].who, j, 0);
			if (g->lastw[u] >= 0 && g->lastw[u] != j) ok &= link_(g, g->lastw[u], j, 0);
			g->lastr[u] = -1; g->lastw[u] = j;
		}
		if (b->input) { if (in >= 0) ok &= link_(g, in, j, 0); in = j; }
		if (g->care && b->tex) { if (read >= 0) ok &= link_(g, read, j, 0); read = j; } more += reads(b);	/* neighbours in the picture stay together */
		if (b->mem == 2) { for (int i = store < 0 ? 0 : store; i < j; i++) if (x[id[i]].mem) ok &= link_(g, i, j, 0); store = j; } else if (b->mem && store >= 0) ok &= link_(g, store, j, 0);
	}
	free(r); if (!ok) return 0;
	for (int i = n - 1; i >= 0; i--) { int32_t m = x[id[i]].rpt + 1; for (int e = g->head[i]; e >= 0; e = g->e[e].next) { int32_t v = g->e[e].d + g->prio[g->e[e].to]; if (v > m) m = v; } g->prio[i] = m; }
	/* how much it may lose against an order without any wait */
	int32_t t = 0, c = 0, sfu = FAR, tex = FAR, work = 0; int nl = 0, lim = n < WINDOW ? n : WINDOW; for (int i = 0; i < n; i++) if (!g->left[i]) g->list[nl++] = i, g->when[i] = NEVER;	/* lim: only the first WINDOW that are left are looked at */
	*k = START;
	for (int m = 0; m < n; m++) {
		int best = -1, bl = 0; int64_t bv = 0; int bf = 0; int32_t bt = 0;
		for (int l = 0; l < nl; l++) {
			const int i = g->list[l]; if (i >= lim) continue; const ins *q = &x[id[i]]; if (g->when[i] == NEVER) g->need[i] = (uint8_t)sync(S, q), g->when[i] = later(S, q, t);	/* all it waits for is on its way, so this stays */
			int f = g->need[i] | q->keep; int32_t w = g->when[i] > t ? g->when[i] : t, stall = 0;
			if (f) {
				if (f & 1 && sfu + SFU_TIME > c) stall = sfu + SFU_TIME - c; if (f & 2 && tex + TEX_TIME > c && tex + TEX_TIME - c > stall) stall = tex + TEX_TIME - c;
				if (g->care) stall += cut(S, f, more); if (w == t && alone(q, f)) stall += 2;
			}
			int64_t v = -(int64_t)(3 * (w - t) + stall) * 100000 + g->prio[i] * 4;
			if (best < 0 || v > bv || (v == bv && i < best)) best = i, bv = v, bf = f, bt = w, bl = l;
		}
		if (best < 0) return 0;
		const ins *q = &x[id[best]]; c += bt - t + q->rpt + 1; if (bt == t && alone(q, bf)) c++; work += q->rpt + 1; step(k, S, q, bf, bt); t = k->t; if (q->sfu || q->local) sfu = c; else if (q->tex || q->ldst) tex = c;
		if (3 * (k->c - work) + k->s >= lose || k->v > cuts) return 0;
		g->list[bl] = g->list[--nl]; if (bf) for (int l = 0; l < nl; l++) g->need[g->list[l]] &= (uint8_t)~bf; if (lim < n) lim++;
		more -= reads(q); out[m] = id[best]; for (int e = g->head[best]; e >= 0; e = g->e[e].next) if (!--g->left[g->e[e].to]) g->list[nl++] = g->e[e].to, g->when[g->e[e].to] = NEVER;
	}
	leave(k, S); return 1;
}

/* ---- other registers for what lives only inside a block ---- */
typedef struct { int32_t def, end; int32_t up, ring; uint16_t u, was; } val;	/* one unit of a result: written at def, read for the last time at end (twice the position in the block; odd: behind the reads of
				 * the instruction there); up: the results it can only move with; ring: all of those, in a circle */
typedef struct { val *v; int32_t *q; int nv; } vals;
enum { FAROFF = 48, PARTS = 16 };

static int32_t top_(vals *k, int32_t v) { while (k->v[v].up != v) v = k->v[v].up = k->v[k->v[v].up].up; return v; }
static void tie(vals *k, int32_t a, int32_t b) { if (a == b) return; a = top_(k, a); b = top_(k, b); if (a == b) return; if (a > b) { int32_t t = a; a = b; b = t; } k->v[b].up = a; int32_t t = k->v[a].ring; k->v[a].ring = k->v[b].ring; k->v[b].ring = t; }

/* Sets of registers as a group of values sees them, W words long. fit loses the places where the part that lies by units behind the group's start would meet a unit that is not in idle */
static inline void narrow(set *fit, const set *idle, unsigned by, int W)
{
	const int c = (int)(by / 64), b = (int)(by % 64); for (int i = 0; i < W; i++) fit->w[i] &= (i + c < W ? idle->w[i + c] >> b : 0) | (b && i + c + 1 < W ? idle->w[i + c + 1] << (64 - b) : 0);
}
/* those that are as far from lo as step allows */
static inline void align(set *fit, int lo, int step, int W) { const uint64_t w = step == 1 ? ~0ull : lo & 1 ? 0xaaaaaaaaaaaaaaaaull : 0x5555555555555555ull; for (int i = 0; i < W; i++) fit->w[i] = w; }
/* the first one from at on, or GPRS */
static inline int onward(const set *fit, int at, int W)
{
	int c = at / 64; if (c >= W) return GPRS; uint64_t w = fit->w[c] >> at % 64 << at % 64; while (!w && ++c < W) w = fit->w[c]; return w ? c * 64 + __builtin_ctzll(w) : GPRS;
}
/* how bad it is to have so little between the last use of a register's old content and the next result in it */
static inline int32_t pinch(int32_t d) { static const int16_t cost[FAROFF] = { 1967, 1284, 943, 738, 601, 504, 431, 374, 328, 291, 260, 234, 211, 192, 175, 159, 146, 134, 123, 114, 105, 97, 89, 82, 76, 70, 65, 60, 55, 51, 47, 43, 39, 36, 32, 29, 26, 24, 21, 18, 16, 14, 12, 10, 8, 6, 4, 2 }; d = (d + 1) / 2; return d >= FAROFF ? 0 : cost[d]; }	/* 4096 / (d + 2) - 4096 / (FAROFF + 2) */

/* Goes through the block in the given order and gives results that only this block uses other registers, where that puts more distance between the old content and the new one: then the
 * instructions are freer to move. Only free registers below limit are taken, so it always fits. x: the instructions, changed. out: what is still needed behind the block. 1: something changed */
static int spread(ins *x, const int *id, int n, const set *out, unsigned limit, unsigned ftop, unsigned htop)
{
	const int G = (int)limit; int refs = 0, units = G, done = 0;	/* G: registers in use, in units */
	for (int i = 0; i < n; i++) { const ins *a = &x[id[i]]; refs += a->ns + a->nd; for (int j = 0; j < a->nd; j++) units += a->d[j].n; }
	vals k; k.nv = G; k.v = malloc(((size_t)units + 1) * sizeof *k.v); k.q = malloc(((size_t)refs + 1) * sizeof *k.q); typedef struct { int32_t def, end; } stay; int32_t cur[GPRS], until[GPRS], next[GPRS]; stay *occ[GPRS], *store = NULL; int no[GPRS], at[GPRS], len_[GPRS], gone[GPRS]; int32_t also[GPRS], *due = malloc(((size_t)n * 2 + 2) * sizeof *due); uint8_t *fix = calloc((size_t)units + 1, 1), *full = calloc((size_t)units + 1, 1), *low = calloc((size_t)units + 1, 1);	/* fix: by top; full: per-val bit0=half bit1=full; low: how far below it the instruction's register is */
	store = malloc(((size_t)units * 2 + (size_t)G) * sizeof *store); if (!k.v || !k.q || !fix || !full || !low || !store || !due) goto end;
	for (int u = 0; u < G; u++) { k.v[u] = (val){ -1, -1, u, u, (uint16_t)u, (uint16_t)u }; cur[u] = u; fix[u] = 1; }
	int r = 0;
	for (int i = 0; i < n; i++) {
		const ins *a = &x[id[i]]; int slow = a->rpt || a->cat > 4, rs = r;
		for (int j = 0; j < a->ns; j++, r++) {
			const ref *f = &a->s[j]; if (f->u >= GPRS || !f->n) { k.q[r] = -1; continue; } int32_t v = k.q[r] = cur[f->u];
			for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { k.v[cur[u]].end = 2 * i; tie(&k, v, cur[u]); if (f->at == NOWHERE) fix[cur[u]] = 1; full[cur[u]] |= f->half ? 1 : 2; unsigned b = (unsigned)f->off * (f->half ? 1 : 2) + (u - f->u); if (b > low[cur[u]]) low[cur[u]] = (uint8_t)b; }
			for (int m = 0; m < j; m++) if (a->s[m].at == f->at && k.q[rs + m] >= 0) { tie(&k, v, k.q[rs + m]); break; }
		}
		int rd_ = r;
		for (int j = 0; j < a->nd; j++, r++) {
			const ref *f = &a->d[j]; if (f->u >= GPRS) { k.q[r] = -1; continue; } int32_t v = k.q[r] = k.nv;
			for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { int32_t c = k.nv++; k.v[c] = (val){ 2 * i + !slow, 2 * i + 1, c, c, (uint16_t)u, (uint16_t)u }; cur[u] = c; tie(&k, v, c); if (f->at == NOWHERE) fix[c] = 1; full[c] |= f->half ? 1 : 2; low[c] = (uint8_t)(f->off * (f->half ? 1 : 2) + (u - f->u)); }
			for (int m = 0; m < j; m++) if (a->d[m].at == f->at && k.q[rd_ + m] >= 0) { tie(&k, v, k.q[rd_ + m]); break; }
		}
	}
	for (unsigned u = 0; u < limit; u++) if (has(out, u)) { fix[cur[u]] = 1; k.v[cur[u]].end = NEVER; }
	for (int32_t v = 0; v < k.nv; v++) { int32_t t = k.v[v].up = top_(&k, v); if (fix[v]) fix[t] = 1; }
	/* what stands in each register, one after the other */
	for (int u = 0; u < G; u++) no[u] = 0; for (int32_t v = 0; v < k.nv; v++) if (k.v[v].end >= 0) no[k.v[v].u]++;
	{
		/* lists that can grow: every unit gets room for twice its own plus some; when one is full, nothing more moves there */
		stay *q = store; int spare_ = (units * 2 + G - k.nv) / (int)(limit ? limit : 1); if (spare_ < 0) spare_ = 0; stay *e = store + (size_t)units * 2 + (size_t)G;
		for (int u = 0; u < G; u++) { occ[u] = q; int room = no[u] + spare_; if (q + room > e) room = (int)(e - q); at[u] = room; q += room; no[u] = len_[u] = 0; }
	}
	for (int32_t v = 0; v < k.nv; v++) if (k.v[v].end >= 0) { const int u = k.v[v].u; occ[u][len_[u]++] = (stay){ k.v[v].def, k.v[v].end }; no[u]++; }
	/* The groups come in the order in which they are made. gone: how many of a register's values were made before this one; until: when the last of those is done with, next: when the first of the others
	 * is made; idle: the registers where it is; due: by time, those that become idle then, also: the next one of them */
	for (int u = 0; u < G; u++) { gone[u] = 0; until[u] = -FAROFF * 4; next[u] = len_[u] ? occ[u][0].def : NEVER * 2; } memset(due, -1, ((size_t)n * 2 + 2) * sizeof *due);
	set idle; clear(&idle); add(&idle, 0, limit); int32_t clock = 0, made = 0;
	for (int32_t g = G; g < k.nv; g++) {
		if (k.v[g].up != g || fix[g]) continue;
		const int32_t born = k.v[g].def; for (; clock < born; clock++) for (int32_t u = due[clock]; u >= 0; u = also[u]) add(&idle, (unsigned)u, 1);
		for (; k.v[made].def < born; made++) {
			const val *a = &k.v[made]; const int u = a->u; if (a->end < 0) continue; until[u] = a->end; gone[u]++; next[u] = gone[u] < len_[u] ? occ[u][gone[u]].def : NEVER * 2;
			if (a->end < born) add(&idle, (unsigned)u, 1); else { del(&idle, (unsigned)u, 1); if (a->end < 2 * n) also[u] = due[a->end], due[a->end] = u; }
		}
		int lo = G, hi = 0, gk = 0, one = 1; int32_t v = g; do { int u = k.v[v].u; if (u - low[v] < lo) lo = u - low[v]; if (u > hi) hi = u; gk |= full[v]; one &= k.v[v].def == born; v = k.v[v].ring; } while (v != g);
		/* it does not stand in its own way */
		do { const val *a = &k.v[v]; const int u = a->u; stay *o = occ[u]; int q = gone[u]; while (o[q].def != a->def || o[q].end != a->end) q++; len_[u]--; memmove(o + q, o + q + 1, (size_t)(len_[u] - q) * sizeof *o); next[u] = gone[u] < len_[u] ? o[gone[u]].def : NEVER * 2; v = a->ring; } while (v != g);
		int best = 0, step = gk & 2 ? 2 : 1; int32_t bv = -1; const int max = gk == 1 ? (int)htop : gk == 2 ? (int)ftop : (int)limit;
		/* where lo may go: all it takes there is idle. Only for those whose parts are all made at the same time */
		const int W = (G + 63) / 64; set fit; align(&fit, lo, step, W); if (one) do { narrow(&fit, &idle, (unsigned)(k.v[v].u - lo), W); v = k.v[v].ring; } while (v != g);
		/* its parts, how far behind lo each lies and until when it is needed; most: the first place that is too far up for one of them */
		int np = 0, off[PARTS], most = max - (hi - lo); int32_t end[PARTS]; if (one) do { const val *a = &k.v[v]; if (np == PARTS) { np = 0; break; } off[np] = a->u - lo; end[np] = a->end; const int up = (full[v] & 2 && ftop < limit ? (int)ftop : (int)limit), uh = full[v] & 1 && (int)htop < up ? (int)htop : up; if (uh - off[np] < most) most = uh - off[np]; np++; v = a->ring; } while (v != g);
		v = g;
		for (int z = lo, here = 1; here || (!np && hi + z - lo < max); z = onward(&fit, here ? 0 : z + 1, W), here = 0) {	/* where it is now first */
			const int s = z - lo; if (!here && !s) continue; int32_t sum = 0; int ok = 1; v = g;
			do {
				const val *a = &k.v[v]; const int u = a->u + s; if ((full[v] & 2 && u >= (int)ftop) || (full[v] & 1 && u >= (int)htop)) { ok = 0; break; }
				int32_t was = until[u], then = next[u]; if (!one) { int q = gone[u]; const stay *o = occ[u]; while (then < a->def) { was = o[q++].end; then = q < len_[u] ? o[q].def : NEVER * 2; } }
				if (was >= a->def || then <= a->end) { ok = 0; break; } sum += pinch(a->def - was) + pinch(then - a->end);
				if ((s && no[u] >= at[u]) || (!here && sum >= bv)) { ok = 0; break; }
				v = a->ring;
			} while (v != g);
			if (here && !ok) sum = 1 << 24, ok = 1;	/* writes over its own sources, with repeat: any other place is better */
			if (ok) bv = sum, best = s; if (!bv) break;	/* nothing is better */
		}
		/* the same as the loop above for nearly all of them, who were made at one time: from there on until and next say it all */
		for (int c = 0; np && bv && c < W; c++) for (uint64_t w = fit.w[c]; w; w &= w - 1) {
			const int z = c * 64 + __builtin_ctzll(w); if (z >= most) { c = W; break; } if (z == lo) continue; int32_t sum = 0; int j = 0;
			for (; j < np; j++) { const int u = z + off[j]; const int32_t then = next[u]; if (then <= end[j] || no[u] >= at[u]) break; sum += pinch(born - until[u]) + pinch(then - end[j]); if (sum >= bv) break; }
			if (j == np) { bv = sum; best = z - lo; if (!sum) { c = W; break; } }
		}
		done |= best; v = g;
		do {
			val *a = &k.v[v]; no[a->u]--; a->u = (uint16_t)(a->u + best); const int u = a->u; no[u]++; stay *o = occ[u]; int q = gone[u]; while (q < len_[u] && o[q].def <= a->def) q++;
			memmove(o + q + 1, o + q, (size_t)(len_[u]++ - q) * sizeof *o); o[q] = (stay){ a->def, a->end }; next[u] = o[gone[u]].def; v = a->ring;
		} while (v != g);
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
	free(k.v); free(k.q); free(fix); free(full); free(low); free(store); free(due); return !!done;
}

/* ---- order and registers in one go ---- */
/* arrange() has to keep the registers as they are, spread() the order. Here both are chosen together: the instructions only wait for the values they read, and a value that lives inside the
 * block gets its register when it is made, out of those that are free by then. Values that have to lie next to each other (a texture's coordinates) get theirs together, when the first of
 * them is made. What comes into the block or is read behind it stays where it is. When the registers run out this gives up, and the block stays as arrange() made it.
 * order: the new order as places in id; y: the instructions by place with their new registers.
 * 0: no way found */
typedef struct { int32_t def, uses, was, prev, slot; } life;	/* of a value: who makes it, how often it is still to be read, the one before it in the same register, the one before it in the same place, that place */
typedef struct { vals k; life *l; uint8_t *fix, *full, *low, *set, *done; int32_t *shift, *left, *after; int32_t *us, *at; int32_t *head, *next, *who; int32_t seen[GPRS], due[GPRS]; uint8_t taken[GPRS]; set idle, open; int limit, ftop, htop, free_, n; void *mem; uint64_t *reach; int32_t *known, *stack; int32_t epoch; } loom;	/* us: the values that a source
			 * is made of, from at[number of the source] on; left: what is still to happen in a place; after: the next value in a place that stays; head, next, who: who reads a value; seen: when a
			 * register was last used; due: the instruction that will write a value that stays there (-1: none): until then the register can be lent */
/* gives back what the sources of an instruction were the last to read; back: takes that back again. Returns how many registers got free */
static inline void hold(loom *m, unsigned u, int on) { m->taken[u] = (uint8_t)on; if (on) m->idle.w[u / 64] &= ~(1ull << u % 64); else m->idle.w[u / 64] |= 1ull << u % 64; }	/* idle: those not taken */
static inline void await(loom *m, unsigned u, int32_t due) { m->due[u] = due; if (due >= 0) m->open.w[u / 64] &= ~(1ull << u % 64); else m->open.w[u / 64] |= 1ull << u % 64; }	/* open: those that nobody is to write any more */
static int release(loom *m, const ins *a, int z, int back)
{
	int c = 0; for (int j = 0; j < a->ns; j++, z++) if (m->at[z] >= 0) for (unsigned u = 0; u < a->s[j].n; u++) {
		int32_t v = m->us[m->at[z] + (int)u], s = m->l[v].slot, r = m->k.v[s].was + m->shift[m->k.v[s].up], *q = m->fix[v] ? &m->l[v].uses : &m->left[s]; if (back) { if (!(*q)++) hold(m, (unsigned)r, 1), c++; } else if (!--*q) hold(m, (unsigned)r, 0), c++;
	}
	return c;
}
/* whether b has to come after a */
static int behind(loom *m, const dag *g, int a, int b)
{
	const size_t w = (size_t)(m->n + 63) / 64; uint64_t *r = m->reach + (size_t)a * w; if (m->known[a] != m->epoch) {
		m->known[a] = m->epoch; memset(r, 0, w * 8); int sp = 0; m->stack[sp++] = a; r[a / 64] |= 1ull << a % 64; while (sp) { int k = m->stack[--sp]; for (int e = g->head[k]; e >= 0; e = g->e[e].next) { int to = g->e[e].to; if (!m->done[to] && !(r[to / 64] >> to % 64 & 1)) r[to / 64] |= 1ull << to % 64, m->stack[sp++] = to; } }
	}
	return (int)(r[b / 64] >> b % 64 & 1);
}
/* whether value c can use a register until instruction f writes it: everybody who has to do with c comes before f then (add: sees to that). i: the instruction that is placed now */
static int lend(loom *m, dag *g, const ins *y, int32_t c, int f, int i, int add)
{
	if (f == i) return 0; int w = m->l[c].def; if (w != i && !m->done[w]) { if (w == f || behind(m, g, f, w)) return 0; if (add) { if (!link_(g, w, f, 0)) return 0; m->epoch++; } }
	for (int q = m->head[c]; q >= 0; q = m->next[q]) { w = m->who[q]; if (m->done[w] || w == i) { if (w == i) return 0; continue; } if (w == f) { if (y[f].rpt || y[f].cat > 4) return 0; continue; } if (behind(m, g, f, w)) return 0; if (add) { if (!link_(g, w, f, 0)) return 0; m->epoch++; } }
	return 1;
}
/* a place for the group t at time now: how far from where it was; NEVER: none. borrow: also registers that are to be written later on */
static int32_t place(loom *m, dag *g, const ins *y, const state *S, int32_t t, int32_t now, int i, int borrow)
{
	const vals *k = &m->k; int lo = m->limit, hi = 0, gk = 0; int32_t v = t; do { int u = k->v[v].was; if (u - m->low[v] < lo) lo = u - m->low[v]; if (u > hi) hi = u; gk |= m->full[v]; v = k->v[v].ring; } while (v != t);
	int step = gk & 2 ? 2 : 1, max = gk == 1 ? m->htop : gk == 2 ? m->ftop : m->limit;
	int32_t best = NEVER, bs = 1 << 30;
	const int W = (m->limit + 63) / 64; set fit, all, waits; for (int j = 0; j < W; j++) all.w[j] = borrow ? m->idle.w[j] : m->idle.w[j] & m->open.w[j], waits.w[j] = S->sswar.w[j] | S->war.w[j] | S->ss.w[j] | S->sy.w[j] | S->stwar.w[j]; align(&fit, lo, step, W); do narrow(&fit, &all, (unsigned)(k->v[v].was - lo), W); while ((v = k->v[v].ring) != t);
	for (int z = onward(&fit, 0, W); hi + z - lo < max; z = onward(&fit, z + 1, W)) {
		const int s = z - lo; int32_t c = 0; int ok = 1; v = t;
		do { int u = k->v[v].was + s; if ((m->full[v] & 2 && u >= m->ftop) || (m->full[v] & 1 && u >= m->htop)) { ok = 0; break; } int32_t d = 12 - (now - m->seen[u]); if (has(&waits, (unsigned)u)) d = 24; if (m->due[u] >= 0) d += 12; if (d > c) c = d; v = k->v[v].ring; } while (v != t);
		if (!ok) continue; c = 4 * c + (lo + s > 0 && !m->taken[lo + s - 1]) + (hi + s + 1 < m->limit && !m->taken[hi + s + 1]); if (c >= bs) continue;
		if (borrow) { v = t; do { int u = k->v[v].was + s; if (m->due[u] >= 0 && !lend(m, g, y, v, m->due[u], i, 0)) { ok = 0; break; } v = k->v[v].ring; } while (v != t); if (!ok) continue; }
		bs = c, best = s;
	}
	return best;
}
static int weave(const ins *x, const int *id, int n, state *S, const set *out, unsigned limit, unsigned ftop, unsigned htop, dag *g, int *order, ins *y, tally *score, int32_t lose, int32_t cuts, int win)
{
	const int G = (int)limit; size_t refs = 1, su = 1, units = (size_t)G + 1; const int last = x[id[n - 1]].flow; int r = 0;
	for (int i = 0; i < n; i++) { const ins *a = &x[id[i]]; if (a->wild && !a->sure) return 0; refs += a->ns; for (int j = 0; j < a->ns; j++) su += a->s[j].n; for (int j = 0; j < a->nd; j++) units += a->d[j].n; }
	loom m; memset(&m, 0, sizeof m); m.limit = G; m.ftop = (int)ftop; m.htop = (int)htop; int32_t cur[GPRS]; uint8_t *done = calloc((size_t)n * 3, 1), *known = done + n, *need = known + n; int32_t *first = malloc(((size_t)n * 3 + 1) * sizeof *first), *dv = first + n, *when = dv + n + 1;
	char *p = m.mem = calloc(units * (sizeof(val) + sizeof(life) + 4 * sizeof(int32_t) + 4) + refs * sizeof(int32_t) + su * 3 * sizeof(int32_t), 1); m.n = n; m.done = done; m.epoch = 1;
	const int borrow = n <= 1024; m.reach = malloc(borrow ? (size_t)n * ((size_t)(n + 63) / 64) * 8 : 8); m.known = calloc((size_t)n * 2, sizeof(int32_t)); m.stack = m.known + n; if (!done || !first || !p || !m.reach || !m.known) goto end;
	m.k.v = (val *)(void *)p; p += units * sizeof(val); m.l = (life *)(void *)p; p += units * sizeof(life); m.shift = (int32_t *)(void *)p; m.left = m.shift + units; m.head = m.left + units; m.after = m.head + units; m.at = m.after + units; m.us = m.at + refs; m.next = m.us + su; m.who = m.next + su; m.fix = (uint8_t *)(m.who + su); m.full = m.fix + units; m.low = m.full + units; m.set = m.low + units;
	vals *k = &m.k; val *v = k->v; life *l = m.l; k->nv = G; int nu = 0;
	for (int u = 0; u < G; u++) { v[u] = (val){ -1, 0, u, u, (uint16_t)u, (uint16_t)u }; l[u] = (life){ -1, 0, -1, -1, u }; cur[u] = u; m.fix[u] = 1; m.head[u] = -1; m.seen[u] = FAR; await(&m, (unsigned)u, -1); m.after[u] = -1; }
	/* the values, as in spread() */
	for (int i = 0, z = 0; i < n; i++) {
		const ins *a = &x[id[i]]; first[i] = z; dv[i] = k->nv; y[i] = *a;
		for (int j = 0; j < a->ns; j++, z++) {
			const ref *f = &a->s[j]; if (f->u >= GPRS || !f->n) { m.at[z] = -1; continue; } if (f->u + f->n > G) goto end; m.at[z] = nu; int32_t f0 = cur[f->u];
			for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { int32_t c = cur[u]; m.us[nu] = c; m.next[nu] = m.head[c]; m.who[nu] = i; m.head[c] = nu++; l[c].uses++; tie(k, f0, c); if (f->at == NOWHERE) m.fix[c] = 1; m.full[c] |= f->half ? 1 : 2; unsigned b = (unsigned)f->off * (f->half ? 1 : 2) + (u - f->u); if (b > m.low[c]) m.low[c] = (uint8_t)b; }
			for (int q = 0; q < j; q++) if (a->s[q].at == f->at && m.at[first[i] + q] >= 0) { tie(k, f0, m.us[m.at[first[i] + q]]); break; }
		}
		for (int j = 0, d0 = k->nv; j < a->nd; j++) {
			const ref *f = &a->d[j]; if (f->u >= GPRS) continue; if (f->u + f->n > G) goto end; int32_t f0 = k->nv;
			for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { int32_t c = k->nv++; v[c] = (val){ i, 0, c, c, (uint16_t)u, (uint16_t)u }; l[c] = (life){ i, 0, cur[u], -1, c }; m.head[c] = -1; cur[u] = c; tie(k, f0, c); if (f->at == NOWHERE) m.fix[c] = 1; m.full[c] |= f->half ? 1 : 2; m.low[c] = (uint8_t)(f->off * (f->half ? 1 : 2) + (u - f->u)); }
			if (j && a->d[0].at == f->at) tie(k, f0, d0);
		}
	}
	for (int u = 0; u < G; u++) if (has(out, (unsigned)u)) m.fix[cur[u]] = 1, l[cur[u]].uses++;	/* read behind the block: never done with */
	for (int32_t c = 0; c < k->nv; c++) { int32_t t = top_(k, c); if (m.fix[c]) m.fix[t] = 1; } for (int32_t c = 0; c < k->nv; c++) v[c].up = top_(k, c), m.fix[c] = m.fix[v[c].up];
	/* values of one group in the same register share a place, one after the other; so do all that stay where they are */
	for (int32_t c = 0; c < k->nv; c++) { if (c >= G) { int32_t w = l[c].was; while (w >= 0 && !(m.fix[c] ? m.fix[w] : v[w].up == v[c].up)) w = l[w].was; l[c].prev = w; if (w >= 0) l[c].slot = l[w].slot; m.after[c] = -1; if (w >= 0) m.after[w] = c; } m.left[l[c].slot] += l[c].uses + (c >= G); }
	for (int u = 0; u < G; u++) { hold(&m, (unsigned)u, l[u].uses > 0); m.free_ += !m.taken[u]; if (m.after[u] >= 0) await(&m, (unsigned)u, l[m.after[u]].def); }
	/* who waits for whom */
	g->ne = 0; for (int i = 0; i < n; i++) { g->head[i] = -1; g->left[i] = 0; } for (int u = GPRS; u < UNITS; u++) g->lastw[u] = g->lastr[u] = -1;
	int fence = -1, store = -1, in = -1, ok = 1, read = -1, more = 0; int32_t *rn = NULL, *rw = NULL; int nr = 0; rn = malloc((su + refs) * 2 * sizeof *rn); if (!rn) goto end; rw = rn + su + refs;
	for (int j = 0; j < n && ok; j++) {
		const ins *b = &x[id[j]]; const int whole = b->fence || b->keep || (j == n - 1 && last);
		if (whole) { for (int i = fence < 0 ? 0 : fence; i < j; i++) ok &= link_(g, i, j, 0); fence = j; } else if (fence >= 0) ok &= link_(g, fence, j, 0);
		if (b->ul) for (int q = g->lastr[A0]; q >= 0; q = rn[q]) ok &= link_(g, rw[q], j, 0);
		for (int i = 0, z = first[j]; i < b->ns; i++, z++) {
			const ref *f = &b->s[i]; if (m.at[z] >= 0) { for (int u = 0; u < f->n; u++) { int32_t c = m.us[m.at[z] + u]; if (l[c].def >= 0) ok &= link_(g, l[c].def, j, wish(&x[id[l[c].def]], b, 0)); } continue; }
			if (f->u != CONST) for (unsigned u = f->u; u < (unsigned)f->u + f->n; u++) { if (g->lastw[u] >= 0) ok &= link_(g, g->lastw[u], j, wish(&x[id[g->lastw[u]]], b, 0)); rn[nr] = g->lastr[u]; rw[nr] = j; g->lastr[u] = nr++; }
		}
		int32_t c = dv[j];
		for (int i = 0; i < b->nd; i++) for (unsigned u = b->d[i].u; u < (unsigned)b->d[i].u + b->d[i].n; u++) {
			if (u < GPRS) { int32_t w = l[c++].prev; if (w < 0) continue; for (int q = m.head[w]; q >= 0; q = m.next[q]) if (m.who[q] != j) ok &= link_(g, m.who[q], j, 0); if (l[w].def >= 0 && l[w].def != j) ok &= link_(g, l[w].def, j, 0); continue; }
			for (int q = g->lastr[u]; q >= 0; q = rn[q]) if (rw[q] != j) ok &= link_(g, rw[q], j, 0); if (g->lastw[u] >= 0 && g->lastw[u] != j) ok &= link_(g, g->lastw[u], j, 0); g->lastr[u] = -1; g->lastw[u] = j;
		}
		if (b->input) { if (in >= 0) ok &= link_(g, in, j, 0); in = j; }
		if (g->care && b->tex) { if (read >= 0) ok &= link_(g, read, j, 0); read = j; } more += reads(b);
		if (b->mem == 2) { for (int i = store < 0 ? 0 : store; i < j; i++) if (x[id[i]].mem) ok &= link_(g, i, j, 0); store = j; } else if (b->mem && store >= 0) ok &= link_(g, store, j, 0);
	}
	free(rn); if (!ok) goto end;
	for (int i = n - 1; i >= 0; i--) { int32_t w = x[id[i]].rpt + 1; for (int q = g->head[i]; q >= 0; q = g->e[q].next) { int32_t e = g->e[q].d + g->prio[g->e[q].to]; if (e > w) w = e; } g->prio[i] = w; }
	/* one after the other */
	int32_t t = 0, c = 0, sfu = FAR, tex = FAR, work = 0; int nl = 0, lim = n < win ? n : win; for (int i = 0; i < n; i++) if (!g->left[i]) g->list[nl++] = i, known[i] = 2;	/* known: 2: only on the list */
	*score = START;
	for (int q = 0; q < n; q++) {
		int best = -1, may = 0, who[WINDOW]; int64_t worth[WINDOW];
		for (int z = 0; z < nl; z++) {
			const int i = g->list[z]; if (i >= lim || g->left[i]) continue; ins *a = &y[i];	/* lend() may have found it another one to wait for */
			if (known[i] == 2) {	/* all it waits for is on its way, so this stays */
				known[i] = 1; for (int j = 0, z = first[i]; j < a->ns; j++, z++) if (m.at[z] >= 0) { int32_t s = m.shift[v[m.us[m.at[z]]].up]; if (s) rename_(a, &a->s[j], (unsigned)(a->s[j].u + s)); }
				const uint8_t nd = a->nd, lost = a->lost; a->nd = a->lost = 0; need[i] = (uint8_t)sync(S, a); when[i] = later(S, a, t); a->nd = nd; a->lost = lost;
			}
			int f = need[i] | a->keep; int32_t w = when[i] > t ? when[i] : t, stall = 0;
			if (f) {
				if (f & 1 && sfu + SFU_TIME > c) stall = sfu + SFU_TIME - c; if (f & 2 && tex + TEX_TIME > c && tex + TEX_TIME - c > stall) stall = tex + TEX_TIME - c;
				if (g->care) stall += cut(S, f, more); if (w == t && alone(a, f)) stall += 2;
			}
			int64_t e = -(int64_t)(3 * (w - t) + stall) * 100000 + g->prio[i] * 4;
			who[may] = i; worth[may++] = e;
		}
		int32_t spot = NEVER, whose = -1;	/* the place of its first result */
		/* the best one whose results find a place */
		while (may && best < 0) {
			int o = 0; for (int j = 1; j < may; j++) if (worth[j] > worth[o] || (worth[j] == worth[o] && who[j] < who[o])) o = j;
			const int i = who[o]; const ins *a = &y[i]; const int slow = a->rpt || a->cat > 4; int fits = 1; whose = -1; if (!slow) release(&m, a, first[i], 0);
			int32_t d = dv[i], one = -1; for (int j = 0; fits && j < a->nd; j++) if (x[id[i]].d[j].u < GPRS) { int32_t w = v[d].up; if (!m.fix[w] && !m.set[w] && w != one) { one = w; int32_t s = place(&m, g, y, S, w, t, i, 0); if (s == NEVER && borrow) s = place(&m, g, y, S, w, t, i, 1); if (s == NEVER) fits = 0; if (whose < 0) whose = w, spot = s; } d += x[id[i]].d[j].n; }
			if (!slow) release(&m, a, first[i], 1); if (fits) best = i; else may--, who[o] = who[may], worth[o] = worth[may];
		}
		if (best < 0) { r = -1; goto end; }
		ins *a = &y[best]; const int slow = a->rpt || a->cat > 4; if (!slow) m.free_ += release(&m, a, first[best], 0);
		for (int j = 0, d = dv[best]; j < a->nd; j++) if (x[id[best]].d[j].u < GPRS) {
			int32_t w = v[d].up; const int num = x[id[best]].d[j].n; if (!m.fix[w] && !m.set[w]) {
				int32_t s = w == whose ? spot : place(&m, g, y, S, w, t, best, 0), e = w; if (s == NEVER && borrow) s = place(&m, g, y, S, w, t, best, 1); if (s == NEVER) goto end; m.set[w] = 1; m.shift[w] = s;
				do { int u = v[e].was + s; if (m.due[u] >= 0 && !lend(&m, g, y, e, m.due[u], best, 1)) goto end; if (!m.taken[u]) hold(&m, (unsigned)u, 1), m.free_--; e = v[e].ring; } while (e != w);
			}
			if (m.shift[w]) rename_(a, &a->d[j], (unsigned)(a->d[j].u + m.shift[w])); d += num;
		}
		if (slow) m.free_ += release(&m, a, first[best], 0);
		int f = sync(S, a) | a->keep; int32_t w = later(S, a, t); c += w - t + a->rpt + 1; if (w == t && alone(a, f)) c++; work += a->rpt + 1; step(score, S, a, f, w); t = score->t; if (a->sfu || a->local) sfu = c; else if (a->tex || a->ldst) tex = c;
		if (3 * (score->c - work) + score->s >= lose || score->v > cuts) goto end;
		for (int z = 0; z < nl; z++) if (g->list[z] == best) { g->list[z] = g->list[--nl]; break; } if (f) for (int z = 0; z < nl; z++) need[g->list[z]] &= (uint8_t)~f; if (lim < n) lim++;
		for (int j = 0, d = dv[best]; j < a->nd; j++) if (x[id[best]].d[j].u < GPRS) for (unsigned u = 0; u < a->d[j].n; u++, d++) {
			const unsigned to = a->d[j].u + u; m.seen[to] = t; if (m.fix[d]) { await(&m, to, m.after[d] >= 0 ? l[m.after[d]].def : -1); if (l[d].uses && !m.taken[to]) hold(&m, to, 1), m.free_--; } else if (!--m.left[l[d].slot]) hold(&m, to, 0), m.free_++;
		}
		 for (int j = 0; j < a->ns; j++) if (a->s[j].u < GPRS) for (unsigned u = a->s[j].u; u < (unsigned)a->s[j].u + a->s[j].n; u++) m.seen[u] = t;
		more -= reads(a); done[best] = 1; order[q] = best; for (int e = g->head[best]; e >= 0; e = g->e[e].next) if (!--g->left[g->e[e].to] && !known[g->e[e].to]) g->list[nl++] = g->e[e].to, known[g->e[e].to] = 2;
	}
	leave(score, S); r = score->v <= cuts;
end:
	free(done); free(first); free(m.mem); free(m.reach); free(m.known); return r;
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
	*no = m; cool(S, t); return c;
}

/* ---- work for the waits in front of a branch ---- */
/* Where the cycles before a branch are empty, plain instructions from behind it can run there: they cost nothing then, whichever way the branch goes, and are gone from the block they come
 * from. Only blocks that this branch alone leads to give any, and the results go to registers that nobody else needs. L, cnt: the instructions of every block; more: what a block hands on
 * beside p->live. Returns how many moved to block a. */
/* The same goes for a block that several ways lead to, if all of them come through this one: its work runs either way, now earlier. On those ways nobody may touch what it reads and writes. */
enum { DEEP = 64, NOWHERE16 = 0xffff };
struct been { state in, out; tally k; uint8_t ok, nroot, root[DEEP]; };	/* see ask(); root: which of the first DEEP instructions could run before the block, as far as the block itself goes; nroot: how many, 255: not known */
typedef struct { int id, k, now; } early;	/* an instruction that now runs before the ways that lead to its block k; now: where, once the new code is there */
typedef struct { int **L, *cnt, *cap; uint8_t *from1, *new; set *more; int32_t *last, *lastw; int *tmp; int *dom; uint8_t *ways, *fine; set *rd, *wr; early *e; int ne, ecap; struct been *been; } lists;	/* dom: the last block that every way to k comes through (-1: none, or not looked at); ways + k * nb: the blocks
			 * that can be reached from there without k; fine: 1: all that lead to k are among those, 2: none leads back to dom; rd, wr: what a block reads and writes */
static void touched(const prog *g, lists *l, int k)
{
	set r, w; clear(&r); clear(&w); if (!g->b[k].ns) r = g->out; for (int i = 0; i < l->cnt[k]; i++) { const ins *x = &g->x[l->L[k][i]]; for (int j = 0; j < x->ns; j++) add(&r, x->s[j].u, x->s[j].n); for (int j = 0; j < x->nd; j++) add(&w, x->d[j].u, x->d[j].n); }
	l->rd[k] = r; l->wr[k] = w;
}
enum { WAYS = 512 };
/* fills dom, ways and fine */
static int paths(const prog *g, lists *l)
{
	const int n = g->nb; int *po = malloc((size_t)n * 4 * sizeof(int)), *at = po + n, *st = at + n, *it = st + n; if (!po) return 0; int c = 0, sp = 0;
	for (int k = 0; k < n; k++) l->dom[k] = -1, at[k] = -1, it[k] = 0; st[sp++] = 0; at[0] = -2;
	while (sp) { int k = st[sp - 1]; if (it[k] < g->b[k].ns) { int s = g->b[k].succ[it[k]++]; if (at[s] == -1) at[s] = -2, st[sp++] = s; } else { at[k] = c; po[c++] = k; sp--; } }	/* in the order in which they are done with */
	l->dom[0] = 0;
	for (int again = 1; again;) {
		again = 0; for (int q = c - 1; q >= 0; q--) { int k = po[q]; for (int e = 0; e < g->b[k].ns; e++) { int s = g->b[k].succ[e], a = k, b = l->dom[s]; if (!s) continue; if (b < 0) b = a; else while (a != b) { while (at[a] < at[b]) a = l->dom[a]; while (at[b] < at[a]) b = l->dom[b]; } if (l->dom[s] != b) l->dom[s] = b, again = 1; } }
	}
	l->dom[0] = -1;
	for (int k = 1; k < n; k++) {
		int d = l->dom[k]; uint8_t *w = l->ways + (size_t)k * (size_t)n; l->fine[k] = 0; if (d < 0) continue; int back = 0; sp = 0; it[0] = 0;
		for (int e = 0; e < g->b[d].ns; e++) { int s = g->b[d].succ[e]; if (s == d) back = 1; else if (s != k && !w[s]) w[s] = 1, st[sp++] = s; }
		while (sp) { int a = st[--sp]; for (int e = 0; e < g->b[a].ns; e++) { int s = g->b[a].succ[e]; if (s == d) back = 1; else if (s != k && !w[s]) w[s] = 1, st[sp++] = s; } }
		int all = 1; for (int a = 0; a < n; a++) for (int e = 0; e < g->b[a].ns; e++) if (g->b[a].succ[e] == k && a != d && !w[a] && g->seen[a]) all = 0; l->fine[k] = (uint8_t)(all | !back << 1);
	}
	free(po); return 1;
}


/* the instructions of a block L that read nothing made in it, and may be moved at all */
static void roots(const ins *x, const int *L, int n, struct been *B)
{
	set dirty; clear(&dirty); B->nroot = 0;
	for (int m = 0; m < n && m < DEEP; m++) {
		const ins *z = &x[L[m]]; if (z->flow || z->fence || z->keep) break;
		int can = z->cat >= 1 && z->cat <= 3 && !z->input && !z->ul && !z->wild && !z->into && z->nd; for (int j = 0; can && j < z->ns; j++) if (z->s[j].u != CONST && ((z->s[j].u < P0 && z->s[j].u + z->s[j].n > A0) || any(&dirty, z->s[j].u, z->s[j].n))) can = 0;
		for (int j = 0; can && j < z->nd; j++) if (z->d[j].u < P0 && z->d[j].u + z->d[j].n > SHARED) can = 0; if (can) B->root[B->nroot++] = (uint8_t)m; for (int j = 0; j < z->nd; j++) add(&dirty, z->d[j].u, z->d[j].n);
	}
}
/* one instruction of block b for the wait of w cycles at t in block a, in front of its i-th. far: b is not simply the next block */
static int take(const prog *g, int a, int b, lists *l, const state *S, int i, int32_t t, int32_t w)
{
	ins *x = g->x; const int far = !l->from1[b], once = l->fine && l->fine[b] >> 1; const uint8_t *ways = l->ways ? l->ways + (size_t)b * (size_t)g->nb : NULL; set rd, wr, before; clear(&rd); clear(&wr); clear(&before); int got = !l->ways;	/* whether rd and wr hold what the blocks on the way read and write */
	int *L = l->L[b], n = l->cnt[b]; struct been *B = &l->been[b]; if (B->nroot == 255) roots(x, L, n, B);
	for (int c0 = 0, seen = 0; c0 < B->nroot; c0++) {
		const int m = B->root[c0]; ins *z = &x[L[m]]; int can = (!far || l->ne < l->ecap) && z->rpt < w, full = 0, half = 0, pred = 0; unsigned lo = UNITS, hi = 0;
		for (int j = 0; can && j < z->ns; j++) if (z->s[j].u != CONST) for (unsigned u = z->s[j].u; u < (unsigned)z->s[j].u + z->s[j].n; u++) if (l->lastw[u] >= i) can = 0;
		if (can) { const uint8_t nd = z->nd, lost = z->lost; z->nd = z->lost = 0; can = !sync(S, z) && later(S, z, t) + len(z) <= t + w; z->nd = nd; z->lost = lost; }	/* what it reads is there in time; most fail here */
		if (can && !got) { got = 1; for (int k = 0; k < g->nb; k++) if (ways[k]) { merge(&rd, &l->rd[k]); merge(&wr, &l->wr[k]); } }
		for (int j = 0; can && far && j < z->ns; j++) if (z->s[j].u != CONST && any(&wr, z->s[j].u, z->s[j].n)) can = 0;
		for (int j = 0; can && j < z->nd; j++) { unsigned u = z->d[j].u; if (u >= SHARED && u < P0) can = 0; pred |= u >= P0; if (u < GPRS) { full |= !z->d[j].half; half |= z->d[j].half; } if (u < lo) lo = u; if (u + z->d[j].n > hi) hi = u + z->d[j].n; }
		if (can) {
			for (; seen < m; seen++) { const ins *y = &x[L[seen]]; for (int j = 0; j < y->ns; j++) add(&before, y->s[j].u, y->s[j].n); }	/* what the ones before it read */
			for (int j = 0; j < z->nd; j++) { unsigned u = z->d[j].u; pred |= u >= P0; if (u < GPRS) { full |= !z->d[j].half; half |= z->d[j].half; } if (u < lo) lo = u; if (u + z->d[j].n > hi) hi = u + z->d[j].n; }
			/* who reads the result, until when, and what else is written meanwhile */
			set D, busy, lastd; clear(&D); clear(&busy); clear(&lastd); for (int j = 0; j < z->nd; j++) add(&D, z->d[j].u, z->d[j].n); set left = D; int free_ = 1, j; for (j = 0; j < m; j++) for (int q = 0; q < x[L[j]].nd; q++) add(&busy, x[L[j]].d[q].u, x[L[j]].d[q].n);
			for (int q = 0; q < z->nd; q++) if (z->d[q].at == NOWHERE) free_ = 0;
			for (j = m + 1; j < n; j++) {
				const ins *y = &x[L[j]]; for (int q = 0; q < y->ns; q++) { const ref *r = &y->s[q]; if (!any(&left, r->u, r->n)) continue; if (r->u < GPRS) { full |= !r->half; half |= r->half; } for (unsigned u = r->u; u < (unsigned)r->u + r->n; u++) if (!has(&left, u)) free_ = 0; if (r->at == NOWHERE) free_ = 0; for (int c = 0; c < y->ns; c++) if (y->s[c].at == r->at && !any(&left, y->s[c].u, y->s[c].n)) free_ = 0; }
				for (int q = 0; q < y->nd; q++) del(&left, y->d[q].u, y->d[q].n);
				uint64_t o = 0; for (int q = 0; q < UNITS / 64; q++) o |= left.w[q]; if (!o) { if (y->rpt || y->cat > 4) for (int q = 0; q < y->nd; q++) add(&lastd, y->d[q].u, y->d[q].n); break; }	/* read for the last time at j or before; what j writes comes after its reads, except with repeat */
				for (int q = 0; q < y->nd; q++) add(&busy, y->d[q].u, y->d[q].n);
			}
			for (unsigned u = lo; u < hi; u++) if (has(&left, u) && (has(&g->live[b], u) || has(&l->more[b], u))) free_ = 0;	/* read behind b as well: it has to stay where it is */
			int lim = pred ? (int)P0 + 4 : full && half ? (int)(g->ftop < g->htop ? g->ftop : g->htop) : full ? (int)g->ftop : (int)g->htop;
			int32_t bl = i; int best = 0, found = 0, step = full ? 2 : 1, from = free_ ? (pred ? (int)P0 : (int)(lo % (unsigned)step)) : (int)lo, to = free_ ? lim : (int)hi;
			for (int r = from; r + (int)(hi - lo) <= to; r += step) {
				int32_t la = -1; int ok = 1; for (unsigned u = lo; ok && u < hi; u++) { if (!has(&D, u)) continue; unsigned v = u + (unsigned)r - lo; int own = r == (int)lo && once && !has(&rd, v) && !has(&wr, v) && !has(&before, v);	/* own: z itself is the last one to read the old value there */
					if ((has(&g->live[a], v) && !own) || has(&l->more[a], v) || has(&busy, v) || (r != (int)lo && has(&lastd, v)) || (far && has(&wr, v)) || l->last[v] >= i) ok = 0; else if (l->last[v] > la) la = l->last[v]; }
				if (ok && la < bl) bl = la, best = r, found = 1;
			}
			if (found) {
				ins y = *z; int d = best - (int)lo; for (int q = 0; d && q < y.nd; q++) rename_(&y, &y.d[q], (unsigned)(y.d[q].u + d));
				if (!sync(S, &y)) {
					if (d) { left = D; for (j = m + 1; j < n; j++) { ins *q = &x[L[j]]; for (int c = 0; c < q->ns; c++) if (any(&left, q->s[c].u, q->s[c].n)) rename_(q, &q->s[c], (unsigned)(q->s[c].u + d)); for (int c = 0; c < q->nd; c++) del(&left, q->d[c].u, q->d[c].n); } }
					int id = L[m]; *z = y; for (int q = 0; q < y.nd; q++) add(&l->more[a], y.d[q].u, y.d[q].n); memmove(L + m, L + m + 1, (size_t)(n - m - 1) * sizeof *L); l->cnt[b]--; l->new[b] = 1; B->ok = 0; B->nroot = 255;
					if (l->ways) touched(g, l, b); if (far) { for (int k = 0; k < g->nb; k++) if (ways[k]) for (int q = 0; q < y.nd; q++) add(&l->more[k], y.d[q].u, y.d[q].n); l->e[l->ne++] = (early){ id, b, 0 }; } return id;
				}
			}
		}
	}
	return -1;
}
static int pick(const prog *g, int a, lists *l, const state *S, int i, int32_t t, int32_t w)
{
	const block *A = &g->b[a]; int y;
	if (l->ways) for (int b = 0; b < g->nb; b++) if (l->dom[b] == a && !l->from1[b] && l->fine[b] == 3 && l->cnt[b] && (y = take(g, a, b, l, S, i, t, w)) >= 0) return y;
	for (int e = 0; e < A->ns; e++) { int b = A->succ[e]; if (b != a && l->from1[b] && (y = take(g, a, b, l, S, i, t, w)) >= 0) return y; }
	return -1;
}
static int lift(const prog *g, int a, lists *l)
{
	const ins *x = g->x; const block *A = &g->b[a]; int n = l->cnt[a], m = 0, moved = 0; if (n < 1 || !g->seen[a]) return 0; const ins *f = &x[l->L[a][n - 1]]; unsigned op = (unsigned)(f->w >> 55 & 15), hi = (unsigned)(f->w >> 49 & 1);
	if (!f->flow || (!hi && op != 1) || (hi && op != 13 && op != 14)) return 0; int some = 0; for (int e = 0; e < A->ns; e++) some |= l->from1[A->succ[e]]; if (l->ways) for (int b = 0; b < g->nb; b++) some |= l->dom[b] == a && l->fine[b] == 3; if (!some) return 0;
	for (int u = 0; u < UNITS; u++) l->last[u] = l->lastw[u] = -1;
	for (int i = 0; i < n; i++) { const ins *q = &x[l->L[a][i]]; for (int j = 0; j < q->ns; j++) for (unsigned u = q->s[j].u; u < (unsigned)q->s[j].u + q->s[j].n; u++) l->last[u] = i; for (int j = 0; j < q->nd; j++) for (unsigned u = q->d[j].u; u < (unsigned)q->d[j].u + q->d[j].n; u++) l->last[u] = l->lastw[u] = i; }
	state S = g->in[a]; int32_t t = 0;
	for (int i = 0; i < n; i++) {
		const ins *q = &x[l->L[a][i]]; int fl = sync(&S, q) | q->keep, y; int32_t w = later(&S, q, t) - t;
		while (w > 0 && n + moved < l->cap[a] && (y = pick(g, a, l, &S, i, t, w)) >= 0) { int32_t at = later(&S, &x[y], t); issue(&S, &x[y], at); t = at + len(&x[y]); w = later(&S, q, t) - t; l->tmp[m++] = y; moved++; }
		apply(&S, fl); issue(&S, q, t + w); t += w + len(q); l->tmp[m++] = l->L[a][i];
	}
	if (moved) { memcpy(l->L[a], l->tmp, (size_t)m * sizeof(int)); l->cnt[a] = m; l->new[a] = 1; l->been[a].ok = 0; l->been[a].nroot = 255; if (l->ways) touched(g, l, a); } return moved;
}

/* ---- the check ---- */
/* Both versions run on names instead of numbers: every register holds a name for the value in it, every instruction makes new names from those it reads. They do the same when all that can be
 * seen from outside is the same: stores, discards and barriers in their order, the varyings in theirs, texture reads and loads, the conditions of the branches, and what a block hands on in the
 * registers that somebody behind it reads. A block that only one other leads to goes on with that one's registers, so that instructions may have moved from it to there. */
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
static int run(const prog *p, int k, nm *v, const prog *old, const int32_t *from, seen_ *o)
{
	uint64_t stores = 0; *o = (seen_){ 1, 2, 3 };
	for (int i = p->b[k].s; i < p->b[k].s + p->b[k].n; i++) {
		const ins *q = &p->x[i]; int keep = q->keep; if (from) { if (from[i] >= 0) keep = old->x[from[i]].keep; else if (!q->nopi) return 0; if (keep & ~(q->ss | q->sy << 1)) return 0; } if (from ? from[i] < 0 : q->nopi) continue;
		if (from && (q->rpt || (q->cat > 4 && q->mem != 1)) && !apart(q, &old->x[from[i]])) return 0;
		uint64_t h = meaning(q, v, q->mem && !q->fixed ? (uint64_t)k << 20 | stores : 0);
		if ((q->mem == 1 && !q->fixed) || q->tex) o->sum += h; if (q->mem == 2 || q->fence) stores++; if (q->input) o->in = mix(o->in, h); if (q->mem == 2 || q->flow || q->fence || keep) o->seq = mix(o->seq, h + (uint64_t)keep);
	}
	return 1;
}
/* What runs early leaves the two versions apart until its old place is reached: on the way to block k the new one has already done the work of these instructions, in this order. Given the
 * names of the old version there, makes those of the new one. */
typedef struct { const prog *a, *b; const int32_t *from; const uint8_t *one; const lists *l; const uint16_t *map; const int *redo; int nredo; } pair;	/* map, redo: see fewer(); NULL: every value is in the register it was in */
static void ahead(const pair *c, int k, nm *v)
{
	const lists *l = c->l; const int nb = c->a->nb; for (int j = 0, last = -1; j < l->ne; j++) if (l->e[j].id != last && (l->e[j].k == k || l->ways[(size_t)l->e[j].k * (size_t)nb + (size_t)k])) { last = l->e[j].id; meaning(&c->b->x[l->e[j].now], v, 0); }
}
/* the names in the old registers at the start of block k, as the new ones have them */
static void moved(const pair *c, int k, const nm *old, nm *v)
{
	memcpy(v, old, sizeof *v * UNITS); if (!c->map || !k) return; const uint16_t *m = c->map + (size_t)k * GPRS; for (unsigned u = 0; u < GPRS; u++) v[u] = m[u] == NOWHERE16 ? unknown(9, u) : old[m[u]];
}
/* What the new version makes afresh instead of holding it: wherever that is so, the old one's register holds what that instruction makes of those that both still have. This is taken for granted at
 * the start of a block (v: the old names there), and seen to at the end of each that leads to it (0: it is not so) */
static void granted(const pair *c, int k, nm *v)
{
	for (int j = 0; j < c->nredo; j++) if (c->redo[2 * j] == k) {
		const ins *x = &c->a->x[c->redo[2 * j + 1]]; meaning(x, v, 0); for (int z = 0; z < x->nd; z++) for (unsigned u = x->d[z].u; u < (unsigned)x->d[z].u + x->d[z].n; u++) if (!has(&c->a->need[k], u)) v[u] = unknown(7, u);
	}
}
static int kept(const pair *c, int k, const nm *v)
{
	int ok = 1; nm *w = NULL; for (int j = 0; ok && j < c->nredo; j++) {
		if (c->redo[2 * j] != k) continue; if (!w && !(w = malloc(sizeof *w * UNITS))) return 0; memcpy(w, v, sizeof *w * UNITS); const ins *x = &c->a->x[c->redo[2 * j + 1]]; meaning(x, w, 0);
		for (int z = 0; ok && z < x->nd; z++) for (unsigned u = x->d[z].u; ok && u < (unsigned)x->d[z].u + x->d[z].n; u++) if (has(&c->a->need[k], u)) ok = equal(v[u], w[u]);
	}
	free(w); return ok;
}
static int follow(const pair *c, int k, int depth, const nm *va, const nm *vb)
{
	if (depth > 300) return 0;	/* branches in branches without end: not worth the stack */
	const prog *a = c->a, *b = c->b; const block *x = &a->b[k], *y = &b->b[k]; seen_ p, q; nm *w = malloc(sizeof *w * UNITS * 3), *t = w + 2 * UNITS; if (!w) return 0; memcpy(w, va, sizeof *w * UNITS); memcpy(w + UNITS, vb, sizeof *w * UNITS);
	int ok = x->ns == y->ns && run(a, k, w, a, NULL, &p) && run(b, k, w + UNITS, a, c->from, &q) && p.seq == q.seq && p.in == q.in && p.sum == q.sum; if (ok && !x->ns) for (unsigned u = 0; ok && u < UNITS; u++) if (has(&a->out, u)) ok = equal(w[u], w[UNITS + u]);
	for (int e = 0; ok && e < x->ns; e++) {
		int s = x->succ[e]; if (y->succ[e] != s) ok = 0; else if (c->one[s] && s != k) ok = follow(c, s, depth + 1, w, w + UNITS);
		else { const nm *to = w; if (c->nredo && !kept(c, s, w)) ok = 0; if (c->l->ne || c->map) { moved(c, s, w, t); ahead(c, s, t); to = t; } for (unsigned u = 0; ok && u < CONST; u++) if (has(&b->need[s], u)) ok = equal(to[u], w[UNITS + u]); }
	}
	free(w); return ok;
}
static int by_place(const void *a, const void *b) { int x = ((const early *)a)->now, y = ((const early *)b)->now; return x < y ? -1 : x > y; }
static int same(const prog *a, const prog *b, const int32_t *from, lists *l, const uint16_t *map, const int *redo, int nredo)
{
	if (a->nb != b->nb || b->ftop > a->ftop || b->htop > a->htop) return 0; nm *v = malloc(sizeof *v * UNITS * 2); int ok = v != NULL; const pair c = { a, b, from, l->from1, l, map, redo, nredo };
	for (int k = 0; ok && k < a->nb; k++) {
		if (k && l->from1[k]) continue; nm *w = v + UNITS; for (unsigned u = 0; u < UNITS; u++) v[u] = unknown(7, u); granted(&c, k, v); moved(&c, k, v, w); if (l->ne) ahead(&c, k, w);
		for (unsigned u = 0; k && u < CONST; u++) if (!has(&b->need[k], u)) w[u] = unknown(8, u); ok = follow(&c, k, 0, v, w);
	}
	free(v); return ok;
}

int xpvk_order_steps = 3; enum { ROUNDS = 2, LIFTS = 3, MORE = 24 };
/* What block k costs and leaves behind when it starts from S, which becomes that. Most of the time nothing has changed since it was asked last: l->been keeps the answer until ok is cleared, by
 * whatever changes the block */
static int alike(const state *a, const state *b)
{
	uint64_t d = a->on ^ b->on; for (int i = 0; i < UNITS / 64; i++) d |= (a->ss.w[i] ^ b->ss.w[i]) | (a->sy.w[i] ^ b->sy.w[i]) | (a->sswar.w[i] ^ b->sswar.w[i]) | (a->stwar.w[i] ^ b->stwar.w[i]) | (a->lwar.w[i] ^ b->lwar.w[i]) | (a->war.w[i] ^ b->war.w[i]) | (a->hot.w[i] ^ b->hot.w[i]);
	if (d) return 0; for (int i = 0; i < UNITS / 64; i++) for (uint64_t h = a->hot.w[i]; h; h &= h - 1) { const int u = i * 64 + __builtin_ctzll(h); if (a->t[u] != b->t[u] || a->kind[u] != b->kind[u]) return 0; } return 1;
}
static tally ask(const prog *g, const lists *l, int k, state *S)
{
	struct been *b = &l->been[k]; if (b->ok && alike(&b->in, S)) { *S = b->out; return b->k; }
	b->in = *S; b->k = judge(g, l->L[k], l->cnt[k], g->x[g->b[k].s].jp, S); b->out = *S; b->ok = 1; return b->k;
}
/* the waits and sync bits depend on what comes before, also around loops: until nothing changes */
static int settle(prog *g, const lists *l)
{
	start(g);
	for (int pass = 0, again = 1; again; pass++) {
		if (pass == 20) return 0; again = 0;
		for (int k = 0; k < g->nb; k++) { const block *b = &g->b[k]; if (!g->seen[k]) continue; state S = g->in[k]; ask(g, l, k, &S); for (int e = 0; e < b->ns; e++) again |= carry(&g->in[b->succ[e]], &S, 0, &g->seen[b->succ[e]]) && b->succ[e] <= k; }
	}
	return 1;
}
/* A better order for block k, with rounds tries of other registers. S: what the blocks before it leave behind; changed to what this one does */
typedef struct { dag g; int *id, *new; ins *keep, *other; set out; int weave; } desk;
static void improve(prog *g, int k, lists *l, desk *d, int rounds, state *S)
{
	const int m = l->cnt[k], care = d->g.care; int *best = l->L[k]; state T = *S; tally old = ask(g, l, k, &T), new; if (m < 3) { *S = T; return; }
	int32_t work = 0; for (int i = 0; i < m; i++) work += g->x[best[i]].rpt + 1; if (old.c > work && !old.s) work = least(g, best, m, *S); if (old.c <= work && !old.s) { *S = T; return; }	/* nothing to gain */
	const int32_t all = work; int32_t bare = 0; for (int i = 0; i < m; i++) bare += g->x[best[i]].rpt + 1;
#define GAIN (3 * (old.c - bare) + old.s)
#define CUTS (care ? old.v : NEVER)
	memcpy(d->id, best, (size_t)m * sizeof *d->id); for (int i = 0; i < m; i++) d->keep[i] = g->x[best[i]]; d->out = g->live[k]; merge(&d->out, &l->more[k]);
	/* none of this again before weave(), which begins from scratch; a second try of other registers only where the first one helped */
	for (int round = 0, took = 1; !d->weave && round <= rounds && (old.c > all || old.s) && (round < 2 || took); round++) {
		if (round && !spread(g->x, d->id, m, &d->out, g->top, g->ftop, g->htop)) break;
		state U = *S; if (!arrange(g, d->id, m, &U, &d->g, d->new, &new, round < rounds ? NEVER : GAIN, round < rounds ? NEVER : CUTS)) break;
		if ((!care || new.v <= old.v) && 3 * new.c + new.s < 3 * old.c + old.s) { old = new; T = U; memcpy(best, d->new, (size_t)m * sizeof *best); for (int i = 0; i < m; i++) d->keep[i] = g->x[best[i]]; took = 1; } else took = 0;
		memcpy(d->id, d->new, (size_t)m * sizeof *d->id);
	}
	for (int i = 0; i < m; i++) g->x[best[i]] = d->keep[i];
	/* where the registers do not last (-1), instructions from less far ahead: fewer values are begun before others are done with */
	state U = *S; int way = 0; if (d->weave && (old.c > all || old.s)) for (int win = WINDOW; win >= CLOSE; win = way < 0 && win * 3 / 8 < m ? win * 3 / 8 : 0) { U = *S; way = weave(g->x, best, m, &U, &d->out, g->top, g->ftop, g->htop, &d->g, d->new, d->other, &new, GAIN, CUTS, win); }
	if (way > 0) {
		T = U; for (int i = 0; i < m; i++) d->id[i] = best[i]; for (int i = 0; i < m; i++) g->x[d->id[i]] = d->other[i], best[i] = d->id[d->new[i]]; old = new;
	}
	struct been *q = &l->been[k]; q->k = old; q->out = T; q->nroot = 255; *S = T;	/* q->in is S as it was */
#undef GAIN
#undef CUTS
}

/* The waits that cut groups of reads in a whole shader, with what each block finds when the ones before it are through; those of the compiler's own code if l is NULL */
static int total(const prog *p, const lists *l, int *id)
{
	int c = 0; for (int k = 0; k < p->nb; k++) { if (!p->seen[k]) continue; int m = 0; if (!l) for (int i = p->b[k].s; i < p->b[k].s + p->b[k].n; i++) if (!p->x[i].nopi) id[m++] = i; state S = p->in[k]; c += (l ? ask(p, l, k, &S) : judge(p, id, m, 0, &S)).v; } return c;
}
/* ---- fewer registers ---- */
/* How many waves of a shader run at the same time depends on how many registers it uses: with 17 to 21 of them it is 6 waves, with 22 only 4. The compiler of 863.1 does not look at that: many
 * shaders use one or two more than such a limit, and a wave that waits for a texture then has too few others beside it. Here a shader gets its registers anew, for the next limit below:
 *  - webs(): a value and everybody who reads it, over all blocks; where several ways meet, what they hand on is one web. From there on no register has a name
 *  - sink(): what only one side of a branch needs is made there and not in front of it: that frees registers in front of the branch, and the other side saves the work
 *  - relax(): where still too much is alive, an order that needs fewer registers
 *  - settle_in(): a register for every web, below the limit; webs that have to lie next to each other move together. Those the outside knows (inputs, results, arrays) stay where they are
 * Nothing is spilled; the only instructions added are the cheap ones of afresh(), at most AFRESH of them. All the other steps follow as usual, inside the new limit, and same() compares the end with what the compiler wrote. */
static const uint8_t LIMITS[] = { 8, 9, 10, 12, 16, 21, 32 };	/* 16, 14, 12, 10, 8, 6 and 4 waves; below that there are enough */
enum { TRIES = 2, ORDERS = 6, AFRESH = 24, HOPE = 32, USUAL = 85, GLUE = 50, GROUP = 64, POOR = 95 };	/* AFRESH: how many instructions may run again; HOPE: how many units too much are worth a try; USUAL: cycles left of 100 after ordering, for most shaders;
						 * GLUE: one instruction of so many saved is worth it; GROUP: how many units may have to lie next to each other; POOR: with fewer registers and up to so many cycles left of 100 the order with those of the compiler is not looked for */
typedef struct {
	const prog *p; int nw, W, lim, half; int32_t *at, *res, *us, *node; uint16_t *un; uint8_t *fix, *full, *from1; int **L, *cnt; uint64_t *in, *out; set taken; uint32_t seed; void *m[8]; int nm, again[AFRESH], na;
} tight;	/* nw: webs; W: words of a set of them; lim, half: units they may use, and those that are read as half registers; us: the webs of all units of all operands, those that instruction i reads from at[i] on, those it writes from
		 * res[i] to at[i + 1]; node: the web of unit u at the start of block k at [k * top + u], or -1; un: the unit it was in; fix: it stays there; full: read or written as 1: half, 2: full registers; in, out: the webs alive at a block's start and end; taken: units that go through the shader without anybody naming them */
static void *hand(tight *t, size_t n) { void *v = t->nm < 8 ? calloc(n ? n : 1, 1) : NULL; if (v) t->m[t->nm++] = v; return v; }
static uint32_t dice(tight *t) { t->seed ^= t->seed << 13; t->seed ^= t->seed >> 17; t->seed ^= t->seed << 5; return t->seed; }
static int32_t find(int32_t *w, int32_t v) { while (w[v] != v) v = w[v] = w[w[v]]; return v; }
static inline int in_(const uint64_t *s, int32_t v) { return (int)(s[v >> 6] >> (v & 63) & 1); }
static inline void put_(uint64_t *s, int32_t v) { s[v >> 6] |= 1ull << (v & 63); }
static inline void out_(uint64_t *s, int32_t v) { s[v >> 6] &= ~(1ull << (v & 63)); }
static int among(const int32_t *l, int n, int32_t v) { for (int i = 0; i < n; i++) if (l[i] == v) return 1; return 0; }
#define READS(t, i, v) for (int32_t q_##v = (t)->at[i], v; q_##v < (t)->res[i] && (v = (t)->us[q_##v], 1); q_##v++)
#define MAKES(t, i, v) for (int32_t q_##v = (t)->res[i], v; q_##v < (t)->at[(i) + 1] && (v = (t)->us[q_##v], 1); q_##v++)

#define TWICE(t, i, v) among((t)->us + (t)->at[i], q_##v - (t)->at[i], v)	/* inside READS: it read that one already */

/* The highest unit in use by what runs once per draw in front, up to shpe. More of it is unknown here: what loads constants from buffers or registers into the constant registers */
static int front(const uint64_t *c, int n)
{
	int top = 0; for (int i = 0; i < n; i++) {
		const uint64_t w = c[i]; ins x; int e = 0; if (decode(w, i, &x)) { for (int j = 0; j < x.nd; j++) if (x.d[j].u < GPRS && x.d[j].u + x.d[j].n > e) e = x.d[j].u + x.d[j].n; for (int j = 0; j < x.ns; j++) if (x.s[j].u < GPRS && x.s[j].u + x.s[j].n > e) e = x.s[j].u + x.s[j].n; }
		else if ((w & 0xe7ff000000000000ull) == 0x0382000000000000ull || (w & 0xe7ff000000000000ull) == 0x0402000000000000ull) continue;	/* shps, shpe */
		else if ((w & 0xeffe000000800000ull) == 0xc706000000800000ull) { const unsigned r = B(1, 8) + B(24, 26); if (r < GPRS / 2) e = 2 * (int)r; }	/* stc: from full registers */
		else if ((w & 0xeffe000000400000ull) == 0xc036000000400000ull && (w >> 14 & 63) == 0x1e) { if (!BIT(23) && B(24, 31) < GPRS / 2) e = 2 * (int)B(24, 31) + 2; if (B(6, 7) && B(41, 48) < GPRS / 2 && 2 * (int)B(41, 48) + 2 > e) e = 2 * (int)B(41, 48) + 2; }	/* ldc.k */
		else return GPRS; if (e > top) top = e;
	}
	return top;
}
/* The next limit below what the shader uses. 0: there is none, or it reads no memory: then no wave has to wait long, and more of them are no use */
static int below_(const prog *p) { int r = 0, wait = 0; for (int i = p->first; i < p->n && !wait; i++) wait = reads(&p->x[i]); for (size_t i = 0; wait && i < sizeof LIMITS; i++) if (LIMITS[i] < (p->top + 7) / 8) r = LIMITS[i]; return r; }
/* What the hardware puts into registers before the shader starts, and takes from there behind it, whether the code uses it or not, stands in tables like the one of the results. None of that may lie above
 * the limit. A pixel shader's varyings have numbers there that are no registers: they do not count as long as they are no smaller than was */
static int inside(const uint32_t *h, unsigned limit, unsigned was)
{
	if (!h) return 0; for (unsigned i = 0; i < h[6]; i++) {
		const uint32_t *t = h + h[5] / 4 + 5 * i; if (t[0] != 2 && t[0] != 3 && t[0] != 8 && t[0] != 27) continue; if (t[4] != 168 || t[2] != t[3] * 168 || t[3] > 64) return 0;
		for (unsigned k = 0; k < t[3]; k++) { const uint32_t *o = h + t[1] / 4 + 42 * k + 23; unsigned g = o[0], last = 0; for (int c = 0; c < 4; c++) { const unsigned v = o[3 + c]; if (v > 3) continue; if (c && v <= last) g++; last = v; const unsigned r = halftype(o[1]) ? g / 2 : g; if (r >= limit && r < was) return 0; } }
	}
	return 1;
}
static int webs(tight *t, const prog *p, int lim)
{
	const int U = (int)p->top; size_t refs = 1; for (int i = p->first; i < p->n; i++) { const ins *x = &p->x[i]; if (x->nopi) continue; for (int j = 0; j < x->nd; j++) refs += x->d[j].n; for (int j = 0; j < x->ns; j++) refs += x->s[j].n; }
	const size_t nodes = (size_t)p->nb * (size_t)U, all = nodes + refs, nb = (size_t)p->nb; if (all > 1 << 24) return 0;
	t->p = p; t->lim = lim; t->half = (int)p->htop < lim ? (int)p->htop : lim; t->seed = 1; char *m = hand(t, ((size_t)p->n + 2) * 8 + refs * 4 + nodes * 4 + all * 2); int32_t *w = malloc(all * 4), *no = malloc(all * 4), cur[GPRS], nn = (int32_t)nodes, nu = 0; uint16_t *u0 = calloc(all, 2); uint8_t *fx = calloc(all * 2, 1), *fl = fx + all; int ok = 0;
	t->L = hand(t, nb * sizeof(int *)); t->cnt = hand(t, nb * sizeof(int) + nb); int *ids = hand(t, ((size_t)p->n + nb * MORE * 2) * sizeof(int)); if (!m || !w || !no || !u0 || !fx || !t->L || !t->cnt || !ids) goto end;
	t->at = (int32_t *)(void *)m; t->res = t->at + p->n + 2; t->us = t->res + p->n + 2; t->node = t->us + refs; t->un = (uint16_t *)(void *)(t->node + nodes); t->from1 = (uint8_t *)(t->cnt + nb);
	for (int32_t v = 0; v < nn; v++) w[v] = v, u0[v] = (uint16_t)(v % U);
	for (int k = 0; k < p->nb; k++) {
		const block *b = &p->b[k]; for (int u = 0; u < U; u++) cur[u] = k * U + u;
		for (int i = b->s; i < b->s + b->n; i++) {
			const ins *x = &p->x[i]; t->at[i] = nu; if (!x->nopi) for (int j = 0; j < x->ns; j++) { const ref *f = &x->s[j]; if (f->u < GPRS) for (int u = f->u; u < f->u + f->n; u++) t->us[nu++] = cur[u], fx[cur[u]] |= f->at == NOWHERE, fl[cur[u]] |= f->half ? 1 : 2; }
			t->res[i] = nu; if (!x->nopi) for (int j = 0; j < x->nd; j++) { const ref *f = &x->d[j]; if (f->u < GPRS) for (int u = f->u; u < f->u + f->n; u++) { w[nn] = x->into ? find(w, cur[u]) : nn; u0[nn] = (uint16_t)u; fx[nn] = f->at == NOWHERE; fl[nn] = f->half ? 1 : 2; t->us[nu++] = nn; cur[u] = nn++; } } t->at[i + 1] = nu;
		}
		for (int e = 0; e < b->ns; e++) { const set *need = &p->need[b->succ[e]]; for (int u = 0; u < U; u++) if (has(need, (unsigned)u)) { int32_t a = find(w, cur[u]), c = find(w, b->succ[e] * U + u); if (a < c) w[c] = a; else w[a] = c; } }
		if (!b->ns) for (int u = 0; u < U; u++) if (has(&p->out, (unsigned)u)) fx[cur[u]] = 1;
	}
	for (int u = 0; u < U; u++) if (has(&p->need[0], (unsigned)u)) fx[u] = 1;	/* what the shader starts with */
	for (int32_t v = 0; v < nn; v++) { const int32_t r = find(w, v); fx[r] |= fx[v]; fl[r] |= fl[v]; no[v] = -1; }
	t->fix = hand(t, (size_t)nu * 2 + 1); if (!t->fix) goto end; t->full = t->fix + nu; for (int32_t q = 0; q < nu; q++) { const int32_t r = find(w, t->us[q]); if (no[r] < 0) { no[r] = t->nw; t->un[t->nw] = u0[r]; t->fix[t->nw] = fx[r]; t->full[t->nw++] = fl[r]; } t->us[q] = no[r]; }
	for (int32_t v = 0; v < (int32_t)nodes; v++) t->node[v] = no[find(w, v)];
	t->W = (t->nw + 63) / 64; if ((size_t)t->W * nb > 1 << 21) goto end; t->in = hand(t, (size_t)t->W * nb * 16 + 8); if (!t->in) goto end; t->out = t->in + (size_t)t->W * nb;
	for (int k = 0; k < p->nb; k++) {	/* what is read behind the shader's end */
		const block *b = &p->b[k]; if (b->ns) continue; for (int u = 0; u < U; u++) cur[u] = t->node[k * U + u]; for (int i = b->s; i < b->s + b->n; i++) { const ins *x = &p->x[i]; int32_t q = t->res[i]; if (!x->nopi) for (int j = 0; j < x->nd; j++) if (x->d[j].u < GPRS) for (int u = 0; u < x->d[j].n; u++) cur[x->d[j].u + u] = t->us[q++]; }
		for (int u = 0; u < U; u++) if (has(&p->out, (unsigned)u)) { if (cur[u] >= 0) put_(t->out + (size_t)k * (size_t)t->W, cur[u]); else if (u < lim) add(&t->taken, (unsigned)u, 1); else goto end; }
	}
	for (int k = 0; k < p->nb; k++) for (int e = 0; e < p->b[k].ns; e++) if (t->from1[p->b[k].succ[e]] < 2) t->from1[p->b[k].succ[e]]++;
	for (int k = 0; k < p->nb; k++) { t->from1[k] = k && t->from1[k] == 1; const block *b = &p->b[k]; t->L[k] = ids + b->s - p->first + (size_t)k * MORE * 2; for (int i = b->s; i < b->s + b->n; i++) if (!p->x[i].nopi) t->L[k][t->cnt[k]++] = i; }
	ok = 1;
end:
	free(w); free(no); free(u0); free(fx); return ok;
}
/* what is alive at the start and the end of every block, with the orders as they are now */
static void lives(tight *t, uint64_t *l)
{
	const prog *p = t->p; const size_t W = (size_t)t->W; memset(t->in, 0, W * (size_t)p->nb * 8); for (int k = 0; k < p->nb; k++) if (p->b[k].ns) memset(t->out + (size_t)k * W, 0, W * 8);
	for (int again = 1; again;) {
		again = 0; for (int k = p->nb - 1; k >= 0; k--) {
			uint64_t *o = t->out + (size_t)k * W, *in = t->in + (size_t)k * W; for (int e = 0; e < p->b[k].ns; e++) { const uint64_t *s = t->in + (size_t)p->b[k].succ[e] * W; for (size_t z = 0; z < W; z++) o[z] |= s[z]; } memcpy(l, o, W * 8);
			for (int m = t->cnt[k] - 1; m >= 0; m--) { const int i = t->L[k][m]; if (!p->x[i].into) MAKES(t, i, v) out_(l, v); READS(t, i, v) put_(l, v); }
			for (size_t z = 0; z < W; z++) if (l[z] & ~in[z]) in[z] |= l[z], again = 1;
		}
	}
}
static int many(const uint64_t *s, int W) { int c = 0; for (int z = 0; z < W; z++) c += __builtin_popcountll(s[z]); return c; }
/* the most units that are alive at once in block k with the order L; over: how much too many, summed up. l: room for a set */
static int peak(const tight *t, int k, const int *L, int *over, uint64_t *l)
{
	const int W = t->W; memcpy(l, t->out + (size_t)k * (size_t)W, (size_t)W * 8); int c = many(l, W), most = c, sum = c > t->lim ? c - t->lim : 0;
	for (int m = t->cnt[k] - 1; m >= 0; m--) {
		const int i = L[m]; int top = c; MAKES(t, i, v) if (!in_(l, v)) put_(l, v), c++; if (c > top) top = c; if (t->p->x[i].rpt) READS(t, i, v) top += !in_(l, v) && !TWICE(t, i, v);	/* with repeat it still reads while it writes */
		if (!t->p->x[i].into) MAKES(t, i, v) if (in_(l, v)) out_(l, v), c--; READS(t, i, v) if (!in_(l, v)) put_(l, v), c++;
		if (c > top) top = c; if (top > most) most = top; if (top > t->lim) sum += top - t->lim;
	}
	if (over) *over = sum; return most;
}
/* whether an instruction may run later, and on one side of a branch only. shared: also if it reads registers shared by the whole wave */
static int waits_(const ins *x, int shared)
{
	if (x->flow || x->fence || x->keep || x->input || x->ul || x->wild || x->into || x->lost || !x->nd || !x->cat || (x->mem && !x->fixed)) return 0; for (int j = 0; j < x->nd; j++) if (x->d[j].u >= GPRS) return 0;
	for (int j = 0; j < x->ns; j++) if (x->s[j].u >= GPRS && x->s[j].u != CONST && !(shared && x->s[j].u < A0)) return 0; return 1;
}
/* compares neighbours in the picture: each of the four has to have the value, also one that does not come here */
static int slopes(const ins *x) { return x->tex && 0x3f0c018 >> (x->w >> 54 & 31) & 1; }
/* The one that stands at m in block k reads a register shared by the whole wave, which an earlier read of constants fills: that one and all who read what it brings, if they can only go together:
 * where they stand, the last one first. to: behind which branches (bits). 0: no */
static int bunch(const tight *t, int k, int m, int to, int *who)
{
	const prog *p = t->p; const int *L = t->L[k], n = t->cnt[k]; const ins *x = &p->x[L[m]]; int d = -1, c = 0; const ref *f = NULL; for (int j = 0; j < x->ns; j++) if (x->s[j].u >= SHARED && x->s[j].u < A0) { if (f) return 0; f = &x->s[j]; } if (!f) return 0;
	for (int z = m - 1; z >= 0 && d < 0; z--) if (touches(p->x[L[z]].d, p->x[L[z]].nd, f)) d = z; if (d < 0) return 0; const ins *y = &p->x[L[d]]; if (!y->fixed || !y->nd || y->rpt || y->flow || y->fence || y->keep || y->ul || y->wild || y->into) return 0;
	for (int j = 0; j < y->nd; j++) { if (y->d[j].u < SHARED || y->d[j].u + y->d[j].n > A0) return 0; for (int e = 0; e < p->b[k].ns; e++) if (any(&p->need[p->b[k].succ[e]], y->d[j].u, y->d[j].n)) return 0; }
	for (int j = 0; j < y->ns; j++) if (y->s[j].u >= GPRS && y->s[j].u != CONST) return 0; set left; clear(&left); for (int j = 0; j < y->nd; j++) add(&left, y->d[j].u, y->d[j].n); int32_t made[64], nm = 0, src[16], nr = 0; READS(t, L[d], v) { if (nr == 16) return 0; src[nr++] = v; }
	int all[32]; for (int z = d + 1; z < n && some(&left); z++) {	/* who reads it; whoever stays may not need what they make, nor write what they read */
		const int i = L[z]; const ins *q = &p->x[i]; int r = 0; for (int j = 0; j < q->ns; j++) r |= any(&left, q->s[j].u, q->s[j].n);
		if (r) { if (z > m || c == 30 || !waits_(q, 1)) return 0; for (int j = 0; j < q->ns; j++) if (q->s[j].u >= SHARED && q->s[j].u < A0) for (unsigned u = q->s[j].u; u < (unsigned)q->s[j].u + q->s[j].n; u++) if (!has(&left, u)) return 0; all[c++] = z; }
		for (int j = 0; j < q->nd; j++) del(&left, q->d[j].u, q->d[j].n);
		if (r) { MAKES(t, i, v) { if (nm == 64 || t->fix[v]) return 0; made[nm++] = v; for (int e = 0; e < p->b[k].ns; e++) if (in_(t->in + (size_t)p->b[k].succ[e] * (size_t)t->W, v) && !(to >> e & 1)) return 0; } READS(t, i, v) { if (nr == 16) return 0; src[nr++] = v; } }
	}
	for (int z = d + 1, a = 0; z < m; z++) { if (a < c && all[a] == z) { a++; continue; } READS(t, L[z], v) if (among(made, nm, v)) return 0; MAKES(t, L[z], v) if (among(src, nr, v) || among(made, nm, v)) return 0; }
	for (int a = 0; a < c; a++) who[a] = all[c - 1 - a]; who[c] = d; return c + 1;
}
/* From the end of block k, as long as more than want are alive there: to the start of the blocks behind it that need the result, if only this one leads to them. Returns how many moved */
static int sink(tight *t, int k, int want, const uint8_t *quad, uint64_t *used)
{
	const prog *p = t->p; const block *b = &p->b[k]; const size_t W = (size_t)t->W; uint64_t *o = t->out + (size_t)k * W, *made = used + W; int moved = 0, now = many(o, t->W), open[2] = { 0, 0 }; memset(used, 0, W * 16);
	for (int e = 0; e < b->ns; e++) { const int s = b->succ[e]; const ins *f = &p->x[p->b[s].s]; open[e] = t->from1[s] && !quad[s] && !(f->flow && f->w >> 49 & 1 && (f->w >> 55 & 15) >= 13); }
	for (int m = t->cnt[k] - 1; m >= 0 && now > want; m--) {
		const int i = t->L[k][m]; int can = waits_(&p->x[i], 0), gain = 0, to = 0, who[32], c = 0; if (!can && waits_(&p->x[i], 1)) can = 2;
		if (can) MAKES(t, i, v) if (in_(used, v) || in_(made, v) || t->fix[v]) can = 0; if (can) READS(t, i, v) if (in_(made, v) || among(t->us + t->res[i], t->at[i + 1] - t->res[i], v)) can = 0;
		for (int e = 0; can && e < b->ns; e++) { int l = 0; MAKES(t, i, v) l |= in_(t->in + (size_t)b->succ[e] * W, v); if (l && (!open[e] || t->cnt[b->succ[e]] >= p->b[b->succ[e]].n + 2 * MORE)) can = 0; to |= l << e; }
		if (can && to) { MAKES(t, i, v) gain += in_(o, v); READS(t, i, v) gain -= !in_(o, v) && !TWICE(t, i, v); }
		if (can == 2 && to && (c = bunch(t, k, m, to, who))) {	/* the whole bunch, the last one first */
			gain = 0; for (int a = 0; a < c; a++) { const int y = t->L[k][who[a]]; MAKES(t, y, v) { gain += in_(o, v); if (in_(used, v) || in_(made, v)) c = 0; } READS(t, y, v) { gain -= !in_(o, v) && !TWICE(t, y, v); if (in_(made, v)) c = 0; } }
			for (int e = 0; e < b->ns; e++) if (to >> e & 1 && t->cnt[b->succ[e]] + c >= p->b[b->succ[e]].n + 2 * MORE) c = 0;
			for (int a = 0; a < c && gain >= 0; a++) {
				const int at = who[a], y = t->L[k][at]; for (int e = 0; e < b->ns; e++) if (to >> e & 1) { const int s = b->succ[e]; memmove(t->L[s] + 1, t->L[s], (size_t)t->cnt[s]++ * sizeof(int)); t->L[s][0] = y; MAKES(t, y, v) out_(t->in + (size_t)s * W, v); READS(t, y, v) put_(t->in + (size_t)s * W, v); }
				memmove(t->L[k] + at, t->L[k] + at + 1, (size_t)(--t->cnt[k] - at) * sizeof(int)); MAKES(t, y, v) out_(o, v); READS(t, y, v) put_(o, v); moved++;
			}
			if (c && gain >= 0) { now = many(o, t->W); continue; }	/* what stood behind the others moved up: at m - 1 the next one to look at, or one that was seen: that does no harm */
		}
		if (can != 1 || !to || gain < 0) { MAKES(t, i, v) put_(made, v); READS(t, i, v) put_(used, v); continue; }
		for (int e = 0; e < b->ns; e++) if (to >> e & 1) { const int s = b->succ[e]; memmove(t->L[s] + 1, t->L[s], (size_t)t->cnt[s]++ * sizeof(int)); t->L[s][0] = i; MAKES(t, i, v) out_(t->in + (size_t)s * W, v); READS(t, i, v) put_(t->in + (size_t)s * W, v); }
		memmove(t->L[k] + m, t->L[k] + m + 1, (size_t)(--t->cnt[k] - m) * sizeof(int)); moved++; MAKES(t, i, v) out_(o, v); READS(t, i, v) put_(o, v); now = many(o, t->W);
	}
	return moved;
}
/* Block k holds on to too much. A number that only goes through it, and that one plain instruction makes from others that are held as well, is given up: that instruction runs again in front of those who
 * read it. deep: how often a block runs, more or less. Returns how many units that frees in block k */
static int afresh(tight *t, int k, const int *deep, uint64_t *l)
{
	const prog *p = t->p; const size_t W = (size_t)t->W; const uint64_t *in = t->in + (size_t)k * W, *o = t->out + (size_t)k * W; int32_t *n = calloc((size_t)t->nw * 2, 4), *here = n + t->nw; int best = -1, home = -1, got = 0; int64_t bv = 0; if (!n) return 0;
	for (int q = 0; q < p->nb; q++) for (int m = 0; m < t->cnt[q]; m++) MAKES(t, t->L[q][m], v) n[v]++;	/* who is written more than once is no number but a variable */
	for (int m = 0; m < t->cnt[k]; m++) READS(t, t->L[k][m], v) here[v] = 1;
	for (int q = 0; q < p->nb; q++) for (int m = 0; q != k && m < t->cnt[q]; m++) {
		const int i = t->L[q][m]; const ins *x = &p->x[i]; if (x->cat > 3 || !waits_(x, 0)) continue; int gain = 0, can = 1; MAKES(t, i, v) { if (n[v] != 1 || t->fix[v] || here[v]) can = 0; gain += in_(in, v) && in_(o, v); } if (!can || !gain) continue;
		READS(t, i, v) if (n[v] > 1) can = 0; int64_t cost = 0; for (int b = 0; can && b < p->nb; b++) {	/* everybody who reads it */
			int at = -1; for (int z = b == q ? m + 1 : 0; z < t->cnt[b] && at < 0; z++) READS(t, t->L[b][z], v) if (among(t->us + t->res[i], t->at[i + 1] - t->res[i], v)) at = z; if (at < 0 || b == q) continue;
			READS(t, i, v) if (!in_(t->in + (size_t)b * W, v)) can = 0; if (t->cnt[b] >= p->b[b].n + 2 * MORE) can = 0; cost += (int64_t)deep[b] * (x->rpt + 1);
		}
		if (can && (best < 0 || (int64_t)gain * bv > (int64_t)got * cost)) best = i, home = q, got = gain, bv = cost;
	}
	if (best < 0) { got = 0; goto end; }
	int kept = 0; for (int b = 0; b < p->nb; b++) {
		int at = -1, m = -1; if (b == home) for (int z = 0; z < t->cnt[b]; z++) if (t->L[b][z] == best) m = z; for (int z = m + 1; z < t->cnt[b] && at < 0; z++) READS(t, t->L[b][z], v) if (among(t->us + t->res[best], t->at[best + 1] - t->res[best], v)) at = z; if (at < 0) continue; if (b == home) { kept = 1; continue; }
		memmove(t->L[b] + at + 1, t->L[b] + at, (size_t)(t->cnt[b]++ - at) * sizeof(int)); t->L[b][at] = best;
	}
	t->again[t->na++] = best; if (!kept) for (int z = 0; z < t->cnt[home]; z++) if (t->L[home][z] == best) { memmove(t->L[home] + z, t->L[home] + z + 1, (size_t)(--t->cnt[home] - z) * sizeof(int)); break; }
	lives(t, l);
end:
	free(n); return got;
}
/* Another order for block k, made from its end: the one of before, but where too much is alive whoever frees most (how 0), or always that (1), or that with some luck (more). R: the order. l: room for a set */
static int relax(tight *t, int k, int how, int *R, uint64_t *l)
{
	const prog *p = t->p; const int n = t->cnt[k], *L = t->L[k], K = t->nw + UNITS + GPRS; size_t reads_ = 1; for (int m = 0; m < n; m++) { reads_ += 2 * (size_t)(t->res[L[m]] - t->at[L[m]]); const ins *x = &p->x[L[m]]; for (int j = 0; j < x->ns; j++) if (x->s[j].u >= GPRS) reads_ += x->s[j].n; }
	dag g; memset(&g, 0, sizeof g); int32_t *h = malloc(((size_t)n * 3 + (size_t)K * 2 + reads_ * 2) * 4); if (!h) return 0; g.head = h; g.left = h + n; g.list = g.left + n; g.lastw = g.list + n; g.lastr = g.lastw + K; int32_t *rn = g.lastr + K, *rw = rn + reads_; int nr = 0, ok = 1, fence = -1, store = -1, in = -1, tex = -1, nl = 0, done = 0;
	for (int m = 0; m < n; m++) g.head[m] = -1, g.left[m] = 0; memset(g.lastw, -1, (size_t)K * 8);
#define LINK(a) do { if ((a) >= 0 && (a) != m) ok &= link_(&g, m, (a), 0); } while (0)	/* backwards: m comes first, then a */
#define GET(v) do { const int32_t y_ = (v); LINK(g.lastw[y_]); rn[nr] = g.lastr[y_]; rw[nr] = m; g.lastr[y_] = nr++; } while (0)
#define SET(v) do { const int32_t y_ = (v); for (int32_t r_ = g.lastr[y_]; r_ >= 0; r_ = rn[r_]) LINK(rw[r_]); LINK(g.lastw[y_]); g.lastw[y_] = m; g.lastr[y_] = -1; } while (0)
	for (int m = 0; m < n && ok; m++) {
		const int i = L[m]; const ins *x = &p->x[i];
		if (x->fence || x->keep || x->flow || x->ul) { for (int z = fence < 0 ? 0 : fence; z < m; z++) LINK(z); fence = m; } else LINK(fence);
		READS(t, i, v) { GET(v); if (t->fix[v]) GET(t->nw + UNITS + t->un[v]); } for (int j = 0; j < x->ns; j++) if (x->s[j].u >= GPRS && x->s[j].u != CONST) for (unsigned u = x->s[j].u; u < (unsigned)x->s[j].u + x->s[j].n; u++) GET(t->nw + (int)u);
		if (x->rpt) for (int j = 0, z = t->at[i]; j < x->ns; z += x->s[j].u < GPRS ? x->s[j].n : 0, j++) if (x->s[j].u < GPRS && touches(x->d, x->nd, &x->s[j])) for (int u = 0; u < x->s[j].n; u++) SET(t->us[z + u]);	/* it writes over its own sources, whatever register they get: who else reads them comes first */
		MAKES(t, i, v) { SET(v); if (t->fix[v]) SET(t->nw + UNITS + t->un[v]); } for (int j = 0; j < x->nd; j++) if (x->d[j].u >= GPRS) for (unsigned u = x->d[j].u; u < (unsigned)x->d[j].u + x->d[j].n; u++) SET(t->nw + (int)u);
		if (x->input) { LINK(in); in = m; } if (x->tex) { LINK(tex); tex = m; }
		if (x->mem == 2) { for (int z = store < 0 ? 0 : store; z < m; z++) if (p->x[L[z]].mem) LINK(z); store = m; } else if (x->mem) LINK(store);
	}
#undef LINK
#undef GET
#undef SET
	memcpy(l, t->out + (size_t)k * (size_t)t->W, (size_t)t->W * 8); int c = many(l, t->W); for (int m = 0; m < n; m++) if (!g.left[m]) g.list[nl++] = m;
	for (; ok && nl; done++) {
		int best = -1, last = 0; int64_t bv = 0; for (int z = 1; z < nl; z++) if (g.list[z] > g.list[last]) last = z; const int slack = how > 1 ? (int)(dice(t) % 6) : 0;
		for (int z = how == 1 ? 0 : -1; z < nl; z++) {	/* first the one that was last until now */
			const int m = g.list[z < 0 ? last : z], i = L[m]; const ins *x = &p->x[i]; int up = 0, down = 0, dead = 0; MAKES(t, i, v) if (in_(l, v)) down++; else dead++; if (x->into) down = dead = 0;
			READS(t, i, v) up += !TWICE(t, i, v) && (!in_(l, v) || (!x->into && among(t->us + t->res[i], t->at[i + 1] - t->res[i], v))); const int then = c - down + up; int top = c + dead + (x->rpt ? up : 0); if (then > top) top = then;
			if (z < 0) { if (top <= t->lim - slack) { best = last; break; } continue; }
			const int64_t e = (int64_t)(top > t->lim ? top - t->lim : 0) * 100000 + (int64_t)(then - c) * 1000 - m + (how > 1 ? dice(t) % (uint32_t)(how * 300) : 0); if (best < 0 || e < bv) best = z, bv = e;
		}
		const int m = g.list[best], i = L[m]; R[n - 1 - done] = i; g.list[best] = g.list[--nl]; if (!p->x[i].into) MAKES(t, i, v) if (in_(l, v)) out_(l, v), c--; READS(t, i, v) if (!in_(l, v)) put_(l, v), c++;
		for (int e = g.head[m]; e >= 0; e = g.e[e].next) if (!--g.left[g.e[e].to]) g.list[nl++] = g.e[e].to;
	}
	free(g.e); free(h); return ok && done == n;
}
/* Looks for a register for every web, in the orders as they are now. by: how many units each one moves */
typedef struct { int32_t s, e, next; } span;	/* alive from s to e, in a count over all blocks; next: the web's next one */
typedef struct { int32_t up, by, first, next, size, cost, back; } knot;	/* webs that can only move together. up: towards the one that stands for all, by: how far they moved, first, next: the webs, size: how many, cost: of taking them out, back: how often that happened */
typedef struct { uint64_t *occ; span *r; int32_t *of, *at, *nx, *lo, *hi; int W; } room;	/* occ: when each unit is in use; r, of: the webs' spans; lo, hi: from the start of the first one to the end of the last; at, nx: the webs in a unit */
static inline uint64_t part_(const span *r, int z) { uint64_t m = ~0ull; if (z == r->s >> 6) m <<= r->s & 63; if (z == r->e >> 6) m &= ~0ull >> (63 - (r->e & 63)); return m; }
static int meets(const room *R, int u, int32_t v)
{
	const uint64_t *o = R->occ + (size_t)u * (size_t)R->W; for (int32_t s = R->of[v]; s >= 0; s = R->r[s].next) { const span *r = &R->r[s]; for (int z = r->s >> 6; z <= r->e >> 6; z++) if (o[z] & part_(r, z)) return 1; } return 0;
}
static inline int both(const room *R, int32_t a, int32_t b) { if (R->hi[a] < R->lo[b] || R->hi[b] < R->lo[a]) return 0; for (int32_t s = R->of[a]; s >= 0; s = R->r[s].next) for (int32_t q = R->of[b]; q >= 0; q = R->r[q].next) if (R->r[s].s <= R->r[q].e && R->r[q].s <= R->r[s].e) return 1; return 0; }
static void lay(room *R, const tight *t, const knot *g, int32_t a, int on)
{
	for (int32_t v = g[a].first; v >= 0; v = g[v].next) {
		const int u = t->un[v] + g[a].by; uint64_t *o = R->occ + (size_t)u * (size_t)R->W; for (int32_t s = R->of[v]; s >= 0; s = R->r[s].next) for (int z = R->r[s].s >> 6; z <= R->r[s].e >> 6; z++) if (on) o[z] |= part_(&R->r[s], z); else o[z] &= ~part_(&R->r[s], z);
		if (on) R->nx[v] = R->at[u], R->at[u] = v; else { int32_t *q = &R->at[u]; while (*q != v) q = &R->nx[*q]; *q = R->nx[v]; }
	}
}
static inline int allowed(uint8_t f, int u, int whole, int half) { return !((f & 2 && u >= whole) || (f & 1 && u >= half)); }
static int32_t knot_(knot *g, int32_t v) { while (g[v].up != v) v = g[v].up = g[g[v].up].up; return v; }
static void join(tight *t, knot *g, int32_t a, int32_t b) { a = knot_(g, a); b = knot_(g, b); if (a == b) return; if (a > b) { int32_t c = a; a = b; b = c; } g[b].up = a; t->fix[a] |= t->fix[b]; t->full[a] |= t->full[b]; }
/* when each web is alive. cap: room in R->r; till: room for a number per web; l: for a set; bare: as if copies with repeat read all before they write */
static int spans(const tight *t, room *R, int cap, int32_t *till, uint64_t *l, int bare)
{
	const prog *p = t->p; const size_t TW = (size_t)t->W; int nr = 0;
	/* point base + m is right behind the instruction at m, base + n the block's end */
	memset(R->of, -1, (size_t)t->nw * 4); for (int k = 0, base = 0; k < p->nb; base += t->cnt[k++] + 1) {
		const int n = t->cnt[k]; memcpy(l, t->out + (size_t)k * TW, TW * 8); for (size_t z = 0; z < TW; z++) for (uint64_t h = l[z]; h; h &= h - 1) till[z * 64 + (size_t)__builtin_ctzll(h)] = base + n;
#define SPAN(v, from) do { if (nr == cap) { span *r_ = realloc(R->r, (size_t)(cap *= 2) * sizeof *r_); if (!r_) return 0; R->r = r_; } R->r[nr] = (span){ (from), till[v], R->of[v] }; R->of[v] = nr++; } while (0)
		for (int m = n - 1; m >= 0; m--) {
			const int i = t->L[k][m]; const ins *x = &p->x[i]; MAKES(t, i, v) if (!in_(l, v)) put_(l, v), till[v] = base + m; if (x->rpt && !(bare && copies(x) == x->nd)) READS(t, i, v) if (!in_(l, v)) put_(l, v), till[v] = base + m;
			if (!x->into) MAKES(t, i, v) if (in_(l, v)) { out_(l, v); SPAN(v, base + m); }
			READS(t, i, v) if (!in_(l, v)) put_(l, v), till[v] = m ? base + m - 1 : -1;
		}
		for (size_t z = 0; z < TW; z++) for (uint64_t h = l[z]; h; h &= h - 1) { const int32_t v = (int32_t)(z * 64) + __builtin_ctzll(h); if (till[v] >= 0) SPAN(v, base); }	/* read by the block's first one only: alive before it, and that is the end of the block in front */
#undef SPAN
	}
	return 1;
}
static void bounds(room *R, int nw, int points) { for (int32_t v = 0; v < nw; v++) { R->lo[v] = points; R->hi[v] = 0; for (int32_t s = R->of[v]; s >= 0; s = R->r[s].next) { const span *q = &R->r[s]; if (q->s < R->lo[v]) R->lo[v] = q->s; if (q->e > R->hi[v]) R->hi[v] = q->e; } } }
/* the parts of a vector, of a repeat, and what a repeat writes over its own sources */
static void together(tight *t, knot *g)
{
	const prog *p = t->p; for (int32_t v = 0; v < t->nw; v++) g[v] = (knot){ v, 0, -1, -1, 0, 0, 0 };
	for (int i = p->first; i < p->n; i++) {
		const ins *x = &p->x[i]; if (x->nopi) continue; int32_t q = t->at[i], at[20]; for (int j = 0; j < x->ns + x->nd; j++) {
			const int res = j >= x->ns; const ref *f = res ? &x->d[j - x->ns] : &x->s[j]; at[j] = -1; if (f->u >= GPRS || !f->n) continue; at[j] = t->us[q]; for (int u = 1; u < f->n; u++) join(t, g, at[j], t->us[q + u]); q += f->n;
			for (int z = res ? x->ns : 0; z < j; z++) if (at[z] >= 0 && (res ? x->d[z - x->ns].at : x->s[z].at) == f->at) join(t, g, at[z], at[j]); for (int z = 0; res && x->rpt && z < x->ns; z++) if (at[z] >= 0 && clash(&x->s[z], f)) join(t, g, at[z], at[j]);
		}
	}
}
/* A copy from one register to another is no work if both are the same register. So the two webs become one, unless one is written with something else while the other is alive, and the copy goes. Webs that
 * have to lie next to each other already (vectors, results of a texture read) are a group that moves as a whole: un says from here on where each web lies within its group, no longer where it was, except
 * in groups with a web that stays where it is */
typedef struct { const tight *t; room R; int32_t *one, *first, *next, *point, *who; uint8_t *early; } glued;	/* one: the web that this one is part of now; first, next: who writes a web: the numbers of the results in t->us; point, who: when that is, and by which instruction; early: alive when the shader starts */
static int pure(const tight *t, int i) { const ins *x = &t->p->x[i]; return x->cat == 1 && x->nd && !x->keep && !x->into && copies(x) == x->nd && t->res[i] - t->at[i] == t->at[i + 1] - t->res[i]; }
static int alive_(const room *R, int32_t v, int32_t at) { for (int32_t s = R->of[v]; s >= 0; s = R->r[s].next) if (R->r[s].s <= at && at <= R->r[s].e) return 1; return 0; }
/* whether they cannot share a register */
static int differ(const glued *g, int32_t a, int32_t b)
{
	const tight *t = g->t; if (g->early[a] && g->early[b]) return 1; if (g->R.hi[a] < g->R.lo[b] || g->R.hi[b] < g->R.lo[a]) return 0;
	for (int z = 0; z < 2; z++) { const int32_t c = z ? b : a, d = z ? a : b; for (int32_t q = g->first[c]; q >= 0; q = g->next[q]) {
		const int i = g->who[q]; if (pure(t, i)) { const int32_t f = find(g->one, t->us[t->at[i] + q - t->res[i]]); if (f == c || f == d) continue; } if (alive_(&g->R, d, g->point[q])) return 1; } }
	return 0;
}
/* Returns how many instructions that saves, -1: no memory */
static int glue(tight *t, uint64_t *l)
{
	const prog *p = t->p; const int nw = t->nw, nu = t->at[p->n]; int points = 0, cap = nw * 3 + 1024, saved = 0; for (int k = 0; k < p->nb; k++) points += t->cnt[k] + 1;
	glued G; G.t = t; G.R.r = malloc((size_t)cap * sizeof *G.R.r); G.R.of = malloc(((size_t)nw * 9 + (size_t)nu * 3) * 4); knot *g = malloc((size_t)nw * sizeof *g); uint8_t *fix = malloc((size_t)nw * 3); if (!G.R.r || !G.R.of || !g || !fix) { saved = -1; goto end; }
	G.R.lo = G.R.of + nw; G.R.hi = G.R.lo + nw; int32_t *till = G.R.hi + nw, *at_ = till + nw, *last = at_ + nw, *end_ = last + nw, *held = end_ + nw; G.one = held + nw; G.first = till; G.next = G.one + nw; G.point = G.next + nu; G.who = G.point + nu; uint8_t *full = fix + nw; G.early = full + nw;
	memcpy(fix, t->fix, (size_t)nw); memcpy(full, t->full, (size_t)nw); if (!spans(t, &G.R, cap, till, l, 1)) { saved = -1; goto end; } bounds(&G.R, nw, points); together(t, g);
	for (int32_t v = 0; v < nw; v++) { G.one[v] = v; at_[v] = t->un[v]; G.early[v] = (uint8_t)in_(t->in, v); G.first[v] = end_[v] = -1; for (int32_t q = G.R.of[v]; q >= 0; q = G.R.r[q].next) end_[v] = q; }
	for (int k = 0, base = 0; k < p->nb; base += t->cnt[k++] + 1) for (int m = 0; m < t->cnt[k]; m++) { const int i = t->L[k][m]; for (int32_t q = t->res[i]; q < t->at[i + 1]; q++) { const int32_t v = t->us[q]; G.point[q] = base + m; G.who[q] = i; G.next[q] = G.first[v]; G.first[v] = q; } }
	for (int32_t v = nw - 1; v >= 0; v--) { const int32_t a = knot_(g, v); if (g[a].first < 0) last[a] = v; g[v].next = g[a].first; g[a].first = v; g[a].size++; g[a].cost |= fix[v]; }	/* here cost says whether one of them stays where it is, and with it all */
	int nh = 0; for (int32_t v = 0; v < nw; v++) if (g[knot_(g, v)].cost) fix[v] = 1, held[nh++] = v;
	for (int k = 0; k < p->nb; k++) for (int m = 0; m < t->cnt[k]; m++) {
		const int i = t->L[k][m]; if (!pure(t, i)) continue; const int n = t->res[i] - t->at[i]; int left = n;
		for (int z = 0; z < n; z++) {
			const int32_t c = find(G.one, t->us[t->at[i] + z]), d = find(G.one, t->us[t->res[i] + z]); if (c == d) { left--; continue; } int32_t a = knot_(g, c), b = knot_(g, d); int by = at_[c] - at_[d];
			if ((a == b ? by : g[a].size + g[b].size > GROUP || (by && g[a].cost && g[b].cost)) || differ(&G, c, d)) continue;
			if (a != b) {	/* the group b moves by so much, or a the other way */
				if (g[b].cost && !g[a].cost) { const int32_t q = a; a = b; b = q; by = -by; } int ok = 1;
				for (int32_t v = g[b].first; ok && v >= 0; v = g[v].next) { if (G.one[v] != v) continue; const int u = at_[v] + by; for (int32_t w = g[a].first; ok && w >= 0; w = g[w].next) ok = at_[w] != u || G.one[w] != w || !differ(&G, v, w);
					if (ok && g[a].cost && !g[b].cost) { ok = u >= 0 && u < t->lim && !((full[v] & 2 && u >= (int)p->ftop) || (full[v] & 1 && u >= t->half)) && !has(&t->taken, (unsigned)u); for (int h = 0; ok && h < nh; h++) ok = at_[held[h]] != u || G.one[held[h]] != held[h] || knot_(g, held[h]) == a || !both(&G.R, v, held[h]); } }
				if (!ok) continue; for (int32_t v = g[b].first; v >= 0; v = g[v].next) { at_[v] += by; if (g[a].cost && !fix[v]) fix[v] = 1, held[nh++] = v; } g[b].up = a; g[a].size += g[b].size; g[last[a]].next = g[b].first; last[a] = last[b];
			}
			G.one[d] = c; full[c] |= full[d]; fix[c] |= fix[d]; G.early[c] |= G.early[d]; if (G.R.of[c] < 0) G.R.of[c] = G.R.of[d]; else if (G.R.of[d] >= 0) G.R.r[end_[c]].next = G.R.of[d]; if (G.R.of[d] >= 0) end_[c] = end_[d];
			if (G.R.lo[d] < G.R.lo[c]) G.R.lo[c] = G.R.lo[d]; if (G.R.hi[d] > G.R.hi[c]) G.R.hi[c] = G.R.hi[d]; G.R.of[d] = -1; G.R.lo[d] = points; G.R.hi[d] = 0; if (G.first[d] >= 0) { int32_t q = G.first[d]; while (G.next[q] >= 0) q = G.next[q]; G.next[q] = G.first[c]; G.first[c] = G.first[d]; G.first[d] = -1; } left--;
		}
		if (!left) { saved += p->x[i].rpt + 1; memmove(t->L[k] + m, t->L[k] + m + 1, (size_t)(--t->cnt[k] - m) * sizeof(int)); m--; }
	}
	for (int32_t a = 0; a < nw; a++) if (knot_(g, a) == a) { int low = 0; for (int32_t v = g[a].first; v >= 0; v = g[v].next) if (at_[v] < low) low = at_[v]; low &= ~1; for (int32_t v = g[a].first; low && v >= 0; v = g[v].next) at_[v] -= low; }
	for (int32_t v = 0; v < nw; v++) { const int own = G.one[v] == v; t->un[v] = (uint16_t)(own ? at_[v] : 0); t->full[v] = own ? full[v] : 0; t->fix[v] = own ? fix[v] : 0; }
	for (int k = 0; k < p->nb; k++) if (!p->b[k].ns) { uint64_t *o = t->out + (size_t)k * (size_t)t->W; for (int32_t v = 0; v < nw; v++) if (G.one[v] != v && in_(o, v)) out_(o, v), put_(o, find(G.one, v)); }
	for (int32_t q = 0; q < nu; q++) t->us[q] = find(G.one, t->us[q]); for (int32_t v = 0; v < (int32_t)((size_t)p->nb * p->top); v++) if (t->node[v] >= 0) t->node[v] = find(G.one, t->node[v]);
	lives(t, l);
end:
	free(G.R.r); free(G.R.of); free(g); free(fix); return saved;
}
static int settle_in(tight *t, int tries, int16_t *by, uint64_t *l)
{
	const prog *p = t->p; const int nw = t->nw, whole = (int)p->ftop < t->lim ? (int)p->ftop : t->lim, half = t->half; int points = 0, cap = nw * 3 + 1024, ok = 0, nt = 0, ng = 0; for (int k = 0; k < p->nb; k++) points += t->cnt[k] + 1;
	room R; R.W = (points + 63) / 64; R.r = malloc((size_t)cap * sizeof *R.r); R.of = malloc((size_t)nw * 7 * 4); R.at = malloc(GPRS * 4); R.occ = malloc(GPRS * (size_t)R.W * 8); knot *g = malloc((size_t)nw * sizeof *g); uint8_t *kind_ = malloc((size_t)nw * 3); if (!R.r || !R.of || !R.at || !R.occ || !g || !kind_) goto end;
	R.nx = R.of + nw; R.lo = R.nx + nw; R.hi = R.lo + nw; int32_t *till = R.hi + nw, *todo = till + nw, *met = todo + nw, mark = 0; uint8_t *fix0 = kind_ + nw, *full0 = fix0 + nw; memcpy(fix0, t->fix, (size_t)nw); memcpy(full0, t->full, (size_t)nw);
	if (!spans(t, &R, cap, till, l, 0)) goto end; memset(met, 0, (size_t)nw * 4);	/* met: seen in the round mark */
	together(t, g);
	bounds(&R, nw, points); const int whole_only = !p->htop;	/* no half registers at all: then the lower halves speak for both */
	for (int32_t v = nw - 1; v >= 0; v--) { const int32_t a = knot_(g, v); ng += a == v; if (whole_only && t->un[v] & 1) continue; g[v].next = g[a].first; g[a].first = v; g[a].size++; int n = 0; for (int32_t s = R.of[v]; s >= 0; s = R.r[s].next) n += R.r[s].e - R.r[s].s + 1; g[a].back += n; }
	for (int32_t a = 0; a < nw; a++) if (g[a].up == a) g[a].cost = 1000 * g[a].size + 300 * (31 - __builtin_clz((unsigned)g[a].back + 1)); else kind_[a] = 3;
	for (int go = 0, few = 1; go < tries && !ok && few == 1; go++) {	/* again only if there was a place for all but one at some time */
		memset(R.occ, 0, GPRS * (size_t)R.W * 8); memset(R.at, -1, GPRS * 4); nt = 0; t->seed = (uint32_t)go * 77 + 1; ok = 1; few = nw;
		for (int32_t a = 0; a < nw; a++) if (g[a].up == a) { g[a].by = g[a].back = 0; int high = 0; for (int32_t v = g[a].first; v >= 0; v = g[v].next) high |= !allowed(full0[v], t->un[v], whole, half) || has(&t->taken, t->un[v]); if (high && t->fix[a]) { ok = 0; goto end; } kind_[a] = (uint8_t)(high ? 0 : t->fix[a] ? 2 : 1); if (high) todo[nt++] = a; if (kind_[a] == 2) lay(&R, t, g, a, 1); }
		for (int32_t a = 0; a < nw; a++) if (kind_[a] == 1) { int bad = 0; for (int32_t v = g[a].first; v >= 0 && !bad; v = g[v].next) bad = meets(&R, t->un[v], v); if (bad) todo[nt++] = a; else lay(&R, t, g, a, 1); }	/* a new order may have brought some together */
		for (int steps = tries > 1 || ng > 600 ? 300 + ng / 2 : 200 + ng / 3; nt; steps--) {
			if (nt < few) few = nt; if (!steps) { ok = 0; break; } int b = 0; for (int z = 1; z < nt; z++) { const knot *x = &g[todo[z]], *y = &g[todo[b]]; if (x->size > y->size || (x->size == y->size && x->back > y->back)) b = z; } const int32_t a = todo[b]; todo[b] = todo[--nt];	/* the big ones first */
			int lo = GPRS, hi = 0, best = GPRS, max = t->lim; int64_t bc = 1ll << 60; int up = t->lim; for (int32_t v = g[a].first; v >= 0; v = g[v].next) { const int u = t->un[v]; if (u < lo) lo = u; if (u > hi) hi = u; if (full0[v] & 2 && whole - u < up) up = whole - u; if (full0[v] & 1 && half - u < up) up = half - u; } const int step = t->full[a] & 2 ? 2 : 1;	/* up: from there on one of them is too far up */
			for (int pass = 0; pass < 2 && best == GPRS; pass++) for (int s = -(lo / step) * step; hi + s < max && s < up; s += step) {	/* first where it is free */
				int fine = 1; for (int32_t v = g[a].first; v >= 0 && fine; v = g[v].next) { const int u = t->un[v] + s; fine = !has(&t->taken, (unsigned)u) && (pass || !meets(&R, u, v)); } if (!fine) continue;
				if (!pass) { int64_t c = s != 0; if (lo + s > 0) c += !meets(&R, lo + s - 1, g[a].first); if (hi + s + 1 < max) c += !meets(&R, hi + s + 1, g[a].first); if (c < bc) bc = c, best = s; continue; }	/* where it leaves the smallest gaps */
				int nw_ = 0; mark++; int64_t c = 1000 + dice(t) % 500;	/* else where it costs least to take out those who are there */
				for (int32_t v = g[a].first; v >= 0 && c < bc; v = g[v].next) for (int32_t q = R.at[t->un[v] + s]; q >= 0 && c < bc; q = R.nx[q]) { if (!both(&R, q, v)) continue; const int32_t y = knot_(g, q); if (met[y] == mark) continue; if (t->fix[y] || nw_ == 32) { c = 1ll << 60; break; } met[y] = mark; nw_++; c += g[y].cost + 10000 * (int64_t)g[y].back; }
				if (c < bc) bc = c, best = s;
			}
			if (best == GPRS) { ok = 0; goto end; } g[a].by = best;
			for (int32_t v = g[a].first; bc >= 1000 && v >= 0; v = g[v].next) for (int32_t q = R.at[t->un[v] + best]; q >= 0;) { const int32_t y = knot_(g, q); if (!both(&R, q, v)) { q = R.nx[q]; continue; } lay(&R, t, g, y, 0); g[y].back++; todo[nt++] = y; q = R.at[t->un[v] + best]; }
			lay(&R, t, g, a, 1);
		}
	}
	for (int32_t v = 0; ok && v < nw; v++) by[v] = (int16_t)g[knot_(g, v)].by;
end:
	free(R.r); free(R.of); free(R.at); free(R.occ); free(g); free(kind_); return ok && !nt;
}
/* The same shader with at most limit registers, as a program of its own: s. org: which of p's instructions each of its own is; map: for the registers at the start of each block, where p has that value (NOWHERE16: nowhere).
 * keep: limit is what it uses now, only the copies go. 0: it does not fit, or there is nothing to gain */
static int fewer(const prog *p, int limit, int keep, int *saved, prog *s, int **org, uint16_t **map, int **redo, int *nredo)
{
	const int lim = limit * 8; int r = 0, most = 0; memset(s, 0, sizeof *s); for (int k = 0; k < p->nb; k++) if (p->seen[k] && many(p->need[k].w, GPRS / 64) > lim + 32) return 0;	/* so much only goes through */
	int work = 0, some_ = 0; for (int i = p->first; *saved && i < p->n; i++) { const ins *x = &p->x[i]; if (x->nopi) continue; work += x->rpt + 1; if (x->cat == 1 && x->nd && !x->keep && !x->into && copies(x) == x->nd && x->s[0].u < GPRS && x->d[0].u < GPRS) some_ += x->rpt + 1; } if (!some_) *saved = 0; if (keep && some_ * GLUE < work) return 0;
	tight t; memset(&t, 0, sizeof t); uint64_t *l = NULL; int16_t *by = NULL; int *R = NULL, *deep = NULL; uint8_t *quad = NULL; if (!webs(&t, p, lim)) goto end;
	size_t big = 1; for (int k = 0; k < p->nb; k++) if ((size_t)p->b[k].n > big) big = (size_t)p->b[k].n; l = malloc((size_t)t.W * 24); by = calloc((size_t)t.nw, sizeof *by); R = malloc((big + 2 * MORE) * sizeof *R); quad = calloc((size_t)p->nb, 1); deep = malloc((size_t)p->nb * sizeof(int)); if (!l || !by || !R || !quad || !deep) goto end; lives(&t, l); if (*saved && (*saved = glue(&t, l)) < 0) goto end; if (keep && *saved * GLUE < work) goto end;
	for (int k = 0; k < p->nb; k++) for (int i = p->b[k].s; i < p->b[k].s + p->b[k].n; i++) quad[k] |= (uint8_t)slopes(&p->x[i]); for (int again = 1; again;) { again = 0; for (int k = p->nb - 1; k >= 0; k--) for (int e = 0; e < p->b[k].ns; e++) { const int q = p->b[k].succ[e]; if (t.from1[q] && quad[q] && !quad[k]) quad[k] = 1, again = 1; } }
	for (int round = 0, moved = !keep; moved && round < 20; round++) { moved = 0; for (int k = 0; k < p->nb; k++) if (peak(&t, k, t.L[k], NULL, l) > lim) moved += sink(&t, k, lim - 8, quad, l); if (moved) lives(&t, l); }
	for (int k = 0; k < p->nb; k++) deep[k] = 1; for (int k = 0; k < p->nb; k++) for (int e = 0; e < p->b[k].ns; e++) for (int z = p->b[k].succ[e]; z <= k; z++) if (deep[z] < 256) deep[z] *= 4;
	for (int aim = lim;; aim -= 4) {	/* where all are taken there may be no place for a vector: then a little less */
		t.lim = aim; for (int k = 0; !keep && k < p->nb; k++) {
			int over, m = peak(&t, k, t.L[k], &over, l); for (int how = 0; m > aim && how < (t.cnt[k] > 400 ? ORDERS / 4 : ORDERS); how++) { int o, q; if (!relax(&t, k, how < 2 ? how : 2 + how / 6, R, l)) goto end; q = peak(&t, k, R, &o, l); if (q < m || (q == m && o < over)) m = q, over = o, memcpy(t.L[k], R, (size_t)t.cnt[k] * sizeof *R); if (how == 1 && m > aim + 12) break; }
			if (m > aim) { if (m > aim + HOPE || t.na == AFRESH || !afresh(&t, k, deep, l)) { WHY("too many alive", p->b[k].s, m - aim); goto end; } k = -1; most = 0; continue; } if (m > most) most = m;	/* from the start again: elsewhere there may be more now */
		}
		t.lim = lim; if (settle_in(&t, aim < lim ? TRIES : 1, by, l)) break; WHY("no place", 0, most); if (keep || aim < lim - 4) goto end;
	}
	/* the new program: each block starts with a nop that nobody writes, for the jump mark */
	size_t N = (size_t)p->first + 1, nb = (size_t)p->nb; for (int k = 0; k < p->nb; k++) N += (size_t)t.cnt[k] + 1; *s = *p; s->live = s->need = NULL; s->x = calloc(N, sizeof(ins)); s->b = malloc(nb * sizeof *s->b); s->blk = calloc(N + 1, sizeof(int)); s->in = malloc(nb * sizeof *s->in); s->seen = calloc(nb, 1); *org = malloc(N * sizeof(int)); *map = malloc(nb * GPRS * sizeof(uint16_t));
	if (!s->x || !s->b || !s->blk || !s->in || !s->seen || !*org || !*map) goto end; memset(*map, 0xff, nb * GPRS * sizeof(uint16_t)); s->ftop = p->ftop < (unsigned)lim ? p->ftop : (unsigned)lim; s->htop = p->htop < (unsigned)lim ? p->htop : (unsigned)lim; s->top = s->ftop > s->htop ? s->ftop : s->htop;
	int n = p->first; for (int k = 0; k < p->nb; k++) {
		s->b[k] = p->b[k]; s->b[k].s = n; s->b[k].n = t.cnt[k] + 1; s->blk[n] = k; (*org)[n] = -1; s->x[n].nopi = 1; s->x[n].to = -1; s->x[n].jp = p->x[p->b[k].s].jp; n++;
		for (int m = 0; m < t.cnt[k]; m++, n++) {
			const int i = t.L[k][m]; ins *x = &s->x[n]; *x = p->x[i]; s->blk[n] = k; (*org)[n] = i; int32_t q = t.at[i]; for (int j = 0; j < x->ns + x->nd; j++) { ref *f = j < x->ns ? &x->s[j] : &x->d[j - x->ns]; if (f->u >= GPRS || !f->n) continue; const int d = t.un[t.us[q]] + by[t.us[q]]; q += f->n; if (d != f->u) rename_(x, f, (unsigned)d); }
		}
		for (unsigned u = 0; u < p->top; u++) { const int32_t v = t.node[(size_t)k * p->top + u]; if (v >= 0 && has(&p->need[k], u) && in_(t.in + (size_t)k * (size_t)t.W, v)) (*map)[(size_t)k * GPRS + (unsigned)(t.un[v] + by[v])] = (uint16_t)u; }
	}
	/* where several ways meet: which of them the old one still holds there, with all that it is made from; in the order in which they come */
	for (int a = 1; a < t.na; a++) for (int z = a; z && t.again[z - 1] > t.again[z]; z--) { const int y = t.again[z]; t.again[z] = t.again[z - 1]; t.again[z - 1] = y; }
	*nredo = 0; *redo = t.na ? malloc(nb * (size_t)t.na * 2 * sizeof(int)) : NULL; if (t.na && !*redo) goto end; for (int k = 1; k < p->nb; k++) for (int a = 0; a < t.na && !t.from1[k]; a++) {
		const ins *x = &p->x[t.again[a]]; const int32_t *q = t.us + t.at[t.again[a]]; int held = 0, all = 1; if (a && t.again[a - 1] == t.again[a]) continue;
		for (int j = 0; j < x->ns + x->nd; j++) { const ref *f = j < x->ns ? &x->s[j] : &x->d[j - x->ns]; if (f->u >= GPRS) continue; for (int u = f->u; u < f->u + f->n; u++, q++) { const int in = has(&p->need[k], (unsigned)u) && t.node[(size_t)k * p->top + (size_t)u] == *q; if (j < x->ns) all &= in; else held |= in; } }
		if (held && all) (*redo)[2 * *nredo] = k, (*redo)[2 * (*nredo)++ + 1] = t.again[a];
	}
	s->n = n; r = 1;
end:
	for (int i = 0; i < t.nm; i++) free(t.m[i]); free(l); free(by); free(R); free(quad); free(deep); return r;
}

/* How many percent more cycles more waves at once are worth, by the limit reached: about half of what the times of whole passes on the 660 say (they go with the waves to the power of -0.43 and
 * with the cycles to the power of 0.65, 2026-12-29); all of it with 128. The more waves there are, the less one more brings */
static int worth_(int limit, int steps) { static const uint8_t P[] = { 4, 5, 6, 7, 10, 14, 26 }; for (int i = 0; i < (int)sizeof LIMITS; i++) if (LIMITS[i] == limit) return P[i] << (steps >> 7 & 1); return 0; }
typedef struct { prog s; int *org; uint16_t *map; int *redo, nredo, limit, front, keep, saved, had, split; } less;	/* what fewer() made: limit: 0: nothing yet, -1: it does not fit; front: units in use by the part in front; had: registers of the compiler; split: it waits so many times more often */
typedef struct { prog p; int32_t was; int state; } given;	/* the shader as the compiler wrote it, read once: state 0: not yet, or used up, 1: ready, -1: not one that can be ordered */
/* without: did not work out, but may without these steps. few: with fewer registers, for more waves at once: then it may take a little more cycles than the code of the compiler (worth_), and full, half say how many full and half registers it uses */
static int better(given *v, uint64_t *c, int n, int room, const uint32_t *table, int32_t *before, int32_t *after, int steps, int *without, less *few, int *full, int *half)
{
	prog *const p = &v->p, q, g; const prog *h = p; const int *org = NULL; const uint16_t *map = NULL; const int limit = few != NULL; int r = 0; memset(&q, 0, sizeof q); memset(&g, 0, sizeof g); int32_t was, now = 0, most_; desk d; memset(&d, 0, sizeof d); lists l; memset(&l, 0, sizeof l); int32_t *from = NULL; int *ord = NULL, *pos = NULL; word *o = NULL; uint64_t *nw = NULL; ins *mine = NULL; uint8_t *gone = NULL; set *live[2] = { NULL, NULL };
	if (!v->state) { drop(p); v->was = 0; v->state = n >= 4 && parse(p, c, n) && !p->open && explain(p, 1, &v->was) && (results(p, table), reach(p)) ? 1 : -1; } was = v->was; if (v->state < 0) goto end;
	int32_t work = 0; for (int i = p->first; i < n; i++) if (!p->x[i].nopi) work += p->x[i].rpt + 1; int idle = (was - work) * 64 >= was, trim = steps >> 2 & 1; if (!idle && !trim && !limit) goto end;	/* it hardly ever waits */
	if (!limit) most_ = was - 1, v->state = 0;	/* what follows writes into p, too */
	if (limit) {
		if (!few->limit) {	/* only if the compiler counts as this does: then nobody else uses registers that this does not know of */
			few->had = (int)(p->top + 7) / 8; int far = few->keep; for (int i = p->first; !far && i < n; i++) far = p->x[i].tex || p->x[i].ldst;	/* who never waits for memory gets nothing from more waves */
			few->limit = few->keep ? (int)(p->top + 7) / 8 : far ? below_(p) : 0; few->front = front(c, p->first); if ((*full >= 0 && (*full != (int)(p->ftop + 7) / 8 || *half != (int)(p->htop + 3) / 4)) || !few->limit || few->front > few->limit * 8 || !inside(table, (unsigned)few->limit, (p->top + 7) / 8) || !fewer(p, few->limit, few->keep, &few->saved, &few->s, &few->org, &few->map, &few->redo, &few->nredo)) few->limit = -1;
		}
		if (few->limit < 0) goto end; most_ = few->keep ? was - 1 : was + (int32_t)((int64_t)was * worth_(few->limit, steps) / 100); h = &few->s; org = few->org; map = few->map;
	}
	if (room < n) room = n; size_t most = 0; for (int k = 0; k < p->nb; k++) { if ((size_t)p->b[k].n > most) most = (size_t)p->b[k].n; if ((size_t)h->b[k].n > most) most = (size_t)h->b[k].n; } most += MORE; const size_t N = (size_t)h->n, nb = (size_t)p->nb, words = 2 * N + 2 * nb + 16;
	d.id = malloc(most * 2 * sizeof(int)); d.keep = malloc(most * 2 * sizeof *d.keep); d.g.head = malloc(most * 5 * sizeof(int32_t)); d.g.need = malloc(most); d.g.lastw = malloc(sizeof(int32_t) * UNITS * 2); mine = malloc(N * sizeof *mine); ord = malloc((N + nb * MORE) * sizeof *ord); pos = malloc(nb * sizeof *pos);
	l.L = malloc(nb * sizeof *l.L); l.cnt = calloc(nb, sizeof(int)); l.cap = malloc(nb * sizeof(int)); l.from1 = calloc(nb * 2, 1); l.more = calloc(nb, sizeof *l.more); l.last = malloc(sizeof(int32_t) * UNITS * 2); l.tmp = malloc(most * sizeof(int)); l.been = malloc(nb * sizeof *l.been); o = malloc(words * sizeof *o); from = malloc((size_t)room * sizeof *from); nw = calloc((size_t)room, 8); gone = calloc(N, 1);
	if (!d.id || !d.keep || !d.g.head || !d.g.need || !d.g.lastw || !mine || !ord || !pos || !l.L || !l.cnt || !l.cap || !l.from1 || !l.more || !l.last || !l.tmp || !l.been || !o || !from || !nw || !gone) goto end;
	d.new = d.id + most; d.other = d.keep + most;  l.new = l.from1 + nb; d.g.left = d.g.head + most; d.g.prio = d.g.left + most; d.g.list = d.g.prio + most; d.g.when = d.g.list + most; d.g.lastr = d.g.lastw + UNITS; l.lastw = l.last + UNITS; memcpy(mine, h->x, N * sizeof *mine); g = *h; g.x = mine;	/* the same program with registers of my own */
	for (int k = 0; k < p->nb; k++) for (int e = 0; e < p->b[k].ns; e++) if (l.from1[p->b[k].succ[e]] < 2) l.from1[p->b[k].succ[e]]++;
	for (int k = 0; k < p->nb; k++) { l.from1[k] = k && l.from1[k] == 1; if (has(&p->need[k], A0)) trim = 0; }	/* a0.x is loaded in the block that uses it, always */
	d.g.care = steps >> 5 & 1;
	if (limit) { g.live = g.need = NULL; const int ok = flow(&g, NULL); live[0] = g.live; live[1] = g.need; if (!ok) goto end; }
	/* less work first */
	if (trim) {
		for (int i = g.first; i < g.n; i++) if (mine[i].ul) mine[i].ul = 0, mine[i].w &= ~(1ull << 45);	/* set again at the end */
		int less = addresses(&g, l.from1, gone) + moves(&g, gone);
		for (int pass = 0, more = 1; more && pass < 4; pass++) { g.live = g.need = NULL; free(live[0]); free(live[1]); int ok = flow(&g, gone); live[0] = g.live; live[1] = g.need; if (!ok) goto end; less += more = less ? unused(&g, gone) : 0; }
		if (!less && !idle && !limit) goto end;
	}
	for (int k = 0, at = 0; k < p->nb; k++) { const block *b = &g.b[k]; l.L[k] = ord + at; l.cap[k] = b->n + MORE; at += l.cap[k]; for (int i = b->s; i < b->s + b->n; i++) if (!mine[i].nopi) l.L[k][l.cnt[k]++] = i; }
	for (int k = 0; k < p->nb; k++) l.been[k].ok = 0, l.been[k].nroot = 255;
	/* an order for each block, with what the blocks before it leave behind */
	start(&g);
	for (int k = 0; k < p->nb; k++) { const block *b = &p->b[k]; state S = g.in[k]; improve(&g, k, &l, &d, steps & 1 ? ROUNDS : 0, &S); for (int e = 0; e < b->ns; e++) if (b->succ[e] > k) carry(&g.in[b->succ[e]], &S, 0, &g.seen[b->succ[e]]); }
	if (!settle(&g, &l)) goto end;
	/* then work from behind the branches into the waits in front of them */
	if (steps & 8 && steps & 2 && p->nb <= WAYS) {
		l.dom = malloc(nb * sizeof(int)); l.fine = calloc(nb, 1); l.rd = malloc(nb * 2 * sizeof(set)); l.e = malloc(N * sizeof *l.e); l.ecap = (int)N; l.ways = calloc(nb, nb); if (!l.dom || !l.fine || !l.rd || !l.e || !l.ways || !paths(&g, &l)) goto end;
		l.wr = l.rd + nb; for (int k = 0; k < p->nb; k++) touched(&g, &l, k);
	}
	for (int pass = 0; pass < LIFTS && steps & 2; pass++) {
		int moved = 0; for (int k = p->nb - 1; k >= 0; k--) moved += lift(&g, k, &l);
		if (!moved || !settle(&g, &l)) break; for (int k = 0; k < p->nb; k++) { if (!l.new[k] || !g.seen[k]) continue; l.new[k] = 0; state S = g.in[k]; improve(&g, k, &l, &d, steps & 1, &S); } if (!settle(&g, &l)) goto end;
	}
	if (steps & 16) { d.weave = 1; for (int k = 0; k < p->nb; k++) if (g.seen[k]) { state S = g.in[k]; improve(&g, k, &l, &d, 0, &S); } if (!settle(&g, &l)) goto end; }
	int at = p->first, m = 0; for (int k = 0; k < p->nb; k++) { int w; state S = g.in[k]; if ((size_t)(m + 2 * l.cnt[k] + 2) > words) goto end; now += walk(&g, l.L[k], l.cnt[k], g.x[g.b[k].s].jp, &S, o + m, &w); pos[k] = at + m; m += w; }
	if (now <= most_ && at + m > room) { WHY("longer by", was - now, at + m - room); *without = steps & 16 ? 16 : 8; }
	if (d.g.care && now <= most_) { int more = total(&g, &l, NULL) - total(p, NULL, d.id); if (more > 0 && was - now < more * CUT && limit && !few->keep && steps & 512) few->split = more; else if (more > 0 && was - now < more * CUT) { WHY("more waits", was - now, more); *without = steps & 16 ? 16 : steps & 8 ? 8 : steps & 2 ? 2 : steps & 1; goto end; } }	/* a register chosen in one block can hold up another */
	if (now > most_ || at + m > room) goto end;
	for (int i = 0; i < at; i++) nw[i] = c[i], from[i] = -1;
	for (int j = 0; j < m; j++) {
		const word *w = &o[j]; uint64_t v; from[at + j] = w->i < 0 || !org ? w->i : org[w->i];
		if (w->i < 0) v = (uint64_t)(w->wait - 1) << 40;
		else { const ins *x = &mine[w->i]; v = x->w; if (x->to != -1) v = (v & ~0xffffffffull) | (uint32_t)(pos[p->blk[x->to]] - (at + j)); if (w->nop) v |= (uint64_t)(w->nop & 1) << 43 | (uint64_t)(w->nop >> 1) << (x->cat == 2 ? 51 : 15); }
		nw[at + j] = v | (uint64_t)(w->f & 1) << 44 | (uint64_t)w->jp << 59 | (uint64_t)(w->f >> 1) << 60;
	}
	/* (ul) stands at the last one that uses a0.x before it is loaded again */
	for (int k = 0; trim && k < p->nb; k++) {
		int last = -1; for (int j = pos[k] - at; j <= m; j++) {
			const ins *x = j < m && o[j].i >= 0 ? &mine[o[j].i] : NULL; int stop = j == m || (k + 1 < p->nb && j == pos[k + 1] - at), load = x && x->nd && x->d[0].u == A0;
			if (last >= 0 && (stop || load)) { nw[at + last] |= 1ull << 45; last = -1; } if (stop) break; if (x && touches(x->s, x->ns, &(ref){ A0, 1, 0, 0, 0, 0, 0 })) last = j, nw[at + j] &= ~(1ull << 45);
		}
	}
	/* read it again as if it were new */
	int32_t now2 = -1; int fine = parse(&q, nw, at + m); for (int j = 0; fine && j < m; j++) if (o[j].i >= 0 && (mine[o[j].i].wild || mine[o[j].i].into)) { ins *y = &q.x[at + j]; const ins *z = &mine[o[j].i]; memcpy(y->s, z->s, sizeof y->s); memcpy(y->d, z->d, sizeof y->d); y->ns = z->ns; y->nd = z->nd; y->sure = z->sure; }	/* what below() and spare() found out: same() sees to it that a0.x holds the same */
	if (!fine || !explain(&q, 0, &now2) || now2 != now) { WHY("the new code is not right", 0, now2); goto end; }
	if (l.ne) {	/* where the work stands now that runs early, in the order in which it does */
		int32_t *now_ = malloc(N * sizeof *now_); if (!now_) goto end; for (size_t i = 0; i < N; i++) now_[i] = -1; for (int j = 0; j < m; j++) if (o[j].i >= 0) now_[o[j].i] = at + j;
		int lost = 0; for (int j = 0; j < l.ne; j++) lost |= (l.e[j].now = now_[l.e[j].id]) < 0; free(now_); if (lost) goto end; qsort(l.e, (size_t)l.ne, sizeof *l.e, by_place);
	}
	q.out = p->out; if (!flow(&q, NULL)) goto end; if (!same(p, &q, from, &l, map, limit ? few->redo : NULL, limit ? few->nredo : 0)) { WHY("the new code does something else", 0, l.ne); *without = 8 | 16; goto end; }
	memcpy(c, nw, (size_t)(at + m > n ? at + m : n) * 8); r = 1; if (limit && few->keep) *full = *half = 0; else if (limit) { *full = ((int)q.ftop > few->front ? (int)q.ftop + 7 : few->front + 7) / 8; *half = (int)(q.htop + 3) / 4; }
end:
	if (before) *before = was; if (after) *after = r ? now : was;
	free(d.id); free(d.keep); free(d.g.head); free(d.g.need); free(d.g.lastw); free(d.g.e); free(mine); free(ord); free(pos); free(l.L); free(l.cnt); free(l.cap); free(l.from1); free(l.more); free(l.last); free(l.tmp); free(l.been); free(o); free(from); free(nw); free(gone); free(live[0]); free(live[1]); free(l.dom); free(l.ways); free(l.fine); free(l.rd); free(l.e); drop(&q); return r;
}
/* ---- more waves against more waits ---- */
/* With fewer registers the reads of a shader's textures may no longer all fit in at once: then it reads some, waits, and reads the others. Whether more waves make up for that depends on how long a read
 * takes, and nobody says that for the 660. So here is a small core that runs all the waves of both versions: one instruction a cycle, the empty cycles of a wave and its waits used by the others, one
 * texture read a cycle or one in four. The version with fewer registers has to be faster with short reads and with long ones, and where the reads queue */
typedef struct { int32_t len, nop; uint8_t tex, sfu, ss, sy; } beat;	/* instructions in a row, and what is behind them; ss, sy: what the first one waits for */
static int beats(const uint64_t *c, int n, beat *o)
{
	while (n && !c[n - 1]) n--; prog p; int m = 0; if (!parse(&p, c, n)) { drop(&p); return 0; }
	for (int i = p.first; i < n; i++) {
		const ins *x = &p.x[i]; const int len = x->nopi ? 0 : x->rpt + 1, nop = x->nopi ? x->rpt + 1 : x->nop, tex = reads(x), sfu = x->sfu || x->local; beat *b = m ? &o[m - 1] : NULL;
		if (!b || b->nop || b->tex || b->sfu || x->ss || x->sy) *(b = &o[m++]) = (beat){ 0, 0, 0, 0, x->ss, x->sy }; b->len += len; b->nop = nop; b->tex = (uint8_t)tex; b->sfu = (uint8_t)sfu;
	}
	drop(&p); return m;
}
static int64_t core(const beat *o, int n, int regs, int32_t time, int32_t each)
{
	struct { int64_t at, res, pick, sfu; int pc, left; } v[16]; int W = 128 / regs & ~1, live; if (W > 16) W = 16; if (W < 2) W = 2; int todo = W * 24; live = W; int64_t t = 0, unit = 0, from = 0;	/* from: after the first few rounds, which all begin at once */ memset(v, 0, sizeof v); for (int i = 0; i < W; i++) v[i].left = 1;
	while (live) {
		int b = -1; for (int i = 0; i < W; i++) if (v[i].left && (b < 0 || v[i].at < v[b].at)) b = i; if (v[b].at > t) t = v[b].at;
		for (;;) {
			if (v[b].pc == n) { v[b].pc = 0; v[b].res = v[b].pick = v[b].sfu = 0; if (todo) { if (--todo == W * 20) from = t; } else v[b].left = 0, live--; v[b].at = t; break; }
			const beat *q = &o[v[b].pc]; int64_t until = t; if (q->sy && v[b].res > until) until = v[b].res; if (q->ss && v[b].pick > until) until = v[b].pick; if (q->ss && v[b].sfu > until) until = v[b].sfu; if (until > t) { v[b].at = until; break; }
			t += q->len; if (q->tex) unit = (unit > t ? unit : t) + each, v[b].pick = unit - each, v[b].res = unit + time; if (q->sfu) v[b].sfu = t + SFU_TIME; v[b].pc++; if (q->nop) { v[b].at = t + q->nop; break; }
		}
	}
	return (t - from) * 1000 / (W * 21);
}
/* a: with fewer registers, b: as it would be otherwise */
static int pays(const uint64_t *a, int regs, const uint64_t *b, int had, int room)
{
	beat *o = malloc((size_t)room * 2 * sizeof *o), *q = o + room; int ok = 0; const int n = o ? beats(a, room, o) : 0, m = n ? beats(b, room, q) : 0;
	if (n && m) { static const int16_t T[][2] = { { 150, 1 }, { 300, 1 }, { 200, 4 } }; ok = 1; for (int i = 0; ok && i < 3; i++) ok = core(o, n, regs, T[i][0], T[i][1]) * 100 <= core(q, m, had, T[i][0], T[i][1]) * 98; }
	free(o); return ok;
}
int xpvk_order(uint64_t *c, int n, int room, const uint32_t *table, int32_t *before, int32_t *after, int *full, int *half)
{
	int32_t was = 0, now = 0, then[2] = { 0, 0 }; int r = 0, all = 0, got = -1, split = 0, f[2], h[2]; const int waves = full && xpvk_order_steps & (64 | 128), copies_ = full && xpvk_order_steps & 256; if (room < n) room = n; const size_t R = (size_t)room;
	given v; memset(&v, 0, sizeof v); less few[2]; memset(few, 0, sizeof few); uint64_t *w = waves || copies_ ? malloc(R * 24) : NULL;
#define FRESH(d) do { memcpy(d, c, (size_t)n * 8); memset((d) + n, 0, (R - (size_t)n) * 8); } while (0)
#define TRY(res, d, now_, few_, f_, h_) for (int steps = xpvk_order_steps, without; !res; steps &= ~without) { without = 0; res = better(&v, d, n, room, table, &was, now_, steps, &without, few_, f_, h_); if ((few_) != NULL || !(steps & without)) break; }	/* fewer registers that did not work out once hardly ever do with less (1 of 57), and each time costs a whole run */
	/* with registers chosen anew. k: 0: fewer of them; 1: as many as now, without the copies from one to another. Fewer of them and no copies was a third way, for shaders that got little out of the first: that
	 * took as long as the first, brought 0.07 % of the cycles, and in Super Mario Odyssey nearly every shader went through it (2026-12-30) */
	for (int k = 0; w && k < 2 && got < 0; k++) {
		uint64_t *const to = w + R * 2 * (size_t)k; int ok = 0; if (k ? !copies_ : !waves) continue;
		few[k].keep = few[k].saved = k; f[k] = *full; h[k] = *half; FRESH(to); TRY(ok, to, &then[k], &few[k], &f[k], &h[k]) if (!ok) continue; if (few[k].split) { split = 1; continue; }
		/* most shaders lose next to nothing by fewer registers, and hardly any does without the copies: then the order with the registers of the compiler need not be looked for. That is only worth
		 * its time where fewer registers leave a shader hardly better than the compiler's order: of 47 that were left with 85 to 95 % of the cycles it won for one, by 2 %. Not for the copies:
		 * without them it is better in all but 3 of 100 cases */
		const int64_t more = 100 + (k ? 0 : worth_(few[0].limit, xpvk_order_steps)), poor = USUAL * more > POOR * 100 ? USUAL * more : POOR * 100; if (!k && then[k] * 10000ll > was * poor) { all = 1; FRESH(w + R); TRY(r, w + R, &now, NULL, NULL, NULL) }
		if (!all || !r || then[k] * 100ll <= now * more) got = k;
	}
	if (got < 0 && !all) TRY(r, c, &now, NULL, NULL, NULL) else if (got >= 0 || r) memcpy(c, w + R * (size_t)(got < 0 ? 1 : 2 * got), R * 8), r = 1;
	if (split && pays(w, few[0].limit, c, few[0].had, room)) memcpy(c, w, R * 8), got = 0, r = 1;
	if (full) *full = got < 0 ? 0 : f[got], *half = got < 0 ? 0 : h[got]; if (before) *before = was; if (after) *after = got < 0 ? now : then[got];
	free(w); drop(&v.p); for (int k = 0; k < 2; k++) { drop(&few[k].s); free(few[k].org); free(few[k].map); free(few[k].redo); } return r;
#undef FRESH
#undef TRY
}
