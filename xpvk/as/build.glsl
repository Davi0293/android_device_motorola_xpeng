// Common parts of the GPU tree builder (accel.c). Everything goes through addresses; one push constant block for all passes.
// 32-bit accesses only: the driver gets others wrong through buffers (spv_8bit.c, spv_int64.c).
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_arithmetic : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_KHR_shader_subgroup_shuffle : require
layout(constant_id = 0) const uint S = 64;	// subgroup size
layout(constant_id = 1) const uint MODE = 0;	// pass within a shader
layout(local_size_x_id = 0) in;

layout(buffer_reference, scalar, buffer_reference_align = 4) buffer U32 { uint v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 4) coherent buffer U32c { uint v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 16) buffer Slots { uvec4 v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 8) coherent buffer U64c { uvec2 v[]; };
#ifndef PAIRS
#define PAIRS U32c	// what b is to a shader: single words, or pairs
#endif

struct Bin {		// inner node of the two-way tree, 88 bytes
	vec3 box[4];		// of its first kid from and to, of its second
	uvec3 kids;		// the two; how to spread the leaves below over wide nodes: 3 bits for each number n of places from 8 down to 2 (n * 3 - 6: where): how many of them the first kid gets; and from bit 21 on how many leaves there are, 8 at most
	vec3 cost; vec4 more;	// for 1 to 7 places: what the wide nodes at and below this one cost a ray, the sum of their areas
};
layout(buffer_reference, scalar, buffer_reference_align = 8) coherent buffer Bins { Bin v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 16) coherent buffer Work {	// head of the scratch memory
	ivec3 lo, hi;		// bounds as ordered integers
	uint inner;		// two-way nodes made
	uint slots, tasks, leaves, next;	// wide tree: slots given out, nodes to do, leaves placed, next node to take
	uint live, fill, extra, no; uvec2 part[2];	// part: wide.comp level by level: from which task to which, for this level and the next; extra: leaves behind those of the instances, for objects in parts; leaves that count: not the inactive ones, and two triangles that share an edge are one; how many are in the list
};
layout(push_constant) uniform Pc {
	uvec2 dst;		// the acceleration structure (no pointer: the compiler refuses casts between pointers)
	Work work;
	Slots leaf;		// leaves, 64 bytes each. Triangles: v0 v1 v2 v3, the second is v2 v1 v3; w: number, geometry, number of the second or ~0, how both were turned. LIVE in the last word
	Bins bins;
	U32c a; PAIRS b;		// key/id pairs; b also: ranges (n words), then tasks (n pairs), all ones when their pass starts
	uvec2 src, idx, xf;	// one geometry: vertices, indices, transform
	uint n;			// primitives in all
	uint first, count;	// of this geometry
	uint stride, fmt, ifmt, geom, kind;	// kind 0 triangles, 1 boxes, 2 instances
	uint shift, pad;
	uvec2 ext;		// keys: the memory to fill with ones; copies: the size
} pc;

#ifndef SPIN
#define SPIN 1000000u	// no loop may hang the GPU, whatever happens
#endif
#define INNER 0x80000000u
#define LIVE 0x80000000u
const uint NONE = ~0u;
int enc(float f) { int i = floatBitsToInt(f); return i < 0 ? int(0x80000000u) - i : i; }	// order-preserving
float dec(int i) { return intBitsToFloat(i < 0 ? int(0x80000000u) - i : i); }
vec3 dec3(ivec3 i) { return vec3(dec(i.x), dec(i.y), dec(i.z)); }
uvec2 add(uvec2 a, uint o) { uint c, l = uaddCarry(a.x, o, c); return uvec2(l, a.y + c); }
float area(vec3 lo, vec3 hi) { vec3 e = hi - lo; return e.x * e.y + e.y * e.z + e.z * e.x; }
void leaf_box(uint i, out vec3 lo, out vec3 hi)
{
	vec3 a = uintBitsToFloat(pc.leaf.v[i * 4u].xyz), b = uintBitsToFloat(pc.leaf.v[i * 4u + 1u].xyz); if (pc.kind != 0u) { lo = a; hi = b; return; }
	vec3 c = uintBitsToFloat(pc.leaf.v[i * 4u + 2u].xyz), d = uintBitsToFloat(pc.leaf.v[i * 4u + 3u].xyz); lo = min(min(a, b), min(c, d)); hi = max(max(a, b), max(c, d));
}
// The grid of a tree: 16 bits per axis over its bounds, steps are powers of two.
void grid(out vec3 org, out vec3 scl)
{
	if (pc.work.lo.x > pc.work.hi.x) { org = vec3(0); scl = vec3(1); return; }
	vec3 lo = dec3(pc.work.lo), e = dec3(pc.work.hi) - lo; float m = max(max(e.x, e.y), e.z); if (!(m > 0.0)) m = 1.0;
	e = max(e, vec3(m / 4096.0)); scl = uintBitsToFloat(floatBitsToUint(65000.0 / e) & 0x7f800000u); org = lo - 2.0 / scl;
}
