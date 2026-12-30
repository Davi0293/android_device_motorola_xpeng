// SPDX-License-Identifier: Apache-2.0
// xpvk: small SPIR-V module editor used by the A6xx shader rewrites (spv_8bit.c, spv_remap.c).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "spv_caps.h"

enum {
	SpvOpName = 5, SpvOpMemberName = 6, SpvOpExtension = 10, SpvOpCapability = 17, SpvOpEntryPoint = 15,
	SpvOpTypeVoid = 19, SpvOpTypeBool = 20, SpvOpTypeInt = 21, SpvOpTypeFloat = 22, SpvOpTypeVector = 23,
	SpvOpTypeMatrix = 24, SpvOpTypeImage = 25, SpvOpTypeArray = 28, SpvOpTypeRuntimeArray = 29, SpvOpTypeStruct = 30,
	SpvOpTypePointer = 32, SpvOpTypeFunction = 33, SpvOpTypeForwardPointer = 39, SpvOpConstant = 43, SpvOpConstantComposite = 44, SpvOpConstantNull = 46,
	SpvOpFunction = 54, SpvOpFunctionParameter = 55, SpvOpVariable = 59, SpvOpLoad = 61, SpvOpStore = 62,
	SpvOpCopyMemory = 63, SpvOpAccessChain = 65, SpvOpInBoundsAccessChain = 66, SpvOpPtrAccessChain = 67,
	SpvOpDecorate = 71, SpvOpMemberDecorate = 72, SpvOpCompositeConstruct = 80, SpvOpCompositeExtract = 81,
	SpvOpCopyObject = 83, SpvOpUConvert = 113, SpvOpSConvert = 114, SpvOpBitcast = 124, SpvOpIAdd = 128, SpvOpISub = 130,
	SpvOpIMul = 132, SpvOpShiftRightLogical = 194, SpvOpShiftLeftLogical = 196, SpvOpBitwiseOr = 197,
	SpvOpBitwiseAnd = 199, SpvOpNot = 200, SpvOpAtomicAnd = 240, SpvOpAtomicOr = 241, SpvOpLabel = 248,
	SpvOpDecorateId = 332, SpvOpCopyLogical = 400, SpvOpExecutionMode = 16, SpvOpExecutionModeId = 331,
};
enum { SpvDecBlock = 2, SpvDecBufferBlock = 3, SpvDecArrayStride = 6, SpvDecBinding = 33, SpvDecDescriptorSet = 34,
       SpvDecOffset = 35, SpvDecNonUniform = 5300 };
enum { SpvScUniform = 2, SpvScPushConstant = 9, SpvScStorageBuffer = 12 };

typedef struct {
	uint32_t *w;	/* w[0] = (count << 16) | opcode */
} spv_inst;

#define SPV_OP(i) ((i).w[0] & 0xffff)
#define SPV_WC(i) ((i).w[0] >> 16)

typedef struct {
	uint32_t hdr[5];
	uint32_t *buf;	/* the code; ins point into it */
	spv_inst *ins; int nins, cap;
	int *def;	/* id -> instruction index (-1) */
	uint32_t def_cap;
	int first_fn;	/* index of the first OpFunction */
	int first_type;	/* index of the first type/constant/variable instruction (end of annotations) */
} spv_mod;

/* A list of instructions to emit; used both for the global section and for replacements in functions. */
typedef struct { uint32_t *w; size_t n, cap; } spv_buf;

int spv_parse(spv_mod *m, const uint32_t *code, size_t nwords);
void spv_free(spv_mod *m);
uint32_t spv_new_id(spv_mod *m);
void spv_reindex(spv_mod *m);
const spv_inst *spv_def(const spv_mod *m, uint32_t id);
int spv_decoration(const spv_mod *m, uint32_t id, uint32_t dec, uint32_t *val);
int spv_member_decoration(const spv_mod *m, uint32_t st, uint32_t member, uint32_t dec, uint32_t *val);
int spv_const_value(const spv_mod *m, uint32_t id, uint32_t *val);

void spv_emit(spv_buf *b, uint32_t op, int n, const uint32_t *ops);
void spv_emitv(spv_buf *b, uint32_t op, int n, ...);
void spv_buf_free(spv_buf *b);

/* The rewrite: every instruction i is emitted as repl[i] (when set) instead of itself; globals are inserted before the
 * first OpFunction, annotations before the first type, extra interface ids appended to every OpEntryPoint. */
typedef struct {
	spv_buf *repl;	/* per instruction, NULL entries keep the original */
	char *drop;	/* per instruction: 1 = drop */
	spv_buf globals, annots, caps, early;	/* early: before the module's own types */
	uint32_t iface[64]; int niface;
} spv_edit;

void spv_edit_init(spv_edit *e, const spv_mod *m);
void spv_edit_free(spv_edit *e, const spv_mod *m);
int spv_write(const spv_mod *m, const spv_edit *e, uint32_t **out, size_t *outn);

/* Type helpers that reuse existing declarations or add new ones to e->globals. */
uint32_t spv_type_int(spv_mod *m, spv_edit *e, uint32_t width, uint32_t sign);
uint32_t spv_type_ptr(spv_mod *m, spv_edit *e, uint32_t sc, uint32_t type);
uint32_t spv_const_u32(spv_mod *m, spv_edit *e, uint32_t v);

/* Passes. Each returns 1 if it changed the module (out/outn set, malloc'd), 0 if nothing to do, <0 on error. */
int xpvk_lower_8bit(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_atomic64(const uint32_t *code, size_t nwords, uint64_t locks, uint32_t **out, size_t *outn);	/* spv_at64.c */
int xpvk_lower_small(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_strip_hints(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_coord(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_lane(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);	/* spv_lane.c */
int xpvk_int64(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_matorder(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);
int xpvk_rq_early(const uint32_t *code, size_t nwords, uint32_t **out, size_t *outn);	/* spv_early.c: before xpvk_ray_query() */
/* have: a bit per vertex attribute location that is given; other vertex inputs become the constant (0, 0, 0, 1) */
int xpvk_vattr(const uint32_t *code, size_t nwords, uint64_t have, uint32_t **out, size_t *outn);
