// SPDX-License-Identifier: Apache-2.0
// xpvk: shader side of the descriptor/push-constant virtualization (virt.c).
//   DescriptorSet s >= 3, Binding b  ->  DescriptorSet 3, Binding base[s] + b
//   the push-constant block T         ->  element idx of a uniform buffer { T slot[XP_PUSH_SLOTS]; } at DescriptorSet 3,
//                                         Binding push_binding (std430 offsets, uniformBufferStandardLayout is enabled
//                                         by the wrapper), idx being the only native push constant (4 bytes at 0)
// Access chains, copies and loads from the push-constant variable index the slot and get Uniform pointer types.
// Shaders passing such a pointer to a function are left alone (that needs variable pointers on the A660 path and does
// not occur in GLSL/HLSL output we have seen).
// A slot index instead of a dynamic offset: the driver applies dynamic offsets at vkCmdBindDescriptorSets by reading
// back and patching descriptors (measured 0.75 us per push with a dynamic offset per push).
#include "spv.h"
#include "xpvk.h"
#include <stdlib.h>
#include <string.h>

int xpvk_remap(const uint32_t *code, size_t nwords, const xp_remap *r, uint32_t **out, size_t *outn)
{
	spv_mod m;
	if (spv_parse(&m, code, nwords)) return -1;
	spv_edit e; spv_edit_init(&e, &m);
	int changed = 0, bad = 0;

	/* descriptor sets */
	for (int i = 0; i < m.first_type; i++) {
		uint32_t *w = m.ins[i].w;
		if (SPV_OP(m.ins[i]) != SpvOpDecorate || SPV_WC(m.ins[i]) < 4 || w[2] != SpvDecDescriptorSet) continue;
		uint32_t set = w[3];
		if (set < XP_VSET || set >= (uint32_t)r->nsets) continue;
		for (int j = 0; j < m.first_type; j++) {
			uint32_t *x = m.ins[j].w;
			if (SPV_OP(m.ins[j]) == SpvOpDecorate && SPV_WC(m.ins[j]) >= 4 && x[1] == w[1] && x[2] == SpvDecBinding) { x[3] += r->base[set]; break; }
		}
		w[3] = XP_VSET;
		changed = 1;
	}

	/* push constants */
	if (r->push_binding >= 0) {
		uint32_t pvar = 0; int pidx = -1;
		for (int i = m.first_type; i < m.first_fn; i++)
			if (SPV_OP(m.ins[i]) == SpvOpVariable && m.ins[i].w[3] == SpvScPushConstant) { pvar = m.ins[i].w[2]; pidx = i; break; }
		const spv_inst *pt = pvar ? spv_def(&m, m.ins[pidx].w[1]) : NULL;
		if (pvar && (!pt || SPV_OP(*pt) != SpvOpTypePointer)) bad = 1;
		if (pvar && !bad) {
			uint32_t T = pt->w[3];
			/* uint32, declared before the variable (non-aggregate types may not be declared twice) */
			uint32_t u32 = 0; int u32_later = 0;
			for (int i = m.first_type; i < m.first_fn; i++)
				if (SPV_OP(m.ins[i]) == SpvOpTypeInt && m.ins[i].w[2] == 32 && m.ins[i].w[3] == 0) { if (i < pidx) u32 = m.ins[i].w[1]; else u32_later = 1; break; }
			if (!u32 && u32_later) bad = 1;
			/* T becomes an array element: no longer a Block */
			for (int j = 0; j < m.first_type; j++)
				if (SPV_OP(m.ins[j]) == SpvOpDecorate && m.ins[j].w[1] == T && m.ins[j].w[2] == SpvDecBlock) e.drop[j] = 1;
			spv_buf *g = &e.repl[pidx];
			if (!u32) { u32 = spv_new_id(&m); spv_emitv(g, SpvOpTypeInt, 3, u32, 32, 0); }
			uint32_t cn = spv_new_id(&m), c0 = spv_new_id(&m), arr = spv_new_id(&m), S = spv_new_id(&m), pS = spv_new_id(&m);
			uint32_t P2 = spv_new_id(&m), pP2 = spv_new_id(&m), ivar = spv_new_id(&m), pPCu = spv_new_id(&m), pUT = spv_new_id(&m);
			spv_emitv(g, SpvOpConstant, 3, u32, cn, XP_PUSH_SLOTS);
			spv_emitv(g, SpvOpConstant, 3, u32, c0, 0);
			spv_emitv(g, SpvOpTypeArray, 3, arr, T, cn);
			spv_emitv(g, SpvOpTypeStruct, 2, S, arr);
			spv_emitv(g, SpvOpTypePointer, 3, pS, SpvScUniform, S);
			spv_emitv(g, SpvOpVariable, 3, pS, pvar, SpvScUniform);
			spv_emitv(g, SpvOpTypeStruct, 2, P2, u32);
			spv_emitv(g, SpvOpTypePointer, 3, pP2, SpvScPushConstant, P2);
			spv_emitv(g, SpvOpVariable, 3, pP2, ivar, SpvScPushConstant);
			spv_emitv(g, SpvOpTypePointer, 3, pPCu, SpvScPushConstant, u32);
			spv_emitv(g, SpvOpTypePointer, 3, pUT, SpvScUniform, T);
			spv_emitv(&e.annots, SpvOpDecorate, 3, arr, SpvDecArrayStride, XP_PUSH_SLOT);
			spv_emitv(&e.annots, SpvOpDecorate, 2, S, SpvDecBlock);
			spv_emitv(&e.annots, SpvOpMemberDecorate, 4, S, 0, SpvDecOffset, 0);
			spv_emitv(&e.annots, SpvOpDecorate, 3, pvar, SpvDecDescriptorSet, XP_VSET);
			spv_emitv(&e.annots, SpvOpDecorate, 3, pvar, SpvDecBinding, (uint32_t)r->push_binding);
			spv_emitv(&e.annots, SpvOpDecorate, 2, P2, SpvDecBlock);
			spv_emitv(&e.annots, SpvOpMemberDecorate, 4, P2, 0, SpvDecOffset, 0);
			if (m.hdr[1] >= 0x10400 && e.niface < 64) e.iface[e.niface++] = ivar;	/* SPIR-V 1.4: every global in the interface */

			uint32_t bound = m.hdr[3];	/* new ids (pointer types) are never looked up in redir */
			char *redir = calloc(bound + 1, 1);
#define RD(id) ((id) < bound && redir[id])
			for (int i = m.first_fn; i < m.nins && !bad; i++) {
				uint32_t op = SPV_OP(m.ins[i]), *w = m.ins[i].w, wc = SPV_WC(m.ins[i]);
				int chain = op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain;
				if ((chain || op == SpvOpCopyObject || op == SpvOpLoad) && wc >= 4 && w[3] == pvar) {
					/* idx = push.idx; then the slot */
					spv_buf *o = &e.repl[i];
					uint32_t ip = spv_new_id(&m), idx = spv_new_id(&m);
					spv_emitv(o, SpvOpAccessChain, 4, pPCu, ip, ivar, c0);
					spv_emitv(o, SpvOpLoad, 3, u32, idx, ip);
					if (chain) {
						const spv_inst *rt = spv_def(&m, w[1]);
						if (!rt || SPV_OP(*rt) != SpvOpTypePointer) { bad = 1; break; }
						uint32_t ops[64]; int n = 0;
						ops[n++] = spv_type_ptr(&m, &e, SpvScUniform, rt->w[3]); ops[n++] = w[2]; ops[n++] = pvar; ops[n++] = c0; ops[n++] = idx;
						for (uint32_t k = 4; k < wc && n < 64; k++) ops[n++] = w[k];
						spv_emit(o, op, n, ops);
						if (w[2] < bound) redir[w[2]] = 1;
					} else if (op == SpvOpCopyObject) {
						spv_emitv(o, SpvOpAccessChain, 5, pUT, w[2], pvar, c0, idx);
						if (w[2] < bound) redir[w[2]] = 1;
					} else {
						uint32_t sp = spv_new_id(&m), lops[16]; int n = 0;
						spv_emitv(o, SpvOpAccessChain, 5, pUT, sp, pvar, c0, idx);
						lops[n++] = w[1]; lops[n++] = w[2]; lops[n++] = sp;
						for (uint32_t k = 4; k < wc && n < 16; k++) lops[n++] = w[k];
						spv_emit(o, SpvOpLoad, n, lops);
					}
					continue;
				}
				if ((chain || op == SpvOpPtrAccessChain || op == SpvOpCopyObject) && wc >= 4 && RD(w[3])) {
					const spv_inst *rt = spv_def(&m, w[1]);
					if (!rt || SPV_OP(*rt) != SpvOpTypePointer) { bad = 1; break; }
					w[1] = spv_type_ptr(&m, &e, SpvScUniform, rt->w[3]);
					if (w[2] < bound) redir[w[2]] = 1;
					continue;
				}
				/* other uses of the variable (memory copies, pointer arithmetic, function arguments): not handled */
				if (op == SpvOpPtrAccessChain && wc >= 4 && w[3] == pvar) bad = 1;
				if ((op == SpvOpCopyMemory || op == 64 /* OpCopyMemorySized */) && wc >= 3 && (w[1] == pvar || w[2] == pvar || RD(w[1]) || RD(w[2]))) bad = 1;
				if (op == 57 /* OpFunctionCall */)
					for (uint32_t k = 4; k < wc; k++) if (w[k] == pvar || RD(w[k])) bad = 1;
			}
#undef RD
			free(redir);
			changed = 1;
		}
	}

	int ret = 0;
	if (!bad && changed) { spv_write(&m, &e, out, outn); ret = 1; }
	else if (bad) ret = -1;
	spv_edit_free(&e, &m); spv_free(&m);
	return ret;
}
