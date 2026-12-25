// Ray queries in software: what SPIR-V's OpRayQuery* instructions are replaced with (rqlink.c). State in struct RQ, one function per instruction.
// Compiled alone (rqlib.comp) it is the library that goes into apps' shaders. All memory through addresses.
#ifndef STACK
#define STACK 20	// entries, one per level with something left to visit; 9 at most with 1.5 M triangles. A deeper tree would lose the farthest one
#endif
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Tree { uvec4 v[]; };
#define NODE(a, i) Tree(a).v[8u + (i)]		// texel i behind the header of the tree at address a

// Address of an instance's bottom level: bits 6-37 in x, 38-45 in the top of w. HIGHVA: for desktop drivers with addresses at the top end (bit 45 = sign).
#ifdef HIGHVA
uvec2 blas_of(uvec4 w) { return uvec2(w.x << 6, w.x >> 26 | (w.w >> 24 & 127u) << 6 | (w.w >> 31 != 0u ? 0xffff8000u : 0u)); }
#else
uvec2 blas_of(uvec4 w) { return uvec2(w.x << 6, w.x >> 26 | (w.w >> 24) << 6); }
#endif

// The fewer registers this takes, the more rays the 660 runs at once (6 waves up to 21 registers, 4 up to 32), and that decides the speed. So a hit is only the
// slot of its leaf: what else there is to know about it is worked out when the shader asks.
#ifdef F16
#define HU uint16_t	// small numbers take half a register
#else
#define HU uint
#endif
struct RQ {
	vec3 ow; float tmin; vec3 dw; uint flags;	// world ray; flags | mask << 24
	uvec2 top;					// top level
	uvec2 cur; vec3 o, d;				// the level being walked, and the ray in its grid
	uvec2 g; HU gv, tris, sp, spInst; uint inst;	// spInst: the stack where the instance began, or NOINST; inst: slot of the instance in the top level | its flags << 24
	float t; uint hit, slot;			// committed: leaf | kind << 24 (0 none 1 triangle 2 made by the shader) | front << 26, and its instance
	float ct; uint chit;				// candidate: leaf | kind << 24 (0 triangle 1 box) | front << 26 | opaque << 27, ~0 none; its instance is inst
};
const uint F_OPAQUE = 1u, F_NOOPAQUE = 2u, F_FIRST = 4u, F_CULLBACK = 16u, F_CULLFRONT = 32u, F_CULLOPAQUE = 64u, F_CULLNOOPAQUE = 128u, F_NOTRI = 256u, F_NOBOX = 512u;

const HU NOINST = HU(0xffff);
uint order_bits(uint m_, HU oct)
{
	HU m = HU(m_);
	m = (oct & HU(1)) != HU(0) ? ((m & HU(0x55)) << 1) | ((m >> 1) & HU(0x55)) : m;
	m = (oct & HU(2)) != HU(0) ? ((m & HU(0x33)) << 2) | ((m >> 2) & HU(0x33)) : m;
	return uint((oct & HU(4)) != HU(0) ? ((m & HU(0x0f)) << 4) | (m >> 4) : m);
}
vec3 safe(vec3 d) { return mix(d, mix(vec3(1e-18), vec3(-1e-18), lessThan(d, vec3(0))), lessThan(abs(d), vec3(1e-18))); }	// a direction that can be divided by
HU oct_of(vec3 i) { return (i.x < 0.0 ? HU(1) : HU(0)) | (i.y < 0.0 ? HU(2) : HU(0)) | (i.z < 0.0 ? HU(4) : HU(0)); }
vec4 bytes(uint w) { return vec4(uvec4(w, w >> 8, w >> 16, w >> 24) & 255u); }
float edge(vec3 a, vec3 b, vec3 d) { return dot(cross(a - b, a + b), d); }

#ifndef F16
uint node_test(uvec2 at, uint n, vec3 o, vec3 d, vec3 inv, float tmin, float tmax, out uint kids, out uint valid)
{
	uvec4 a = NODE(at, n), lo0 = NODE(at, n + 1u), lo1 = NODE(at, n + 2u), hi1 = NODE(at, n + 3u);
	kids = a.z; valid = a.w & 255u;
	vec3 base = vec3(a.x & 0xffffu, a.x >> 16, a.y & 0xffffu), scale = uintBitsToFloat((uvec3(a.y >> 16, a.y >> 20, a.y >> 24) & 15u) + 127u << 23);
	vec3 dq = inv * scale, oq = (base - o) * inv; bvec3 s = lessThan(inv, vec3(0));
	uvec2 lx = lo0.xy, ly = lo0.zw, lz = lo1.xy, hx = lo1.zw, hy = hi1.xy, hz = hi1.zw;
	uvec2 nx = s.x ? hx : lx, fx = s.x ? lx : hx, ny = s.y ? hy : ly, fy = s.y ? ly : hy, nz = s.z ? hz : lz, fz = s.z ? lz : hz;
	vec4 tn = max(max(bytes(nx.x) * dq.x + oq.x, bytes(ny.x) * dq.y + oq.y), max(bytes(nz.x) * dq.z + oq.z, vec4(tmin)));
	vec4 tf = min(min(bytes(fx.x) * dq.x + oq.x, bytes(fy.x) * dq.y + oq.y), min(bytes(fz.x) * dq.z + oq.z, vec4(tmax)));
	uvec4 h = mix(uvec4(0), uvec4(1, 2, 4, 8), lessThanEqual(tn, tf)); uint hits = h.x | h.y | h.z | h.w;
	tn = max(max(bytes(nx.y) * dq.x + oq.x, bytes(ny.y) * dq.y + oq.y), max(bytes(nz.y) * dq.z + oq.z, vec4(tmin)));
	tf = min(min(bytes(fx.y) * dq.x + oq.x, bytes(fy.y) * dq.y + oq.y), min(bytes(fz.y) * dq.z + oq.z, vec4(tmax)));
	h = mix(uvec4(0), uvec4(16, 32, 64, 128), lessThanEqual(tn, tf));
	return (hits | h.x | h.y | h.z | h.w) & valid;
}
#else
// The same in half precision (a quarter less time on the 660, exactly the same hits). Everything is taken relative to the ray's stretch inside the
// node: position c at its start in plane steps (0..255), time 0..1. c is made from times, not from o + a0 * d: on a thin axis (a floor's height) that is off by many
// steps, while the difference of two times is exact for the axis that decides. All rounding together stays below half a plane step (c 1/8, plane - c 1/16, both
// products 1/8 each), so the planes are moved outwards by that much: a box can only be met too often, never missed. Clamping a slope only brings planes
// closer in time, which is safe too.
f16vec4 bytes16(uint w) { return f16vec4(u16vec4(u16vec2(w & 0xffffu, w >> 16).xxyy >> u16vec4(0, 8, 0, 8)) & uint16_t(255)); }
uint node_test(uvec2 at, uint n, vec3 o, vec3 d, vec3 inv, float tmin, float tmax, out uint kids, out uint valid)
{
	uvec4 a = NODE(at, n), lo0 = NODE(at, n + 1u), lo1 = NODE(at, n + 2u), hi1 = NODE(at, n + 3u);
	kids = a.z; valid = a.w & 255u;
	vec3 base = vec3(a.x & 0xffffu, a.x >> 16, a.y & 0xffffu); uvec3 e = (uvec3(a.y >> 16, a.y >> 20, a.y >> 24) & 15u) << 23;
	vec3 scale = uintBitsToFloat(e + 0x3f800000u), rscale = uintBitsToFloat(0x3f800000u - e), rel = o - base; bvec3 s = lessThan(inv, vec3(0));
	vec3 t0 = -rel * inv, t1 = (255.0 * scale - rel) * inv, tn = mix(t0, t1, s), tf = mix(t1, t0, s);
	float a0 = max(max(tn.x, tn.y), max(tn.z, tmin)), a1 = min(min(tf.x, tf.y), min(tf.z, tmax)), rs = 1.0 / max(a1 - a0, abs(a0) * 1e-6 + 1e-30);
	f16vec3 k = f16vec3(clamp(inv * scale * rs, vec3(-120), vec3(120))), h = mix(f16vec3(0.5), f16vec3(-0.5), s), c = f16vec3(clamp((a0 - t0) * d * rscale, vec3(-1), vec3(256))), cn = c + h, cf = c - h;
	uvec2 lx = lo0.xy, ly = lo0.zw, lz = lo1.xy, hx = lo1.zw, hy = hi1.xy, hz = hi1.zw;
	uvec2 nx = s.x ? hx : lx, fx = s.x ? lx : hx, ny = s.y ? hy : ly, fy = s.y ? ly : hy, nz = s.z ? hz : lz, fz = s.z ? lz : hz;
	f16vec4 p = max(max((bytes16(nx.x) - cn.x) * k.x, (bytes16(ny.x) - cn.y) * k.y), max((bytes16(nz.x) - cn.z) * k.z, float16_t(0)));
	f16vec4 q = min(min((bytes16(fx.x) - cf.x) * k.x, (bytes16(fy.x) - cf.y) * k.y), min((bytes16(fz.x) - cf.z) * k.z, float16_t(1)));
	u16vec4 m = mix(u16vec4(0), u16vec4(1, 2, 4, 8), lessThanEqual(p, q));
	p = max(max((bytes16(nx.y) - cn.x) * k.x, (bytes16(ny.y) - cn.y) * k.y), max((bytes16(nz.y) - cn.z) * k.z, float16_t(0)));
	q = min(min((bytes16(fx.y) - cf.x) * k.x, (bytes16(fy.y) - cf.y) * k.y), min((bytes16(fz.y) - cf.z) * k.z, float16_t(1)));
	m |= mix(u16vec4(0), u16vec4(16, 32, 64, 128), lessThanEqual(p, q));
	return uint(m.x | m.y | m.z | m.w) & valid;
}
#endif

// Children of one node still to visit: x = its first child | inner children << 24, y = in visiting order | the node << 8; and gv = its children's slots.
// On the stack only y: the rest is read from the node again (half the registers, so more rays run at once).
#define ROOT uvec2(0xff000000u, 1u)	// a group whose only member is the root node
void rq_init(inout RQ q, uvec2 as, uint flags, uint mask, vec3 o, float tmin, vec3 d, float tmax)
{
	q.ow = o; q.dw = d; q.tmin = tmin; q.flags = (flags & 0xffffffu) | mask << 24; q.top = as; q.cur = as; q.gv = HU(0); q.sp = HU(0); q.spInst = NOINST; q.tris = HU(0); q.inst = 0u;
	q.t = tmax; q.hit = 0u; q.slot = 0u; q.ct = tmax; q.chit = ~0u; q.o = vec3(0); q.d = vec3(0); q.g = uvec2(0);
	if (all(equal(as, uvec2(0)))) return;
	vec3 mn = uintBitsToFloat(Tree(as).v[0].xyz), sc = uintBitsToFloat(Tree(as).v[1].xyz); q.o = (o - mn) * sc; q.d = d * sc; q.g = ROOT;
}
// The stack is apart from the state: an array that is indexed takes everything in its struct out of the registers (400 bytes of scratch memory per ray
// on the 660, three times as slow).
bool rq_proceed(inout RQ q, inout uint stk[STACK])
{
	uvec2 cur = q.cur, g = q.g; vec3 o = q.o, d = safe(q.d), inv = 1.0 / d; HU oct = oct_of(inv), tris = q.tris, gv = q.gv, sp = q.sp, spInst = q.spInst; uint inst = q.inst, flags = q.flags; float tmin = q.tmin, tbest = q.t;
	bool found = false;
	for (;;) {
		while (tris != HU(0)) {	// leaves of the last node, whose children g still is
			uint s = uint(findLSB(uint(tris))); tris &= tris - HU(1); uint l = (g.x & 0xffffffu) + uint(bitCount(uint(gv) & ((1u << s) - 1u))), n = l << 2;
			uvec4 a = NODE(cur, n), b = NODE(cur, n + 1u), c = NODE(cur, n + 2u);
			bool box = (b.w >> 30 & 1u) != 0u, opaque = (b.w >> 31) != 0u;
			if ((inst & 4u << 24) != 0u) opaque = true; else if ((inst & 8u << 24) != 0u) opaque = false;
			if ((flags & F_OPAQUE) != 0u) opaque = true; else if ((flags & F_NOOPAQUE) != 0u) opaque = false;
			if ((flags & (opaque ? F_CULLOPAQUE : F_CULLNOOPAQUE)) != 0u) continue;
			vec3 v0 = uintBitsToFloat(a.xyz) - o, v1 = uintBitsToFloat(b.xyz) - o;
			if (box) {
				if ((flags & F_NOBOX) != 0u || c.x != 0u) continue;
				vec3 x = v0 * inv, y = v1 * inv, e = min(x, y), h = max(x, y); float t0 = max(max(e.x, e.y), max(e.z, tmin)), t1 = min(min(h.x, h.y), min(h.z, tbest));
				if (!(t0 <= t1)) continue;
				q.ct = t0; q.chit = l | 1u << 24 | (opaque ? 1u << 27 : 0u); found = true; break;
			}
			if ((flags & F_NOTRI) != 0u) continue;
			vec3 v2 = uintBitsToFloat(c.xyz) - o; float U = edge(v2, v1, d), V = edge(v0, v2, d), W = edge(v1, v0, d);
			if (min(min(U, V), W) < 0.0 && max(max(U, V), W) > 0.0) continue;
			vec3 ng = cross(v1 - v0, v2 - v0); float den = dot(ng, d), t = dot(ng, v0) / den;
			if (!(t >= tmin && t < tbest) || den == 0.0) continue;
			bool front = (den < 0.0) != ((inst & 2u << 24) != 0u);
			if ((inst & 1u << 24) == 0u && (flags & (front ? F_CULLFRONT : F_CULLBACK)) != 0u) continue;
			if (front) l |= 1u << 26;
			if (!opaque) { q.ct = t; q.chit = l; found = true; break; }
			tbest = t; q.hit = l | 1u << 24; q.slot = inst;
			if ((flags & F_FIRST) != 0u) { tris = HU(0); g = uvec2(0); sp = HU(0); spInst = NOINST; break; }
		}
		if (found) break;
		// the next node
		bool node = false; uint n = 0u;
		while (!node) {
			if ((g.y & 255u) == 0u) {
				if (sp == spInst) { spInst = NOINST; inst = 0u; cur = q.top; vec3 mn = uintBitsToFloat(Tree(cur).v[0].xyz), sc = uintBitsToFloat(Tree(cur).v[1].xyz); o = (q.ow - mn) * sc; d = safe(q.dw * sc); inv = 1.0 / d; oct = oct_of(inv); }
				if (sp == HU(0)) break;
				g.y = stk[min(uint(--sp), STACK - 1u)]; uvec4 w = NODE(cur, (g.y >> 8) << 2); g.x = w.z; gv = HU(w.w & 255u);
			}
			uint s = uint(findLSB(g.y)) ^ (g.x == ROOT.x ? 0u : uint(oct)); g.y &= g.y - 1u; n = (g.x & 0xffffffu) + uint(bitCount(uint(gv) & ((1u << s) - 1u)));
			node = ((g.x >> (24u + s)) & 1u) != 0u;
			if (!node) {	// an instance
				uvec4 w = NODE(cur, n * 4u + 3u); if (((w.y & flags) >> 24) == 0u) continue;
				if ((g.y & 255u) != 0u) { stk[min(uint(sp), STACK - 1u)] = g.y; sp++; }
				vec4 r0 = uintBitsToFloat(NODE(cur, n * 4u)), r1 = uintBitsToFloat(NODE(cur, n * 4u + 1u)), r2 = uintBitsToFloat(NODE(cur, n * 4u + 2u)); vec4 p = vec4(q.ow, 1);
				o = vec3(dot(r0, p), dot(r1, p), dot(r2, p)); d = safe(vec3(dot(r0.xyz, q.dw), dot(r1.xyz, q.dw), dot(r2.xyz, q.dw))); inv = 1.0 / d; oct = oct_of(inv);
				inst = n | (w.z & 0xff000000u); cur = blas_of(w); spInst = sp; g = ROOT;
			}
		}
		if (!node) break;	// all done
		if ((g.y & 255u) != 0u) { stk[min(uint(sp), STACK - 1u)] = g.y; sp++; }
		uint kids, valid, hits = node_test(cur, n * 4u, o, d, inv, tmin, tbest, kids, valid), im = kids >> 24;
		if (spInst != NOINST) { tris = HU(hits & ~im); hits &= im; }
		g = uvec2(kids, order_bits(hits, oct) | n << 8); gv = HU(valid);
	}
	if (!found) q.chit = ~0u;
	q.cur = cur; q.g = g; q.gv = gv; q.o = o; q.d = d; q.tris = tris; q.inst = inst; q.sp = sp; q.spInst = spInst; q.t = tbest;
	return found;
}
void rq_end(inout RQ q) { q.tris = HU(0); q.g = uvec2(0); q.sp = HU(0); q.spInst = NOINST; }
void rq_confirm(inout RQ q) { q.t = q.ct; q.hit = (q.chit & 0x4ffffffu) | 1u << 24; q.slot = q.inst; if ((q.flags & F_FIRST) != 0u) { q.tris = HU(0); q.g = uvec2(0); q.sp = HU(0); q.spInst = NOINST; } }
void rq_generate(inout RQ q, float t)
{
	if (!(t >= q.tmin && t <= q.t)) return;
	q.t = t; q.hit = (q.chit & 0xffffffu) | 2u << 24; q.slot = q.inst; if ((q.flags & F_FIRST) != 0u) { q.tris = HU(0); q.g = uvec2(0); q.sp = HU(0); q.spInst = NOINST; }
}
// What a shader may ask about a hit. Asking about one that is not there gives nothing useful, but must not read from a wild address.
bool none(RQ q, bool c) { return c ? (q.hit >> 24 & 3u) == 0u : q.chit == ~0u; }
uint slot_of(RQ q, bool c) { return (c ? q.slot : q.inst) & 0xffffffu; }	// the instance
uvec2 leaf_of(RQ q, bool c) { return blas_of(NODE(q.top, slot_of(q, c) * 4u + 3u)); }	// its tree
uint leaf_at(RQ q, bool c) { return ((c ? q.hit : q.chit) & 0xffffffu) << 2; }
void obj_ray(RQ q, bool c, out vec3 o, out vec3 d) { uint n = slot_of(q, c) * 4u; vec4 r0 = uintBitsToFloat(NODE(q.top, n)), r1 = uintBitsToFloat(NODE(q.top, n + 1u)), r2 = uintBitsToFloat(NODE(q.top, n + 2u)), p = vec4(q.ow, 1); o = vec3(dot(r0, p), dot(r1, p), dot(r2, p)); d = safe(vec3(dot(r0.xyz, q.dw), dot(r1.xyz, q.dw), dot(r2.xyz, q.dw))); }	// as in rq_proceed
uint rq_type(inout RQ q, bool c) { return (c ? q.hit : q.chit) >> 24 & 3u; }
float rq_t(inout RQ q, bool c) { return c ? q.t : q.ct; }
vec2 rq_uv(inout RQ q, bool c)
{
	if (none(q, c)) return vec2(0); uvec2 b = leaf_of(q, c); uint n = leaf_at(q, c); vec3 o, d; obj_ray(q, c, o, d);
	vec3 v0 = uintBitsToFloat(NODE(b, n).xyz) - o, v1 = uintBitsToFloat(NODE(b, n + 1u).xyz) - o, v2 = uintBitsToFloat(NODE(b, n + 2u).xyz) - o; float U = edge(v2, v1, d), V = edge(v0, v2, d), W = edge(v1, v0, d); return vec2(V, W) / (U + V + W);
}
uint rq_prim(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(leaf_of(q, c), leaf_at(q, c)).w; }
uint rq_geom(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(leaf_of(q, c), leaf_at(q, c) + 1u).w & 0xffffffu; }
bool rq_front(inout RQ q, bool c) { return ((c ? q.hit : q.chit) >> 26 & 1u) != 0u; }
bool rq_boxopaque(inout RQ q) { return (q.chit >> 27 & 1u) != 0u; }
uint rq_id(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(q.top, slot_of(q, c) * 4u + 3u).w & 0xffffffu; }
uint rq_custom(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(q.top, slot_of(q, c) * 4u + 3u).y & 0xffffffu; }
uint rq_sbt(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(q.top, slot_of(q, c) * 4u + 3u).z & 0xffffffu; }
float rq_tmin(inout RQ q) { return q.tmin; }
uint rq_flags(inout RQ q) { return q.flags & 0xffffffu; }
vec3 rq_world_o(inout RQ q) { return q.ow; }
vec3 rq_world_d(inout RQ q) { return q.dw; }
mat4x3 rq_w2o(inout RQ q, bool c)
{
	if (none(q, c)) return mat4x3(1); 
	uint n = slot_of(q, c) * 4u; vec4 r0 = uintBitsToFloat(NODE(q.top, n)), r1 = uintBitsToFloat(NODE(q.top, n + 1u)), r2 = uintBitsToFloat(NODE(q.top, n + 2u)); uvec4 w = NODE(q.top, n + 3u);
	uvec2 b = blas_of(w); vec3 mn = uintBitsToFloat(Tree(b).v[0].xyz), k = 1.0 / uintBitsToFloat(Tree(b).v[1].xyz);
	return mat4x3(vec3(r0.x, r1.x, r2.x) * k, vec3(r0.y, r1.y, r2.y) * k, vec3(r0.z, r1.z, r2.z) * k, vec3(r0.w, r1.w, r2.w) * k + mn);
}
mat4x3 rq_o2w(inout RQ q, bool c)
{
	if (none(q, c)) return mat4x3(1); 
	uint n = slot_of(q, c) * 4u; vec4 r0 = uintBitsToFloat(NODE(q.top, n)), r1 = uintBitsToFloat(NODE(q.top, n + 1u)), r2 = uintBitsToFloat(NODE(q.top, n + 2u)); uvec4 w = NODE(q.top, n + 3u);
	uvec2 b = blas_of(w); vec3 mn = uintBitsToFloat(Tree(b).v[0].xyz), k = 1.0 / uintBitsToFloat(Tree(b).v[1].xyz);
	mat3 m = inverse(mat3(vec3(r0.x, r1.x, r2.x) * k, vec3(r0.y, r1.y, r2.y) * k, vec3(r0.z, r1.z, r2.z) * k)); return mat4x3(m[0], m[1], m[2], -(m * (vec3(r0.w, r1.w, r2.w) * k + mn)));
}
vec3 rq_obj_o(inout RQ q, bool c) { if (none(q, c)) return vec3(0); uint n = slot_of(q, c) * 4u; vec4 p = vec4(q.ow, 1); uvec4 w = NODE(q.top, n + 3u); uvec2 b = blas_of(w); return vec3(dot(uintBitsToFloat(NODE(q.top, n)), p), dot(uintBitsToFloat(NODE(q.top, n + 1u)), p), dot(uintBitsToFloat(NODE(q.top, n + 2u)), p)) / uintBitsToFloat(Tree(b).v[1].xyz) + uintBitsToFloat(Tree(b).v[0].xyz); }
vec3 rq_obj_d(inout RQ q, bool c) { if (none(q, c)) return vec3(0); uint n = slot_of(q, c) * 4u; vec4 p = vec4(q.dw, 0); uvec4 w = NODE(q.top, n + 3u); uvec2 b = blas_of(w); return vec3(dot(uintBitsToFloat(NODE(q.top, n)), p), dot(uintBitsToFloat(NODE(q.top, n + 1u)), p), dot(uintBitsToFloat(NODE(q.top, n + 2u)), p)) / uintBitsToFloat(Tree(b).v[1].xyz); }
