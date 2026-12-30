// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_KHR_fragment_shader_barycentric on the A660 (863.1).
// The 863.1 compiler accepts BaryCoordKHR / BaryCoordNoPerspKHR / PerVertexKHR on the A660 but reads whatever is in
// the registers (measured 2026-12-17, vkexttest fragment_shader_barycentric: values 3.0, -1.0, 0.24 ... that change
// from tile to tile, the three components never sum to 1). The A6xx interpolates from the hardware i/j, which the
// compiler does not hand to the shader. So pipelines whose fragment shader declares FragmentBarycentricKHR get a
// pass-through geometry shader made here:
//   - every vertex of the primitive gets (1,0,0) / (0,1,0) / (0,0,1) in two new outputs, one smooth and one
//     noperspective: interpolated by the hardware they are exactly the perspective and linear barycentrics;
//   - each PerVertexKHR input T v[3] at location L becomes three flat inputs at new locations, written by the
//     geometry shader from gl_in[0..2] at L, and copied into a private T[3] at the start of the fragment shader;
//   - the fragment shader inputs, gl_Position, clip/cull distances, point size and gl_PrimitiveID go through as they
//     are (outputs keep the fragment input's interpolation decorations, so flat inputs still take the provoking
//     vertex: the geometry shader emits the vertices in the order it gets them).
// Pipelines with their own geometry or tessellation stages, transform feedback, or a vertex shader writing
// gl_Layer / gl_ViewportIndex are left alone.
#include "xpvk.h"
#include <stdlib.h>
#include <string.h>

enum {
	OpExtension = 10, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
	OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeMatrix = 24,
	OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33, OpConstant = 43,
	OpConstantComposite = 44, OpFunction = 54, OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59,
	OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpPtrAccessChain = 67,
	OpDecorate = 71, OpMemberDecorate = 72, OpInBoundsPtrAccessChain = 70, OpCopyObject = 83, OpSelect = 169,
	OpPhi = 245, OpLabel = 248, OpReturn = 253, OpLine = 8, OpNoLine = 317, OpEmitVertex = 218,
	OpEndPrimitive = 219, OpDecorateId = 332, OpDecorateString = 5632,
	DecBlock = 2, DecBuiltIn = 11, DecNoPersp = 13, DecFlat = 14, DecCentroid = 16, DecSample = 17,
	DecLocation = 30, DecComponent = 31, DecPerVertex = 5285,
	BiPointSize = 1, BiClip = 3, BiCull = 4, BiPrimId = 7, BiLayer = 9, BiViewport = 10, BiPosition = 0,
	BiBary = 5286, BiBaryNP = 5287,
	CapGeometry = 2, CapGeomPointSize = 24, CapClip = 32, CapCull = 33, CapBary = 5284,
	ScInput = 1, ScOutput = 3, ScPrivate = 6, ModelVertex = 0, ModelFragment = 4, ModeXfb = 11,
};

typedef struct { uint32_t *w; size_t n, cap; int bad; } ob;
static void put(ob *o, const uint32_t *w, size_t n)
{
	if (o->n + n > o->cap) {
		size_t c = (o->cap ? o->cap * 2 : 512) + n;
		uint32_t *t = realloc(o->w, c * 4);
		if (!t) { o->bad = 1; return; }
		o->w = t; o->cap = c;
	}
	memcpy(o->w + o->n, w, n * 4); o->n += n;
}
#define EMIT(o, op, ...) do { uint32_t _a[] = { __VA_ARGS__ }; uint32_t _h = (uint32_t)((1 + sizeof(_a) / 4) << 16) | (op); \
	put(o, &_h, 1); put(o, _a, sizeof(_a) / 4); } while (0)

/* ---- module index ---- */
typedef struct {
	const uint32_t *w; size_t n; uint32_t bound;
	uint32_t *def;		/* global result id -> word offset */
	size_t first_fn, first_decl;
	size_t ep; uint32_t main_id;
} mod;

static int is_type(uint32_t op) { return op >= 19 && op <= 39; }
static int is_global_def(uint32_t op) { return is_type(op) || (op >= 41 && op <= 52) || op == OpVariable || op == 1; }

static int mod_index(mod *m, const uint32_t *w, size_t n, uint32_t model, const char *entry)
{
	memset(m, 0, sizeof(*m));
	if (n < 5 || w[0] != 0x07230203) return -1;
	m->w = w; m->n = n; m->bound = w[3];
	m->def = calloc(m->bound, sizeof(uint32_t));
	if (!m->def) return -1;
	for (size_t i = 5; i < n;) {
		uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
		if (!wc || i + wc > n) return -1;
		if (op == OpFunction && !m->first_fn) m->first_fn = i;
		if (!m->first_fn) {
			if (op == OpEntryPoint && w[i + 1] == model && (!entry || !strcmp((const char *)(w + i + 3), entry)) && !m->ep) { m->ep = i; m->main_id = w[i + 2]; }
			if (is_global_def(op)) {
				if (!m->first_decl) m->first_decl = i;
				uint32_t id = is_type(op) ? w[i + 1] : w[i + 2];
				if (id < m->bound) m->def[id] = (uint32_t)i;
			}
		}
		i += wc;
	}
	return m->ep && m->first_fn && m->first_decl ? 0 : -1;
}
#define W(m, id) ((m)->w + (m)->def[id])
static uint32_t const_val(const mod *m, uint32_t id) { return id < m->bound && m->def[id] && (W(m, id)[0] & 0xffff) == OpConstant ? W(m, id)[3] : 0; }
static uint32_t ptr_pointee(const mod *m, uint32_t ptype) { return ptype < m->bound && m->def[ptype] && (W(m, ptype)[0] & 0xffff) == OpTypePointer ? W(m, ptype)[3] : 0; }

/* locations consumed by a type */
static uint32_t slots(const mod *m, uint32_t t, int depth)
{
	if (t >= m->bound || !m->def[t] || depth > 8) return 1;
	const uint32_t *w = W(m, t); uint32_t op = w[0] & 0xffff;
	switch (op) {
	case OpTypeVector: {
		const uint32_t *c = W(m, w[2]);
		return c[2] == 64 && w[3] > 2 ? 2 : 1;
	}
	case OpTypeMatrix: return w[3] * slots(m, w[2], depth + 1);
	case OpTypeArray: return const_val(m, w[3]) * slots(m, w[2], depth + 1);
	case OpTypeStruct: { uint32_t s = 0; for (uint32_t k = 2; k < (w[0] >> 16); k++) s += slots(m, w[k], depth + 1); return s; }
	default: return 1;
	}
}

typedef struct {
	uint32_t var, ptype, type;
	int builtin, loc, comp, flat, noper, centroid, sample, pervertex;
	int member_builtin, member_pervertex, member_loc_end;
} fin;

#define MAX_IN 64
typedef struct {
	fin in[MAX_IN]; int nin;
	int bary, bary_np, primid;	/* indices into in[] or -1 */
	int pv[8]; int npv;
	uint32_t base;			/* first free location */
} fsinfo;

static void scan_inputs(const mod *m, fsinfo *fi)
{
	memset(fi, 0, sizeof(*fi)); fi->bary = fi->bary_np = fi->primid = -1;
	const uint32_t *w = m->w;
	uint32_t wc = w[m->ep] >> 16;
	size_t sl = strlen((const char *)(w + m->ep + 3)) / 4 + 1;
	for (uint32_t k = 3 + sl; k < wc && fi->nin < MAX_IN; k++) {
		uint32_t v = w[m->ep + k];
		if (v >= m->bound || !m->def[v]) continue;
		const uint32_t *d = W(m, v);
		if ((d[0] & 0xffff) != OpVariable || d[3] != ScInput) continue;
		fin *f = &fi->in[fi->nin++];
		memset(f, 0, sizeof(*f));
		f->var = v; f->ptype = d[1]; f->type = ptr_pointee(m, d[1]); f->builtin = -1; f->loc = -1; f->comp = -1;
	}
	for (size_t i = 5; i < m->first_decl;) {
		uint32_t c = w[i] >> 16, op = w[i] & 0xffff;
		if (op == OpDecorate)
			for (int j = 0; j < fi->nin; j++) {
				fin *f = &fi->in[j];
				if (w[i + 1] != f->var) continue;
				switch (w[i + 2]) {
				case DecBuiltIn: f->builtin = w[i + 3]; break;
				case DecLocation: f->loc = w[i + 3]; break;
				case DecComponent: f->comp = w[i + 3]; break;
				case DecFlat: f->flat = 1; break;
				case DecNoPersp: f->noper = 1; break;
				case DecCentroid: f->centroid = 1; break;
				case DecSample: f->sample = 1; break;
				case DecPerVertex: f->pervertex = 1; break;
				}
			}
		else if (op == OpMemberDecorate)
			for (int j = 0; j < fi->nin; j++) {
				fin *f = &fi->in[j];
				if (w[i + 1] != f->type) continue;
				if (w[i + 3] == DecBuiltIn) f->member_builtin = 1;
				if (w[i + 3] == DecPerVertex) f->member_pervertex = 1;
				if (w[i + 3] == DecLocation) {
					const uint32_t *st = W(m, f->type);
					uint32_t e = w[i + 4] + slots(m, st[2 + w[i + 2]], 0);
					if ((int)e > f->member_loc_end) f->member_loc_end = e;
				}
			}
		i += c;
	}
	uint32_t base = 0;
	for (int j = 0; j < fi->nin; j++) {
		fin *f = &fi->in[j];
		if (f->builtin == BiBary) fi->bary = j;
		else if (f->builtin == BiBaryNP) fi->bary_np = j;
		else if (f->builtin == BiPrimId) fi->primid = j;
		if (f->pervertex && fi->npv < 8) fi->pv[fi->npv++] = j;
		uint32_t e = 0;
		if (f->loc >= 0) {
			uint32_t t = f->type;
			if (f->pervertex && m->def[t] && (W(m, t)[0] & 0xffff) == OpTypeArray) t = W(m, t)[2];
			e = f->loc + slots(m, t, 0);
		}
		if ((uint32_t)f->member_loc_end > e) e = f->member_loc_end;
		if (e > base) base = e;
	}
	fi->base = base;
}

/* ---- vertex shader facts ---- */
typedef struct { int clip, cull, psize, bad; } vsinfo;
static void scan_vs(const mod *m, vsinfo *vi)
{
	memset(vi, 0, sizeof(*vi));
	const uint32_t *w = m->w;
	int capclip = 0, capcull = 0; uint32_t pv_struct = 0; int ps_member = -1, clip_member = -1, cull_member = -1;
	for (size_t i = 5; i < m->first_fn;) {
		uint32_t c = w[i] >> 16, op = w[i] & 0xffff;
		if (op == OpCapability) { capclip |= w[i + 1] == CapClip; capcull |= w[i + 1] == CapCull; }
		if (op == OpExecutionMode && w[i + 1] == m->main_id && w[i + 2] == ModeXfb) vi->bad = 1;
		if (op == OpMemberDecorate && w[i + 3] == DecBuiltIn) {
			uint32_t b = w[i + 4];
			if (b == BiLayer || b == BiViewport) vi->bad = 1;
			if (b == BiPosition) pv_struct = w[i + 1];
			if (b == BiPointSize) ps_member = w[i + 2];
			if (b == BiClip) clip_member = w[i + 2];
			if (b == BiCull) cull_member = w[i + 2];
		}
		if (op == OpDecorate && w[i + 2] == DecBuiltIn && (w[i + 3] == BiLayer || w[i + 3] == BiViewport)) {
			uint32_t v = w[i + 1];
			if (v < m->bound && m->def[v] && W(m, v)[3] == ScOutput) vi->bad = 1;
		}
		i += c;
	}
	if (pv_struct && m->def[pv_struct]) {
		const uint32_t *st = W(m, pv_struct);
		if (capclip && clip_member >= 0) { const uint32_t *a = W(m, st[2 + clip_member]); if ((a[0] & 0xffff) == OpTypeArray) vi->clip = const_val(m, a[3]); }
		if (capcull && cull_member >= 0) { const uint32_t *a = W(m, st[2 + cull_member]); if ((a[0] & 0xffff) == OpTypeArray) vi->cull = const_val(m, a[3]); }
	}
	/* point size: written through an access chain on the gl_PerVertex output */
	if (ps_member >= 0 && pv_struct) {
		uint32_t var = 0;
		for (uint32_t id = 1; id < m->bound; id++)
			if (m->def[id] && (W(m, id)[0] & 0xffff) == OpVariable && W(m, id)[3] == ScOutput && ptr_pointee(m, W(m, id)[1]) == pv_struct) var = id;
		for (size_t i = m->first_fn; var && i < m->n; i += w[i] >> 16) {
			uint32_t op = w[i] & 0xffff;
			if ((op == OpAccessChain || op == OpInBoundsAccessChain) && w[i + 3] == var && (w[i] >> 16) > 4 && const_val(m, w[i + 4]) == (uint32_t)ps_member) vi->psize = 1;
		}
	}
}

/* ---- the geometry shader ---- */
typedef struct {
	ob cap, hdr, dec, glob, fn;
	uint32_t next;
	uint32_t tk[64][5]; uint32_t tid[64]; int nt;	/* non-aggregate type dedup: op, operands */
	const mod *src; uint32_t *map;	/* fragment type id -> geometry type id */
} gsb;

static uint32_t gtype(gsb *g, uint32_t op, uint32_t a, uint32_t b, uint32_t c)
{
	for (int i = 0; i < g->nt; i++)
		if (g->tk[i][0] == op && g->tk[i][1] == a && g->tk[i][2] == b && g->tk[i][3] == c) return g->tid[i];
	uint32_t id = g->next++;
	switch (op) {
	case OpTypeVoid: case OpTypeBool: EMIT(&g->glob, op, id); break;
	case OpTypeInt: EMIT(&g->glob, op, id, a, b); break;
	case OpTypeFloat: EMIT(&g->glob, op, id, a); break;
	case OpTypeVector: case OpTypeMatrix: EMIT(&g->glob, op, id, a, b); break;
	case OpTypePointer: EMIT(&g->glob, op, id, a, b); break;
	case OpTypeFunction: EMIT(&g->glob, op, id, a); break;
	}
	if (g->nt < 64) { g->tk[g->nt][0] = op; g->tk[g->nt][1] = a; g->tk[g->nt][2] = b; g->tk[g->nt][3] = c; g->tid[g->nt++] = id; }
	return id;
}
static uint32_t gu32(gsb *g) { return gtype(g, OpTypeInt, 32, 0, 0); }
static uint32_t gf32(gsb *g) { return gtype(g, OpTypeFloat, 32, 0, 0); }
static uint32_t gconst_u(gsb *g, uint32_t v) { uint32_t id = g->next++; EMIT(&g->glob, OpConstant, gu32(g), id, v); return id; }
static uint32_t gconst_f(gsb *g, float v) { uint32_t id = g->next++, b; memcpy(&b, &v, 4); EMIT(&g->glob, OpConstant, gf32(g), id, b); return id; }
static uint32_t garray(gsb *g, uint32_t elem, uint32_t len) { uint32_t id = g->next++; EMIT(&g->glob, OpTypeArray, id, elem, gconst_u(g, len)); return id; }

/* copy a fragment-shader type (and the decorations that matter on struct members) */
static uint32_t gcopy(gsb *g, uint32_t t, int depth)
{
	const mod *m = g->src;
	if (t >= m->bound || !m->def[t] || depth > 8) return 0;
	if (g->map[t]) return g->map[t];
	const uint32_t *w = W(m, t); uint32_t op = w[0] & 0xffff, id = 0;
	switch (op) {
	case OpTypeBool: id = gtype(g, op, 0, 0, 0); break;
	case OpTypeInt: id = gtype(g, op, w[2], w[3], 0); break;
	case OpTypeFloat: id = gtype(g, op, w[2], 0, 0); break;
	case OpTypeVector: case OpTypeMatrix: { uint32_t e = gcopy(g, w[2], depth + 1); if (!e) return 0; id = gtype(g, op, e, w[3], 0); break; }
	case OpTypeArray: { uint32_t e = gcopy(g, w[2], depth + 1); if (!e) return 0; id = garray(g, e, const_val(m, w[3])); break; }
	case OpTypeStruct: {
		uint32_t nm = (w[0] >> 16) - 2, mem[32];
		if (nm > 32) return 0;
		for (uint32_t k = 0; k < nm; k++) if (!(mem[k] = gcopy(g, w[2 + k], depth + 1))) return 0;
		id = g->next++;
		uint32_t h = ((2 + nm) << 16) | OpTypeStruct;
		put(&g->glob, &h, 1); put(&g->glob, &id, 1); put(&g->glob, mem, nm);
		for (size_t i = 5; i < m->first_decl; i += m->w[i] >> 16) {
			const uint32_t *d = m->w + i; uint32_t dop = d[0] & 0xffff;
			if (dop == OpDecorate && d[1] == t && d[2] == DecBlock) EMIT(&g->dec, OpDecorate, id, DecBlock);
			if (dop == OpMemberDecorate && d[1] == t) {
				uint32_t k = d[3];
				if (k == DecLocation || k == DecComponent) EMIT(&g->dec, OpMemberDecorate, id, d[2], k, d[4]);
				else if (k == DecFlat || k == DecNoPersp || k == DecCentroid || k == DecSample) EMIT(&g->dec, OpMemberDecorate, id, d[2], k);
			}
		}
		break;
	}
	default: return 0;
	}
	g->map[t] = id;
	return id;
}

static uint32_t gvar(gsb *g, uint32_t type, uint32_t sc)
{
	uint32_t p = gtype(g, OpTypePointer, sc, type, 0), id = g->next++;
	EMIT(&g->glob, OpVariable, p, id, sc);
	return id;
}

static void deco_io(gsb *g, uint32_t id, const fin *f, int loc, int with_interp)
{
	if (loc >= 0) EMIT(&g->dec, OpDecorate, id, DecLocation, (uint32_t)loc);
	if (f && f->comp >= 0) EMIT(&g->dec, OpDecorate, id, DecComponent, (uint32_t)f->comp);
	if (f && with_interp) {
		if (f->flat) EMIT(&g->dec, OpDecorate, id, DecFlat);
		if (f->noper) EMIT(&g->dec, OpDecorate, id, DecNoPersp);
		if (f->centroid) EMIT(&g->dec, OpDecorate, id, DecCentroid);
		if (f->sample) EMIT(&g->dec, OpDecorate, id, DecSample);
	}
}

/* topology: 0 points, 1 lines, 2 triangles, +adjacency flag */
static int make_gs(const mod *fm, const fsinfo *fi, const vsinfo *vi, int prim, int adj, uint32_t loc_b, uint32_t loc_n,
		   const uint32_t *pv_loc, uint32_t **out, size_t *outn)
{
	static const uint32_t nin_tab[2][3] = { { 1, 2, 3 }, { 1, 4, 6 } };
	uint32_t nin = nin_tab[adj][prim], nv = prim + 1;
	gsb g; memset(&g, 0, sizeof(g)); g.next = 1; g.src = fm;
	g.map = calloc(fm->bound, sizeof(uint32_t));
	if (!g.map) return -1;
	uint32_t iface[160]; int ni = 0;
	uint32_t main_id = g.next++;
	uint32_t f32 = gf32(&g), u32 = gu32(&g), i32 = gtype(&g, OpTypeInt, 32, 1, 0);
	uint32_t v4 = gtype(&g, OpTypeVector, f32, 4, 0), v3 = gtype(&g, OpTypeVector, f32, 3, 0);
	uint32_t cidx[6]; for (uint32_t k = 0; k < 6; k++) cidx[k] = gconst_u(&g, k);

	/* gl_PerVertex in / out */
	uint32_t mem[4], nm = 0, m_ps = 0, m_clip = 0, m_cull = 0;
	mem[nm++] = v4;
	int psize = vi->psize && prim == 0;
	if (psize) { m_ps = nm; mem[nm++] = f32; }
	if (vi->clip) { m_clip = nm; mem[nm++] = garray(&g, f32, vi->clip); }
	if (vi->cull) { m_cull = nm; mem[nm++] = garray(&g, f32, vi->cull); }
	uint32_t pvs[2];
	for (int d = 0; d < 2; d++) {
		pvs[d] = g.next++;
		uint32_t h = ((2 + nm) << 16) | OpTypeStruct;
		put(&g.glob, &h, 1); put(&g.glob, &pvs[d], 1); put(&g.glob, mem, nm);
		EMIT(&g.dec, OpDecorate, pvs[d], DecBlock);
		EMIT(&g.dec, OpMemberDecorate, pvs[d], 0, DecBuiltIn, BiPosition);
		if (psize) EMIT(&g.dec, OpMemberDecorate, pvs[d], m_ps, DecBuiltIn, BiPointSize);
		if (vi->clip) EMIT(&g.dec, OpMemberDecorate, pvs[d], m_clip, DecBuiltIn, BiClip);
		if (vi->cull) EMIT(&g.dec, OpMemberDecorate, pvs[d], m_cull, DecBuiltIn, BiCull);
	}
	uint32_t gl_in = gvar(&g, garray(&g, pvs[0], nin), ScInput), gl_out = gvar(&g, pvs[1], ScOutput);
	iface[ni++] = gl_in; iface[ni++] = gl_out;
	uint32_t prim_in = 0, prim_out = 0;
	if (fi->primid >= 0) {
		prim_in = gvar(&g, i32, ScInput); prim_out = gvar(&g, i32, ScOutput);
		EMIT(&g.dec, OpDecorate, prim_in, DecBuiltIn, BiPrimId); EMIT(&g.dec, OpDecorate, prim_out, DecBuiltIn, BiPrimId);
		iface[ni++] = prim_in; iface[ni++] = prim_out;
	}
	/* pass-through of the fragment inputs */
	uint32_t uin[MAX_IN], uout[MAX_IN], utype[MAX_IN];
	for (int j = 0; j < fi->nin; j++) {
		const fin *f = &fi->in[j];
		uin[j] = 0;
		if (f->builtin >= 0 || f->member_builtin || f->pervertex) continue;
		if (f->loc < 0 && !f->member_loc_end) continue;
		uint32_t t = gcopy(&g, f->type, 0);
		if (!t) { free(g.map); return -1; }
		utype[j] = t;
		uin[j] = gvar(&g, garray(&g, t, nin), ScInput); deco_io(&g, uin[j], f, f->loc, 0);
		uout[j] = gvar(&g, t, ScOutput); deco_io(&g, uout[j], f, f->loc, 1);
		iface[ni++] = uin[j]; iface[ni++] = uout[j];
		if (ni > 150) { free(g.map); return -1; }
	}
	uint32_t bo = 0, bno = 0;
	if (fi->bary >= 0) { bo = gvar(&g, v3, ScOutput); deco_io(&g, bo, NULL, loc_b, 0); iface[ni++] = bo; }
	if (fi->bary_np >= 0) { bno = gvar(&g, v3, ScOutput); deco_io(&g, bno, NULL, loc_n, 0); EMIT(&g.dec, OpDecorate, bno, DecNoPersp); iface[ni++] = bno; }
	uint32_t pvin[8], pvout[8][3], pvt[8];
	for (int q = 0; q < fi->npv; q++) {
		const fin *f = &fi->in[fi->pv[q]];
		const uint32_t *at = W(fm, f->type);	/* T[3] */
		pvt[q] = gcopy(&g, at[2], 0);
		if (!pvt[q] || ni > 140) { free(g.map); return -1; }
		pvin[q] = gvar(&g, garray(&g, pvt[q], nin), ScInput); deco_io(&g, pvin[q], f, f->loc, 0);
		iface[ni++] = pvin[q];
		for (int k = 0; k < 3; k++) {
			pvout[q][k] = gvar(&g, pvt[q], ScOutput);
			deco_io(&g, pvout[q][k], f, pv_loc[q * 3 + k], 0);
			EMIT(&g.dec, OpDecorate, pvout[q][k], DecFlat);
			iface[ni++] = pvout[q][k];
		}
	}
	uint32_t one = gconst_f(&g, 1.0f), zero = gconst_f(&g, 0.0f), e[3];
	for (int k = 0; k < 3; k++) { e[k] = g.next++; EMIT(&g.glob, OpConstantComposite, v3, e[k], k == 0 ? one : zero, k == 1 ? one : zero, k == 2 ? one : zero); }
	uint32_t vd = gtype(&g, OpTypeVoid, 0, 0, 0), fnt = gtype(&g, OpTypeFunction, vd, 0, 0);
	uint32_t p_in_v4 = gtype(&g, OpTypePointer, ScInput, v4, 0), p_out_v4 = gtype(&g, OpTypePointer, ScOutput, v4, 0);
	uint32_t p_in_f = gtype(&g, OpTypePointer, ScInput, f32, 0), p_out_f = gtype(&g, OpTypePointer, ScOutput, f32, 0);

	/* main */
	ob *b = &g.fn;
	EMIT(b, OpFunction, vd, main_id, 0, fnt);
	EMIT(b, OpLabel, g.next++);
	for (uint32_t v = 0; v < nv; v++) {
		uint32_t ii = adj ? (prim == 2 ? 2 * v : v + 1) : v;
		uint32_t a = g.next++, l = g.next++;
		EMIT(b, OpAccessChain, p_in_v4, a, gl_in, cidx[ii], cidx[0]); EMIT(b, OpLoad, v4, l, a);
		uint32_t o = g.next++; EMIT(b, OpAccessChain, p_out_v4, o, gl_out, cidx[0]); EMIT(b, OpStore, o, l);
		if (psize) {
			a = g.next++; l = g.next++; o = g.next++;
			EMIT(b, OpAccessChain, p_in_f, a, gl_in, cidx[ii], cidx[m_ps]); EMIT(b, OpLoad, f32, l, a);
			EMIT(b, OpAccessChain, p_out_f, o, gl_out, cidx[m_ps]); EMIT(b, OpStore, o, l);
		}
		for (int cc = 0; cc < 2; cc++) {
			uint32_t n = cc ? vi->cull : vi->clip, mi = cc ? m_cull : m_clip;
			for (uint32_t k = 0; k < n && k < 6; k++) {
				a = g.next++; l = g.next++; o = g.next++;
				EMIT(b, OpAccessChain, p_in_f, a, gl_in, cidx[ii], cidx[mi], cidx[k]); EMIT(b, OpLoad, f32, l, a);
				EMIT(b, OpAccessChain, p_out_f, o, gl_out, cidx[mi], cidx[k]); EMIT(b, OpStore, o, l);
			}
		}
		if (prim_in) { l = g.next++; EMIT(b, OpLoad, i32, l, prim_in); EMIT(b, OpStore, prim_out, l); }
		for (int j = 0; j < fi->nin; j++) {
			if (!uin[j]) continue;
			a = g.next++; l = g.next++;
			EMIT(b, OpAccessChain, gtype(&g, OpTypePointer, ScInput, utype[j], 0), a, uin[j], cidx[ii]);
			EMIT(b, OpLoad, utype[j], l, a); EMIT(b, OpStore, uout[j], l);
		}
		if (bo) EMIT(b, OpStore, bo, e[v]);
		if (bno) EMIT(b, OpStore, bno, e[v]);
		for (int q = 0; q < fi->npv; q++)
			for (uint32_t k = 0; k < nv; k++) {
				uint32_t ik = adj ? (prim == 2 ? 2 * k : k + 1) : k;
				a = g.next++; l = g.next++;
				EMIT(b, OpAccessChain, gtype(&g, OpTypePointer, ScInput, pvt[q], 0), a, pvin[q], cidx[ik]);
				EMIT(b, OpLoad, pvt[q], l, a); EMIT(b, OpStore, pvout[q][k], l);
			}
		uint32_t h = (1u << 16) | OpEmitVertex; put(b, &h, 1);
	}
	uint32_t h = (1u << 16) | OpEndPrimitive; put(b, &h, 1);
	h = (1u << 16) | OpReturn; put(b, &h, 1);
	h = (1u << 16) | OpFunctionEnd; put(b, &h, 1);
	(void)u32;

	/* header */
	EMIT(&g.cap, OpCapability, CapGeometry);
	if (vi->clip) EMIT(&g.cap, OpCapability, CapClip);
	if (vi->cull) EMIT(&g.cap, OpCapability, CapCull);
	if (psize) EMIT(&g.cap, OpCapability, CapGeomPointSize);
	for (size_t i = 5; i < fm->first_decl; i += fm->w[i] >> 16) {
		uint32_t op = fm->w[i] & 0xffff, c = fm->w[i + 1];
		if (op == OpCapability && (c == 9 || c == 10 || c == 11 || c == 22 || c == 39 || c == 4436)) EMIT(&g.cap, OpCapability, c);
		if (op == OpExtension && !strcmp((const char *)(fm->w + i + 1), "SPV_KHR_16bit_storage")) put(&g.cap, fm->w + i, fm->w[i] >> 16);
	}
	EMIT(&g.hdr, 14 /* OpMemoryModel */, 0, 1);
	{
		uint32_t pre[2] = { 3 /* Geometry */, main_id };
		size_t sl = 2;	/* "main" */
		uint32_t hh = (uint32_t)((1 + 2 + sl + ni) << 16) | OpEntryPoint;
		uint32_t name[2] = { 0x6e69616d, 0 };
		put(&g.hdr, &hh, 1); put(&g.hdr, pre, 2); put(&g.hdr, name, 2); put(&g.hdr, iface, ni);
	}
	static const uint32_t in_mode[2][3] = { { 19, 20, 22 }, { 19, 21, 23 } }, out_mode[3] = { 27, 28, 29 };
	EMIT(&g.hdr, OpExecutionMode, main_id, in_mode[adj][prim]);
	EMIT(&g.hdr, OpExecutionMode, main_id, 0 /* Invocations */, 1);
	EMIT(&g.hdr, OpExecutionMode, main_id, out_mode[prim]);
	EMIT(&g.hdr, OpExecutionMode, main_id, 26 /* OutputVertices */, nv);

	ob o = { 0 };
	uint32_t hd[5] = { 0x07230203, 0x00010000, 0, g.next, 0 };
	put(&o, hd, 5);
	put(&o, g.cap.w, g.cap.n); put(&o, g.hdr.w, g.hdr.n); put(&o, g.dec.w, g.dec.n); put(&o, g.glob.w, g.glob.n); put(&o, g.fn.w, g.fn.n);
	int bad = o.bad || g.cap.bad || g.hdr.bad || g.dec.bad || g.glob.bad || g.fn.bad;
	free(g.cap.w); free(g.hdr.w); free(g.dec.w); free(g.glob.w); free(g.fn.w); free(g.map);
	if (bad) { free(o.w); return -1; }
	o.w[3] = g.next;
	*out = o.w; *outn = o.n;
	return 0;
}

/* ---- the fragment shader ---- */
static int rewrite_fs(const mod *m, const fsinfo *fi, uint32_t loc_b, uint32_t loc_n, const uint32_t *pv_loc, uint32_t **out, size_t *outn)
{
	const uint32_t *w = m->w;
	uint32_t bound = m->bound, ver = w[1];
	uint8_t *inS = calloc(bound, 1); uint32_t *nptr = calloc(bound, sizeof(uint32_t));
	if (!inS || !nptr) { free(inS); free(nptr); return -1; }
	int bad = 0;
	for (int q = 0; q < fi->npv; q++) { const fin *f = &fi->in[fi->pv[q]]; inS[f->var] = 1; nptr[f->ptype] = 1; }
	for (size_t i = m->first_fn; i < m->n && !bad; i += w[i] >> 16) {
		uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
		if ((op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain || op == OpInBoundsPtrAccessChain || op == OpCopyObject) && inS[w[i + 3]]) {
			inS[w[i + 2]] = 1; nptr[w[i + 1]] = 1;
		} else if (op == OpFunctionCall) { for (uint32_t k = 4; k < wc; k++) bad |= inS[w[i + k]] != 0; }
		else if (op == OpPhi || op == OpSelect) { for (uint32_t k = 3; k < wc; k++) bad |= w[i + k] < bound && inS[w[i + k]]; }
	}
	if (bad) { free(inS); free(nptr); return -1; }
	/* new ids */
	uint32_t u32 = 0;
	for (uint32_t id = 1; id < bound; id++)
		if (m->def[id] && (W(m, id)[0] & 0xffff) == OpTypeInt && W(m, id)[2] == 32) { u32 = id; break; }
	uint32_t new_u32 = u32 ? 0 : (u32 = bound++), c[3];
	for (int k = 0; k < 3; k++) c[k] = bound++;
	for (uint32_t id = 1; id < m->bound; id++) if (nptr[id]) nptr[id] = bound++;
	uint32_t pvv[8][3], pvptr[8], pvpp[8];
	for (int q = 0; q < fi->npv; q++) { pvptr[q] = bound++; pvpp[q] = bound++; for (int k = 0; k < 3; k++) pvv[q][k] = bound++; }

	ob o = { 0 };
	put(&o, w, 5);
	uint32_t cur_fn = 0; int after_label = 0, copied = 0;
	for (size_t i = 5; i < m->n;) {
		uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
		const uint32_t *x = w + i;
		if (i == m->first_decl) {
			if (fi->bary >= 0) EMIT(&o, OpDecorate, fi->in[fi->bary].var, DecLocation, loc_b);
			if (fi->bary_np >= 0) { EMIT(&o, OpDecorate, fi->in[fi->bary_np].var, DecLocation, loc_n); EMIT(&o, OpDecorate, fi->in[fi->bary_np].var, DecNoPersp); }
			for (int q = 0; q < fi->npv; q++) {
				const fin *f = &fi->in[fi->pv[q]];
				for (int k = 0; k < 3; k++) {
					EMIT(&o, OpDecorate, pvv[q][k], DecLocation, pv_loc[q * 3 + k]);
					if (f->comp >= 0) EMIT(&o, OpDecorate, pvv[q][k], DecComponent, (uint32_t)f->comp);
					EMIT(&o, OpDecorate, pvv[q][k], DecFlat);
				}
			}
		}
		if (i == m->first_fn) {
			if (new_u32) EMIT(&o, OpTypeInt, u32, 32, 0);
			for (int k = 0; k < 3; k++) EMIT(&o, OpConstant, u32, c[k], (uint32_t)k);
			for (uint32_t id = 1; id < m->bound; id++) if (nptr[id]) EMIT(&o, OpTypePointer, nptr[id], ScPrivate, ptr_pointee(m, id));
			for (int q = 0; q < fi->npv; q++) {
				const fin *f = &fi->in[fi->pv[q]];
				uint32_t elem = W(m, f->type)[2];
				EMIT(&o, OpTypePointer, pvptr[q], ScInput, elem);
				EMIT(&o, OpTypePointer, pvpp[q], ScPrivate, elem);
				for (int k = 0; k < 3; k++) EMIT(&o, OpVariable, pvptr[q], pvv[q][k], ScInput);
				EMIT(&o, OpVariable, nptr[f->ptype], f->var, ScPrivate);
			}
		}
		int skip = 0;
		if (op == OpCapability && x[1] == CapBary) skip = 1;
		else if (op == OpExtension && (!strcmp((const char *)(x + 1), "SPV_KHR_fragment_shader_barycentric") || !strcmp((const char *)(x + 1), "SPV_NV_fragment_shader_barycentric"))) skip = 1;
		else if ((op == OpDecorate || op == OpDecorateId || op == OpDecorateString) && i < m->first_decl) {
			for (int q = 0; q < fi->npv; q++) skip |= x[1] == fi->in[fi->pv[q]].var;
			if (op == OpDecorate && x[2] == DecBuiltIn && (x[3] == BiBary || x[3] == BiBaryNP)) skip = 1;
		} else if (op == OpVariable && !cur_fn && i < m->first_fn) {
			for (int q = 0; q < fi->npv; q++) skip |= x[2] == fi->in[fi->pv[q]].var;
		}
		if (skip) { i += wc; continue; }
		if (i == m->ep) {
			size_t sl = strlen((const char *)(x + 3)) / 4 + 1;
			ob ep = { 0 };
			put(&ep, x, 3 + sl);
			for (uint32_t k = 3 + sl; k < wc; k++) {
				int drop = 0;
				if (ver < 0x00010400) for (int q = 0; q < fi->npv; q++) drop |= x[k] == fi->in[fi->pv[q]].var;
				if (!drop) put(&ep, x + k, 1);
			}
			for (int q = 0; q < fi->npv; q++) put(&ep, pvv[q], 3);
			if (ep.bad) bad = 1;
			else { ep.w[0] = (uint32_t)(ep.n << 16) | OpEntryPoint; put(&o, ep.w, ep.n); }
			free(ep.w);
			i += wc; continue;
		}
		if (op == OpFunction) { cur_fn = x[2]; after_label = 0; }
		if (cur_fn == m->main_id && !copied) {
			if (op == OpLabel && !after_label) { after_label = 1; put(&o, x, wc); i += wc; continue; }
			if (after_label && op != OpVariable && op != OpLine && op != OpNoLine) {
				for (int q = 0; q < fi->npv; q++) {
					const fin *f = &fi->in[fi->pv[q]];
					uint32_t elem = W(m, f->type)[2];
					uint32_t pp = pvpp[q];
					for (int k = 0; k < 3; k++) {
						uint32_t ld = bound++, ac = bound++;
						EMIT(&o, OpLoad, elem, ld, pvv[q][k]);
						EMIT(&o, OpAccessChain, pp, ac, f->var, c[k]);
						EMIT(&o, OpStore, ac, ld);
					}
				}
				copied = 1;
			}
		}
		if (cur_fn && (op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain || op == OpInBoundsPtrAccessChain || op == OpCopyObject) && inS[x[2]]) {
			put(&o, x, 1); put(&o, &nptr[x[1]], 1); put(&o, x + 2, wc - 2);
		} else put(&o, x, wc);
		i += wc;
	}
	free(inS); free(nptr);
	if (bad || o.bad) { free(o.w); return -1; }
	o.w[3] = bound;
	*out = o.w; *outn = o.n;
	return 0;
}

int xp_spv_has_cap(const uint32_t *w, size_t n, uint32_t cap)
{
	if (n < 5 || w[0] != 0x07230203) return 0;
	for (size_t i = 5; i < n;) {
		uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
		if (!wc) return 0;
		if (op == OpCapability && w[i + 1] == cap) return 1;
		if (op != OpCapability && op != OpExtension && op != 11 /* OpExtInstImport */ && op != 14 && op != 0) return 0;
		i += wc;
	}
	return 0;
}

int xpvk_bary(const uint32_t *vs, size_t vsn, const char *vs_entry, const uint32_t *fs, size_t fsn, const char *fs_entry,
	      VkPrimitiveTopology topo, uint32_t **fs_out, size_t *fs_outn, uint32_t **gs_out, size_t *gs_outn)
{
	int prim, adj = 0;
	switch (topo) {
	case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: prim = 0; break;
	case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: prim = 1; break;
	case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: prim = 1; adj = 1; break;
	case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: prim = 2; adj = 1; break;
	case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return -1;
	default: prim = 2; break;
	}
	mod vm, fm; int r = -1;
	memset(&vm, 0, sizeof(vm)); memset(&fm, 0, sizeof(fm));
	fsinfo *fi = calloc(1, sizeof(*fi));
	if (!fi) return -1;
	if (mod_index(&vm, vs, vsn, ModelVertex, vs_entry) || mod_index(&fm, fs, fsn, ModelFragment, fs_entry)) goto done;
	vsinfo vi; scan_vs(&vm, &vi);
	if (vi.bad || vi.clip > 6 || vi.cull > 6) goto done;
	scan_inputs(&fm, fi);
	for (int j = 0; j < fi->nin; j++) if (fi->in[j].member_pervertex) goto done;
	for (int q = 0; q < fi->npv; q++) {
		const fin *f = &fi->in[fi->pv[q]];
		if (f->loc < 0 || !fm.def[f->type] || (W(&fm, f->type)[0] & 0xffff) != OpTypeArray) goto done;
	}
	uint32_t loc = fi->base, loc_b = 0, loc_n = 0, pv_loc[24];
	if (fi->bary >= 0) loc_b = loc++;
	if (fi->bary_np >= 0) loc_n = loc++;
	for (int q = 0; q < fi->npv; q++) {
		uint32_t s = slots(&fm, W(&fm, fi->in[fi->pv[q]].type)[2], 0);
		for (int k = 0; k < 3; k++) { pv_loc[q * 3 + k] = loc; loc += s; }
	}
	if (rewrite_fs(&fm, fi, loc_b, loc_n, pv_loc, fs_out, fs_outn)) goto done;
	if (make_gs(&fm, fi, &vi, prim, adj, loc_b, loc_n, pv_loc, gs_out, gs_outn)) { free(*fs_out); goto done; }
	r = 0;
done:
	free(vm.def); free(fm.def); free(fi);
	return r;
}

/* ======== VK_EXT_conservative_rasterization (overestimation) ========
 * The A660 has no conservative rasterization (863.1 accepts the state and ignores it: a 0.2-pixel-wide quad that
 * misses the pixel centres covers nothing, measured 2026-12-17). Pipelines that ask for overestimation get, for each
 * viewport they are drawn with, a variant with a geometry shader made here (the viewport is baked in). In window
 * coordinates each edge of the triangle moves out by the pixel semi-diagonal in its normal direction
 * (0.5 |n.x| + 0.5 |n.y|, plus the extra size): exactly the farthest the pixel square reaches across that edge. Where
 * two moved edges meet far out (sharp corners), the corner is cut across its bisector at the pixel semi-diagonal from
 * the vertex, as no pixel touching the corner reaches past that. The result, a convex hexagon (some sides empty), goes
 * out as one strip of four triangles that do not overlap, so a pixel is still drawn once per triangle; it covers every
 * pixel the triangle touches, and nothing farther than 0.21 px beyond those (corners only). Its points are written as
 * combinations of the original clip-space vertices, so depth and every attribute keep the plane of the original
 * triangle (perspective-correct ones with clip-space weights, noperspective ones with window-space weights, flat ones
 * from the provoking vertex). Degenerate triangles, ones crossing w = 0 and ones whose plane's horizon is within a
 * pixel of them are drawn as they are.
 * Where the fragment shader can be changed (one sample, cons_fs) this is better (2026-12-24, probe touch):
 *   - The A660 runs a geometry shader once per point it may send, so six points cost six runs (extbench touch: 5.4 ms,
 *     4.0 ms with three). The triangle goes out with its uncut tips, and the fragment shader drops the pixels outside the
 *     box around the triangle: what lies within the moved edges and that box is exactly what the pixel square touches.
 *     (Clip distances instead: 140 ms, the A660 cuts very slowly.) A shader that asks for early tests, with depth or
 *     stencil writes, keeps the hexagon: they would come before the box.
 *   - Points of a triangle under strong perspective can lie past the horizon of its plane, where there is no clip-space
 *     point: a third of such pixels had wrong inputs. So all points go out in window space (w = 1), perspective inputs
 *     divided by w, which is linear there; the fragment shader divides what it loads by the 1/w it gets with them.
 *   - The depth of a steep triangle leaves 0..1 between its edge and the moved one, and clipping took those pixels: the
 *     variant does not clip, the fragment shader drops pixels before the near and behind the far plane, only for
 *     triangles that reach past one. The hexagon has its points' depth held within 0..1 instead.
 * Triangles that would be culled are dropped first. */
enum {
	OpExtInstImport = 11, OpExtInst = 12, OpFNegate = 127, OpFAdd = 129, OpFSub = 131, OpFMul = 133, OpFDiv = 136,
	OpVectorTimesScalar = 142, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpFConvert = 115, OpFOrdGreaterThan = 186,
	OpFOrdLessThan = 184, OpBranchConditional = 250, OpFOrdGreaterThanEqual = 190, OpLogicalAnd = 167, OpLogicalOr = 166, OpSelectionMerge = 247, OpBranch = 249,
	GlslFAbs = 4, GlslSqrt = 31, GlslFMax = 40,
};

typedef struct {
	gsb *g; ob *b; uint32_t f32, glsl, bt;
} fx;
static uint32_t fb(fx *x, uint32_t op, uint32_t a, uint32_t c) { uint32_t r = x->g->next++; EMIT(x->b, op, x->f32, r, a, c); return r; }
static uint32_t fneg(fx *x, uint32_t a) { uint32_t r = x->g->next++; EMIT(x->b, OpFNegate, x->f32, r, a); return r; }
static uint32_t fext(fx *x, uint32_t fn, uint32_t a) { uint32_t r = x->g->next++; EMIT(x->b, OpExtInst, x->f32, r, x->glsl, fn, a); return r; }
static uint32_t fext2(fx *x, uint32_t fn, uint32_t a, uint32_t c) { uint32_t r = x->g->next++; EMIT(x->b, OpExtInst, x->f32, r, x->glsl, fn, a, c); return r; }
static uint32_t fcmp(fx *x, uint32_t op, uint32_t a, uint32_t c) { uint32_t r = x->g->next++; EMIT(x->b, op, x->bt, r, a, c); return r; }
static uint32_t land(fx *x, uint32_t a, uint32_t c) { uint32_t r = x->g->next++; EMIT(x->b, OpLogicalAnd, x->bt, r, a, c); return r; }
static uint32_t fsel(fx *x, uint32_t cnd, uint32_t a, uint32_t c) { uint32_t r = x->g->next++; EMIT(x->b, OpSelect, x->f32, r, cnd, a, c); return r; }
static uint32_t xtr(fx *x, uint32_t type, uint32_t v, uint32_t k) { uint32_t r = x->g->next++; EMIT(x->b, OpCompositeExtract, type, r, v, k); return r; }
#define MUL(a, c) fb(&X, OpFMul, a, c)
#define ADD(a, c) fb(&X, OpFAdd, a, c)
#define SUB(a, c) fb(&X, OpFSub, a, c)
#define DIV(a, c) fb(&X, OpFDiv, a, c)

/* sum_k w[k] * a[k] for a fragment-shader input type t (geometry type gt); integers and flat ones: a[prov] */
static uint32_t lerp3(gsb *g, ob *b, uint32_t t, const uint32_t *a, const uint32_t *w, const uint32_t *w16, int prov, int flat, int depth)
{
	const mod *m = g->src;
	uint32_t gt = g->map[t];
	const uint32_t *d = W(m, t); uint32_t op = d[0] & 0xffff;
	if (flat || depth > 8) return a[prov];
	if (op == OpTypeFloat || (op == OpTypeVector && (W(m, d[2])[0] & 0xffff) == OpTypeFloat)) {
		uint32_t width = op == OpTypeFloat ? d[2] : W(m, d[2])[2];
		const uint32_t *ww = width == 16 ? w16 : w;
		if (width != 32 && (width != 16 || !w16)) return a[prov];
		uint32_t r = 0;
		for (int k = 0; k < 3; k++) {
			uint32_t p = g->next++;
			if (op == OpTypeFloat) EMIT(b, OpFMul, gt, p, a[k], ww[k]); else EMIT(b, OpVectorTimesScalar, gt, p, a[k], ww[k]);
			if (r) { uint32_t s = g->next++; EMIT(b, OpFAdd, gt, s, r, p); r = s; } else r = p;
		}
		return r;
	}
	if (op == OpTypeMatrix || op == OpTypeArray || op == OpTypeStruct) {
		uint32_t n = op == OpTypeMatrix ? d[3] : op == OpTypeArray ? const_val(m, d[3]) : (d[0] >> 16) - 2;
		if (n > 64) return a[prov];
		uint32_t parts[64];
		for (uint32_t i = 0; i < n; i++) {
			uint32_t et = op == OpTypeStruct ? d[2 + i] : d[2], e[3];
			for (int k = 0; k < 3; k++) { e[k] = g->next++; EMIT(b, OpCompositeExtract, g->map[et], e[k], a[k], i); }
			int mflat = 0;
			if (op == OpTypeStruct)
				for (size_t j = 5; j < m->first_decl; j += m->w[j] >> 16)
					if ((m->w[j] & 0xffff) == OpMemberDecorate && m->w[j + 1] == t && m->w[j + 2] == i && m->w[j + 3] == DecFlat) mflat = 1;
			/* members with NoPerspective: the caller's weights are kept (the block's own qualifier rules) */
			parts[i] = lerp3(g, b, et, e, w, w16, prov, mflat, depth + 1);
		}
		uint32_t r = g->next++, h = ((3 + n) << 16) | OpCompositeConstruct;
		put(b, &h, 1); put(b, &gt, 1); put(b, &r, 1); put(b, parts, n);
		return r;
	}
	return a[prov];
}

static int has_f16(const mod *m)
{
	for (size_t i = 5; i < m->first_decl; i += m->w[i] >> 16)
		if ((m->w[i] & 0xffff) == OpTypeFloat && m->w[i + 2] == 16) return 1;
	return 0;
}

static int make_cons_gs(const mod *fm, const fsinfo *fi, const vsinfo *vi, const float *vp, float extra, int prov_last,
			int box_loc, int ext_loc, int clip, int cull, uint32_t **out, size_t *outn)
{
	gsb g; memset(&g, 0, sizeof(g)); g.next = 1; g.src = fm;
	g.map = calloc(fm->bound, sizeof(uint32_t));
	if (!g.map) return -1;
	uint32_t iface[160]; int ni = 0;
	uint32_t main_id = g.next++, glsl = g.next++;
	uint32_t f32 = gf32(&g), i32 = gtype(&g, OpTypeInt, 32, 1, 0), bt = gtype(&g, OpTypeBool, 0, 0, 0);
	uint32_t v4 = gtype(&g, OpTypeVector, f32, 4, 0);
	uint32_t cidx[6]; for (uint32_t k = 0; k < 6; k++) cidx[k] = gconst_u(&g, k);
	uint32_t mem[4], nm = 0, m_clip = 0, m_cull = 0;
	mem[nm++] = v4;
	if (vi->clip) { m_clip = nm; mem[nm++] = garray(&g, f32, vi->clip); }
	if (vi->cull) { m_cull = nm; mem[nm++] = garray(&g, f32, vi->cull); }
	uint32_t pvs[2];
	for (int d = 0; d < 2; d++) {
		pvs[d] = g.next++;
		uint32_t h = ((2 + nm) << 16) | OpTypeStruct;
		put(&g.glob, &h, 1); put(&g.glob, &pvs[d], 1); put(&g.glob, mem, nm);
		EMIT(&g.dec, OpDecorate, pvs[d], DecBlock);
		EMIT(&g.dec, OpMemberDecorate, pvs[d], 0, DecBuiltIn, BiPosition);
		if (vi->clip) EMIT(&g.dec, OpMemberDecorate, pvs[d], m_clip, DecBuiltIn, BiClip);
		if (vi->cull) EMIT(&g.dec, OpMemberDecorate, pvs[d], m_cull, DecBuiltIn, BiCull);
	}
	uint32_t gl_in = gvar(&g, garray(&g, pvs[0], 3), ScInput), gl_out = gvar(&g, pvs[1], ScOutput);
	iface[ni++] = gl_in; iface[ni++] = gl_out;
	uint32_t prim_in = 0, prim_out = 0;
	if (fi->primid >= 0) {
		prim_in = gvar(&g, i32, ScInput); prim_out = gvar(&g, i32, ScOutput);
		EMIT(&g.dec, OpDecorate, prim_in, DecBuiltIn, BiPrimId); EMIT(&g.dec, OpDecorate, prim_out, DecBuiltIn, BiPrimId);
		iface[ni++] = prim_in; iface[ni++] = prim_out;
	}
	uint32_t uin[MAX_IN], uout[MAX_IN], utype[MAX_IN];
	for (int j = 0; j < fi->nin; j++) {
		const fin *f = &fi->in[j];
		uin[j] = 0;
		if (f->builtin >= 0 || f->member_builtin) continue;
		if (f->loc < 0 && !f->member_loc_end) continue;
		uint32_t t = gcopy(&g, f->type, 0);
		if (!t || ni > 150) { free(g.map); return -1; }
		utype[j] = t;
		uin[j] = gvar(&g, garray(&g, t, 3), ScInput); deco_io(&g, uin[j], f, f->loc, 0);
		uout[j] = gvar(&g, t, ScOutput); deco_io(&g, uout[j], f, f->loc, 1);
		iface[ni++] = uin[j]; iface[ni++] = uout[j];
	}
	uint32_t box = 0, ext = 0, v3 = gtype(&g, OpTypeVector, f32, 3, 0);	/* ext: how far in front of the near and the far plane, 1/w */
	if (box_loc >= 0) { box = gvar(&g, v4, ScOutput); EMIT(&g.dec, OpDecorate, box, DecLocation, (uint32_t)box_loc); EMIT(&g.dec, OpDecorate, box, DecFlat); iface[ni++] = box; }
	if (ext_loc >= 0) { ext = gvar(&g, v3, ScOutput); EMIT(&g.dec, OpDecorate, ext, DecLocation, (uint32_t)ext_loc); iface[ni++] = ext; }
	int win = box || ext;	/* points in window space */
	uint32_t c_hx = gconst_f(&g, vp[2] * 0.5f), c_hy = gconst_f(&g, vp[3] * 0.5f);
	uint32_t c_ox = gconst_f(&g, vp[0] + vp[2] * 0.5f), c_oy = gconst_f(&g, vp[1] + vp[3] * 0.5f);
	/* 1/64 px more than the exact reach: pixels touching an edge or corner within the rasterizer's snapping */
	uint32_t c_half = gconst_f(&g, 0.5f), c_ext = gconst_f(&g, extra + 1.0f / 64);
	uint32_t c_one = gconst_f(&g, 1.0f), c_zero = gconst_f(&g, 0.0f), c_eps = gconst_f(&g, 1e-6f), c_epsa = gconst_f(&g, 1e-8f);
	uint32_t f16 = 0;
	if (has_f16(fm)) f16 = gtype(&g, OpTypeFloat, 16, 0, 0);
	uint32_t vd = gtype(&g, OpTypeVoid, 0, 0, 0), fnt = gtype(&g, OpTypeFunction, vd, 0, 0);
	uint32_t p_in_v4 = gtype(&g, OpTypePointer, ScInput, v4, 0), p_out_v4 = gtype(&g, OpTypePointer, ScOutput, v4, 0);
	uint32_t p_in_f = gtype(&g, OpTypePointer, ScInput, f32, 0), p_out_f = gtype(&g, OpTypePointer, ScOutput, f32, 0);
	/* types used by lerp3 for pointers to the inputs */
	uint32_t uptr[MAX_IN];
	for (int j = 0; j < fi->nin; j++) if (uin[j]) uptr[j] = gtype(&g, OpTypePointer, ScInput, utype[j], 0);

	ob *b = &g.fn;
	fx X = { &g, b, f32, glsl, bt };
	EMIT(b, OpFunction, vd, main_id, 0, fnt);
	EMIT(b, OpLabel, g.next++);
	uint32_t c[3], w[3], sx[3], sy[3];
	for (int k = 0; k < 3; k++) {
		uint32_t a = g.next++; c[k] = g.next++;
		EMIT(b, OpAccessChain, p_in_v4, a, gl_in, cidx[k], cidx[0]); EMIT(b, OpLoad, v4, c[k], a);
		w[k] = xtr(&X, f32, c[k], 3);
		sx[k] = ADD(MUL(DIV(xtr(&X, f32, c[k], 0), w[k]), c_hx), c_ox);
		sy[k] = ADD(MUL(DIV(xtr(&X, f32, c[k], 1), w[k]), c_hy), c_oy);
	}
	/* twice the signed area, orientation */
	uint32_t e1x = SUB(sx[1], sx[0]), e1y = SUB(sy[1], sy[0]), e2x = SUB(sx[2], sx[0]), e2y = SUB(sy[2], sy[0]);
	uint32_t area = SUB(MUL(e1x, e2y), MUL(e1y, e2x));
	uint32_t sg = fsel(&X, fcmp(&X, OpFOrdGreaterThan, area, c_zero), c_one, fneg(&X, c_one));
	uint32_t ok = land(&X, fcmp(&X, OpFOrdGreaterThan, fext(&X, GlslFAbs, area), c_epsa),
			   land(&X, fcmp(&X, OpFOrdGreaterThan, w[0], c_eps), land(&X, fcmp(&X, OpFOrdGreaterThan, w[1], c_eps), fcmp(&X, OpFOrdGreaterThan, w[2], c_eps))));
	if (cull) {	/* the side the pipeline does not draw */
		uint32_t gone = land(&X, ok, fcmp(&X, cull > 0 ? OpFOrdGreaterThan : OpFOrdLessThan, area, c_zero)), l0 = g.next++, l1 = g.next++;
		EMIT(b, OpSelectionMerge, l1, 0); EMIT(b, OpBranchConditional, gone, l0, l1);
		EMIT(b, OpLabel, l0); { uint32_t rh = (1u << 16) | OpReturn; put(b, &rh, 1); } EMIT(b, OpLabel, l1);
	}
	/* moved edges k: from vertex k to k+1, n.p = bk */
	uint32_t nx[3], ny[3], bb[3];
	for (int k = 0; k < 3; k++) {
		int k1 = (k + 1) % 3;
		uint32_t dx = SUB(sx[k1], sx[k]), dy = SUB(sy[k1], sy[k]);
		uint32_t len = fext(&X, GlslSqrt, ADD(MUL(dx, dx), MUL(dy, dy)));
		uint32_t s = DIV(sg, fext2(&X, GlslFMax, len, c_epsa));
		nx[k] = MUL(dy, s); ny[k] = MUL(fneg(&X, dx), s);
		uint32_t dlt = ADD(MUL(c_half, ADD(fext(&X, GlslFAbs, nx[k]), fext(&X, GlslFAbs, ny[k]))), c_ext);	/* c_ext: + 1/64 */
		bb[k] = ADD(ADD(MUL(nx[k], sx[k]), MUL(ny[k], sy[k])), dlt);
	}
	/* tips: where the moved edges v-1 and v meet; a tip farther than R from its vertex (sharp corners) is cut by
	 * the line across the outward bisector at R: no point of the pixel-sized neighbourhood of the corner lies beyond
	 * it. The polygon is A0 B0 A1 B1 A2 B2 (A = B where nothing is cut) */
	uint32_t px6[6], py6[6];
	uint32_t c_r = gconst_f(&g, (0.5f + extra + 1.0f / 64) * 1.41421356f + 1e-3f);
	for (int v = 0; v < 3; v++) {
		int p = (v + 2) % 3;
		uint32_t det = SUB(MUL(nx[p], ny[v]), MUL(ny[p], nx[v]));
		ok = land(&X, ok, fcmp(&X, OpFOrdGreaterThan, fext(&X, GlslFAbs, det), c_eps));
		uint32_t qx = DIV(SUB(MUL(bb[p], ny[v]), MUL(ny[p], bb[v])), det);
		uint32_t qy = DIV(SUB(MUL(nx[p], bb[v]), MUL(bb[p], nx[v])), det);
		uint32_t dx = SUB(qx, sx[v]), dy = SUB(qy, sy[v]);
		if (box) {	/* a tip farther than 65536 px (corners under 0.001 degrees): drawn as it is */
			ok = land(&X, ok, fcmp(&X, OpFOrdLessThan, fext2(&X, GlslFMax, fext(&X, GlslFAbs, dx), fext(&X, GlslFAbs, dy)), gconst_f(&g, 65536.0f)));
			px6[v] = qx; py6[v] = qy; continue;
		}
		uint32_t dist = fext(&X, GlslSqrt, ADD(MUL(dx, dx), MUL(dy, dy)));
		uint32_t cut = fcmp(&X, OpFOrdGreaterThan, dist, c_r);
		uint32_t id = DIV(c_one, fext2(&X, GlslFMax, dist, c_epsa)), bx = MUL(dx, id), by = MUL(dy, id);
		uint32_t cc = ADD(ADD(MUL(bx, sx[v]), MUL(by, sy[v])), c_r);
		for (int h = 0; h < 2; h++) {
			int k = h ? v : p;
			uint32_t dt = SUB(MUL(nx[k], by), MUL(ny[k], bx));
			dt = fsel(&X, fcmp(&X, OpFOrdGreaterThan, fext(&X, GlslFAbs, dt), c_eps), dt, c_one);
			uint32_t cx = DIV(SUB(MUL(bb[k], by), MUL(ny[k], cc)), dt), cy = DIV(SUB(MUL(nx[k], cc), MUL(bb[k], bx)), dt);
			px6[2 * v + h] = fsel(&X, cut, cx, qx); py6[2 * v + h] = fsel(&X, cut, cy, qy);
		}
	}
	int np = box ? 3 : 6;
	/* weights of each point: window-space (noperspective) and clip-space (perspective, needs the point in front) */
	uint32_t iw[3]; for (int k = 0; k < 3; k++) iw[k] = DIV(c_one, w[k]);
	uint32_t ia = DIV(c_one, area), lr[6][3], mr[6][3], Sr[6];
	for (int j = 0; j < np; j++) {
		uint32_t ax = SUB(sx[1], px6[j]), ay = SUB(sy[1], py6[j]), bx = SUB(sx[2], px6[j]), by = SUB(sy[2], py6[j]), cx = SUB(sx[0], px6[j]), cy = SUB(sy[0], py6[j]);
		lr[j][0] = MUL(SUB(MUL(ax, by), MUL(ay, bx)), ia); lr[j][1] = MUL(SUB(MUL(bx, cy), MUL(by, cx)), ia);
		lr[j][2] = SUB(SUB(c_one, lr[j][0]), lr[j][1]);
		for (int k = 0; k < 3; k++) mr[j][k] = MUL(lr[j][k], iw[k]);
		if (win) continue;
		Sr[j] = ADD(ADD(mr[j][0], mr[j][1]), mr[j][2]);
	}
	/* not ok (degenerate, crossing w = 0): the triangle as it is. A point past the horizon of the triangle's plane
	 * (thin triangles under strong perspective) has no clip-space form with w > 0: it goes out in window space with
	 * w = 1 and the screen-linear depth, its attributes from the window-space weights */
	uint32_t mu[6][3], la[6][3], mu16[6][3], front[6], zn[3];
	for (int k = 0; k < 3; k++) zn[k] = MUL(xtr(&X, f32, c[k], 2), iw[k]);
	for (int j = 0; j < np; j++) {
		if (win) {	/* mu: over w */
			for (int k = 0; k < 3; k++) { uint32_t e = k == (box ? j : j / 2) ? c_one : c_zero; la[j][k] = fsel(&X, ok, lr[j][k], e); mu[j][k] = fsel(&X, ok, mr[j][k], e); }
			continue;
		}
		front[j] = land(&X, ok, fcmp(&X, OpFOrdGreaterThan, Sr[j], c_epsa));
		for (int k = 0; k < 3; k++) {
			uint32_t e = k == j / 2 ? c_one : c_zero;
			la[j][k] = fsel(&X, ok, lr[j][k], e);
			mu[j][k] = fsel(&X, front[j], DIV(mr[j][k], Sr[j]), la[j][k]);
			if (f16) { mu16[j][k] = g.next++; EMIT(b, OpFConvert, f16, mu16[j][k], mu[j][k]); }
		}
	}
	/* attribute inputs, loaded once */
	uint32_t ua[MAX_IN][3];
	for (int j = 0; j < fi->nin; j++) {
		if (!uin[j]) continue;
		for (int k = 0; k < 3; k++) { uint32_t a = g.next++; ua[j][k] = g.next++; EMIT(b, OpAccessChain, uptr[j], a, uin[j], cidx[k]); EMIT(b, OpLoad, utype[j], ua[j][k], a); }
	}
	int prov = prov_last ? 2 : 0;
	/* the convex polygon as a strip: P0 P1 P5 P2 P4 P3 (cut-free corners give empty triangles) */
	static const int order[6] = { 0, 1, 5, 2, 4, 3 };
	uint32_t boxv = 0, inside = 0;
	for (int k = 0; k < 3 && win && clip; k++) {	/* nothing of the triangle itself is to be clipped */
		uint32_t z = xtr(&X, f32, c[k], 2), t = land(&X, fcmp(&X, OpFOrdGreaterThanEqual, z, c_zero), fcmp(&X, OpFOrdGreaterThanEqual, w[k], z));
		inside = inside ? land(&X, inside, t) : t;
	}
	if (box) {
		uint32_t mm[4], reach = ADD(c_half, c_ext), big = gconst_f(&g, 1e9f), nbig = gconst_f(&g, -1e9f);
		for (int q = 0; q < 4; q++) { const uint32_t *t = q & 1 ? sy : sx; uint32_t fn = q < 2 ? 37 : 40, e = fext2(&X, fn, fext2(&X, fn, t[0], t[1]), t[2]); mm[q] = fsel(&X, ok, q < 2 ? SUB(e, reach) : ADD(e, reach), q < 2 ? nbig : big); }	/* FMin, FMax */
		boxv = g.next++; EMIT(b, OpCompositeConstruct, v4, boxv, mm[0], mm[1], mm[2], mm[3]);
	}
	for (int oi = 0; oi < np; oi++) {
		int v = box ? oi : order[oi];
		uint32_t r = win ? c[box ? v : v / 2] : 0;
		for (int k = 0; k < 3 && !win; k++) {
			uint32_t t = g.next++; EMIT(b, OpVectorTimesScalar, v4, t, c[k], mu[v][k]);
			if (r) { uint32_t s2 = g.next++; EMIT(b, OpFAdd, v4, s2, r, t); r = s2; } else r = t;
		}
		{	/* past the horizon: window-space position */
			uint32_t wxn = DIV(SUB(px6[v], c_ox), c_hx), wyn = DIV(SUB(py6[v], c_oy), c_hy);
			uint32_t wz = ADD(ADD(MUL(zn[0], la[v][0]), MUL(zn[1], la[v][1])), MUL(zn[2], la[v][2]));
			if (inside && !box) wz = fsel(&X, inside, fext2(&X, GlslFMax, fext2(&X, 37, wz, c_one), c_zero), wz);
			uint32_t wp = g.next++; EMIT(b, OpCompositeConstruct, v4, wp, wxn, wyn, wz, c_one);
			uint32_t fr = 0; if (!win) { fr = g.next++; EMIT(b, OpCompositeConstruct, gtype(&g, OpTypeVector, bt, 4, 0), fr, front[v], front[v], front[v], front[v]); }
			uint32_t sel = g.next++; if (win) sel = wp; else EMIT(b, OpSelect, v4, sel, fr, r, wp);
			/* not ok at all: the original vertex (mu = e, and r is that) */
			uint32_t okv = g.next++; EMIT(b, OpCompositeConstruct, gtype(&g, OpTypeVector, bt, 4, 0), okv, ok, ok, ok, ok);
			uint32_t sel2 = g.next++; EMIT(b, OpSelect, v4, sel2, okv, sel, r);
			r = sel2;
		}
		uint32_t o = g.next++; EMIT(b, OpAccessChain, p_out_v4, o, gl_out, cidx[0]); EMIT(b, OpStore, o, r);
		for (int cc = 0; cc < 2; cc++) {
			uint32_t n = cc ? vi->cull : vi->clip, mi = cc ? m_cull : m_clip;
			for (uint32_t q = 0; q < n && q < 6; q++) {
				uint32_t vals[3];
				for (int k = 0; k < 3; k++) { uint32_t a = g.next++; vals[k] = g.next++; EMIT(b, OpAccessChain, p_in_f, a, gl_in, cidx[k], cidx[mi], cidx[q]); EMIT(b, OpLoad, f32, vals[k], a); }
				uint32_t s2 = ADD(ADD(MUL(vals[0], mu[v][0]), MUL(vals[1], mu[v][1])), MUL(vals[2], mu[v][2]));
				o = g.next++; EMIT(b, OpAccessChain, p_out_f, o, gl_out, cidx[mi], cidx[q]); EMIT(b, OpStore, o, s2);
			}
		}
		if (prim_in) { uint32_t l = g.next++; EMIT(b, OpLoad, i32, l, prim_in); EMIT(b, OpStore, prim_out, l); }
		if (box) EMIT(b, OpStore, box, boxv);
		if (ext) {
			uint32_t e = g.next++, z = xtr(&X, f32, r, 2), n = c_one, fa = c_one;
			if (box && clip) { n = fsel(&X, inside, c_one, z); fa = fsel(&X, inside, c_one, SUB(xtr(&X, f32, r, 3), z)); }
			EMIT(b, OpCompositeConstruct, v3, e, n, fa, ADD(ADD(mu[v][0], mu[v][1]), mu[v][2])); EMIT(b, OpStore, ext, e);
		}
		for (int j = 0; j < fi->nin; j++) {
			if (!uin[j]) continue;
			const fin *f = &fi->in[j];
			const uint32_t *ww = f->noper ? la[v] : mu[v];
			uint32_t val = lerp3(&g, b, f->type, ua[j], ww, f16 && !f->noper && !win ? mu16[v] : NULL, prov, f->flat, 0);
			EMIT(b, OpStore, uout[j], val);
		}
		uint32_t h = (1u << 16) | OpEmitVertex; put(b, &h, 1);
	}
	uint32_t h = (1u << 16) | OpEndPrimitive; put(b, &h, 1);
	h = (1u << 16) | OpReturn; put(b, &h, 1);
	h = (1u << 16) | OpFunctionEnd; put(b, &h, 1);

	EMIT(&g.cap, OpCapability, CapGeometry);
	if (vi->clip) EMIT(&g.cap, OpCapability, CapClip);
	if (vi->cull) EMIT(&g.cap, OpCapability, CapCull);
	for (size_t i = 5; i < fm->first_decl; i += fm->w[i] >> 16) {
		uint32_t op = fm->w[i] & 0xffff, cp = fm->w[i + 1];
		if (op == OpCapability && (cp == 9 || cp == 10 || cp == 11 || cp == 22 || cp == 39 || cp == 4436)) EMIT(&g.cap, OpCapability, cp);
		if (op == OpExtension && !strcmp((const char *)(fm->w + i + 1), "SPV_KHR_16bit_storage")) put(&g.cap, fm->w + i, fm->w[i] >> 16);
	}
	{
		uint32_t hh = (6u << 16) | OpExtInstImport, nm4[4] = { 0x4c534c47, 0x6474732e, 0x3035342e, 0 };	/* "GLSL.std.450" */
		put(&g.hdr, &hh, 1); put(&g.hdr, &glsl, 1); put(&g.hdr, nm4, 4);
	}
	EMIT(&g.hdr, 14, 0, 1);
	{
		uint32_t pre[2] = { 3, main_id }, name[2] = { 0x6e69616d, 0 };
		uint32_t hh = (uint32_t)((1 + 2 + 2 + ni) << 16) | OpEntryPoint;
		put(&g.hdr, &hh, 1); put(&g.hdr, pre, 2); put(&g.hdr, name, 2); put(&g.hdr, iface, ni);
	}
	EMIT(&g.hdr, OpExecutionMode, main_id, 22);
	EMIT(&g.hdr, OpExecutionMode, main_id, 0, 1);
	EMIT(&g.hdr, OpExecutionMode, main_id, 29);
	EMIT(&g.hdr, OpExecutionMode, main_id, 26, (uint32_t)np);

	ob o = { 0 };
	uint32_t hd[5] = { 0x07230203, 0x00010000, 0, g.next, 0 };
	put(&o, hd, 5);
	put(&o, g.cap.w, g.cap.n); put(&o, g.hdr.w, g.hdr.n); put(&o, g.dec.w, g.dec.n); put(&o, g.glob.w, g.glob.n); put(&o, g.fn.w, g.fn.n);
	int bad = o.bad || g.cap.bad || g.hdr.bad || g.dec.bad || g.glob.bad || g.fn.bad;
	free(g.cap.w); free(g.hdr.w); free(g.dec.w); free(g.glob.w); free(g.fn.w); free(g.map);
	if (bad) { free(o.w); return -1; }
	o.w[3] = g.next;
	*out = o.w; *outn = o.n;
	return 0;
}

/* The fragment shader for points in window space. *box_loc >= 0: with a new entry point where pixels outside the box of
 * that input (and, with clip, outside the depth range) end, the others call the old one; those whose neighbours may need
 * them for derivatives go on as helpers. *ext_loc >= 0: perspective inputs come divided by w, their loads are followed by
 * the division by the 1/w in that input. early: depth or stencil may be 1 tested, 2 written before a shader that asks for it. -1: a shader this is not possible or not the same for */
static int cons_fs(const mod *m, const fsinfo *fi, uint32_t loc, int clip, int early, int *box_loc, int *ext_loc, uint32_t **out, size_t *outn)
{
	enum { Smooth = 1, Coord = 2, CoordV = 4 };	/* a pointer into a perspective input; into gl_FragCoord; its value */
	const uint32_t *w = m->w; uint32_t next = m->bound, eps = 0, f32 = 0, v4 = 0, bt = 0, fc = 0; int quad = 0, has_cap = 0, has_ext = 0, r = -1;
	uint8_t *is = calloc(m->bound, 1); if (!is) return -1;
	ob o = { 0 }, dec = { 0 }, glob = { 0 }, f = { 0 }; int persp = 0, kill = 1; *box_loc = *ext_loc = -1;
	for (int j = 0; j < fi->nin; j++) {
		const fin *x = &fi->in[j];
		if (x->builtin == 15) { fc = x->var; is[fc] = Coord; continue; }
		if (x->builtin >= 0) continue;
		if (x->member_builtin || x->member_loc_end || x->loc < 0) goto out;
		if (!x->flat && !x->noper) { is[x->var] = Smooth; persp = 1; }
	}
	for (size_t i = 5; i < m->n; i += w[i] >> 16) {
		uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
#define IS(k) (w[i + (k)] < m->bound ? is[w[i + (k)]] : 0)
		switch (op) {
		case OpEntryPoint: eps++; break;
		case OpExecutionMode: { uint32_t e = w[i + 2]; if (e == 6) goto out; if ((e == 9 && early > 1) || e == 4446 || (e >= 5366 && e <= 5371)) kill = 0; break; }	/* PixelCenterInteger; early tests, post-depth coverage, interlock: they come before the box */
		case OpCapability: has_cap |= w[i + 1] == 5379; break;
		case OpExtension: has_ext |= !strcmp((const char *)(w + i + 1), "SPV_EXT_demote_to_helper_invocation"); break;
		case OpTypeBool: bt = w[i + 1]; break;
		case OpTypeFloat: if (w[i + 2] == 32) f32 = w[i + 1]; break;
		case OpTypeVector: if (f32 && w[i + 2] == f32 && w[i + 3] == 4) v4 = w[i + 1]; break;
		case OpAccessChain: case OpInBoundsAccessChain:
			if (IS(3) & Coord && (wc != 5 || !m->def[w[i + 4]] || const_val(m, w[i + 4]) > 2)) goto out;
			if (IS(3) == Smooth) is[w[i + 2]] = Smooth;
			break;
		case OpLoad: {
			if (IS(3) == Coord) is[w[i + 2]] = CoordV;
			if (IS(3) != Smooth) break;
			const uint32_t *t = W(m, w[i + 1]); uint32_t to = t[0] & 0xffff;
			if (to == OpTypeMatrix) { t = W(m, t[2]); to = t[0] & 0xffff; }
			if (!(w[i + 1] == f32 || (to == OpTypeVector && t[2] == f32))) goto out;
			break;
		}
		/* w of gl_FragCoord is 1 now: only shaders that take the other three */
		case OpCompositeExtract: if (IS(3) == CoordV && (wc != 5 || w[i + 4] > 2)) goto out; break;
		case 79: if (IS(3) == CoordV || IS(4) == CoordV) for (uint32_t k = 5; k < wc; k++) if ((w[i + k] & 3) == 3) goto out; break;	/* OpVectorShuffle */
		case OpDecorate: case OpMemberDecorate: case 5: case 6: case OpVariable: case OpConstant: case OpLine: break;
		default:
			if (i >= m->first_fn && op != OpLabel && op != OpBranch && op != OpFunction)
				for (uint32_t k = 1; k < wc; k++) if (IS(k)) goto out;	/* any other use (or a literal that looks like one) */
		}
#undef IS
		quad |= op == 87 || op == 89 || op == 91 || op == 93 || op == 105 || (op >= 207 && op <= 215) || op == 305 || op == 307 || op == 309 || op == 311 || (op >= 333 && op <= 366) || (op >= 4480 && op <= 4500);
	}
	const uint32_t *fn = NULL;
	for (size_t i = m->first_fn; i < m->n; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunction && w[i + 2] == m->main_id) fn = w + i;
	if (eps != 1 || !fn || (!kill && !persp)) goto out;
	if (kill) *box_loc = loc++; else quad = 0;
	if (persp || (kill && clip)) *ext_loc = loc;
	uint32_t nmain = next++, box = 0, pt = next++, newfc = 0, ext = 0, one = 0, zero = 0, v3 = 0, h;
	if (!bt) { bt = next++; EMIT(&glob, OpTypeBool, bt); }
	if (!f32) { f32 = next++; EMIT(&glob, OpTypeFloat, f32, 32); }
	if (!v4) { v4 = next++; EMIT(&glob, OpTypeVector, v4, f32, 4); }
	for (size_t i = 5; i < m->first_fn; i += w[i] >> 16) if ((w[i] & 0xffff) == OpTypeVector && w[i + 2] == f32 && w[i + 3] == 3) v3 = w[i + 1];
	EMIT(&glob, OpTypePointer, pt, ScInput, v4);
	if (kill) { box = next++; EMIT(&glob, OpVariable, pt, box, ScInput); EMIT(&dec, OpDecorate, box, DecLocation, (uint32_t)*box_loc); EMIT(&dec, OpDecorate, box, DecFlat); }
	if (!fc && kill) { fc = newfc = next++; EMIT(&glob, OpVariable, pt, fc, ScInput); EMIT(&dec, OpDecorate, fc, DecBuiltIn, 15); }
	if (*ext_loc >= 0) {
		uint32_t pf = next++, k1; float v1 = 1; memcpy(&k1, &v1, 4); if (!v3) { v3 = next++; EMIT(&glob, OpTypeVector, v3, f32, 3); }
		ext = next++; one = next++; zero = next++; EMIT(&glob, OpTypePointer, pf, ScInput, v3); EMIT(&glob, OpVariable, pf, ext, ScInput); EMIT(&glob, OpConstant, f32, one, k1); EMIT(&glob, OpConstant, f32, zero, 0); EMIT(&dec, OpDecorate, ext, DecLocation, (uint32_t)*ext_loc);
	}
	if (kill) {
	uint32_t l0 = next++, lk = next++, lm = next++, p = next++, bx = next++, c = 0;
	EMIT(&f, OpFunction, fn[1], nmain, 0, fn[4]); EMIT(&f, OpLabel, l0); EMIT(&f, OpLoad, v4, p, fc); EMIT(&f, OpLoad, v4, bx, box);
	for (uint32_t k = 0; k < 4; k++) {
		uint32_t a = next++, e = next++, t = next++;
		EMIT(&f, OpCompositeExtract, f32, a, p, k & 1); EMIT(&f, OpCompositeExtract, f32, e, bx, k); EMIT(&f, k < 2 ? OpFOrdLessThan : OpFOrdGreaterThan, bt, t, a, e);
		if (c) { uint32_t q = next++; EMIT(&f, OpLogicalOr, bt, q, c, t); c = q; } else c = t;
	}
	if (clip) {
		uint32_t e = next++; EMIT(&f, OpLoad, v3, e, ext);
		for (uint32_t k = 0; k < 2; k++) { uint32_t a = next++, t = next++, q = next++; EMIT(&f, OpCompositeExtract, f32, a, e, k); EMIT(&f, OpFOrdLessThan, bt, t, a, zero); EMIT(&f, OpLogicalOr, bt, q, c, t); c = q; }
	}
	EMIT(&f, OpSelectionMerge, lm, 0); EMIT(&f, OpBranchConditional, c, lk, lm); EMIT(&f, OpLabel, lk);
	h = (1u << 16) | (quad ? 5380 : 252); put(&f, &h, 1); if (quad) EMIT(&f, OpBranch, lm);	/* OpDemoteToHelperInvocation, OpKill */
	EMIT(&f, OpLabel, lm); EMIT(&f, OpFunctionCall, fn[1], next, m->main_id); next++;
	h = (1u << 16) | OpReturn; put(&f, &h, 1); h = (1u << 16) | OpFunctionEnd; put(&f, &h, 1);
	} else nmain = m->main_id;

	put(&o, w, 5); int caps = 0;
	for (size_t i = 5; i < m->n;) {
		uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
		if (!caps && op != OpCapability) {
			caps = 1; if (quad && !has_cap) EMIT(&o, OpCapability, 5379);
			if (quad && !has_ext) { char nm[36] = "SPV_EXT_demote_to_helper_invocation"; uint32_t x[9]; memcpy(x, nm, 36); h = (10u << 16) | OpExtension; put(&o, &h, 1); put(&o, x, 9); }
		}
		if (i == m->first_decl) put(&o, dec.w, dec.n);
		if (i == m->first_fn) put(&o, glob.w, glob.n);
		if (i == m->ep) {
			uint32_t add[3], k = 0; if (box) add[k++] = box; if (newfc) add[k++] = newfc; if (ext) add[k++] = ext; h = (wc + k) << 16 | OpEntryPoint;
			put(&o, &h, 1); put(&o, w + i + 1, 1); put(&o, &nmain, 1); put(&o, w + i + 3, wc - 3); put(&o, add, k);
		} else if (op == OpExecutionMode && w[i + 2] == 9 && kill && !early) { ;	/* or the box would come too late for sample counts */
		} else if ((op == OpExecutionMode || op == 331) && w[i + 1] == m->main_id) { put(&o, w + i, 1); put(&o, &nmain, 1); put(&o, w + i + 2, wc - 2); }
		else if (op == OpLoad && w[i + 3] < m->bound && is[w[i + 3]] == Smooth) {
			uint32_t a = next++, x = next++, q = next++, s = next++, to = W(m, w[i + 1])[0] & 0xffff;
			put(&o, w + i, 2); put(&o, &a, 1); put(&o, w + i + 3, wc - 3); EMIT(&o, OpLoad, v3, x, ext); EMIT(&o, OpCompositeExtract, f32, q, x, 2); EMIT(&o, OpFDiv, f32, s, one, q);
			EMIT(&o, to == OpTypeMatrix ? 143 : to == OpTypeVector ? OpVectorTimesScalar : OpFMul, w[i + 1], w[i + 2], a, s);
		} else put(&o, w + i, wc);
		i += wc;
	}
	put(&o, f.w, f.n);
	if (!(o.bad || dec.bad || glob.bad || f.bad)) { o.w[3] = next; *out = o.w; *outn = o.n; o.w = NULL; r = 0; }
out:
	free(o.w); free(dec.w); free(glob.w); free(f.w); free(is);
	return r;
}

int xpvk_conservative(const uint32_t *vs, size_t vsn, const char *vs_entry, const uint32_t *fs, size_t fsn, const char *fs_entry,
		      const float *viewport, float extra, int prov_last, int change_fs, int early, int cull, int *clip, uint32_t **gs_out, size_t *gs_outn, uint32_t **fs_out, size_t *fs_outn)
{
	*fs_out = NULL;
	mod vm, fm; int r = -1;
	memset(&vm, 0, sizeof(vm)); memset(&fm, 0, sizeof(fm));
	fsinfo *fi = calloc(1, sizeof(*fi));
	if (!fi) return -1;
	if (mod_index(&vm, vs, vsn, ModelVertex, vs_entry) || mod_index(&fm, fs, fsn, ModelFragment, fs_entry)) goto done;
	vsinfo vi; scan_vs(&vm, &vi);
	if (vi.bad || vi.clip > 6 || vi.cull > 6) goto done;
	scan_inputs(&fm, fi);
	if (fi->npv || fi->bary >= 0 || fi->bary_np >= 0) goto done;
	int box = -1, ext = -1; if (!change_fs || fi->base >= 28 || cons_fs(&fm, fi, fi->base, *clip, early, &box, &ext, fs_out, fs_outn)) box = ext = -1;
	int c = *clip; if (box < 0) *clip = 0;
	if (make_cons_gs(&fm, fi, &vi, viewport, extra, prov_last, box, ext, c, cull, gs_out, gs_outn)) { free(*fs_out); *fs_out = NULL; goto done; }
	r = 0;
done:
	free(vm.def); free(fm.def); free(fi);
	return r;
}
