// SPDX-License-Identifier: Apache-2.0
// xpvk: gl_FragCoord.w. The A660 compiler (863.1) has the hardware supply w only when it sees .w taken from the input
// itself. Read from a copy in a variable (p = gl_FragCoord; p.w), or by an index that is not constant, it is whatever the
// register held: wrong at every pixel (claude/tools/xpvk-test, probe coord, 2026-12-24). ANGLE copies gl_FragCoord to
// turn y around, so with it every OpenGL ES shader that uses .w is hit (fog, linear depth).
// A shuffle that names all four components, right after the load, is enough. Only where w is read from a copy in the end:
// having it costs 6 % in the cheapest shader there is (400 layers that take x and y of a copy: 80.5 -> 85.2 ms), and
// ANGLE makes the copy for x and y alone too.
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { OpFunctionCall = 57, OpVectorExtractDynamic = 77, OpVectorShuffle = 79, OpCompositeInsert = 82, OpSelect = 169, OpPhi = 245, OpReturnValue = 254 };

/* the variable that is BuiltIn FragCoord, 0: none or no fragment shader. Reads the start of the module only */
uint32_t xpvk_frag_coord(const uint32_t *code, size_t n)
{
	int frag = 0;
	for (size_t i = 5; i < n && code[i] >> 16 && i + (code[i] >> 16) <= n; i += code[i] >> 16) {
		uint32_t op = code[i] & 0xffff, wc = code[i] >> 16;
		if (op == SpvOpEntryPoint) { if (code[i + 1] == 4) frag = 1; }
		else if (op == SpvOpDecorate && !frag) return 0;	/* the entry points came before */
		else if (op == SpvOpDecorate && wc == 4 && code[i + 2] == 11 /* BuiltIn */ && code[i + 3] == 15) return code[i + 1];
		else if (op >= SpvOpTypeVoid && op <= SpvOpTypeFunction) return 0;
	}
	return 0;
}

int xpvk_coord(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	uint32_t fc = xpvk_frag_coord(code, nw), bound = nw > 5 ? code[3] : 0, ptr = 0, v4 = 0; size_t more = 0; int need = 0, again = 1;
	if (!fc || fc >= bound || bound > 1u << 22) return 0;
	/* what an id is. Direct: loaded from the input, the driver sees what is taken from it; Copy: a vec4 that came out of a variable with w of the input as its w;
	 * Mem: such a variable; Chain: a pointer into the input by an index that is not constant; Ptr4: the type pointer to vec4 */
	enum { Const = 1, Direct = 2, Copy = 4, Mem = 8, Chain = 16, Ptr4 = 32, Var4 = 64 };
	uint8_t *is = calloc(bound, 1); uint32_t *idx = NULL, *o; if (!is) return -1;
#define IS(k) (w[k] < bound ? is[w[k]] : 0)
#define SET(k, f) do { if (w[k] < bound && !(is[w[k]] & (f))) { is[w[k]] |= (f); again = 1; } } while (0)
	for (int pass = 0; again && pass < 16; pass++) {	/* until nothing new turns up: a function may read what a later one stores */
		again = 0; more = 0; need = 0;	/* the last round, which knows everything, decides */
		for (size_t i = 5, fn = 0; i < nw; i += code[i] >> 16) {
			const uint32_t *w = code + i; uint32_t wc = w[0] >> 16, op = w[0] & 0xffff;
			if (!wc || i + wc > nw) { free(is); free(idx); return -1; }
			fn |= op == SpvOpFunction;
			switch (op) {
			case SpvOpConstant: SET(2, Const); break;
			case SpvOpTypePointer: if (v4 && w[3] == v4) SET(1, Ptr4); if (w[1] == ptr && !v4) { v4 = w[3]; again = 1; } break;
			case SpvOpVariable: if (w[2] == fc && !ptr) { ptr = w[1]; again = 1; } if (IS(1) & Ptr4) SET(2, Var4); break;
			case SpvOpLoad:
				if (w[3] == fc) { SET(2, Direct); more += 9; } else if (IS(3) & Chain) more += 18; else if (IS(3) & Mem) SET(2, Copy);
				break;
			case SpvOpCopyMemory: if (w[2] == fc) { need = 1; more += 18; } else if (IS(2) & Mem) need = 1; break;
			case SpvOpCopyObject: if (IS(3) & (Direct | Copy)) SET(2, Copy); break;
			case SpvOpStore: if (IS(2) & (Direct | Copy)) { if (IS(1) & Var4) SET(1, Mem); else need = 1; } break;
			case SpvOpAccessChain: case SpvOpInBoundsAccessChain:
				if (IS(3) & Mem && (wc != 5 || !(IS(4) & Const))) need = 1;
				else if (IS(3) & Mem) for (size_t c = 5; c < nw; c += code[c] >> 16) { if ((code[c] & 0xffff) == SpvOpConstant && code[c + 2] == w[4]) { need |= code[c + 3] > 2; break; } if ((code[c] & 0xffff) == SpvOpFunction) break; }
				if (w[3] != fc || wc != 5 || IS(4) & Const || w[2] >= bound) break;
				if (!idx && !(idx = malloc(bound * 4))) { free(is); return -1; }
				need = 1; SET(2, Chain); idx[w[2]] = w[4]; break;
			case SpvOpCompositeExtract: if (IS(3) & Copy && w[4] > 2) need = 1; break;
			case OpVectorShuffle: {
				uint32_t n1 = 4;	/* only vec4 is tracked; the number of components of the first one matters when the second is a copy */
				if (IS(4) & Copy && !(IS(3) & Copy)) for (size_t c = 5; c < nw; c += code[c] >> 16) { const uint32_t *t = code + c; if (wc && (t[0] >> 16) > 2 && (t[0] & 0xffff) >= SpvOpConstant && t[2] == w[3]) { for (size_t y = 5; y < c; y += code[y] >> 16) if ((code[y] & 0xffff) == SpvOpTypeVector && code[y + 1] == t[1]) n1 = code[y + 3]; break; } }
				for (uint32_t k = 5; k < wc; k++) if ((IS(3) & Copy && w[k] == 3) || (IS(4) & Copy && w[k] == n1 + 3)) { if (k == 8 && wc == 9) SET(2, Copy); else need = 1; }
				break;
			}
			case SpvOpCompositeConstruct: case OpCompositeInsert: case OpSelect: case OpPhi: case OpFunctionCall: case OpReturnValue:
				for (uint32_t k = op == OpReturnValue ? 1 : 3; k < (op == OpCompositeInsert ? 5 : wc); k++) if (IS(k) & (Direct | Copy | Mem)) need = 1;
				break;
			default: if (fn) for (uint32_t k = 1; k < wc; k++) if (IS(k) & (Copy | Mem)) need = 1;	/* any other use, or a literal that looks like one */
			}
		}
	}
	if (again) need = 1;
	if (!need || !v4 || !(o = malloc((nw + more) * 4))) { free(is); free(idx); return need && v4 ? -1 : 0; }
	size_t n = 5; memcpy(o, code, 20);
#define PUT(...) do { const uint32_t p_[] = { __VA_ARGS__ }; memcpy(o + n, p_, sizeof(p_)); n += sizeof(p_) / 4; } while (0)
#define ALL(type, id, from) PUT(9u << 16 | OpVectorShuffle, type, id, from, from, 0, 1, 2, 3)
	for (size_t i = 5; i < nw; i += code[i] >> 16) {
		const uint32_t *w = code + i; uint32_t wc = w[0] >> 16, op = w[0] & 0xffff;
		if (op == SpvOpLoad && w[3] == fc) {
			uint32_t t = bound++; memcpy(o + n, w, wc * 4); o[n + 2] = t; n += wc; ALL(w[1], w[2], t);
		} else if (op == SpvOpLoad && w[3] < code[3] && is[w[3]] & Chain) {
			uint32_t t = bound++, a = bound++; PUT(4u << 16 | SpvOpLoad, v4, t, fc); ALL(v4, a, t); PUT(5u << 16 | OpVectorExtractDynamic, w[1], w[2], a, idx[w[3]]);
		} else if (op == SpvOpCopyMemory && w[2] == fc) {
			uint32_t t = bound++, a = bound++; PUT(4u << 16 | SpvOpLoad, v4, t, fc); ALL(v4, a, t); PUT(3u << 16 | SpvOpStore, w[1], a);
		} else { memcpy(o + n, w, wc * 4); n += wc; }
	}
	o[3] = bound; free(is); free(idx); *out = o; *outn = n;
	return 1;
}
