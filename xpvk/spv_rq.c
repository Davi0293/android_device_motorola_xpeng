// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_KHR_ray_query without hardware. A shader's ray query instructions become calls of the functions in rq.glsl (rqlib.inc, made by
// rqlib.py), its acceleration structures become storage buffers over the tree itself (whose header holds the tree's own address at XP_AS_SELF).
//  - The library's types go before the shader's. Where the shader has the same simple type already, that one moves up and is used for both.
//  - OpTypeRayQueryKHR is defined as the library's state struct; ray query variables become module-private, so one version of the functions does.
//    Each comes with two more variables for its stacks (in registers, in scratch memory), and every pointer to one with two more pointers (twins).
//  - Loading an acceleration structure loads the address.
#include "spv.h"
#include <stdlib.h>
#include <string.h>
#include "rqlib.inc"
#define XP_AS_SELF 64
enum { TRayQuery = 4472, TAccel = 5341, CRayQuery = 4472, CCulling = 4478, CAddresses = 5347 };
#define ISID(m, k) ((m)[(k) >> 5] >> ((k) & 31) & 1)

typedef struct { spv_mod *m; spv_edit *e; uint32_t *map; } ctx;
static uint32_t mapped(ctx *c, uint32_t lib) { if (!c->map[lib]) c->map[lib] = spv_new_id(c->m); return c->map[lib]; }
static int simple(uint32_t op) { return (op >= SpvOpTypeVoid && op <= SpvOpTypeMatrix) || op == SpvOpTypePointer || op == SpvOpTypeFunction; }
static uint32_t type_of(const spv_mod *m, uint32_t id) { const spv_inst *d = spv_def(m, id); return d ? d->w[1] : 0; }

#define TWINS for (int k2 = 0; k2 < 2; k2++)
int xpvk_ray_query(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	spv_mod m; if (spv_parse(&m, code, nw)) return -1;
	int has = 0; for (int i = 0; i < m.nins && SPV_OP(m.ins[i]) == SpvOpCapability; i++) has |= m.ins[i].w[1] == CRayQuery;
	if (!has) { spv_free(&m); return 0; }
	spv_edit e; spv_edit_init(&e, &m); int nins = m.nins; uint32_t map[RL_BOUND] = { 0 }; ctx c = { &m, &e, map }; uint32_t rq = 0, as = 0, glsl = 0; int phys = 0, f16 = !RL_F16, i16 = !RL_F16;
	/* what the module has */
	for (int i = 0; i < m.first_fn; i++) { const uint32_t *w = m.ins[i].w; uint32_t op = SPV_OP(m.ins[i]);
		if (op == SpvOpCapability) { if (w[1] == CRayQuery || w[1] == CCulling) e.drop[i] = 1; phys |= w[1] == CAddresses; f16 |= w[1] == 9; i16 |= w[1] == 22; }
		if (op == SpvOpExtension && !strcmp((const char *)(w + 1), "SPV_KHR_ray_query")) e.drop[i] = 1;
		if (op == 11 /* OpExtInstImport */ && !strcmp((const char *)(w + 2), "GLSL.std.450")) glsl = w[1];
		if (op == TRayQuery) rq = w[1], e.drop[i] = 1;
		if (op == TAccel) as = w[1], e.drop[i] = 1; }
	/* capabilities, extension, import and memory model */
	for (int i = 0; i < m.first_fn; i++) if (SPV_OP(m.ins[i]) == 14 /* OpMemoryModel */) {
		spv_buf *b = &e.repl[i]; if (!f16) spv_emitv(&e.caps, SpvOpCapability, 1, 9 /* Float16 */); if (!i16) spv_emitv(&e.caps, SpvOpCapability, 1, 22 /* Int16 */);
		if (!phys) { spv_emitv(&e.caps, SpvOpCapability, 1, CAddresses); uint32_t t[8]; memcpy(t, "SPV_KHR_physical_storage_buffer", 32); spv_emit(&e.caps, SpvOpExtension, 8, t); }
		if (!glsl) { uint32_t t[5] = { glsl = spv_new_id(&m) }; memcpy(t + 1, "GLSL.std.450\0\0\0", 16); spv_emit(b, 11, 5, t); }
		spv_emitv(b, 14, 2, 5348, m.ins[i].w[2]); break; }
	map[RL_EXT] = glsl; if (rq) map[RL_RQ] = rq;
	/* library types and constants, in front */
	for (size_t p = 0; p < sizeof rl_glob / 4; p += rl_glob[p] >> 16) {
		uint32_t op = rl_glob[p] & 0xffff, n = rl_glob[p] >> 16, w[64]; int res = op == SpvOpConstant || op == 41 || op == 42 || op == 44 ? 2 : 1; uint32_t lib = rl_glob[p + res]; w[0] = rl_glob[p];
		for (uint32_t k = 1; k < n; k++) w[k] = !ISID(rl_glob_id, p + k) ? rl_glob[p + k] : (int)k == res ? 0 : mapped(&c, rl_glob[p + k]);
		if (simple(op) && !(op == SpvOpTypePointer && w[2] == 5349 /* PhysicalStorageBuffer */)) {
			int f = -1; for (int i = m.first_type; i < m.first_fn && f < 0; i++) if (m.ins[i].w[0] == w[0] && !memcmp(m.ins[i].w + 2, w + 2, (n - 2) * 4)) f = i;
			if (f >= 0) { map[lib] = m.ins[f].w[1]; if (!e.drop[f]) { spv_emit(&e.early, op, n - 1, m.ins[f].w + 1); e.drop[f] = 1; } continue; }
		}
		w[res] = mapped(&c, lib); spv_emit(&e.early, op, n - 1, w + 1);
	}
	for (size_t p = 0; p < sizeof rl_ann / 4; p += rl_ann[p] >> 16) { uint32_t n = rl_ann[p] >> 16, w[8]; for (uint32_t k = 1; k < n; k++) w[k] = ISID(rl_ann_id, p + k) ? mapped(&c, rl_ann[p + k]) : rl_ann[p + k]; spv_emit(&e.annots, rl_ann[p] & 0xffff, n - 1, w + 1); }
	uint32_t uv2 = map[RL_UVEC2], u32 = map[RL_UINT], voidt = map[RL_VOID], c0 = 0, pu = 0;
	/* acceleration structures: a block with the address in it */
	if (as) {
		spv_emitv(&e.early, SpvOpTypeStruct, 2, as, uv2); spv_emitv(&e.annots, SpvOpDecorate, 2, as, SpvDecBlock); spv_emitv(&e.annots, SpvOpMemberDecorate, 4, as, 0, SpvDecOffset, XP_AS_SELF); spv_emitv(&e.annots, SpvOpMemberDecorate, 3, as, 0, 24 /* NonWritable */);
		c0 = spv_new_id(&m); spv_emitv(&e.early, SpvOpConstant, 3, u32, c0, 0); pu = spv_new_id(&m); spv_emitv(&e.early, SpvOpTypePointer, 3, pu, SpvScStorageBuffer, uv2);
	}
	/* types and variables made of them */
	char *rqt = calloc(m.hdr[3] + 16, 1), *ast = calloc(m.hdr[3] + 16, 1), *asv = calloc(m.hdr[3] + 16, 1); uint32_t lim = m.hdr[3], *twin[2] = { calloc(lim + 16, 4), calloc(lim + 16, 4) }, *canon = calloc(lim + 16, 4); if (rq) rqt[rq] = 1, twin[0][rq] = map[RL_STACK], twin[1][rq] = map[RL_DEEP]; if (as) ast[as] = 1;
	for (int i = m.first_type; i < nins; i++) { const uint32_t *w = m.ins[i].w; uint32_t op = SPV_OP(m.ins[i]);
		if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray) { rqt[w[1]] = rqt[w[2]]; ast[w[1]] = ast[w[2]]; if (rqt[w[1]]) { spv_emit(&e.repl[i], op, SPV_WC(m.ins[i]) - 1, w + 1); TWINS { twin[k2][w[1]] = spv_new_id(&m); uint32_t t[3] = { twin[k2][w[1]], twin[k2][w[2]], w[3] }; spv_emit(&e.repl[i], op, SPV_WC(m.ins[i]) - 1, t); } } }
		else if (op == SpvOpTypePointer && rq && w[3] == rq) { rqt[w[1]] = 2; e.drop[i] = 1; twin[0][w[1]] = map[RL_PSTACK]; twin[1][w[1]] = map[RL_PDEEP]; canon[w[1]] = map[RL_PRQ]; }	/* the library's own: the functions want exactly that type */
		else if (op == SpvOpTypePointer && !e.drop[i]) { if (rqt[w[3]]) { rqt[w[1]] = 2; canon[w[1]] = w[1]; spv_emitv(&e.repl[i], op, 3, w[1], 6, w[3]); TWINS { twin[k2][w[1]] = spv_new_id(&m); spv_emitv(&e.repl[i], op, 3, twin[k2][w[1]], 6, twin[k2][w[3]]); } } else if (ast[w[3]]) ast[w[1]] = 2, spv_emitv(&e.repl[i], op, 3, w[1], SpvScStorageBuffer, w[3]); }
		else if (op == SpvOpTypeFunction) { uint32_t t[256], k = 0; int any = 0; for (uint32_t a = 1; a < SPV_WC(m.ins[i]) && k < 248; a++) { if (a > 1 && rqt[w[a]] == 2) { t[k++] = canon[w[a]]; if (a > 2) TWINS t[k++] = twin[k2][w[a]]; any = 1; } else t[k++] = w[a]; } if (any) spv_emit(&e.repl[i], op, k, t); }
		else if (op == SpvOpVariable && w[1] < lim) { if (rqt[w[1]] == 2 && (w[3] == 7 || w[3] == 6)) { e.drop[i] = 1; spv_emitv(&e.globals, op, 3, canon[w[1]], w[2], 6); TWINS { twin[k2][w[2]] = spv_new_id(&m); spv_emitv(&e.globals, op, 3, twin[k2][w[1]], twin[k2][w[2]], 6); }
			if (m.hdr[1] >= 0x10400 && e.niface < 62) { if (w[3] == 7) e.iface[e.niface++] = w[2]; TWINS e.iface[e.niface++] = twin[k2][w[2]]; } } else if (ast[w[1]] == 2) { spv_emitv(&e.repl[i], op, 3, w[1], w[2], SpvScStorageBuffer); asv[w[2]] = 1; } }
	}
	/* instructions */
	int bad = 0;
	for (int i = m.first_fn; i < nins; i++) {
		const uint32_t *w = m.ins[i].w; uint32_t op = SPV_OP(m.ins[i]), wc = SPV_WC(m.ins[i]); spv_buf *b = &e.repl[i]; uint32_t v;
#define CALL(fn, ...) do { uint32_t a_[] = { voidt, spv_new_id(&m), mapped(&c, fn), __VA_ARGS__ }; spv_emit(b, 57, sizeof a_ / 4, a_); } while (0)
		if (op == SpvOpLoad && as && w[1] == as) { v = spv_new_id(&m); spv_emitv(b, SpvOpAccessChain, 4, pu, v, w[3], c0); spv_emitv(b, SpvOpLoad, 3, uv2, w[2], v); if (spv_decoration(&m, w[3], SpvDecNonUniform, NULL) || spv_decoration(&m, w[2], SpvDecNonUniform, NULL)) spv_emitv(&e.annots, SpvOpDecorate, 2, v, SpvDecNonUniform); continue; }
		if (op == SpvOpCopyObject && as && w[1] == as) { spv_emitv(b, op, 3, uv2, w[2], w[3]); continue; }
		if (op == 4447) { spv_emitv(b, type_of(&m, w[3]) == uv2 ? SpvOpCopyObject : SpvOpBitcast, 3, uv2, w[2], w[3]); continue; }
		if (op == 4473) { uint32_t f = w[3], k = w[4]; if (type_of(&m, f) != u32) { v = spv_new_id(&m); spv_emitv(b, SpvOpBitcast, 3, u32, v, f); f = v; } if (type_of(&m, k) != u32) { v = spv_new_id(&m); spv_emitv(b, SpvOpBitcast, 3, u32, v, k); k = v; } CALL(RL_INIT, w[1], w[2], f, k, w[5], w[6], w[7], w[8]); continue; }
		if (op == 4474) { CALL(RL_END, w[1]); continue; }
		if (op == 4475) { CALL(RL_GENERATE, w[1], w[2]); continue; }
		if (op == 4476) { CALL(RL_CONFIRM, w[1]); continue; }
		if ((op == 55 /* OpFunctionParameter */ || op == SpvOpAccessChain || op == 66 || op == SpvOpCopyObject) && w[1] < lim && rqt[w[1]] == 2) {	/* a pointer to a query: its twin beside it */
			uint32_t t[64]; if (wc > 60 || (op != 55 && !twin[0][w[3]])) { bad = 1; continue; } memcpy(t, w + 1, (wc - 1) * 4); t[0] = canon[w[1]]; spv_emit(b, op, wc - 1, t); TWINS { t[0] = twin[k2][w[1]]; t[1] = twin[k2][w[2]] = spv_new_id(&m); if (op != 55) t[2] = twin[k2][w[3]]; spv_emit(b, op, wc - 1, t); } continue; }
		if (op == 57 /* OpFunctionCall */) { uint32_t t[256], k = 0; int any = 0; for (uint32_t a = 1; a < wc && k < 248; a++) { t[k++] = w[a]; if (a > 3 && w[a] < lim && twin[0][w[a]]) { TWINS t[k++] = twin[k2][w[a]]; any = 1; } } if (any) spv_emit(b, op, k, t); continue; }
		uint32_t fn = 0, isu = 0, one = 0;
		switch (op) {
		case 4477: fn = RL_PROCEED; one = 1; break;
		case 4479: fn = RL_TYPE; isu = 1; break;
		case 6016: fn = RL_TMIN; one = 1; break;
		case 6017: fn = RL_FLAGS; one = 1; isu = 1; break;
		case 6018: fn = RL_T; break;
		case 6019: fn = RL_CUSTOM; isu = 1; break;
		case 6020: fn = RL_ID; isu = 1; break;
		case 6021: fn = RL_SBT; isu = 1; break;
		case 6022: fn = RL_GEOM; isu = 1; break;
		case 6023: fn = RL_PRIM; isu = 1; break;
		case 6024: fn = RL_UV; break;
		case 6025: fn = RL_FRONT; break;
		case 6026: fn = RL_BOXOPAQUE; one = 1; break;
		case 6027: fn = RL_OBJ_D; break;
		case 6028: fn = RL_OBJ_O; break;
		case 6029: fn = RL_WORLD_D; one = 1; break;
		case 6030: fn = RL_WORLD_O; one = 1; break;
		case 6031: fn = RL_O2W; break;
		case 6032: fn = RL_W2O; break;
		case 5340: bad = 1; break;	/* triangle positions: not offered */
		}
		if (!fn) continue;
		uint32_t a[6] = { w[1], w[2], mapped(&c, fn), w[3] }; int na = 4;
		if (op == 4477) { if (w[3] >= lim || !twin[0][w[3]]) bad = 1; else TWINS a[na++] = twin[k2][w[3]]; }
		if (!one) { uint32_t k = 0; if (wc < 5 || !spv_const_value(&m, w[4], &k)) { const spv_inst *d = spv_def(&m, w[4]); if (!d || SPV_OP(*d) != 46 /* OpConstantNull */) bad = 1; } a[na++] = map[k ? RL_TRUE : RL_FALSE]; }
		if (isu && w[1] != u32) { v = spv_new_id(&m); a[0] = u32; a[1] = v; spv_emit(b, 57, na, a); spv_emitv(b, SpvOpBitcast, 3, w[1], w[2], v); } else spv_emit(b, 57, na, a);
	}
	free(rqt); free(ast); free(asv); free(twin[0]); free(twin[1]); free(canon); int r = -1;
	if (!bad && !spv_write(&m, &e, out, outn)) {	/* the library's code at the end */
		size_t n = *outn, k = sizeof rl_fn / 4; uint32_t *o = realloc(*out, (n + k) * 4);
		for (size_t p = 0; p < k; p++) o[n + p] = ISID(rl_fn_id, p) ? mapped(&c, rl_fn[p]) : rl_fn[p];
		o[3] = m.hdr[3]; *out = o; *outn = n + k; r = 1;
	}
	spv_edit_free(&e, &m); spv_free(&m); return r;
}
#ifdef RQ_TOOL
#include <stdio.h>
int main(int c, char **v)
{
	static uint32_t w[1 << 20]; FILE *f = fopen(v[1], "rb"); if (c < 3 || !f) return 1; size_t n = fread(w, 4, 1 << 20, f), on = 0; fclose(f); uint32_t *o = NULL; int r = xpvk_ray_query(w, n, &o, &on);
	if (r != 1) { printf("result %d\n", r); return 1; } f = fopen(v[2], "wb"); fwrite(o, 4, on, f); fclose(f); return 0;
}
#endif
