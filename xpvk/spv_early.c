// SPDX-License-Identifier: Apache-2.0
// xpvk: less to hold on to while a ray is traced. How many rays the A660 traces at once depends on the registers each of them needs (6 waves up to 21, 8 up to 16), and what the shader made before
// the ray query and reads behind it stays in registers all the way through the traversal. A shader with a surface to light holds its normal, colour, roughness and view direction, say, and from
// these makes one reflectance behind the query: 11 numbers go through where 3 would do. So here such work moves in front of the query, as far as that leaves less to hold.
//  - What moves: plain arithmetic behind the traversal whose operands are all there before the query starts, and reads of constants. It is done for every ray then, also for those that hit
//    nothing: some ten instructions, where a traversal takes thousands.
//  - How far: a cut through the values between those that are there and those who need them (stores, branches, texture reads, arithmetic with the hit), so that the numbers in the cut are the
//    fewest there can be (maximum flow). Of two such cuts the one with less to move.
// The results are the same, only made earlier. Off: debug.vendor.xpvk.rq_early=0
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { OpInitialize = 4473, OpProceed = 4477, OpExtInst = 12, OpPhi = 245, MOST = 200, INF = 1 << 28 };	/* MOST: instructions that may move for one query */
enum { VOIDED, PURE, ALIAS };	/* ALIAS: only another name for numbers that are there already */

/* plain work without a trace, whose operands are ids from word *a up to *b */
static int plain(const uint32_t *w, uint32_t glsl, uint32_t *a, uint32_t *b)
{
	uint32_t op = w[0] & 0xffff, wc = w[0] >> 16; *a = 3; *b = wc;
	switch (op) {
	case 79 /* VectorShuffle */: *b = 5; return ALIAS;
	case SpvOpCompositeExtract: *b = 4; return ALIAS;
	case SpvOpCompositeConstruct: case SpvOpCopyObject: case 127 /* FNegate */: case SpvOpBitcast: return ALIAS;
	case 82 /* CompositeInsert */: *b = 5; return PURE;
	case OpExtInst: *a = 5; return w[3] == glsl && w[4] <= 81 && w[4] != 35 && w[4] != 51 && !(w[4] >= 76 && w[4] <= 78) ? PURE : VOIDED;	/* no pointers (Modf, Frexp), no varyings (InterpolateAt...) */
	case 84: case 169: return PURE;	/* Transpose, Select */
	case 134: case 135: case 137: case 138: case 139: return VOIDED;	/* whole numbers may be divided by 0 where the shader looks first */
	}
	return (op >= 109 && op <= 116) || op == 126 || (op >= 128 && op <= 148) || (op >= 154 && op <= 191) || (op >= 194 && op <= 205) ? PURE : VOIDED;
}
/* how many half registers a value of this type takes; 0: not known */
static int size_of(const spv_mod *m, uint32_t type)
{
	const spv_inst *t = spv_def(m, type); if (!t) return 0; int k;
	switch (SPV_OP(*t)) {
	case SpvOpTypeBool: return 1;
	case SpvOpTypeInt: case SpvOpTypeFloat: return (int)(t->w[2] + 15) / 16;
	case SpvOpTypeVector: case SpvOpTypeMatrix: k = size_of(m, t->w[2]); return t->w[3] <= 4 ? k * (int)t->w[3] : 0;
	}
	return 0;
}

typedef struct { int to, next, room; } arc;	/* the arc back is the one beside it */
typedef struct { arc *a; int n, cap, *head, *seen, *queue, *by, nodes; } net;
static void link_(net *g, int u, int v, int room)
{
	if (g->n + 2 > g->cap) { int cap = g->cap ? g->cap * 2 : 1024; arc *a = realloc(g->a, (size_t)cap * sizeof *a); if (!a) { g->cap = -1; return; } g->a = a; g->cap = cap; }
	g->a[g->n] = (arc){ v, g->head[u], room }; g->head[u] = g->n++; g->a[g->n] = (arc){ u, g->head[v], 0 }; g->head[v] = g->n++;
}
/* one more way from s to t; the nodes that can be reached from s are in seen */
static int more(net *g, int s, int t)
{
	memset(g->seen, 0, (size_t)g->nodes * sizeof(int)); int h = 0, n = 0; g->queue[n++] = s; g->seen[s] = 1; g->by[s] = -1;
	while (h < n) { int u = g->queue[h++]; for (int e = g->head[u]; e >= 0; e = g->a[e].next) if (g->a[e].room > 0 && !g->seen[g->a[e].to]) { g->seen[g->a[e].to] = 1; g->by[g->a[e].to] = e; g->queue[n++] = g->a[e].to; } }
	if (!g->seen[t]) return 0; int f = INF; for (int v = t; v != s; v = g->a[g->by[v] ^ 1].to) if (g->a[g->by[v]].room < f) f = g->a[g->by[v]].room;
	for (int v = t; v != s; v = g->a[g->by[v] ^ 1].to) g->a[g->by[v]].room -= f, g->a[g->by[v] ^ 1].room += f; return f;
}

typedef struct { spv_mod m; int first, last, *blk, *start, nb, *succ, *ns, *dom; uint8_t *reach; uint32_t glsl; } fn;	/* one function: its instructions; blk: by instruction, its block; start: a block's OpLabel; succ: 8 a block */
static int block_of(const fn *f, uint32_t label) { const int i = label < f->m.def_cap ? f->m.def[label] : -1; return i > f->first && i < f->last ? f->blk[i - f->first] : -1; }
static int blocks(fn *f)
{
	const spv_mod *m = &f->m; f->nb = 0; for (int i = f->first; i < f->last; i++) { if (SPV_OP(m->ins[i]) == SpvOpLabel) f->start[f->nb++] = i; f->blk[i - f->first] = f->nb - 1; } f->start[f->nb] = f->last;
	for (int k = 0; k < f->nb; k++) {
		f->ns[k] = 0; for (int i = f->start[k]; i < f->start[k + 1]; i++) {
			const uint32_t *w = m->ins[i].w, op = w[0] & 0xffff, wc = w[0] >> 16; uint32_t a = 0, b = 0; if (op == 249) a = 1, b = 2; else if (op == 250) a = 2, b = 4; else if (op == 251) a = 2, b = wc; else continue;
			for (uint32_t j = a; j < b && j < wc; j++) { int s = block_of(f, w[j]); if (s < 0 || (op == 251 && SPV_OP(m->ins[m->def[w[j]]]) != SpvOpLabel)) { if (op == 251) continue; return 0; } if (f->ns[k] == 8) return 0; f->succ[k * 8 + f->ns[k]++] = s; }	/* a case number that looks like a label only adds a way */
		}
	}
	for (int k = 0; k < f->nb; k++) f->dom[k] = k ? -1 : 0;
	for (int again = 1, round = 0; again; round++) {	/* a block comes behind the one that dominates it */
		if (round > 60) return 0; again = 0; for (int k = 0; k < f->nb; k++) if (f->dom[k] >= 0) for (int e = 0; e < f->ns[k]; e++) { const int s = f->succ[k * 8 + e]; int x = f->dom[s], y = k; if (!s) return 0; if (x < 0) x = y; while (x != y) { while (x > y) x = f->dom[x]; while (y > x) y = f->dom[y]; } if (f->dom[s] != x) f->dom[s] = x, again = 1; }
	}
	return 1;
}
static int over(const fn *f, int a, int b) { if (f->dom[b] < 0) return 0; while (b > a) b = f->dom[b]; return a == b; }	/* block a is on every way to b */

/* For the query that starts at instruction at: 1: something is to move, those are marked with 2 in mark (by instruction) */
static int query(fn *f, int at, uint8_t *mark)
{
	const spv_mod *m = &f->m; const int home = f->blk[at - f->first], n = m->nins; const uint32_t var = m->ins[at].w[1]; int found = 0, r = 0;
	/* from where the traversal can still be reached without a new start: reach: from the block's start */
	memset(f->reach, 0, (size_t)f->nb); for (int again = 1; again;) {
		again = 0; for (int k = f->nb - 1; k >= 0; k--) {
			if (f->reach[k]) continue; int go = 1, hit = 0; for (int i = f->start[k]; i < f->start[k + 1] && go; i++) { const uint32_t *w = m->ins[i].w, op = w[0] & 0xffff; if (op == OpProceed && w[3] == var) hit = 1, go = 0; if (op == OpInitialize && w[1] == var) go = 0; }
			for (int e = 0; go && e < f->ns[k]; e++) hit |= f->reach[f->succ[k * 8 + e]]; if (hit) f->reach[k] = 1, again = 1;
		}
	}
	int *id = calloc((size_t)n, sizeof(int)), *cost = calloc((size_t)n + 1, sizeof(int)), nn = 0; uint8_t *kind = calloc((size_t)n, 4), *held = kind + n, *need = held + n; net g; memset(&g, 0, sizeof g); if (!id || !cost || !kind) goto end;	/* kind: 1: there before the query, 2: could move, 3: behind it; held: needed during the traversal anyway; need: by something that stays behind */
	/* where each instruction is */
	for (int k = 0; k < f->nb; k++) {
		if (f->dom[k] < 0) continue; const int front = over(f, k, home), back = over(f, home, k); int live = 0; for (int i = f->start[k + 1] - 1; i >= f->start[k]; i--) {
			const uint32_t *w = m->ins[i].w, op = w[0] & 0xffff; if (i == f->start[k + 1] - 1) for (int e = 0; e < f->ns[k]; e++) live |= f->reach[f->succ[k * 8 + e]];
			if (front && (k != home || i < at)) kind[i] = 1; else if (back && (k != home || i > at)) kind[i] = live ? 4 : 3; else kind[i] = 5;	/* 4: on the way through the traversal, 5: elsewhere */
			if (op == OpProceed && w[3] == var) live = 1, found |= kind[i] == 3 || kind[i] == 4, kind[i] = kind[i] == 3 ? 4 : kind[i]; if (op == OpInitialize && w[1] == var) live = 0;
		}
	}
	if (!found) goto end;
	/* what can move: from the first to the last, so that its operands are known */
	for (int i = at + 1; i < f->last; i++) {
		if (kind[i] != 3) continue; const uint32_t *w = m->ins[i].w; uint32_t a, b; int can = plain(w, f->glsl, &a, &b) != VOIDED && size_of(m, w[1]) > 0; if ((w[0] & 0xffff) == SpvOpAccessChain || (w[0] & 0xffff) == SpvOpLoad) can = mark[i] & 1, a = 3, b = (w[0] & 0xffff) == SpvOpLoad ? 4 : w[0] >> 16;
		for (uint32_t j = a; can && j < b; j++) { const int d = w[j] < m->def_cap ? m->def[w[j]] : -1; if (d < 0) can = 0; else if (d > f->first && kind[d] != 1 && kind[d] != 2) can = 0; } if (can) kind[i] = 2;
	}
	/* who needs what */
#define EACH(w, a, b, d) for (uint32_t j_ = (a); j_ < (b); j_++) for (int d = (w)[j_] < m->def_cap ? m->def[(w)[j_]] : -1; d > f->first; d = -1)
	{ const uint32_t *w = m->ins[at].w; EACH(w, 5, 8, d) held[d] = 1; }	/* the ray itself */
	for (int i = f->first + 1; i < f->last; i++) { const uint32_t *w = m->ins[i].w; if (kind[i] == 4) EACH(w, 1, w[0] >> 16, d) held[d] = 1; if (kind[i] == 3 || kind[i] == 5) EACH(w, 1, w[0] >> 16, d) need[d] = 1; }
	for (int i = f->last - 1; i > f->first; i--) if (held[i]) { const uint32_t *w = m->ins[i].w, op = w[0] & 0xffff; if (op == SpvOpCompositeConstruct || op == SpvOpCopyObject || op == 127 || op == SpvOpBitcast) EACH(w, 3, w[0] >> 16, d) held[d] = 1; }
	for (int i = f->first + 1; i < f->last; i++) {	/* made of nothing but such, by another name; and constants */
		const uint32_t *w = m->ins[i].w; uint32_t a, b; if (kind[i] != 1 && kind[i] != 2) continue; if (mark[i] & 1) { held[i] = 1; continue; } if (plain(w, f->glsl, &a, &b) != ALIAS) continue;
		int all = 1; for (uint32_t j = a; j < b; j++) { const int d = w[j] < m->def_cap ? m->def[w[j]] : -1; if (d > f->first && !held[d]) all = 0; } if (all) held[i] = 1;
	}
	/* the net: two nodes for each value, with its size between them */
	uint8_t *used = need + n; for (int i = f->first + 1; i < f->last; i++) if (kind[i] == 2) { const uint32_t *w = m->ins[i].w; uint32_t a, b; if (!plain(w, f->glsl, &a, &b)) a = 3, b = w[0] >> 16; EACH(w, a, b, d) used[d] = 1; }
	for (int i = f->first + 1; i < f->last; i++) {
		const uint32_t *w = m->ins[i].w; const int z = w[0] >> 16 > 2 && ((w[0] & 0xffff) != SpvOpLabel) ? size_of(m, w[1]) : 0;	/* 0: a pointer, an image, a label: nobody's choice */
		if (kind[i] == 2 || (kind[i] == 1 && z && (need[i] || used[i]))) id[i] = ++nn, cost[nn] = held[i] ? 0 : z;
	}
	if (!nn) goto end; g.nodes = 2 * nn + 2; g.head = malloc((size_t)g.nodes * 4 * sizeof(int)); if (!g.head) goto end; g.seen = g.head + g.nodes; g.queue = g.seen + g.nodes; g.by = g.queue + g.nodes; memset(g.head, -1, (size_t)g.nodes * sizeof(int));
	const int S = 0, T = 1; int before = 0, after = 0;
	for (int i = f->first + 1; i < f->last; i++) if (id[i]) {
		const int in = 2 * id[i], out = in + 1; link_(&g, in, out, cost[id[i]]); if (kind[i] == 1) { link_(&g, S, in, INF); before += cost[id[i]]; } if (need[i]) link_(&g, out, T, INF);
		if (kind[i] == 2) { const uint32_t *w = m->ins[i].w; uint32_t a, b; if (!plain(w, f->glsl, &a, &b)) a = 3, b = w[0] >> 16; EACH(w, a, b, d) if (id[d]) { link_(&g, 2 * id[d] + 1, in, INF); link_(&g, in, 2 * id[d], INF); } }	/* it can only go together with what it is made from */
	}
	if (g.cap < 0) goto end;
	for (int x, k = 0; (x = more(&g, S, T)); k++) if ((after += x) >= before || k > 1000) break;
	int moved = 0; for (int i = at + 1; i < f->last && after < before; i++) if (kind[i] == 2 && g.seen[2 * id[i]]) moved++, mark[i] |= 2; r = moved > 0 && moved <= MOST; if (!r) for (int i = at + 1; i < f->last; i++) mark[i] &= 1;
#ifdef EARLY_LOG
	EARLY_LOG(before, after, moved, r);
#endif
end:
	free(id); free(cost); free(kind); free(g.a); free(g.head); return r;
}
/* a constant's place in a uniform block or among the push constants, with fixed indices only, and the read of one: by instruction, 1 */
static void constants(const fn *f, uint8_t *mark)
{
	const spv_mod *m = &f->m; for (int i = f->first; i < f->last; i++) {
		const uint32_t *w = m->ins[i].w, op = w[0] & 0xffff; if (op != SpvOpAccessChain && op != SpvOpInBoundsAccessChain && op != SpvOpLoad) continue; const int d = w[3] < m->def_cap ? m->def[w[3]] : -1; if (d < 0) continue;
		if (op == SpvOpLoad) { if (d > f->first && mark[d] && (w[0] >> 16) == 4) mark[i] = 1; continue; } if (op != SpvOpAccessChain) continue;
		const spv_inst *t = spv_def(m, m->ins[d].w[1]); if (d > f->first || SPV_OP(m->ins[d]) != SpvOpVariable || !t || SPV_OP(*t) != SpvOpTypePointer || (t->w[2] != SpvScUniform && t->w[2] != SpvScPushConstant)) continue;
		if (t->w[2] == SpvScUniform && !spv_decoration(m, t->w[3], SpvDecBlock, NULL)) continue; int all = 1; uint32_t v; for (uint32_t j = 4; j < w[0] >> 16; j++) all &= spv_const_value(m, w[j], &v); mark[i] = (uint8_t)all;
	}
}
int xpvk_rq_early(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	fn f; memset(&f, 0, sizeof f); if (spv_parse(&f.m, code, nw)) return -1; spv_mod *m = &f.m; const size_t n = (size_t)m->nins; int r = 0; spv_edit e; spv_edit_init(&e, m);
	int *b = malloc((n + 2) * 13 * sizeof(int)); uint8_t *mark = calloc(n * 2 + 2, 1); if (!b || !mark) goto end; f.blk = b; f.start = b + n + 1; f.ns = f.start + n + 2; f.dom = f.ns + n; f.succ = f.dom + n; f.reach = mark + n;
	for (int i = 0; i < m->first_fn; i++) if (SPV_OP(m->ins[i]) == 11 && !strcmp((const char *)(m->ins[i].w + 2), "GLSL.std.450")) f.glsl = m->ins[i].w[1];
	for (int i = m->first_fn; i < m->nins; i++) {
		if (SPV_OP(m->ins[i]) != SpvOpFunction) continue; f.first = i; while (i < m->nins && SPV_OP(m->ins[i]) != 56 /* OpFunctionEnd */) i++; f.last = i; int at = -1; for (int k = f.first; k < f.last && at < 0; k++) if (SPV_OP(m->ins[k]) == OpInitialize) at = k; if (at < 0 || !blocks(&f)) continue;
		constants(&f, mark); if (!query(&f, at, mark)) continue; spv_buf *to = &e.repl[at]; for (int k = at + 1; k < f.last; k++) if (mark[k] & 2) spv_emit(to, SPV_OP(m->ins[k]), (int)SPV_WC(m->ins[k]) - 1, m->ins[k].w + 1), e.drop[k] = 1;
		spv_emit(to, OpInitialize, (int)SPV_WC(m->ins[at]) - 1, m->ins[at].w + 1); r = 1;
	}
	if (r && spv_write(m, &e, out, outn)) r = -1;
end:
	free(b); free(mark); spv_edit_free(&e, m); spv_free(m); return r;
}
