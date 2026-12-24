// SPDX-License-Identifier: Apache-2.0
// xpvk: shader side of VK_EXT_descriptor_heap (heap.c). The compiler of the A660 knows neither the mappings nor
// SPV_EXT_descriptor_heap, so every access becomes one the driver has:
//   set 0 binding 0   the resource heap, set 1 binding 0 the sampler heap: arrays of 64-byte descriptors, one variable
//                     per type on the same binding
//   set 2 binding 0   embedded samplers
//   push constants    slot index @0, address of the resource heap @8 and of the sampler heap @16, the first 96 bytes of
//                     the push data @32
//   set 3 binding 0   all push data: the slots of virt.c, for shaders that read more than its start
// Variables with a set and binding are indexed as their mapping says; those backed by an address become physical storage
// buffer accesses. Untyped pointers into a heap become typed access chains. A shader this cannot express (pointers to
// heap resources that go through functions, phis or variables) is refused: xpvk_heap returns < 0.
#include "xpvk.h"
#include "spv.h"
#include "heap.h"
#include <stdlib.h>
#include <string.h>

enum { OpExtInst = 12, OpMemoryModel = 14, OpTypeSampler = 26, OpTypeSampledImage = 27, OpFunctionCall = 57, OpImageTexelPointer = 60, OpArrayLength = 68, OpSampledImage = 86,
       OpSelect = 169, OpULessThan = 176, OpPhi = 245, OpReturnValue = 254, OpTypeUntypedPointer = 4417, OpUntypedVariable = 4418, OpUntypedAccessChain = 4419,
       OpUntypedInBoundsAccessChain = 4420, OpUntypedPtrAccessChain = 4423, OpUntypedInBoundsPtrAccessChain = 4424, OpUntypedArrayLength = 4425, OpTypeBuffer = 5115,
       OpBufferPointer = 5119, OpUntypedImageTexelPointer = 5126, OpMemberDecorateIdEXT = 5127, OpConstantSizeOf = 5129 };
enum { ScUniformConstant = 0, ScImage = 11, ScPhysical = 5349, DecBuiltIn = 11, DecVolatile = 21, DecCoherent = 23, DecRestrict = 19, DecAliased = 20, DecNonWritable = 24, DecNonReadable = 25, DecArrayStrideId = 5124, DecOffsetId = 5125,
       BuiltInSamplerHeap = 5122, BuiltInResourceHeap = 5123, DESC = 64 };
enum { K_NONE, K_DESC, K_COMB, K_ADDR, K_PUSH,	/* mapped variables: a descriptor, image + sampler, memory at an address, push data */
       K_COMBPTR,	/* pointer to an image + sampler: slots a, b */
       K_MEM,		/* pointer that moved to storage class sc */
       K_HEAP, K_HEAPPTR,	/* a heap variable, a pointer into it: at.s slots and at.b bytes */
       K_BUF, K_TYPED };	/* the data of buffer a, a pointer to type */

typedef struct { uint32_t id, k; } val;	/* id (0: none) + k */
typedef struct { uint8_t kind, sampler, nonuni, dec; uint32_t sc, a, b, type, bind; const VkDescriptorSetAndBindingMappingEXT *map; struct { val s, b; } at; } ent;
typedef struct { uint32_t type, sc, set, dec, var; } hvar;
typedef struct {
	spv_mod m; spv_edit e; ent *t; char *gone, *nu, *holds; uint32_t bound;	/* per id: no longer defined, non-uniform, a type with a descriptor in it */
	uint32_t u32, uv2, boolt, ivar, words, samplert; struct { uint32_t t, off; } near[8]; int nnear, wide;	/* structs at the start of the push data; the slots are read */
	hvar v[96]; int nv; uint32_t nvars[128]; int nnv;
	xp_embed embed; void *ctx; int phys, nonuni; const char *why;
} hc;

#define E(...) spv_emitv(o, __VA_ARGS__)
#define FAIL(c, w) do { (c)->why = w; return 0; } while (0)
static ent *T(hc *c, uint32_t id) { return id < c->bound && c->t[id].kind ? &c->t[id] : NULL; }
static uint32_t op_of(hc *c, uint32_t id) { const spv_inst *i = spv_def(&c->m, id); return i ? SPV_OP(*i) : 0; }
static uint32_t k32(hc *c, uint32_t v) { return spv_const_u32(&c->m, &c->e, v); }
static uint32_t ptr(hc *c, uint32_t sc, uint32_t t) { return spv_type_ptr(&c->m, &c->e, sc, t); }
static void nonuni(hc *c, uint32_t id) { spv_emitv(&c->e.annots, SpvOpDecorate, 2, id, SpvDecNonUniform); c->nonuni = 1; }
static uint32_t bin(hc *c, spv_buf *o, uint32_t op, uint32_t t, uint32_t a, uint32_t b) { uint32_t r = spv_new_id(&c->m); E(op, 4, t, r, a, b); return r; }

static val vadd(hc *c, spv_buf *o, val x, val y) { return (val){ x.id && y.id ? bin(c, o, SpvOpIAdd, c->u32, x.id, y.id) : x.id | y.id, x.k + y.k }; }
static val vmul(hc *c, spv_buf *o, val x, uint32_t f) { return (val){ !x.id || !f ? 0 : f == 1 ? x.id : bin(c, o, SpvOpIMul, c->u32, x.id, k32(c, f)), x.k * f }; }
static uint32_t vid(hc *c, spv_buf *o, val x) { return !x.id ? k32(c, x.k) : x.k ? bin(c, o, SpvOpIAdd, c->u32, x.id, k32(c, x.k)) : x.id; }

/* an index operand */
static val index_of(hc *c, spv_buf *o, uint32_t id)
{
	uint32_t k; const spv_inst *i = spv_def(&c->m, id), *t = i ? spv_def(&c->m, i->w[1]) : NULL;
	if (i && SPV_OP(*i) == SpvOpConstant && t && t->w[2] <= 32 && spv_const_value(&c->m, id, &k)) return (val){ 0, k };
	if (t && SPV_OP(*t) == SpvOpTypeInt && t->w[2] != 32) { uint32_t r = spv_new_id(&c->m); E(SpvOpUConvert, 3, c->u32, r, id); return (val){ r, 0 }; }
	return (val){ id, 0 };
}

/* ---------------- variables ---------------- */

static uint32_t new_var(hc *c, uint32_t type, uint32_t sc) { uint32_t p = ptr(c, sc, type), v = spv_new_id(&c->m); spv_emitv(&c->e.globals, SpvOpVariable, 3, p, v, sc); if (c->nnv < 128) c->nvars[c->nnv++] = v; return v; }
static void place(hc *c, uint32_t v, uint32_t set) { spv_emitv(&c->e.annots, SpvOpDecorate, 3, v, SpvDecDescriptorSet, set); spv_emitv(&c->e.annots, SpvOpDecorate, 3, v, SpvDecBinding, 0); }
static uint32_t runtime_array(hc *c, uint32_t t) { uint32_t a = spv_new_id(&c->m); spv_emitv(&c->e.globals, SpvOpTypeRuntimeArray, 2, a, t); return a; }

/* the array of all descriptors of set seen as type t */
static uint32_t heap_var(hc *c, uint32_t t, uint32_t sc, uint32_t set, uint32_t dec)
{
	for (int i = 0; i < c->nv; i++) if (c->v[i].type == t && c->v[i].sc == sc && c->v[i].set == set && c->v[i].dec == dec) return c->v[i].var;
	if (c->nv == 96) { c->why = "too many types"; return 0; }
	uint32_t v = new_var(c, runtime_array(c, t), sc); place(c, v, set);
	if (dec & 1) spv_emitv(&c->e.annots, SpvOpDecorate, 2, v, DecCoherent);
	if (dec & 2) spv_emitv(&c->e.annots, SpvOpDecorate, 2, v, DecVolatile);
	if (dec & 4) spv_emitv(&c->e.annots, SpvOpDecorate, 2, v, DecNonWritable);
	if (dec & 8) spv_emitv(&c->e.annots, SpvOpDecorate, 2, v, DecNonReadable);
	c->v[c->nv++] = (hvar){ t, sc, set, dec, v };
	return v;
}
static uint32_t sampler_type(hc *c)
{
	if (c->samplert) return c->samplert;
	for (int i = c->m.first_type; i < c->m.first_fn; i++) if (SPV_OP(c->m.ins[i]) == OpTypeSampler) return c->samplert = c->m.ins[i].w[1];
	c->samplert = spv_new_id(&c->m); spv_emitv(&c->e.globals, OpTypeSampler, 1, c->samplert); return c->samplert;
}
static int has_block(hc *c, uint32_t t) { return op_of(c, t) == SpvOpTypeStruct && (spv_decoration(&c->m, t, SpvDecBlock, NULL) || spv_decoration(&c->m, t, SpvDecBufferBlock, NULL)); }

/* struct { t slot[256]; } over the push slots, the struct's data starting off bytes into a slot */
static uint32_t push_view(hc *c, uint32_t t, uint32_t off)
{
	uint32_t a = spv_new_id(&c->m), s = spv_new_id(&c->m), n = k32(c, XP_PUSH_SLOTS);
	spv_emitv(&c->e.globals, SpvOpTypeArray, 3, a, t, n); spv_emitv(&c->e.globals, SpvOpTypeStruct, 2, s, a);
	spv_emitv(&c->e.annots, SpvOpDecorate, 3, a, SpvDecArrayStride, XP_PUSH_SLOT); spv_emitv(&c->e.annots, SpvOpDecorate, 2, s, SpvDecBlock);
	spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 0, SpvDecOffset, off);
	uint32_t v = new_var(c, s, SpvScUniform); place(c, v, XP_VSET); return v;
}
/* the native push constants { uint slot; uvec2 resource heap at 8, sampler heap at 16; uint push data[24] at 32; the same as the shader's structs } */
static uint32_t native_push(hc *c)
{
	if (c->ivar) return c->ivar;
	uint32_t s = spv_new_id(&c->m), a = spv_new_id(&c->m), n = k32(c, XP_PUSH_NEAR / 4), m[13] = { s, c->u32, c->uv2, c->uv2, a };
	spv_emitv(&c->e.globals, SpvOpTypeArray, 3, a, c->u32, n); spv_emitv(&c->e.annots, SpvOpDecorate, 3, a, SpvDecArrayStride, 4);
	for (int i = 0; i < c->nnear; i++) { m[5 + i] = c->near[i].t; spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 4 + i, SpvDecOffset, XP_PUSH_NEAR_AT + c->near[i].off); }
	spv_emit(&c->e.globals, SpvOpTypeStruct, 5 + c->nnear, m); spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 3, SpvDecOffset, XP_PUSH_NEAR_AT);
	spv_emitv(&c->e.annots, SpvOpDecorate, 2, s, SpvDecBlock); spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 0, SpvDecOffset, 0); spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 1, SpvDecOffset, 8); spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 2, SpvDecOffset, 16);
	return c->ivar = new_var(c, s, SpvScPushConstant);
}
static uint32_t load(hc *c, spv_buf *o, uint32_t t, uint32_t p) { uint32_t r = spv_new_id(&c->m); E(SpvOpLoad, 3, t, r, p); return r; }
static uint32_t slot_index(hc *c, spv_buf *o) { c->wide = 1; uint32_t v = native_push(c), p = spv_new_id(&c->m); E(SpvOpAccessChain, 4, ptr(c, SpvScPushConstant, c->u32), p, v, k32(c, 0)); return load(c, o, c->u32, p); }
static uint32_t push_word(hc *c, spv_buf *o, uint32_t byte)
{
	if (byte + 4 <= XP_PUSH_NEAR) { uint32_t v = native_push(c), p = spv_new_id(&c->m); E(SpvOpAccessChain, 5, ptr(c, SpvScPushConstant, c->u32), p, v, k32(c, 3), k32(c, byte / 4)); return load(c, o, c->u32, p); }
	if (!c->words) {
		uint32_t a = spv_new_id(&c->m), s = spv_new_id(&c->m), n = k32(c, XP_MAX_PUSH / 4);
		spv_emitv(&c->e.globals, SpvOpTypeArray, 3, a, c->u32, n); spv_emitv(&c->e.globals, SpvOpTypeStruct, 2, s, a);
		spv_emitv(&c->e.annots, SpvOpDecorate, 3, a, SpvDecArrayStride, 4); spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 0, SpvDecOffset, 0);
		c->words = push_view(c, s, 0);
	}
	uint32_t i = slot_index(c, o), p = spv_new_id(&c->m);
	E(SpvOpAccessChain, 7, ptr(c, SpvScUniform, c->u32), p, c->words, k32(c, 0), i, k32(c, 0), k32(c, byte / 4 & 63));
	return load(c, o, c->u32, p);
}

/* ---------------- addresses: uvec2, no 64-bit integers needed ---------------- */

static uint32_t pair(hc *c, spv_buf *o, uint32_t lo, uint32_t hi) { uint32_t r = spv_new_id(&c->m); E(SpvOpCompositeConstruct, 4, c->uv2, r, lo, hi); return r; }
static uint32_t half(hc *c, spv_buf *o, uint32_t a, uint32_t k) { uint32_t r = spv_new_id(&c->m); E(SpvOpCompositeExtract, 4, c->u32, r, a, k); return r; }
static uint32_t addr_add(hc *c, spv_buf *o, uint32_t a, val v)
{
	if (!v.id && !v.k) return a;
	uint32_t lo = half(c, o, a, 0), sum = bin(c, o, SpvOpIAdd, c->u32, lo, vid(c, o, v)), wrap = bin(c, o, OpULessThan, c->boolt, sum, lo), one = spv_new_id(&c->m);
	E(OpSelect, 5, c->u32, one, wrap, k32(c, 1), k32(c, 0));
	return pair(c, o, sum, bin(c, o, SpvOpIAdd, c->u32, half(c, o, a, 1), one));
}
static uint32_t push_addr(hc *c, spv_buf *o, uint32_t byte) { uint32_t lo = push_word(c, o, byte), hi = push_word(c, o, byte + 4); return pair(c, o, lo, hi); }
static uint32_t at(hc *c, spv_buf *o, uint32_t a, uint32_t t) { uint32_t r = spv_new_id(&c->m); c->phys = 1; E(SpvOpBitcast, 3, ptr(c, ScPhysical, t), r, a); return r; }
static uint32_t heap_addr(hc *c, spv_buf *o, int sampler) { uint32_t n = native_push(c), p = spv_new_id(&c->m); E(SpvOpAccessChain, 4, ptr(c, SpvScPushConstant, c->uv2), p, n, k32(c, 1 + sampler)); return load(c, o, c->uv2, p); }
static uint32_t load_at(hc *c, spv_buf *o, uint32_t a, uint32_t t) { uint32_t p = at(c, o, a, t), r = spv_new_id(&c->m); E(SpvOpLoad, 5, t, r, p, 2, 4); return r; }

/* ---------------- mappings ---------------- */

static uint32_t kind_bits(hc *c, uint32_t var, uint32_t t, uint32_t sc)
{
	const spv_inst *i = spv_def(&c->m, t); int ro = spv_decoration(&c->m, var, DecNonWritable, NULL);
	switch (i ? SPV_OP(*i) : 0) {
	case OpTypeSampler: return VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT;
	case OpTypeSampledImage: return VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT;
	case SpvOpTypeImage: return i->w[7] == 1 ? VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT : ro ? VK_SPIRV_RESOURCE_TYPE_READ_ONLY_IMAGE_BIT_EXT : VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT;
	case SpvOpTypeStruct:
		if (sc == SpvScUniform && !spv_decoration(&c->m, t, SpvDecBufferBlock, NULL)) return VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT;
		for (uint32_t k = 0, all = 1; !ro && k + 2 < SPV_WC(*i); k++) { all &= spv_member_decoration(&c->m, t, k, DecNonWritable, NULL); if (k + 3 == SPV_WC(*i)) ro = all; }
		return ro ? VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT : VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT;
	}
	return 0;
}
typedef struct { uint32_t off, istr, astr, push, addr, packed; const VkSamplerCreateInfo *emb; } place_t;
static place_t place_of(const VkDescriptorSetAndBindingMappingEXT *m, int comb, int smp)	/* smp: the sampler of a combined one */
{
	place_t p = { 0 };
#define ALL(s) p.off = smp ? s.samplerHeapOffset : s.heapOffset; p.emb = s.pEmbeddedSampler;
#define PUSH(s) p.packed = comb && s.useCombinedImageSamplerIndex; p.push = smp && !p.packed ? s.samplerPushOffset : s.pushOffset; p.istr = smp ? s.samplerHeapIndexStride : s.heapIndexStride;
#define ARR(s) p.astr = smp ? s.samplerHeapArrayStride : s.heapArrayStride;
#define ADDR(s) p.addr = smp && !p.packed ? s.samplerAddressOffset : s.addressOffset;
	switch ((int)m->source) {
	case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT: ALL(m->sourceData.constantOffset) ARR(m->sourceData.constantOffset) break;
	case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT: ALL(m->sourceData.pushIndex) PUSH(m->sourceData.pushIndex) ARR(m->sourceData.pushIndex) break;
	case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT: ALL(m->sourceData.indirectIndex) PUSH(m->sourceData.indirectIndex) ARR(m->sourceData.indirectIndex) ADDR(m->sourceData.indirectIndex) break;
	case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT: ALL(m->sourceData.indirectIndexArray) PUSH(m->sourceData.indirectIndexArray) ADDR(m->sourceData.indirectIndexArray) break;
	}
#undef ALL
#undef PUSH
#undef ARR
#undef ADDR
	return p;
}

/* the slot of a mapped variable's element arr */
static uint32_t slot_of(hc *c, spv_buf *o, const ent *v, int smp, val arr, int nu)
{
	const VkDescriptorSetAndBindingMappingEXT *m = v->map; int comb = v->kind == K_COMB;
	if (!m) return k32(c, 0);	/* not mapped: only allowed when never used */
	place_t p = place_of(m, comb, smp);
	if (p.emb && (smp || v->sampler)) return k32(c, c->embed(c->ctx, p.emb));
	arr.k += v->bind - m->firstBinding;
	val idx = { 0, 0 };
	if (m->source != VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT) {
		if (m->source == VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT) idx.id = push_word(c, o, p.push);
		else {
			val at4 = { 0, p.addr };
			if (m->source == VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT) at4 = vadd(c, o, at4, vmul(c, o, arr, 4));
			idx.id = load_at(c, o, addr_add(c, o, push_addr(c, o, p.push), at4), c->u32);
		}
		if (p.packed) idx.id = smp ? bin(c, o, SpvOpShiftRightLogical, c->u32, idx.id, k32(c, 20)) : bin(c, o, SpvOpBitwiseAnd, c->u32, idx.id, k32(c, 0xfffff));
	}
	uint32_t f = (p.off | p.istr | p.astr) % DESC ? 1 : DESC, r;
	r = vid(c, o, vadd(c, o, (val){ 0, p.off / f }, vadd(c, o, vmul(c, o, idx, p.istr / f), vmul(c, o, arr, p.astr / f))));
	if (f == 1) r = bin(c, o, SpvOpShiftRightLogical, c->u32, r, k32(c, 6));
	if (nu && op_of(c, r) != SpvOpConstant) nonuni(c, r);
	return r;
}
/* the address of a K_ADDR variable */
static uint32_t addr_of(hc *c, spv_buf *o, const ent *v)
{
	const VkDescriptorSetAndBindingMappingEXT *m = v->map;
	if (m->source == VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT) return push_addr(c, o, m->sourceData.pushAddressOffset);
	if (m->source == VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT) return load_at(c, o, addr_add(c, o, push_addr(c, o, m->sourceData.indirectAddress.pushOffset), (val){ 0, m->sourceData.indirectAddress.addressOffset }), c->uv2);
	uint32_t base = heap_addr(c, o, 0);
	return addr_add(c, o, base, (val){ push_word(c, o, m->sourceData.heapData.pushOffset), m->sourceData.heapData.heapOffset });
}

/* pointer p = var[slot], for uses that take the variable itself */
static uint32_t chain1(hc *c, spv_buf *o, uint32_t sc, uint32_t t, uint32_t var, uint32_t slot, int nu)
{
	uint32_t p = spv_new_id(&c->m); E(SpvOpAccessChain, 4, ptr(c, sc, t), p, var, slot); if (nu) nonuni(c, p); return p;
}
/* image and sampler of a combined one, loaded and joined as r */
static void load_combined(hc *c, spv_buf *o, uint32_t var, const ent *v, uint32_t img, uint32_t smp, uint32_t type, uint32_t r, int nu)
{
	uint32_t it = spv_def(&c->m, type)->w[2], st = sampler_type(c); int emb = v->map && place_of(v->map, 1, 1).emb;
	uint32_t i = load(c, o, it, chain1(c, o, ScUniformConstant, it, var, img, nu)), s = load(c, o, st, chain1(c, o, ScUniformConstant, st, heap_var(c, st, ScUniformConstant, emb ? 2 : 1, 0), smp, nu));
	if (nu) { nonuni(c, i); nonuni(c, s); }
	E(OpSampledImage, 4, type, r, i, s);
}

static uint32_t align_of(hc *c, uint32_t t)
{
	const spv_inst *i = spv_def(&c->m, t); uint32_t a = 8;
	switch (i ? SPV_OP(*i) : 0) {
	case SpvOpTypeInt: case SpvOpTypeFloat: return i->w[2] / 8;
	case SpvOpTypeVector: case SpvOpTypeMatrix: case SpvOpTypeArray: case SpvOpTypeRuntimeArray: return align_of(c, i->w[2]);
	case SpvOpTypeStruct: for (uint32_t k = 2; k < SPV_WC(*i); k++) { uint32_t b = align_of(c, i->w[k]); if (b < a) a = b; } return a;
	case SpvOpTypePointer: return 8;
	}
	return 4;
}
/* w[k..]: memory operands of an access through a physical pointer: they need an alignment */
static int with_align(uint32_t *v, int n, const uint32_t *w, uint32_t k, uint32_t wc, uint32_t al)
{
	uint32_t mask = k < wc ? w[k++] : 0; int had = mask & 2;
	v[n++] = mask | 2; if (!had) v[n++] = al;
	while (k < wc && n < 60) v[n++] = w[k++];
	return n;
}

/* ---------------- untyped pointers ---------------- */

static uint32_t id_decoration(hc *c, uint32_t id, uint32_t dec)
{
	for (int i = 0; i < c->m.first_type; i++) { const uint32_t *w = c->m.ins[i].w; if (SPV_OP(c->m.ins[i]) == SpvOpDecorateId && w[1] == id && w[2] == dec) return w[3]; }
	return 0;
}
static uint32_t member_id_decoration(hc *c, uint32_t id, uint32_t mem, uint32_t dec)
{
	for (int i = 0; i < c->m.first_type; i++) { const uint32_t *w = c->m.ins[i].w; if (SPV_OP(c->m.ins[i]) == OpMemberDecorateIdEXT && w[1] == id && w[2] == mem && w[3] == dec) return w[4]; }
	return 0;
}
/* a constant by its id: known now, or added in the shader (specialization) */
static val constant(hc *c, spv_buf *o, uint32_t id) { return op_of(c, id) == OpConstantSizeOf ? (val){ 0, DESC } : index_of(c, o, id); }

static int matrices(hc *c, uint32_t t) { while (op_of(c, t) == SpvOpTypeArray || op_of(c, t) == SpvOpTypeRuntimeArray) t = spv_def(&c->m, t)->w[2]; return op_of(c, t) == SpvOpTypeMatrix; }
/* whether a step into t can be counted in bytes (a matrix needs the layout its struct member has) */
static int steps(hc *c, uint32_t t, uint32_t ix)
{
	const spv_inst *i = spv_def(&c->m, t); uint32_t op = i ? SPV_OP(*i) : 0, mem;
	if (t < c->bound && c->holds[t]) return 1;
	if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray) return !matrices(c, t);
	return op == SpvOpTypeStruct && spv_const_value(&c->m, ix, &mem) && mem + 2 < SPV_WC(*i) && !matrices(c, i->w[2 + mem]);
}
/* walks an access chain into a heap from type *pt as far as steps() allows: adds to slots and bytes, *used indices */
static int heap_walk(hc *c, spv_buf *o, uint32_t *pt, const uint32_t *ix, uint32_t n, uint32_t *used, val *slots, val *bytes)
{
	uint32_t t = *pt, k;
	for (k = 0; k < n && steps(c, t, ix[k]); k++) {
		const spv_inst *i = spv_def(&c->m, t); uint32_t op = i ? SPV_OP(*i) : 0, lit;
		if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray) {
			val x = index_of(c, o, ix[k]), s = { 0, DESC }; uint32_t id = id_decoration(c, t, DecArrayStrideId);
			if (id) s = constant(c, o, id); else if (spv_decoration(&c->m, t, SpvDecArrayStride, &lit)) s.k = lit;
			if (s.id) *bytes = vadd(c, o, *bytes, (val){ bin(c, o, SpvOpIMul, c->u32, vid(c, o, x), vid(c, o, s)), 0 });
			else if (s.k % DESC) *bytes = vadd(c, o, *bytes, vmul(c, o, x, s.k));
			else *slots = vadd(c, o, *slots, vmul(c, o, x, s.k / DESC));
			t = i->w[2];
		} else if (op == SpvOpTypeStruct) {
			uint32_t mem, id; if (!spv_const_value(&c->m, ix[k], &mem) || mem + 2 >= SPV_WC(*i)) FAIL(c, "member index");
			if ((id = member_id_decoration(c, t, mem, DecOffsetId))) *bytes = vadd(c, o, *bytes, constant(c, o, id));
			else if (spv_member_decoration(&c->m, t, mem, SpvDecOffset, &lit)) bytes->k += lit;
			t = i->w[2 + mem];
		} else FAIL(c, "heap chain type");
	}
	*pt = t; *used = k; return 1;
}
static uint32_t join(hc *c, spv_buf *o, val slots, val bytes, int nu)
{
	if (!bytes.id) { slots.k += bytes.k / DESC; bytes.k = 0; }
	uint32_t r = vid(c, o, slots);
	if (bytes.id) r = bin(c, o, SpvOpIAdd, c->u32, r, bin(c, o, SpvOpShiftRightLogical, c->u32, vid(c, o, bytes), k32(c, 6)));
	if (nu && slots.id | bytes.id) nonuni(c, r);
	return r;
}
static uint32_t heap_slot(hc *c, spv_buf *o, const ent *x) { return join(c, o, x->at.s, x->at.b, x->nonuni); }
static uint32_t heap_data(hc *c, spv_buf *o, const ent *x) { return addr_add(c, o, heap_addr(c, o, x->sampler), vadd(c, o, vmul(c, o, x->at.s, DESC), x->at.b)); }
/* the type an access chain ends at */
static uint32_t leaf(hc *c, uint32_t t, const uint32_t *ix, uint32_t n)
{
	for (uint32_t k = 0; k < n; k++) {
		const spv_inst *i = spv_def(&c->m, t); uint32_t op = i ? SPV_OP(*i) : 0, mem;
		if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray || op == SpvOpTypeVector || op == SpvOpTypeMatrix) t = i->w[2];
		else if (op == SpvOpTypeStruct && spv_const_value(&c->m, ix[k], &mem) && mem + 2 < SPV_WC(*i)) t = i->w[2 + mem];
		else return 0;
	}
	return t;
}
/* t as the data of a buffer: a Block, made around t if it is none (*wrapped) */
static uint32_t block_for(hc *c, uint32_t t, int *wrapped)
{
	*wrapped = !has_block(c, t); if (!*wrapped) return t;
	for (int i = 0; i < c->nv; i++) if (c->v[i].set == ~0u && c->v[i].type == t) return c->v[i].var;
	if (c->nv == 96) { c->why = "too many types"; return 0; }
	uint32_t s = spv_new_id(&c->m); spv_emitv(&c->e.globals, SpvOpTypeStruct, 2, s, t);
	spv_emitv(&c->e.annots, SpvOpDecorate, 2, s, SpvDecBlock); spv_emitv(&c->e.annots, SpvOpMemberDecorate, 4, s, 0, SpvDecOffset, 0);
	c->v[c->nv++] = (hvar){ t, 0, ~0u, 0, s }; return s;
}
static uint32_t size_of(hc *c, uint32_t t) { const spv_inst *i = spv_def(&c->m, t); uint32_t op = i ? SPV_OP(*i) : 0; return op == SpvOpTypeInt || op == SpvOpTypeFloat ? i->w[2] : op == SpvOpTypeVector ? i->w[3] * size_of(c, i->w[2]) : 0; }

/* pointer to type t at the start of what untyped pointer p points to; 0: not possible */
static uint32_t typed(hc *c, spv_buf *o, uint32_t p, const ent *x, uint32_t t)
{
	if (x->kind == K_TYPED) return x->type == t ? p : 0;
	if (x->kind != K_BUF) return 0;
	int wr; uint32_t b = block_for(c, t, &wr), v = b ? heap_var(c, b, x->sc, 0, x->dec) : 0, r = spv_new_id(&c->m); if (!v) return 0;
	if (wr) E(SpvOpAccessChain, 5, ptr(c, x->sc, t), r, v, x->a, k32(c, 0)); else E(SpvOpAccessChain, 4, ptr(c, x->sc, t), r, v, x->a);
	if (x->nonuni) nonuni(c, r);
	return r;
}

/* ---------------- one instruction ---------------- */

static int is_chain(uint32_t op) { return op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain; }

static int rewrite(hc *c, int i)
{
	uint32_t *w = c->m.ins[i].w, wc = SPV_WC(c->m.ins[i]), op = SPV_OP(c->m.ins[i]), v[64]; spv_buf *o = &c->e.repl[i]; ent *x; int n = 0;
	if (wc > 56 && (is_chain(op) || op == OpUntypedAccessChain || op == OpUntypedInBoundsAccessChain)) FAIL(c, "long access chain");
	switch (op) {
	case SpvOpCopyObject:
		if (!(x = T(c, w[3]))) return 1;
		if (x->kind == K_MEM || x->kind == K_TYPED) FAIL(c, "copied pointer");
		c->t[w[2]] = *x; c->e.drop[i] = 1; c->gone[w[2]] = 1; return 1;
	case SpvOpAccessChain: case SpvOpInBoundsAccessChain: {
		if (!(x = T(c, w[3]))) return 1;
		uint32_t to = spv_def(&c->m, w[1])->w[3], k = 4, base = w[3], sc = x->sc; int nu = c->nu[w[2]]; val arr = { 0, 0 };
		if (x->kind == K_DESC || x->kind == K_COMB) {
			if (x->type) { nu |= c->nu[w[4]]; arr = index_of(c, o, w[k++]); }	/* the app's array */
			if (x->kind == K_COMB) {
				ent r = { K_COMBPTR, 0, nu, 0, w[3], slot_of(c, o, x, 0, arr, nu), slot_of(c, o, x, 1, arr, nu) }; c->t[w[2]] = r; c->gone[w[2]] = 1;
				if (!o->n) c->e.drop[i] = 1;
				return 1;
			}
			v[n++] = w[1]; v[n++] = w[2]; v[n++] = w[3]; v[n++] = slot_of(c, o, x, 0, arr, nu);
			if (nu && !c->nu[w[2]]) nonuni(c, w[2]);
		} else if (x->kind == K_ADDR || x->kind == K_PUSH) {
			v[n++] = ptr(c, sc, to); v[n++] = w[2];
			if (x->kind == K_ADDR) v[n++] = at(c, o, addr_of(c, o, x), x->a); else if (sc == SpvScPushConstant) { v[n++] = native_push(c); v[n++] = k32(c, x->b); } else { v[n++] = x->a; v[n++] = k32(c, 0); v[n++] = slot_index(c, o); }
			c->t[w[2]] = (ent){ K_MEM, .sc = sc, .type = to };
		} else if (x->kind == K_MEM) { v[n++] = ptr(c, sc, to); v[n++] = w[2]; v[n++] = base; c->t[w[2]] = (ent){ K_MEM, .sc = sc, .type = to }; }
		else FAIL(c, "typed chain on an untyped pointer");
		for (; k < wc; k++) v[n++] = w[k];
		spv_emit(o, op, n, v); return 1; }
	case SpvOpLoad: {
		if (!(x = T(c, w[3]))) return 1;
		int nu = c->nu[w[2]] | x->nonuni; uint32_t p = 0, al = 0;
		if (x->kind == K_COMB) { uint32_t a = slot_of(c, o, x, 0, (val){ 0, 0 }, 0), b = slot_of(c, o, x, 1, (val){ 0, 0 }, 0); load_combined(c, o, w[3], x, a, b, w[1], w[2], 0); return 1; }
		if (x->kind == K_COMBPTR) { load_combined(c, o, x->sc, T(c, x->sc), x->a, x->b, w[1], w[2], nu); return 1; }
		if (x->kind == K_DESC) p = chain1(c, o, x->sc, w[1], w[3], slot_of(c, o, x, 0, (val){ 0, 0 }, 0), 0);
		else if (x->kind == K_ADDR) { p = at(c, o, addr_of(c, o, x), x->a); al = 1; }
		else if (x->kind == K_PUSH && x->sc == SpvScPushConstant) { p = spv_new_id(&c->m); E(SpvOpAccessChain, 4, ptr(c, SpvScPushConstant, w[1]), p, native_push(c), k32(c, x->b)); }
		else if (x->kind == K_PUSH) { p = spv_new_id(&c->m); E(SpvOpAccessChain, 5, ptr(c, SpvScUniform, w[1]), p, x->a, k32(c, 0), slot_index(c, o)); }
		else if (x->kind == K_MEM) { p = w[3]; al = x->sc == ScPhysical; }
		else if (x->kind == K_HEAPPTR) {
			uint32_t t = op_of(c, w[1]);
			if (t == SpvOpTypeImage || t == OpTypeSampler) {
				p = heap_var(c, w[1], ScUniformConstant, x->sampler, 0); if (!p) return 0;
				p = chain1(c, o, ScUniformConstant, w[1], p, heap_slot(c, o, x), nu);
			} else if (c->holds[w[1]]) FAIL(c, "loaded type"); else { p = at(c, o, heap_data(c, o, x), w[1]); al = 1; }
		} else if (!(p = typed(c, o, w[3], x, w[1]))) {
			if (x->kind != K_TYPED || !size_of(c, w[1]) || size_of(c, w[1]) != size_of(c, x->type)) FAIL(c, "load with another type");
			uint32_t r = spv_new_id(&c->m); v[n++] = x->type; v[n++] = r; v[n++] = w[3]; for (uint32_t k = 4; k < wc; k++) v[n++] = w[k];
			if (x->sc == ScPhysical) { n = 3; n = with_align(v, n, w, 4, wc, align_of(c, x->type)); }
			spv_emit(o, op, n, v); E(SpvOpBitcast, 3, w[1], w[2], r); return 1;
		} else al = x->sc == ScPhysical;
		v[n++] = w[1]; v[n++] = w[2]; v[n++] = p;
		if (al) n = with_align(v, n, w, 4, wc, align_of(c, w[1])); else for (uint32_t k = 4; k < wc; k++) v[n++] = w[k];
		spv_emit(o, op, n, v); return 1; }
	case SpvOpStore: {
		if (T(c, w[2])) FAIL(c, "stored pointer");
		if (!(x = T(c, w[1]))) return 1;
		const spv_inst *od = spv_def(&c->m, w[2]); uint32_t t = od ? od->w[1] : 0, p = 0, val2 = w[2], al = 0; if (!t) FAIL(c, "stored value");
		if (x->kind == K_MEM) { p = w[1]; al = x->sc == ScPhysical; }
		else if (x->kind == K_ADDR) { p = at(c, o, addr_of(c, o, x), x->a); al = 1; }
		else if (x->kind == K_DESC) p = chain1(c, o, x->sc, t, w[1], slot_of(c, o, x, 0, (val){ 0, 0 }, 0), 0);
		else if (!(p = typed(c, o, w[1], x, t))) {
			if (x->kind != K_TYPED || !size_of(c, t) || size_of(c, t) != size_of(c, x->type)) FAIL(c, "store with another type");
			val2 = spv_new_id(&c->m); E(SpvOpBitcast, 3, x->type, val2, w[2]); p = w[1];
		}
		v[n++] = p; v[n++] = val2; if (al) n = with_align(v, n, w, 3, wc, align_of(c, t)); else for (uint32_t k = 3; k < wc; k++) v[n++] = w[k];
		spv_emit(o, op, n, v); return 1; }
	case OpImageTexelPointer: case OpArrayLength:
		if (!(x = T(c, w[3]))) return 1;
		if (x->kind != K_DESC) FAIL(c, op == OpArrayLength ? "length of a buffer without a descriptor" : "texel pointer");
		memcpy(v, w + 1, (wc - 1) * 4); { const spv_inst *vt = spv_def(&c->m, spv_def(&c->m, w[3])->w[1]); v[2] = chain1(c, o, x->sc, vt->w[3], w[3], slot_of(c, o, x, 0, (val){ 0, 0 }, 0), 0); }
		spv_emit(o, op, wc - 1, v); return 1;
	case OpFunctionCall: {
		int any = 0; for (uint32_t k = 4; k < wc; k++) any |= T(c, w[k]) != NULL; if (!any) return 1;
		if (wc > 60) FAIL(c, "call");
		memcpy(v, w + 1, (wc - 1) * 4);
		for (uint32_t k = 4; k < wc; k++) if ((x = T(c, w[k]))) {
			const spv_inst *vt = spv_def(&c->m, spv_def(&c->m, w[k])->w[1]);
			if (x->kind != K_DESC || x->type) FAIL(c, "resource passed to a function");
			v[k - 1] = chain1(c, o, x->sc, vt->w[3], w[k], slot_of(c, o, x, 0, (val){ 0, 0 }, 0), 0);
		}
		spv_emit(o, op, wc - 1, v); return 1; }
	case OpUntypedAccessChain: case OpUntypedInBoundsAccessChain: {
		if (!(x = T(c, w[4]))) FAIL(c, "untyped pointer");
		int nu = c->nu[w[2]] | x->nonuni; for (uint32_t k = 5; k < wc; k++) nu |= c->nu[w[k]];
		if (x->kind == K_HEAP || x->kind == K_HEAPPTR) {
			ent r = { K_HEAPPTR, x->sampler, nu, .at = x->at }; uint32_t t = w[3], used; if (!heap_walk(c, o, &t, w + 5, wc - 5, &used, &r.at.s, &r.at.b)) return 0;
			if (used == wc - 5) { c->t[w[2]] = r; c->gone[w[2]] = 1; if (!o->n) c->e.drop[i] = 1; return 1; }
			uint32_t to = leaf(c, t, w + 5 + used, wc - 5 - used), a = heap_data(c, o, &r); if (!to) FAIL(c, "heap data type");	/* data that lies in the heap itself */
			v[n++] = ptr(c, ScPhysical, to); v[n++] = w[2]; v[n++] = at(c, o, a, t); for (uint32_t k = 5 + used; k < wc; k++) v[n++] = w[k];
			spv_emit(o, SpvOpAccessChain, n, v);
			c->t[w[2]] = (ent){ K_TYPED, .sc = ScPhysical, .type = to }; return 1;
		}
		uint32_t to = leaf(c, w[3], w + 5, wc - 5), base = w[4]; if (!to) FAIL(c, "untyped chain");
		if (x->kind == K_BUF) {
			int wr; uint32_t b = block_for(c, w[3], &wr), hv = b ? heap_var(c, b, x->sc, 0, x->dec) : 0; if (!hv) return 0;
			v[n++] = ptr(c, x->sc, to); v[n++] = w[2]; v[n++] = hv; v[n++] = x->a; if (wr) v[n++] = k32(c, 0);
		} else if (x->kind == K_TYPED && x->type == w[3]) { v[n++] = ptr(c, x->sc, to); v[n++] = w[2]; v[n++] = base; }
		else FAIL(c, "untyped chain with another type");
		for (uint32_t k = 5; k < wc; k++) v[n++] = w[k];
		ent r = { K_TYPED, .nonuni = nu, .sc = x->sc, .type = to }; c->t[w[2]] = r; spv_emit(o, op == OpUntypedAccessChain ? SpvOpAccessChain : SpvOpInBoundsAccessChain, n, v);
		if (nu && !c->nu[w[2]]) nonuni(c, w[2]);
		return 1; }
	case OpBufferPointer: {
		if (!(x = T(c, w[3])) || x->kind != K_HEAPPTR) FAIL(c, "buffer pointer");
		const spv_inst *pt = spv_def(&c->m, w[1]); int nu = c->nu[w[2]] | x->nonuni; uint32_t dec = (spv_decoration(&c->m, w[2], DecCoherent, NULL) ? 1 : 0) | (spv_decoration(&c->m, w[2], DecVolatile, NULL) ? 2 : 0) |
			(spv_decoration(&c->m, w[2], DecNonWritable, NULL) ? 4 : 0) | (spv_decoration(&c->m, w[2], DecNonReadable, NULL) ? 8 : 0);
		if (SPV_OP(*pt) == OpTypeUntypedPointer) { ent r = { K_BUF, .nonuni = nu, .dec = dec, .sc = pt->w[2], .a = heap_slot(c, o, x) }; c->t[w[2]] = r; c->gone[w[2]] = 1; if (!o->n) c->e.drop[i] = 1; return 1; }
		for (int j = 0; j < c->m.first_type; j++) { const uint32_t *q = c->m.ins[j].w; if (SPV_OP(c->m.ins[j]) == SpvOpDecorate && q[1] == w[2] && q[2] >= DecRestrict && q[2] <= DecNonReadable) c->e.drop[j] = 1; }	/* the variable has them */
		int wr; uint32_t b = block_for(c, pt->w[3], &wr), hv = b ? heap_var(c, b, pt->w[2], 0, dec) : 0, sl = heap_slot(c, o, x); if (!hv) return 0;
		if (wr) E(SpvOpAccessChain, 5, w[1], w[2], hv, sl, k32(c, 0)); else E(SpvOpAccessChain, 4, w[1], w[2], hv, sl);
		if (nu && !c->nu[w[2]]) nonuni(c, w[2]);
		return 1; }
	case OpUntypedImageTexelPointer: {
		if (!(x = T(c, w[4])) || x->kind != K_HEAPPTR) FAIL(c, "texel pointer");
		uint32_t hv = heap_var(c, w[3], ScUniformConstant, 0, 0); if (!hv) return 0;
		uint32_t p = chain1(c, o, ScUniformConstant, w[3], hv, heap_slot(c, o, x), x->nonuni), st = spv_def(&c->m, w[3])->w[2];
		E(OpImageTexelPointer, 5, ptr(c, ScImage, st), w[2], p, w[5], w[6]); return 1; }
	case OpUntypedArrayLength: {
		if (!(x = T(c, w[4]))) FAIL(c, "untyped length");
		uint32_t p = has_block(c, w[3]) ? typed(c, o, w[4], x, w[3]) : 0; if (!p) FAIL(c, "untyped length");
		E(OpArrayLength, 4, w[1], w[2], p, w[5]); return 1; }
	case OpUntypedPtrAccessChain: case OpUntypedInBoundsPtrAccessChain: FAIL(c, "untyped pointer arithmetic");
	case SpvOpCopyMemory: case 64: case OpSelect: case OpPhi: case OpReturnValue: case SpvOpPtrAccessChain:
		for (uint32_t k = op == SpvOpCopyMemory || op == 64 || op == OpReturnValue ? 1 : 3; k < wc; k++) if (T(c, w[k]) && !(op == SpvOpCopyMemory && T(c, w[k])->kind == K_TYPED)) FAIL(c, "pointer used in a way not handled");
		return 1;
	default:
		if (op >= 227 && op <= 242 && (x = T(c, op == 228 ? w[1] : w[3]))) {	/* atomics */
			if (x->kind == K_MEM) return 1;
			if (x->kind == K_TYPED && (op == 228 || x->type == w[1])) return 1;
			FAIL(c, "atomic with another type");
		}
		return 1;
	}
}

/* ---------------- the module ---------------- */

static uint32_t find_type(hc *c, uint32_t op, uint32_t a, uint32_t b)
{
	for (int i = c->m.first_type; i < c->m.first_fn; i++) { const uint32_t *w = c->m.ins[i].w; if (SPV_OP(c->m.ins[i]) == op && (op == SpvOpTypeBool || (w[2] == a && w[3] == b))) return w[1]; }
	uint32_t id = spv_new_id(&c->m); spv_emitv(&c->e.globals, op, op == SpvOpTypeBool ? 1 : 3, id, a, b); return id;
}

/* bytes from the start of t to its end, a lot if that is not known */
static uint32_t extent(hc *c, uint32_t t)
{
	const spv_inst *i = spv_def(&c->m, t); uint32_t k, n, s, end = 0; enum { LOT = 1 << 20 };
	switch (i ? SPV_OP(*i) : 0) {
	case SpvOpTypeInt: case SpvOpTypeFloat: return i->w[2] / 8;
	case SpvOpTypePointer: return 8;
	case SpvOpTypeVector: return extent(c, i->w[2]) * i->w[3];
	case SpvOpTypeArray: return spv_decoration(&c->m, t, SpvDecArrayStride, &s) && spv_const_value(&c->m, i->w[3], &n) && n < 1024 && s < 1024 ? n * s : LOT;
	case SpvOpTypeStruct:
		for (k = 0; k + 2 < SPV_WC(*i); k++) {
			uint32_t m = i->w[k + 2], e, at; const spv_inst *x = spv_def(&c->m, m);
			if (!spv_member_decoration(&c->m, t, k, SpvDecOffset, &at)) return LOT;
			if (matrices(c, m)) { if (SPV_OP(*x) != SpvOpTypeMatrix || !spv_member_decoration(&c->m, t, k, 7 /* MatrixStride */, &s)) return LOT; e = s * 4; } else e = extent(c, m);
			if (at > LOT || e >= LOT) return LOT;
			if (at + e > end) end = at + e;
		}
		return end;
	}
	return LOT;
}
/* the push data seen as t, from byte off on */
static void push_struct(hc *c, ent *r, uint32_t t, uint32_t off)
{
	r->kind = K_PUSH;
	if (off <= XP_PUSH_NEAR && extent(c, t) <= XP_PUSH_NEAR - off && c->nnear < 8) { r->sc = SpvScPushConstant; r->b = 4 + c->nnear; c->near[c->nnear].t = t; c->near[c->nnear++].off = off; }
	else { r->sc = SpvScUniform; r->a = push_view(c, t, off); }
}

/* a variable with a set and binding, or the push constants */
static int variable(hc *c, int i, const VkShaderDescriptorSetAndBindingMappingInfoEXT *mi)
{
	const uint32_t *w = c->m.ins[i].w; uint32_t id = w[2], sc = w[3], set, bind; const spv_inst *pt = spv_def(&c->m, w[1]);
	if (!pt || SPV_OP(*pt) != SpvOpTypePointer) return 1;
	uint32_t t = pt->w[3], arr = op_of(c, t) == SpvOpTypeArray || op_of(c, t) == SpvOpTypeRuntimeArray ? t : 0; if (arr) t = spv_def(&c->m, arr)->w[2];
	ent r = { .kind = K_DESC, .sc = sc, .type = arr };	/* type: the app declared an array */
	if (sc == SpvScPushConstant) { r.type = 0; t = pt->w[3]; push_struct(c, &r, t, 0); goto moved; }
	if ((sc != ScUniformConstant && sc != SpvScUniform && sc != SpvScStorageBuffer) || !spv_decoration(&c->m, id, SpvDecDescriptorSet, &set) || !spv_decoration(&c->m, id, SpvDecBinding, &bind)) return 1;
	uint32_t bits = kind_bits(c, id, t, sc); if (!bits) FAIL(c, "resource type");
	for (uint32_t k = 0; mi && k < mi->mappingCount && !r.map; k++) {
		const VkDescriptorSetAndBindingMappingEXT *m = &mi->pMappings[k];
		if (m->descriptorSet == set && bind >= m->firstBinding && bind - m->firstBinding < m->bindingCount && (m->resourceMask & bits)) r.map = m;
	}
	r.bind = bind;
	if (r.map) switch ((int)r.map->source) {
	case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT: case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT:
	case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT: case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT: break;
	case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT:
		if (arr || bits != VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT) FAIL(c, "push data mapping");
		push_struct(c, &r, t, r.map->sourceData.pushDataOffset); goto moved;
	case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT: case VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT: case VK_DESCRIPTOR_MAPPING_SOURCE_RESOURCE_HEAP_DATA_EXT:
		if (arr || op_of(c, t) != SpvOpTypeStruct) FAIL(c, "address mapping");
		r.kind = K_ADDR; r.sc = ScPhysical; r.a = t; c->t[id] = r; c->e.drop[i] = 1; c->gone[id] = 1; return 1;
	default: FAIL(c, "mapping source");
	}
	uint32_t to = 0;
	if (op_of(c, t) == OpTypeSampledImage) { r.kind = K_COMB; t = spv_def(&c->m, t)->w[2]; }
	else if (op_of(c, t) == OpTypeSampler) { r.sampler = 1; to = r.map && place_of(r.map, 0, 0).emb ? 2 : 1; }
	for (int j = 0; j < c->m.first_type; j++) { uint32_t *d = c->m.ins[j].w; if (SPV_OP(c->m.ins[j]) == SpvOpDecorate && d[1] == id) { if (d[2] == SpvDecDescriptorSet) d[3] = to; else if (d[2] == SpvDecBinding) d[3] = 0; } }
	c->e.drop[i] = 1; c->t[id] = r;
	uint32_t p = ptr(c, sc, runtime_array(c, t)); spv_emitv(&c->e.globals, SpvOpVariable, 3, p, id, sc);
	return 1;
moved:	/* the struct is an element of the slots now, no Block of its own unless another variable needs it */
	c->t[id] = r; c->e.drop[i] = 1; c->gone[id] = 1; int users = 0;
	for (int j = c->m.first_type; j < c->m.first_fn; j++) if (SPV_OP(c->m.ins[j]) == SpvOpTypePointer && c->m.ins[j].w[3] == t && c->m.ins[j].w[1] != w[1]) users++;
	for (int j = c->m.first_type; j < c->m.first_fn; j++) if (j != i && SPV_OP(c->m.ins[j]) == SpvOpVariable && c->m.ins[j].w[1] == w[1]) users++;
	if (!users) for (int j = 0; j < c->m.first_type; j++) if (SPV_OP(c->m.ins[j]) == SpvOpDecorate && c->m.ins[j].w[1] == t && c->m.ins[j].w[2] == SpvDecBlock) c->e.drop[j] = 1;
	return 1;
}

static int globals(hc *c, const VkShaderDescriptorSetAndBindingMappingInfoEXT *mi)
{
	int found = 0;
	for (int i = 0; i < c->m.first_fn; i++) {
		uint32_t *w = c->m.ins[i].w, op = SPV_OP(c->m.ins[i]), wc = SPV_WC(c->m.ins[i]);
		if (op == SpvOpCapability && (w[1] == 5128 || w[1] == 4473)) c->e.drop[i] = 1;
		else if (op == SpvOpExtension && (!strcmp((char *)(w + 1), "SPV_EXT_descriptor_heap") || !strcmp((char *)(w + 1), "SPV_KHR_untyped_pointers"))) c->e.drop[i] = 1;
		else if (op == OpMemberDecorateIdEXT || (op == SpvOpDecorateId && w[2] == DecArrayStrideId)) c->e.drop[i] = 1;
		else if (op == OpTypeUntypedPointer || op == OpTypeBuffer) { c->e.drop[i] = 1; c->gone[w[1]] = 1; c->holds[w[1]] = op == OpTypeBuffer; }
		else if (op == SpvOpTypeImage || op == OpTypeSampler || op == OpTypeSampledImage || op == 4456) c->holds[w[1]] = 1;
		else if (op == OpUntypedVariable) {
			uint32_t b; if (!spv_decoration(&c->m, w[2], DecBuiltIn, &b) || (b != BuiltInSamplerHeap && b != BuiltInResourceHeap)) FAIL(c, "untyped variable");
			c->t[w[2]] = (ent){ K_HEAP, b == BuiltInSamplerHeap }; c->e.drop[i] = 1; c->gone[w[2]] = 1; found = 1;
		} else if (op == OpConstantSizeOf) { if (spv_def(&c->m, w[1])->w[2] == 64) spv_emitv(&c->e.repl[i], SpvOpConstant, 4, w[1], w[2], DESC, 0); else spv_emitv(&c->e.repl[i], SpvOpConstant, 3, w[1], w[2], DESC); }
		else if (op == SpvOpTypeArray || op == SpvOpTypeRuntimeArray || op == SpvOpTypeStruct) {	/* structs of descriptors exist only in untyped chains */
			for (uint32_t k = 2; k < (op == SpvOpTypeStruct ? wc : 3); k++) if (w[k] < c->bound && c->holds[w[k]]) { c->holds[w[1]] = 1; if (op == SpvOpTypeStruct || c->gone[w[k]]) { c->e.drop[i] = 1; c->gone[w[1]] = 1; } }
		} else if (op == SpvOpVariable) { if (!variable(c, i, mi)) return -1; found |= T(c, w[2]) != NULL; }
	}
	return found;
}

int xpvk_heap(const uint32_t *code, size_t nw, const VkShaderDescriptorSetAndBindingMappingInfoEXT *mi, xp_embed embed, void *ctx, uint32_t **out, size_t *outn, int *wide, const char **why)
{
	hc *c = calloc(1, sizeof(*c)); int r = -1; if (!c) return -1;
	c->embed = embed; c->ctx = ctx; if (why) *why = "not SPIR-V";
	if (spv_parse(&c->m, code, nw)) { free(c); return -1; }
	spv_edit_init(&c->e, &c->m); c->bound = c->m.hdr[3];
	c->t = calloc(c->bound + 1, sizeof(ent)); c->gone = calloc(c->bound + 1, 1); c->nu = calloc(c->bound + 1, 1); c->holds = calloc(c->bound + 1, 1);
	c->u32 = spv_type_int(&c->m, &c->e, 32, 0); c->uv2 = find_type(c, SpvOpTypeVector, c->u32, 2); c->boolt = find_type(c, SpvOpTypeBool, 0, 0);
	for (int i = 0; i < c->m.first_type; i++) if (SPV_OP(c->m.ins[i]) == SpvOpDecorate && c->m.ins[i].w[2] == SpvDecNonUniform && c->m.ins[i].w[1] < c->bound) c->nu[c->m.ins[i].w[1]] = 1;
	int f = globals(c, mi); if (f <= 0) { r = f; goto done; }
	for (int i = c->m.first_fn; i < c->m.nins; i++) if (!rewrite(c, i) || c->why) goto done;
	/* names and decorations of what is no more; the memory model; the interfaces */
	for (int i = 0; i < c->m.first_type; i++) {
		uint32_t *w = c->m.ins[i].w, op = SPV_OP(c->m.ins[i]), wc = SPV_WC(c->m.ins[i]);
		if ((op == SpvOpName || op == SpvOpMemberName || op == SpvOpDecorate || op == SpvOpMemberDecorate || op == SpvOpDecorateId) && w[1] < c->bound && c->gone[w[1]]) c->e.drop[i] = 1;
		if (op == OpMemoryModel && c->phys) spv_emitv(&c->e.repl[i], op, 2, 5348, w[2]);
		if (op == SpvOpEntryPoint) {
			uint32_t *v = malloc((wc + c->nnv) * 4), k = 3, n; if (!v) goto done;
			while (k < wc && w[k] >> 24 && (w[k] >> 16 & 255) && (w[k] >> 8 & 255) && (w[k] & 255)) k++;	/* the name */
			k++; n = k - 1; memcpy(v, w + 1, n * 4);
			for (; k < wc; k++) if (!(w[k] < c->bound && c->gone[w[k]])) v[n++] = w[k];
			for (int j = 0; j < c->nnv && c->m.hdr[1] >= 0x10400; j++) v[n++] = c->nvars[j];
			spv_emit(&c->e.repl[i], op, n, v); free(v);
		}
	}
	if (c->nnv == 128) { c->why = "too many variables"; goto done; }
	static const uint32_t caps[] = { 28, 29, 30, 31, 5302 }, nucaps[] = { 5301, 5306, 5307, 5308, 5309 };
	for (int i = 0; i < 5; i++) spv_emitv(&c->e.caps, SpvOpCapability, 1, caps[i]);
	for (int i = 0; i < 5 && c->nonuni; i++) spv_emitv(&c->e.caps, SpvOpCapability, 1, nucaps[i]);
	if (c->phys) spv_emitv(&c->e.caps, SpvOpCapability, 1, 5347);
	uint32_t s[9] = { 0 }; memcpy(s, "SPV_EXT_descriptor_indexing", 28); spv_emit(&c->e.caps, SpvOpExtension, 7, s);
	if (c->phys) { memset(s, 0, 36); memcpy(s, "SPV_KHR_physical_storage_buffer", 32); spv_emit(&c->e.caps, SpvOpExtension, 8, s); }
	r = spv_write(&c->m, &c->e, out, outn) ? -1 : 1;
done:
	if (why) *why = c->why ? c->why : "";
	if (wide) *wide = c->wide;
	free(c->t); free(c->gone); free(c->nu); free(c->holds); spv_edit_free(&c->e, &c->m); spv_free(&c->m); free(c);
	return r;
}
