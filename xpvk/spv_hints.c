// SPDX-License-Identifier: Apache-2.0
// xpvk: VK_KHR_shader_expect_assume. The A660 compiler (libllvm-qgl, 863.1) dereferences NULL on OpAssumeTrueKHR /
// OpExpectKHR (measured 2026-12-16). Both are pure optimisation hints, so they are removed: OpAssumeTrueKHR is
// dropped, OpExpectKHR becomes OpCopyObject of its value, and the capability and extension go.
// VK_EXT_fragment_shader_interlock: the same compiler fails any shader with an interlock execution mode
// (VK_ERROR_UNKNOWN for pixel/sample, ordered/unordered). So the interlock capability, extension, execution
// modes and Begin/End instructions are removed. What remains of the order is the hardware's: nearly always the
// primitives' (bench3d blend, 2026-12-24: 160 overlapping quads that blend in the shader, 5 to 11 of 11485 checked
// pixels off by up to 16/255; 6 quads: none; 2 of 40 cold runs of vkexttest's interlock test lost updates). virt.c sets
// the primitive order mode (a6xx.c) for shaders that only write buffers. For images it stays off: they are compressed,
// and with it neighbouring fragments in separate batches lose writes to a common block (52 to 63 pixels off by up to
// 171/255); uncompressed images are exact with it, but the same scene takes 56 instead of 22 ms.
#include "spv.h"
#include <stdlib.h>
#include <string.h>

enum { OpAssumeTrueKHR = 5630, OpExpectKHR = 5631, CapExpectAssumeKHR = 5629,
	OpBeginInvocationInterlockEXT = 5364, OpEndInvocationInterlockEXT = 5365,
	CapFragmentShaderSampleInterlockEXT = 5363, CapFragmentShaderPixelInterlockEXT = 5378, CapFragmentShaderShadingRateInterlockEXT = 5372,
	ModePixelInterlockOrderedEXT = 5366, ModeShadingRateInterlockUnorderedEXT = 5371 };

static int strip_cap(uint32_t c)
{
	return c == CapExpectAssumeKHR || c == CapFragmentShaderSampleInterlockEXT || c == CapFragmentShaderPixelInterlockEXT ||
		c == CapFragmentShaderShadingRateInterlockEXT;
}

static int is_ext(const uint32_t *w, uint32_t wc, const char *name)
{
	size_t n = strlen(name);
	return (wc - 1) * 4 > n && !memcmp(w + 1, name, n + 1);
}

int xpvk_writes_images(const uint32_t *code, size_t nw)
{
	for (size_t i = 5; i < nw && code[i] >> 16; i += code[i] >> 16) {
		uint32_t op = code[i] & 0xffff;
		if (op == 99 /* OpImageWrite */ || op == 60 /* OpImageTexelPointer */) return 1;
	}
	return 0;
}

int xpvk_strip_hints(const uint32_t *code, size_t nw, uint32_t **out, size_t *outn)
{
	if (nw < 5 || code[0] != 0x07230203) return 0;
	int found = 0;
	for (size_t i = 5; i < nw;) {
		uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
		if (!wc || i + wc > nw) return -1;
		if (op == SpvOpCapability && strip_cap(code[i + 1])) { found = 1; break; }
		if (op == SpvOpFunction) break;	/* capabilities come first */
		i += wc;
	}
	if (!found) return 0;
	uint32_t *o = malloc(nw * 4);
	if (!o) return -1;
	memcpy(o, code, 20);
	size_t k = 5;
	for (size_t i = 5; i < nw;) {
		uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
		if (!wc || i + wc > nw) { free(o); return -1; }
		const uint32_t *w = code + i;
		if ((op == SpvOpCapability && strip_cap(w[1])) || (op == SpvOpExtension && (is_ext(w, wc, "SPV_KHR_expect_assume") ||
		    is_ext(w, wc, "SPV_EXT_fragment_shader_interlock"))) || op == OpAssumeTrueKHR || op == OpBeginInvocationInterlockEXT ||
		    op == OpEndInvocationInterlockEXT || ((op == SpvOpExecutionMode || op == SpvOpExecutionModeId) && wc == 3 &&
		    w[2] >= ModePixelInterlockOrderedEXT && w[2] <= ModeShadingRateInterlockUnorderedEXT)) {
			/* dropped */
		} else if (op == OpExpectKHR && wc == 5) {
			o[k++] = (4u << 16) | SpvOpCopyObject; o[k++] = w[1]; o[k++] = w[2]; o[k++] = w[3];
		} else {
			memcpy(o + k, w, wc * 4); k += wc;
		}
		i += wc;
	}
	*out = o; *outn = k;
	return 1;
}
