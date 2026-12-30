// SPDX-License-Identifier: Apache-2.0
// xpvk: matrix products in vertex shaders. proj * view * model * pos is ((proj * view) * model) * pos: two products of whole matrices for every vertex, 194
// instructions, where proj * (view * (model * pos)) takes 54 (863.1's compiler for the A660, 2026-12-26). In fragment and compute shaders the compiler works out
// such products once per draw; in vertex shaders it never does. So a vertex times a product becomes one vertex times each matrix, from the inside out.
// The result differs from the other order by rounding. Shaders that must agree on a position (a depth pass and the pass that tests EQUAL against it) write the same
// product, so every use is changed, whatever else the product is used for, also when it went through variables (tested bit for bit on pairs of shaders). Not followed:
// a product handed to a function as an argument. Untouched: modules that say Invariant, products marked NoContraction ("precise"), a use in a loop that the
// product is outside of.
// mat3(view * model) * normal is changed too, if nothing else needs the product. Off: debug.vendor.xpvk.matorder=0
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { OpVectorShuffle = 79, OpVectorTimesMatrix = 144, OpMatrixTimesVector = 145, OpMatrixTimesMatrix = 146, OpLoopMerge = 246, DecInvariant = 18, DecNoContraction = 42 };

/* A module worth a look: a vertex, tessellation evaluation or geometry shader with a product of matrices in it. */
int xpvk_mat_chain(const uint32_t *w, size_t n)
{
	int vert = 0;
	for (size_t i = 5; i < n && w[i] >> 16; i += w[i] >> 16) switch (w[i] & 0xffff) {
	case SpvOpEntryPoint: if (i + 1 >= n || (w[i + 1] != 0 && w[i + 1] != 2 && w[i + 1] != 3)) return 0; vert = 1; break;
	case SpvOpDecorate: case SpvOpMemberDecorate: case SpvOpTypeVoid: if (!vert) return 0; break;
	case OpMatrixTimesMatrix: return vert;
	}
	return 0;
}

typedef struct { int store; uint32_t root; uint8_t bad, many, live; } id_info;	/* store: the last one into a variable; many: not the only one; root: the variable a pointer leads into; bad: not followed */
typedef struct { spv_mod m; spv_edit e; id_info *id; int *block, *idom, *stack, *prev; char *hit; uint32_t zero, f32, v4; } pass;	/* block, idom: by instruction, its OpLabel and that label's dominator; prev: the store before this one into the same variable; hit: 1 = v times a product, 2 = v times mat3(product) */

/* The labels a block goes on to; returns how many of them were put in `to` (up to 64) */
static int next_blocks(const spv_mod *m, int i, int *to)
{
	int n = 0; for (i++; i < m->nins; i++) {
		const uint32_t *w = m->ins[i].w; uint32_t op = SPV_OP(m->ins[i]), wc = SPV_WC(m->ins[i]);
#define TO(k) do { if ((k) < wc && w[k] < m->def_cap && m->def[w[k]] >= 0 && n < 64) to[n++] = m->def[w[k]]; } while (0)
		if (op == 249 /* Branch */) { TO(1); return n; }
		if (op == 250 /* BranchConditional */) { TO(2); TO(3); return n; }
		if (op == 251 /* Switch */) { if (wc > 100) return -1; TO(2); for (uint32_t k = 3; k < wc; k++) if (w[k] < m->def_cap && m->def[w[k]] >= 0 && SPV_OP(m->ins[m->def[w[k]]]) == SpvOpLabel) TO(k); return n; }	/* a case number that looks like a label only adds a way */
#undef TO
		if (op == SpvOpLabel || op == 56 || (op >= 252 && op <= 255) || op == 4416 || op == 5380 || op == 4448) return n;
	}
	return n;
}

/* Which block is sure to run before which, for every function (Cooper, Harvey, Kennedy; blocks in the order of the module). 0 if it did not work out. */
static int dominators(pass *p)
{
	const spv_mod *m = &p->m; int to[64], entry = -1, again = 1; for (int i = 0; i < m->nins; i++) p->idom[i] = -1;
	for (int i = m->first_fn; i < m->nins; i++) { if (SPV_OP(m->ins[i]) == SpvOpFunction) entry = -1; else if (SPV_OP(m->ins[i]) == SpvOpLabel && entry < 0) { entry = i; p->idom[i] = i; } }
	for (int round = 0; again; round++) {
		if (round > 50) return 0;
		again = 0; for (int i = m->first_fn; i < m->nins; i++) {
			if (SPV_OP(m->ins[i]) != SpvOpLabel || p->idom[i] < 0) continue;
			int n = next_blocks(m, i, to); if (n < 0) return 0;
			for (int k = 0; k < n; k++) {
				int a = to[k], b = i, x = p->idom[a]; if (x == a) continue;	/* a function's first block has none */
				if (x >= 0) { int y = b; for (int g = 0; x != y; g++) { if (g > m->nins) return 0; while (x > y) x = p->idom[x]; while (y > x) y = p->idom[y]; } } else x = b;
				if (p->idom[a] != x) { p->idom[a] = x; again = 1; }
			}
		}
	}
	return 1;
}

/* instruction a is sure to have run when b does */
static int before(pass *p, int a, int b)
{
	int x = p->block[a], y = p->block[b]; if (x < 0 || y < 0 || p->idom[y] < 0) return 0;
	if (x == y) return a < b;
	while (p->idom[y] != y) { y = p->idom[y]; if (y == x) return 1; }
	return 0;
}

static const spv_inst *type_def(pass *p, uint32_t id) { const spv_inst *d = spv_def(&p->m, id); return d && SPV_WC(*d) > 2 ? spv_def(&p->m, d->w[1]) : NULL; }

/* What a matrix id stands for: follows copies, and variables whose value at that point is sure (one store that comes first, or the last store in the same block) */
static uint32_t resolve(pass *p, uint32_t id)
{
	for (int k = 0; k < 16; k++) {
		const spv_inst *d = spv_def(&p->m, id); if (!d) return id;
		if (SPV_OP(*d) == SpvOpCopyObject) { id = d->w[3]; continue; }
		if (SPV_OP(*d) != SpvOpLoad || d->w[3] >= p->m.def_cap) return id;
		const spv_inst *v = spv_def(&p->m, d->w[3]); const id_info *x = &p->id[d->w[3]]; int at = (int)(d - p->m.ins);
		if (!v || SPV_OP(*v) != SpvOpVariable || v->w[3] != 7 /* Function */ || SPV_WC(*v) != 4 || x->bad || x->store < 0) return id;
		int st = x->store; if (x->many) while (st >= 0 && st > at) st = p->prev[st];
		if (st < 0 || (x->many && p->block[st] != p->block[at]) || !before(p, st, at) || p->m.ins[st].w[1] != d->w[3]) return id;	/* the last test: a part was written */
		id = p->m.ins[st].w[2];
	}
	return id;
}

/* The product an id stands for; NULL also for one outside of a loop that instruction `use` is in: there the product is the cheaper one */
static const spv_inst *product(pass *p, uint32_t id, int use)
{
	const spv_inst *d = spv_def(&p->m, resolve(p, id)), *e; if (!d || SPV_OP(*d) != OpMatrixTimesMatrix || SPV_WC(*d) != 5 || p->id[d->w[2]].bad) return NULL;
	for (int i = (int)(d - p->m.ins); i < use; i++) if (SPV_OP(p->m.ins[i]) == OpLoopMerge && (e = spv_def(&p->m, p->m.ins[i].w[1])) && (int)(e - p->m.ins) > use) return NULL;
	return d;
}

/* mat3(M) of a 4x4 product M: three columns of three numbers each, taken from M one by one (GLSL) or as shortened columns (HLSL). Returns the id of M. */
static uint32_t cut3(pass *p, uint32_t id, int use)
{
	const spv_inst *d = spv_def(&p->m, resolve(p, id)), *t, *x; uint32_t from = 0; if (!d || SPV_OP(*d) != SpvOpCompositeConstruct || SPV_WC(*d) != 6) return 0;
	if (!(t = spv_def(&p->m, d->w[1])) || SPV_OP(*t) != SpvOpTypeMatrix) return 0;
	for (uint32_t c = 0; c < 3; c++) {
		const spv_inst *v = spv_def(&p->m, d->w[3 + c]); if (!v) return 0;
		int one = SPV_OP(*v) == SpvOpCompositeConstruct && SPV_WC(*v) == 6, col = SPV_OP(*v) == OpVectorShuffle && SPV_WC(*v) == 8 && v->w[5] == 0 && v->w[6] == 1 && v->w[7] == 2; if (!one && !col) return 0;
		for (uint32_t r = 0; r < (one ? 3u : 1u); r++) {
			x = spv_def(&p->m, v->w[3 + r]); if (!x || SPV_OP(*x) != SpvOpCompositeExtract || SPV_WC(*x) != (one ? 6u : 5u) || x->w[4] != c || (one && x->w[5] != r) || (from && x->w[3] != from)) return 0;
			from = x->w[3];
		}
	}
	const spv_inst *q = product(p, from, use), *qt = q ? spv_def(&p->m, q->w[1]) : NULL;
	return q && p->v4 && qt && SPV_OP(*qt) == SpvOpTypeMatrix && qt->w[2] == p->v4 && qt->w[3] == 4 ? from : 0;
}

static uint32_t row_type(pass *p, const spv_inst *mt)	/* v * M has as many numbers as M has columns */
{
	const spv_inst *c = spv_def(&p->m, mt->w[2]); for (int i = p->m.first_type; c && i < p->m.first_fn; i++) if (SPV_OP(p->m.ins[i]) == SpvOpTypeVector && p->m.ins[i].w[2] == c->w[2] && p->m.ins[i].w[3] == mt->w[3]) return p->m.ins[i].w[1];
	return 0;
}

/* M * v (left: v * M), one matrix after the other; out: the id the result must have, 0 = a new one */
static uint32_t times(pass *p, spv_buf *b, int use, uint32_t M, uint32_t v, int left, uint32_t type, uint32_t out, int depth)
{
	const spv_inst *q = depth < 16 ? product(p, M, use) : NULL;
	if (q) {
		uint32_t first = left ? q->w[3] : q->w[4], second = left ? q->w[4] : q->w[3]; const spv_inst *ft = type_def(p, first);
		uint32_t t = !ft || SPV_OP(*ft) != SpvOpTypeMatrix ? 0 : left ? row_type(p, ft) : ft->w[2];	/* A * v has as many numbers as A has rows */
		if (t) return times(p, b, use, second, times(p, b, use, first, v, left, t, 0, depth + 1), left, type, out, depth + 1);
	}
	if (!out) out = spv_new_id(&p->m);
	if (left) spv_emitv(b, OpVectorTimesMatrix, 4, type, out, v, M); else spv_emitv(b, OpMatrixTimesVector, 4, type, out, M, v);
	return out;
}

/* Marks what is still needed when every use in hit[] is written the new way. A plain number taken for an id only keeps more. */
static void mark(pass *p)
{
	spv_mod *m = &p->m; int n = 0; for (uint32_t i = 0; i < m->def_cap; i++) p->id[i].live = 0;
#define NEED(x) do { uint32_t x_ = (x); if (x_ < m->def_cap && m->def[x_] >= m->first_fn && !p->id[x_].live) { p->id[x_].live = 1; p->stack[n++] = m->def[x_]; } } while (0)
	for (int i = m->first_fn; i < m->nins; i++) {
		uint32_t op = SPV_OP(m->ins[i]), wc = SPV_WC(m->ins[i]); const uint32_t *w = m->ins[i].w;
		if (op == SpvOpStore) { uint32_t r = w[1] < m->def_cap ? p->id[w[1]].root : 0; if (r && !p->id[r].bad && m->ins[m->def[r]].w[3] == 7) continue; }	/* kept by the loads of its variable */
		else if (wc > 2 && w[2] < m->def_cap && m->def[w[2]] == i && op != SpvOpFunction && op != 57 /* OpFunctionCall */ && !(op >= 227 && op <= 242) /* atomics */) continue;	/* kept by its users */
		for (uint32_t k = 1; k < wc; k++) NEED(w[k]);
	}
	while (n) {
		int i = p->stack[--n]; uint32_t op = SPV_OP(m->ins[i]), wc = SPV_WC(m->ins[i]); const uint32_t *w = m->ins[i].w;
		if (op == SpvOpCompositeExtract) wc = 4; else if (op == OpVectorShuffle) wc = 5;
		if (op == SpvOpVariable && !p->id[w[2]].bad) for (int s = p->id[w[2]].store; s >= 0; s = p->prev[s]) { NEED(m->ins[s].w[1]); NEED(m->ins[s].w[2]); }
		if (p->hit[i]) {	/* its vector, and the matrices at the ends of the product */
			int left = op == OpVectorTimesMatrix, d = 0; uint32_t ms[32]; NEED(left ? w[3] : w[4]); ms[d++] = p->hit[i] == 2 ? cut3(p, left ? w[4] : w[3], i) : left ? w[4] : w[3];
			while (d) { uint32_t M = ms[--d]; const spv_inst *q = d < 30 ? product(p, M, i) : NULL; if (q) { ms[d++] = q->w[3]; ms[d++] = q->w[4]; } else NEED(M); }
			continue;
		}
		for (uint32_t k = 1; k < wc; k++) NEED(w[k]);
	}
#undef NEED
}

int xpvk_matorder(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	pass P, *p = &P; int n = 0, cuts = 0; memset(p, 0, sizeof *p); if (spv_parse(&p->m, code, nw)) return -1;
	spv_mod *m = &p->m; spv_edit_init(&p->e, m);
	p->id = calloc(m->def_cap, sizeof *p->id); p->block = calloc(m->nins + 1, sizeof(int)); p->idom = calloc(m->nins + 1, sizeof(int)); p->stack = calloc(m->nins + 1, sizeof(int)); p->prev = calloc(m->nins + 1, sizeof(int)); p->hit = calloc(m->nins + 1, 1);
	if (!p->id || !p->block || !p->idom || !p->stack || !p->prev || !p->hit || !p->e.repl || !p->e.drop) { n = -1; goto end; }
	for (uint32_t i = 0; i < m->def_cap; i++) p->id[i].store = -1;
	for (int i = 0, bl = -1; i < m->nins; i++) {
		const uint32_t *w = m->ins[i].w; uint32_t op = SPV_OP(m->ins[i]), wc = SPV_WC(m->ins[i]);
		if (op == SpvOpFunction) bl = -1; else if (op == SpvOpLabel) bl = i;
		p->block[i] = bl;
		if (i < m->first_fn) {
			if (op == SpvOpTypeFloat && wc == 3 && w[2] == 32) p->f32 = w[1];
			if (op == SpvOpTypeVector && p->f32 && w[2] == p->f32 && w[3] == 4) p->v4 = w[1];
			if (op == SpvOpDecorate && w[2] == DecNoContraction && w[1] < m->def_cap) p->id[w[1]].bad = 1;
			if ((op == SpvOpDecorate && w[2] == DecInvariant) || (op == SpvOpMemberDecorate && wc > 3 && w[3] == DecInvariant)) goto end;
			continue;
		}
		if (op == SpvOpVariable) { p->id[w[2]].root = w[2]; continue; }
		if (op == SpvOpLoad) continue;
		if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && w[3] < m->def_cap) { p->id[w[2]].root = p->id[w[3]].root; continue; }	/* reading a part of a variable is fine */
		if (op == SpvOpStore && w[1] < m->def_cap) { if (p->id[w[1]].root) { id_info *x = &p->id[p->id[w[1]].root]; p->prev[i] = x->store; x->many |= x->store >= 0 || p->id[w[1]].root != w[1]; x->store = i; } if (w[2] < m->def_cap && p->id[w[2]].root) p->id[p->id[w[2]].root].bad = 1; continue; }
		for (uint32_t k = 1; k < wc; k++) if (w[k] < m->def_cap && p->id[w[k]].root) p->id[p->id[w[k]].root].bad = 1;	/* it goes to a function or is written in another way */
	}
	if (!dominators(p)) goto end;
	for (int i = m->first_fn; i < m->nins; i++) {
		const uint32_t *w = m->ins[i].w; uint32_t op = SPV_OP(m->ins[i]); if ((op != OpMatrixTimesVector && op != OpVectorTimesMatrix) || SPV_WC(m->ins[i]) != 5 || p->id[w[2]].bad) continue;
		uint32_t M = op == OpVectorTimesMatrix ? w[4] : w[3]; if (product(p, M, i)) { p->hit[i] = 1; n++; } else if (cut3(p, M, i)) { p->hit[i] = 2; cuts++; }
	}
	for (int again = cuts > 0; again;) {	/* mat3(M): worth it for up to two vectors, when nothing else needs M (24 instructions for each against 45 and 9) */
		again = 0; mark(p);
		for (int i = m->first_fn; i < m->nins; i++) if (p->hit[i] == 2) {
			const uint32_t *w = m->ins[i].w; const spv_inst *q = product(p, cut3(p, SPV_OP(m->ins[i]) == OpVectorTimesMatrix ? w[4] : w[3], i), i); int k = 0;
			for (int j = m->first_fn; j < m->nins; j++) if (p->hit[j] == 2) { const uint32_t *u = m->ins[j].w; k += product(p, cut3(p, SPV_OP(m->ins[j]) == OpVectorTimesMatrix ? u[4] : u[3], j), j) == q; }
			if (p->id[q->w[2]].live || k > 2) { p->hit[i] = 0; cuts--; again = 1; }
		}
		if (!cuts) break;
	}
	if (!(n += cuts)) goto end;
	if (cuts) { p->zero = spv_new_id(m); spv_emitv(&p->e.globals, SpvOpConstant, 3, p->f32, p->zero, 0); }
	for (int i = m->first_fn; i < m->nins; i++) if (p->hit[i]) {
		const uint32_t *w = m->ins[i].w; int left = SPV_OP(m->ins[i]) == OpVectorTimesMatrix; uint32_t M = left ? w[4] : w[3], v = left ? w[3] : w[4]; spv_buf *b = &p->e.repl[i];
		if (p->hit[i] == 1) { times(p, b, i, M, v, left, w[1], w[2], 0); continue; }
		uint32_t v4 = spv_new_id(m); spv_emitv(b, SpvOpCompositeConstruct, 4, p->v4, v4, v, p->zero);
		uint32_t r = times(p, b, i, cut3(p, M, i), v4, left, p->v4, 0, 0); spv_emitv(b, OpVectorShuffle, 7, w[1], w[2], r, r, 0, 1, 2);
	}
	n = spv_write(m, &p->e, out, outn) ? -1 : 1;
end:	spv_edit_free(&p->e, m); free(p->id); free(p->block); free(p->idom); free(p->stack); free(p->prev); free(p->hit); spv_free(m);
	return n;
}
