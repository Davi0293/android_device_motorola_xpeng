// Ray queries in software: what SPIR-V's OpRayQuery* instructions are replaced with (rqlink.c). State in struct RQ, one function per instruction.
// Compiled alone (rqlib.comp) it is the library that goes into apps' shaders, in two versions:
//  - all memory through addresses: always right.
//  - NEAR: all memory through one texel buffer (tb) that shows the 2 GB around the top level, which is its texel MID. On the 660 a node is one read instead of
//    many: 13 to 22 % less time. The wrapper sees to it that all trees lie within 1 GB of each other, or takes the other version (accel.c).
#ifndef STACK
#define STACK 4		// entries in registers, one per level with something left to visit
#endif
#define DEEP 128	// and above them: an array of this size goes to scratch memory (100 ns for each use), so it takes no registers. 9 entries at most with 1.5 M triangles
#ifdef NEAR
#define AT uint			// where a tree is: its first texel in tb
const uint MID = 1u << 26;
#define TEXEL(a, i) texelFetch(tb, int((a) + (i)))
#define NODE4(a, i, r0, r1, r2, r3) { int k_ = int((a) + (i)) + 8; r0 = texelFetch(tb, k_); r1 = texelFetch(tb, k_ + 1); r2 = texelFetch(tb, k_ + 2); r3 = texelFetch(tb, k_ + 3); }
#define TOP MID
#else
#define AT uvec2		// its address
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Tree { uvec4 v[]; };
#define TEXEL(a, i) Tree(a).v[i]
#define NODE4(a, i, r0, r1, r2, r3) { r0 = NODE(a, i); r1 = NODE(a, i + 1u); r2 = NODE(a, i + 2u); r3 = NODE(a, i + 3u); }
#define TOP q.top
#endif
#define NODE(a, i) TEXEL(a, 8u + (i))	// texel i behind the header

// An instance's bottom level. Address: bits 6-37 in x, 38-45 in the top of w. HIGHVA: for desktop drivers with addresses at the top end (bit 45 = sign).
#if defined(NEAR)	// steps of 64 bytes from the top level, whose own address is texel 4 of its header. Read again each time: kept, it would take a register
uint steps_to(uvec4 w) { uvec2 h = TEXEL(MID, 4u).xy; return w.x - (h.x >> 6 | h.y << 26); }
uint blas_of(uvec4 w) { return MID + (steps_to(w) << 2); }
#elif defined(HIGHVA)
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
#ifndef NEAR
	uvec2 top;					// top level
#endif
	AT cur; vec3 o, d;				// the level being walked, and the ray in its grid
	uvec2 g; HU gv, tris, sp, spInst; uint inst;	// spInst: the stack where the instance began, or NOINST; inst: slot of the instance in the top level | its flags << 24
	float t; uint hit, slot;			// committed: leaf | kind << 24 (0 none 1 triangle 2 made by the shader) | second << 28, and its instance
	float ct; uint chit;				// candidate: leaf | kind << 24 (0 triangle 1 box) | opaque << 27 | the leaf's second triangle << 28, ~0 none; its instance is inst
	vec2 cuv; bool cfront;				// and what is at hand when a triangle is found. Registers only in shaders that ask, and only until the next step
};
const uint F_OPAQUE = 1u, F_NOOPAQUE = 2u, F_FIRST = 4u, F_CULLBACK = 16u, F_CULLFRONT = 32u, F_CULLOPAQUE = 64u, F_CULLNOOPAQUE = 128u, F_NOTRI = 256u, F_NOBOX = 512u;

const HU NOINST = HU(0xffff);
vec3 safe(vec3 d) { return mix(d, mix(vec3(1e-18), vec3(-1e-18), lessThan(d, vec3(0))), lessThan(abs(d), vec3(1e-18))); }	// a direction that can be divided by
vec4 bytes(uint w) { return vec4(uvec4(w, w >> 8, w >> 16, w >> 24) & 255u); }
// The corners of a leaf's two triangles (0 1 2 and 2 1 3; a lone one has 3 = 2; a box: its ends) as the ray sees them: x and y across it, z along its main axis.
// (Woop, Benthin, Wald: Watertight Ray/Triangle Intersection, 2013.) Leaves hold all x, all y, all z, so the axes are only which row to read. o and d are turned
// to these axes, d becomes the slopes and 1 / d.
void seen(AT at, uint n, inout vec3 o, inout vec3 d, out vec4 x, out vec4 y, out vec4 z)
{
	vec3 a = abs(d); uint kz = a.x >= max(a.y, a.z) ? 0u : a.y >= a.z ? 1u : 2u, kx = kz == 2u ? 0u : kz + 1u, ky = kz == 0u ? 2u : kz - 1u;
	o = kz == 0u ? o.yzx : kz == 1u ? o.zxy : o; d = kz == 0u ? d.yzx : kz == 1u ? d.zxy : d; d.z = 1.0 / d.z; d.xy *= -d.z;
	vec4 w = uintBitsToFloat(NODE(at, n + kz)); z = w - o.z; w = uintBitsToFloat(NODE(at, n + kx)); x = (w - o.x) + d.x * z; w = uintBitsToFloat(NODE(at, n + ky)); y = (w - o.y) + d.y * z;
}

vec2 weights(AT at, uint n, bool second, vec3 w, float sum)	// the first corner here was the triangle's r-th
{ uint r = NODE(at, n + 3u).w; r = (second ? r >> 2 : r) & 3u; return (r == 0u ? w.yz : r == 1u ? w.xy : w.zx) / sum; }

#ifndef F16
uint node_test(AT at, uint n, vec3 o, vec3 d, vec3 inv, float tmin, float tmax, out uint kids, out uint valid)
{
	uvec4 a, lo0, lo1, hi1; NODE4(at, n, a, lo0, lo1, hi1)
	kids = a.z; valid = a.w & 0xffffu;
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
// The same in half precision (a quarter less time on the 660, the same hits). Everything is taken relative to the ray's stretch inside the node: a plane's time
// is plane * k + c, one mad each, 0 at the start of the stretch and 1 at its end. c is the time of plane 0, a difference of two times: made from o + a0 * d it would be
// off by many steps on a thin axis (a floor's height), while the difference is exact for the axis that decides.
// Rounding (k, c, the product: at most 1/8 of a plane step each, and where the sum rounds the others are smaller) stays below 0.375 steps (0.358 is the worst found, 0.25
// if mad.f16 is fused), so near planes come 0.4 steps early and far ones 0.4 late: a box can only be met too often, never missed.
// A ray that moves less than 1/128 of a step along an axis gets a slope of 128 there (r): its near planes only come earlier, its far ones stay behind the end (0.4 * 128 > 1).
#define MARGIN 0.4
#define HITS(b) u16vec4 h##b = mix(u16vec4(0), u16vec4(1), lessThan(p, q)); uint16_t m##b = ((h##b.w << 1 | h##b.z) << 1 | h##b.y) << 1 | h##b.x;
f16vec4 bytes16(uint w) { return f16vec4(uvec4(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u, w >> 24)); }
#define AXIS(w, k, c) fma(bytes16(w), f16vec4(k), f16vec4(c))
uint node_test(AT at, uint n, vec3 o, vec3 d, vec3 inv, float tmin, float tmax, out uint kids, out uint valid)
{
	uvec4 a, lo0, lo1, hi1; NODE4(at, n, a, lo0, lo1, hi1)
	kids = a.z; valid = a.w & 0xffffu;
	vec3 base = vec3(a.x & 0xffffu, a.x >> 16, a.y & 0xffffu); uvec3 e = (uvec3(a.y >> 16, a.y >> 20, a.y >> 24) & 15u) << 23; bvec3 s = lessThan(inv, vec3(0));
	vec3 st = uintBitsToFloat(e + 0x3f800000u) * inv, t0 = (base - o) * inv, t1 = t0 + 255.0 * st, tn = mix(t0, t1, s), tf = mix(t1, t0, s);
	float a0 = max(max(tn.x, tn.y), max(tn.z, tmin)), a1 = min(min(tf.x, tf.y), min(tf.z, tmax)), rs = 1.0 / max(a1 - a0, abs(a0) * 1e-6 + 1e-30);
	vec3 r = min(vec3(rs), abs(d) * uintBitsToFloat(0x43000000u - e)), k32 = st * r, c32 = (t0 - a0) * r;
	f16vec3 k = f16vec3(k32), cn = f16vec3(c32 - abs(k32) * MARGIN), cf = f16vec3(c32 + abs(k32) * MARGIN);
	uvec2 lx = lo0.xy, ly = lo0.zw, lz = lo1.xy, hx = lo1.zw, hy = hi1.xy, hz = hi1.zw;
	uvec2 nx = s.x ? hx : lx, fx = s.x ? lx : hx, ny = s.y ? hy : ly, fy = s.y ? ly : hy, nz = s.z ? hz : lz, fz = s.z ? lz : hz;
	f16vec4 p = max(max(AXIS(nx.x, k.x, cn.x), AXIS(ny.x, k.y, cn.y)), clamp(AXIS(nz.x, k.z, cn.z), float16_t(0), float16_t(1)));
	f16vec4 q = min(min(AXIS(fx.x, k.x, cf.x), AXIS(fy.x, k.y, cf.y)), clamp(AXIS(fz.x, k.z, cf.z), float16_t(0), float16_t(1)));
	HITS(0)
	p = max(max(AXIS(nx.y, k.x, cn.x), AXIS(ny.y, k.y, cn.y)), clamp(AXIS(nz.y, k.z, cn.z), float16_t(0), float16_t(1)));
	q = min(min(AXIS(fx.y, k.x, cf.x), AXIS(fy.y, k.y, cf.y)), clamp(AXIS(fz.y, k.z, cf.z), float16_t(0), float16_t(1)));
	HITS(4)
	return uint(m4 << 4 | m0) & valid;
}
#endif

// Children of one node still to visit: x = its first child | inner children << 24, y = their slots, one bit each | the node << 8; and gv = its children's slots | the opaque leaves among them << 8.
// On the stack only y: the rest is read from the node again (half the registers, so more rays run at once).
#define ONLY(slot) uvec2(0xff000000u + (slot), 1u)	// a group whose only member is the node in that slot (0: the root), as child 0
void rq_init(inout RQ q, uvec2 as, uint flags, uint mask, vec3 o, float tmin, vec3 d, float tmax)
{
	q.ow = o; q.dw = d; q.tmin = tmin; q.flags = (flags & 0xffffffu) | mask << 24; q.gv = HU(0); q.sp = HU(0); q.spInst = NOINST; q.tris = HU(0); q.inst = 0u;
	q.t = tmax; q.hit = 0u; q.slot = 0u; q.ct = tmax; q.chit = ~0u; q.cuv = vec2(0); q.cfront = false; q.o = vec3(0); q.d = vec3(0); q.g = uvec2(0);
#ifndef NEAR
	q.top = as;
#endif
	q.cur = TOP; if (all(equal(as, uvec2(0)))) return;
	vec3 mn = uintBitsToFloat(TEXEL(q.cur, 0u).xyz), sc = uintBitsToFloat(TEXEL(q.cur, 1u).xyz); q.o = (o - mn) * sc; q.d = safe(d * sc); q.g = ONLY(0u);
}
// The top of the stack is always stk[0]: moving the entries takes less time than picking one by number, which goes through an address register.
// The stack is apart from the state: an array that is indexed takes everything in its struct out of the registers (400 bytes of scratch memory per ray
// on the 660, three times as slow).
#define PUSH(v) { if (sp >= HU(STACK)) deep[min(uint(sp) - STACK, DEEP - 1u)] = stk[3]; stk[3] = stk[2]; stk[2] = stk[1]; stk[1] = stk[0]; stk[0] = v; sp++; }
#define POP(v) { v = stk[0]; stk[0] = stk[1]; stk[1] = stk[2]; stk[2] = stk[3]; --sp; if (sp >= HU(STACK)) stk[3] = deep[min(uint(sp) - STACK, DEEP - 1u)]; }
#ifdef STATS	// direct.comp: boxes of 8, triangles, instances; deepest stack
uint s_node, s_tri, s_inst, s_deep, s_top;
#define COUNT(x) x
#else
#define COUNT(x)
#endif
#ifndef DEEPARG	// direct.comp has it outside: GLSL would copy all of it for every call
#define DEEPARG , inout uint deep[DEEP]
#endif
bool rq_proceed(inout RQ q, inout uint stk[STACK] DEEPARG)
{
	AT cur = q.cur; uvec2 g = q.g; vec3 o = q.o, d = q.d; HU tris = q.tris, gv = q.gv, sp = q.sp, spInst = q.spInst; uint inst = q.inst, flags = q.flags; float tmin = q.tmin, tbest = q.t;
	float ct = 0.0; uint chit = ~0u; vec2 cuv = vec2(0); bool cfront = false;	// not the last candidate's, which would take registers all the way
	bool found = false; const bool sure = (flags & F_OPAQUE) != 0u, nobox = (flags & F_NOBOX) != 0u, notri = (flags & F_NOTRI) != 0u;	// mostly numbers the compiler knows
	for (;;) {
		while (tris != HU(0)) {	// leaves of the last node, whose children g still is
			HU m = tris & (~tris + HU(1)); tris ^= m; bool late = !sure && m > HU(255); if (late) m >>= 8; uint l = (g.x & 0xffffffu) + uint(bitCount(uint(gv & (m - HU(1))))), n = l << 2;	// m: the first one's bit; late: only the second triangle, the shader was asked about the first
			COUNT(s_tri++;) bool box = (inst & 16u << 24) != 0u, opaque = (gv >> 8 & m) != HU(0);
			if (box ? nobox : notri) continue;
			if ((inst & 4u << 24) != 0u) opaque = true; else if ((inst & 8u << 24) != 0u) opaque = false;
			if (sure) opaque = true; else if ((flags & F_NOOPAQUE) != 0u) opaque = false;
			if ((flags & (opaque ? F_CULLOPAQUE : F_CULLNOOPAQUE)) != 0u) continue;
			vec3 ro = o, rd = d; vec4 x, y, z; seen(cur, n, ro, rd, x, y, z);
			if (!nobox && box) {	// back to upright, and to the ends of the ray's stretch inside
				vec2 e = z.xy * rd.z, f = (x.xy - rd.x * z.xy) * (-1.0 / rd.x) * rd.z, h = (y.xy - rd.y * z.xy) * (-1.0 / rd.y) * rd.z; float t0 = max(max(min(e.x, e.y), min(f.x, f.y)), max(min(h.x, h.y), tmin)), t1 = min(min(max(e.x, e.y), max(f.x, f.y)), min(max(h.x, h.y), tbest));
				if (!(t0 <= t1)) continue;
				ct = t0; chit = l | 1u << 24 | (opaque ? 1u << 27 : 0u); found = true; break;
			}
			float r = rd.z;
			precise float U = x.z * y.y - y.z * x.y, V = x.x * y.z - y.x * x.z, W = x.y * y.x - y.y * x.x, X = x.w * y.y - y.w * x.y, Y = x.z * y.w - y.z * x.w;	// an edge seen from its other side must be the exact negative
			bool h0 = !late && !(min(min(U, V), W) < 0.0 && max(max(U, V), W) > 0.0), h1 = !(min(min(X, Y), -U) < 0.0 && max(max(X, Y), -U) > 0.0); if (!h0 && !h1) continue;
			float s0 = U + V + W, s1 = X + Y - U, t0 = (U * z.x + V * z.y + W * z.z) / s0 * r, t1 = (X * z.z + Y * z.y - U * z.w) / s1 * r;	// nothing to see of it: 0 / 0, no hit
			bool turn = (r < 0.0) != ((inst & 2u << 24) != 0u); float side = (inst & 1u << 24) != 0u || (flags & (F_CULLFRONT | F_CULLBACK)) == 0u ? 0.0 : ((flags & F_CULLBACK) != 0u) != turn ? 1.0 : -1.0;	// the sign of a front face is that of s0, or the other if turned
			h0 = h0 && t0 >= tmin && t0 < tbest && s0 * side >= 0.0; h1 = h1 && t1 >= tmin && t1 < tbest && s1 * side >= 0.0; if (!h0 && !h1) continue;
			if (!opaque && h0 && h1) tris |= m << 8;
			bool second = !h0 || (opaque && h1 && t1 < t0); float t = second ? t1 : t0; if (second) l |= 1u << 28;
			if (!opaque) { ct = t; chit = l; float s = second ? s1 : s0; cuv = weights(cur, n, second, second ? vec3(X, Y, -U) : vec3(U, V, W), s); cfront = (s > 0.0) != turn; found = true; break; }
			tbest = t; q.hit = l | 1u << 24; q.slot = inst;
			if ((flags & F_FIRST) != 0u) { tris = HU(0); g = uvec2(0); sp = HU(0); spInst = NOINST; break; }
		}
		if (found) break;
		// the next node
		bool node = false; uint n = 0u;
		while (!node) {
			if ((g.y & 255u) == 0u) {
				if (sp == spInst) { spInst = NOINST; inst = 0u; cur = TOP; vec3 mn = uintBitsToFloat(TEXEL(cur, 0u).xyz), sc = uintBitsToFloat(TEXEL(cur, 1u).xyz); o = (q.ow - mn) * sc; d = safe(q.dw * sc);  }
				if (sp == HU(0)) break;
				POP(g.y) uvec4 w = NODE(cur, (g.y >> 8) << 2); g.x = w.z; gv = HU(w.w & 0xffffu);
			}
			uint m = g.y & 255u, w = m & (d.z < 0.0 ? 240u : 15u); m = w != 0u ? w : m; w = m & (d.y < 0.0 ? 204u : 51u); m = w != 0u ? w : m; w = m & (d.x < 0.0 ? 170u : 85u); m = w != 0u ? w : m;	// the first in the ray's direction
			g.y ^= m; n = (g.x & 0xffffffu) + uint(bitCount(uint(gv) & (m - 1u)));
			node = (g.x >> 24 & m) != 0u;
			if (!node) {	// an instance
				uvec4 w = NODE(cur, n * 4u + 3u); if (((w.y & flags) >> 24) == 0u) continue;
#ifdef NEAR
				uint to = steps_to(w); if (to + (1u << 24) >= 1u << 25) continue;	// out of reach: only if old command buffers meet new trees. Rather no object than a walk through other memory
#endif
				if ((g.y & 255u) != 0u) PUSH(g.y)
				vec4 r0 = uintBitsToFloat(NODE(cur, n * 4u)), r1 = uintBitsToFloat(NODE(cur, n * 4u + 1u)), r2 = uintBitsToFloat(NODE(cur, n * 4u + 2u)); vec4 p = vec4(q.ow, 1);
				o = vec3(dot(r0, p), dot(r1, p), dot(r2, p)); d = safe(vec3(dot(r0.xyz, q.dw), dot(r1.xyz, q.dw), dot(r2.xyz, q.dw))); 
				COUNT(s_inst++;) inst = n | (w.z & 0x0f000000u) | (w.z >> 28 == 1u ? 16u << 24 : 0u);	// made of boxes: a bit of its own, for (inst >> 28 == 1u) at the leaf took twice as long on the 660
#ifdef NEAR
				cur = MID + (to << 2);
#else
				cur = blas_of(w);
#endif
				spInst = sp; g = ONLY(w.z >> 31 != 0u ? 1u + (w.z >> 28 & 7u) : 0u);	// a part: the root's children are slots 1 to 8
			}
		}
		if (!node) break;	// all done
		if ((g.y & 255u) != 0u) PUSH(g.y)
		COUNT(s_node++; if (spInst == NOINST) s_top++; s_deep = max(s_deep, uint(sp));) uint kids, valid, hits = node_test(cur, n * 4u, o, d, 1.0 / d, tmin, tbest, kids, valid), im = kids >> 24;
		if (spInst != NOINST) { tris = HU(hits & ~im); hits &= im; }
		g = uvec2(kids, hits | n << 8); gv = HU(valid);
	}
	q.ct = ct; q.chit = chit; q.cuv = cuv; q.cfront = cfront;
	q.cur = cur; q.g = g; q.gv = gv; q.o = o; q.d = d; q.tris = tris; q.inst = inst; q.sp = sp; q.spInst = spInst; q.t = tbest;
	return found;
}
void rq_end(inout RQ q) { q.tris = HU(0); q.g = uvec2(0); q.sp = HU(0); q.spInst = NOINST; }
void rq_confirm(inout RQ q) { q.t = q.ct; q.hit = (q.chit & 0x10ffffffu) | 1u << 24; q.slot = q.inst; if ((q.flags & F_FIRST) != 0u) { q.tris = HU(0); q.g = uvec2(0); q.sp = HU(0); q.spInst = NOINST; } }
void rq_generate(inout RQ q, float t)
{
	if (!(t >= q.tmin && t <= q.t)) return;
	q.t = t; q.hit = (q.chit & 0xffffffu) | 2u << 24; q.slot = q.inst; if ((q.flags & F_FIRST) != 0u) { q.tris = HU(0); q.g = uvec2(0); q.sp = HU(0); q.spInst = NOINST; }
}
// What a shader may ask about a hit. Asking about one that is not there gives nothing useful, but must not read from a wild address.
bool none(RQ q, bool c) { return c ? (q.hit >> 24 & 3u) == 0u : q.chit == ~0u; }
uint slot_of(RQ q, bool c) { return (c ? q.slot : q.inst) & 0xffffffu; }	// the instance
AT leaf_of(RQ q, bool c) { return c ? blas_of(NODE(TOP, slot_of(q, c) * 4u + 3u)) : q.cur; }	// its tree: a candidate's is the one being walked
uint leaf_at(RQ q, bool c) { return ((c ? q.hit : q.chit) & 0xffffffu) << 2; }
void obj_ray(RQ q, bool c, out vec3 o, out vec3 d) { uint n = slot_of(q, c) * 4u; vec4 r0 = uintBitsToFloat(NODE(TOP, n)), r1 = uintBitsToFloat(NODE(TOP, n + 1u)), r2 = uintBitsToFloat(NODE(TOP, n + 2u)), p = vec4(q.ow, 1); o = vec3(dot(r0, p), dot(r1, p), dot(r2, p)); d = safe(vec3(dot(r0.xyz, q.dw), dot(r1.xyz, q.dw), dot(r2.xyz, q.dw))); }	// as in rq_proceed
uint rq_type(inout RQ q, bool c) { return (c ? q.hit : q.chit) >> 24 & 3u; }
float rq_t(inout RQ q, bool c) { return c ? q.t : q.ct; }
vec2 rq_uv(inout RQ q, bool c)
{
	if (none(q, c)) return vec2(0); if (!c) return q.cuv; AT b = leaf_of(q, c); uint n = leaf_at(q, c); vec3 o, d; obj_ray(q, c, o, d); vec4 x, y, z; seen(b, n, o, d, x, y, z); bool second = (q.hit >> 28 & 1u) != 0u;
	if (second) { x = x.zyww; y = y.zyww; } vec3 w = vec3(x.z * y.y - y.z * x.y, x.x * y.z - y.x * x.z, x.y * y.x - y.y * x.x); return weights(b, n, second, w, w.x + w.y + w.z);
}
uint rq_prim(inout RQ q, bool c)	// no [i] with a computed i: the 863.1 compiler reads the wrong word (2026-12-25)
{ if (none(q, c)) return 0u; uvec4 w = NODE(leaf_of(q, c), leaf_at(q, c) + 3u); return ((c ? q.hit : q.chit) >> 28 & 1u) != 0u ? w.z : w.x; }
uint rq_geom(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(leaf_of(q, c), leaf_at(q, c) + 3u).y; }
bool rq_front(inout RQ q, bool c)	// the sign of the triangle's area as the ray sees it: worked out only for shaders that ask
{
	if (none(q, c)) return false; if (!c) return q.cfront; vec3 o, d; obj_ray(q, c, o, d); vec4 x, y, z; seen(leaf_of(q, c), leaf_at(q, c), o, d, x, y, z);
	if (((c ? q.hit : q.chit) >> 28 & 1u) != 0u) { x = x.zyww; y = y.zyww; } vec3 w = vec3(x.z * y.y - y.z * x.y, x.x * y.z - y.x * x.z, x.y * y.x - y.y * x.x);
	return (w.x + w.y + w.z > 0.0) != ((d.z < 0.0) != (((c ? q.slot : q.inst) & 2u << 24) != 0u));
}
bool rq_boxopaque(inout RQ q) { return (q.chit >> 27 & 1u) != 0u; }
uint rq_id(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(TOP, slot_of(q, c) * 4u + 3u).w & 0xffffffu; }
uint rq_custom(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(TOP, slot_of(q, c) * 4u + 3u).y & 0xffffffu; }
uint rq_sbt(inout RQ q, bool c) { return none(q, c) ? 0u : NODE(TOP, slot_of(q, c) * 4u + 3u).z & 0xffffffu; }
float rq_tmin(inout RQ q) { return q.tmin; }
uint rq_flags(inout RQ q) { return q.flags & 0xffffffu; }
vec3 rq_world_o(inout RQ q) { return q.ow; }
vec3 rq_world_d(inout RQ q) { return q.dw; }
mat4x3 rq_w2o(inout RQ q, bool c)
{
	if (none(q, c)) return mat4x3(1); 
	uint n = slot_of(q, c) * 4u; vec4 r0 = uintBitsToFloat(NODE(TOP, n)), r1 = uintBitsToFloat(NODE(TOP, n + 1u)), r2 = uintBitsToFloat(NODE(TOP, n + 2u)); uvec4 w = NODE(TOP, n + 3u);
	AT b = blas_of(w); vec3 mn = uintBitsToFloat(TEXEL(b, 0u).xyz), k = 1.0 / uintBitsToFloat(TEXEL(b, 1u).xyz);
	return mat4x3(vec3(r0.x, r1.x, r2.x) * k, vec3(r0.y, r1.y, r2.y) * k, vec3(r0.z, r1.z, r2.z) * k, vec3(r0.w, r1.w, r2.w) * k + mn);
}
mat4x3 rq_o2w(inout RQ q, bool c)
{
	if (none(q, c)) return mat4x3(1); 
	uint n = slot_of(q, c) * 4u; vec4 r0 = uintBitsToFloat(NODE(TOP, n)), r1 = uintBitsToFloat(NODE(TOP, n + 1u)), r2 = uintBitsToFloat(NODE(TOP, n + 2u)); uvec4 w = NODE(TOP, n + 3u);
	AT b = blas_of(w); vec3 mn = uintBitsToFloat(TEXEL(b, 0u).xyz), k = 1.0 / uintBitsToFloat(TEXEL(b, 1u).xyz);
	mat3 m = inverse(mat3(vec3(r0.x, r1.x, r2.x) * k, vec3(r0.y, r1.y, r2.y) * k, vec3(r0.z, r1.z, r2.z) * k)); return mat4x3(m[0], m[1], m[2], -(m * (vec3(r0.w, r1.w, r2.w) * k + mn)));
}
// The ray as the instance sees it. A candidate's is the one being walked, only out of the tree's grid again (d without what safe() put in for 0)
vec3 rq_obj_o(inout RQ q, bool c) { if (none(q, c)) return vec3(0); AT b = leaf_of(q, c); vec3 o = q.o, d; if (c) obj_ray(q, c, o, d); return o / uintBitsToFloat(TEXEL(b, 1u).xyz) + uintBitsToFloat(TEXEL(b, 0u).xyz); }
vec3 rq_obj_d(inout RQ q, bool c) { if (none(q, c)) return vec3(0); AT b = leaf_of(q, c); vec3 o, d = q.d; if (c) obj_ray(q, c, o, d); return mix(d, vec3(0), lessThanEqual(abs(d), vec3(1e-18))) / uintBitsToFloat(TEXEL(b, 1u).xyz); }
