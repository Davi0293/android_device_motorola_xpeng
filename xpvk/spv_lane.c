// SPDX-License-Identifier: Apache-2.0
// xpvk: gl_SubgroupInvocationID. The A660 compiler (863.1) knows that it is below 128 and therefore does what is made from it in 16 bits, without asking whether the result still fits:
//  - id * 60000u and id << 14 lose their upper half (mul.s24 and shl.b with half registers).
//  - A number below 0 that is then read as unsigned gets zeros above, not copies of its sign: uint(int(id) - 5 >> 31) is 0xffff and not ~0 (ashr.b r0.x, hr0.x, h(15); the A6xx
//    widens the result of every shift with zeros), id - 5u is 0xfffb, uint(max(int(id) - 5, -1)) is 0xffff. Seen first in as/ploc.comp on the 660, 2026-12-30.
// It does that with no other input of compute, vertex and fragment shaders (16 more tried, and numbers cut out of bigger ones). The same instructions are right for real 16-bit numbers and
// for mediump, so it can't be told from the finished code, only here: the number goes to float and back, its bits as they are. The compiler then knows nothing of it and stays at 32 bits.
// GLSL also declares this input mediump, and so everything made from it alone, which allows 16 bits, though shaders written on a PC don't expect them: these marks go from the whole numbers
// of the module. In 10 small tests all that costs nothing in 3 and saves 1 to 4 instructions in 7. Only for modules with that input. Off: debug.vendor.xpvk.lane=0
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { InSubgroupLocalInvocationId = 41 };

int xpvk_lane(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	uint32_t in[8], flt = 0, bound = nw < 5 || code[0] != 0x07230203 ? 0 : code[3]; int nin = 0; size_t loads = 0, fn = 0, marks = 0; if (bound > 1u << 22) return 0;
	for (size_t i = 5; i < nw && bound; i += code[i] >> 16) {
		const uint32_t *w = code + i, wc = w[0] >> 16, op = w[0] & 0xffff; if (!wc || i + wc > nw) return -1;
		if (op == SpvOpDecorate && wc == 4 && w[2] == 11 /* BuiltIn */ && w[3] == InSubgroupLocalInvocationId && nin < 8) in[nin++] = w[1];
		else if (op == SpvOpDecorate && wc == 3 && !w[2] /* RelaxedPrecision */) marks++;
		else if (op == SpvOpTypeFloat && wc == 3 && w[2] == 32) flt = w[1];
		else if (op == SpvOpFunction && !fn) { fn = i; if (!nin) return 0; }
		else if (op == SpvOpLoad && wc >= 4) for (int k = 0; k < nin; k++) loads += w[3] == in[k];
	}
	if (!loads || !fn) return 0;
	uint32_t *o = malloc((nw + 3 + loads * 8) * 4), id = bound; uint8_t *whole = calloc(bound, 1); if (!o || !whole) { free(o); free(whole); return -1; }
	/* whole: 1 a type of whole numbers or a pointer to one, 2 something of that type */
	if (marks) for (size_t i = 5; i < nw; i += code[i] >> 16) {
		const uint32_t *w = code + i, wc = w[0] >> 16, op = w[0] & 0xffff;
		if (wc == 4 && (op == SpvOpTypeInt || (op == SpvOpTypeVector && w[2] < bound && whole[w[2]] == 1) || (op == SpvOpTypePointer && w[3] < bound && whole[w[3]] == 1))) { if (w[1] < bound) whole[w[1]] = 1; }
		else if (op >= SpvOpFunction && op != SpvOpStore && wc >= 3 && w[1] < bound && w[2] < bound && whole[w[1]] == 1 && !whole[w[2]]) whole[w[2]] = 2;
	}
	size_t k = 5; memcpy(o, code, 20);
	for (size_t i = 5; i < nw; i += code[i] >> 16) {
		const uint32_t *w = code + i, wc = w[0] >> 16, op = w[0] & 0xffff; int mine = 0;
		if (i == fn && !flt) { flt = id++; o[k++] = 3u << 16 | SpvOpTypeFloat; o[k++] = flt; o[k++] = 32; }
		if (op == SpvOpDecorate && wc == 3 && !w[2] && w[1] < bound && whole[w[1]] == 2) continue;
		memcpy(o + k, w, wc * 4); if (op == SpvOpLoad && wc >= 4) for (int j = 0; j < nin; j++) mine |= w[3] == in[j];
		if (mine) {
			o[k + 2] = id; k += wc; const uint32_t two[8] = { 4u << 16 | SpvOpBitcast, flt, id + 1, id, 4u << 16 | SpvOpBitcast, w[1], w[2], id + 1 }; memcpy(o + k, two, sizeof two); k += 8; id += 2;
		} else k += wc;
	}
	free(whole); o[3] = id; *out = o; *outn = k; return 1;
}
