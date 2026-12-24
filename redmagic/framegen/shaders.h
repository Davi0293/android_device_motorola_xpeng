// SPDX-License-Identifier: Apache-2.0
// GLES 3.2 shaders of the frame generator. Everything works on Y'CbCr as stored: GL_EXT_YUV_target samples and renders the
// (compressed) NV12 buffers without a colour conversion.
//
// The game's pictures come in full range, but the display is told limited range (16-235): "range" converts what goes out.
//
// Motion vectors are half vectors h in full-size pixels, as seen from the frame halfway between the two pictures: the
// content at x was at x - h in the older picture (A) and is at x + h in the newer one (B).
#pragma once

namespace framegen {

inline constexpr const char* kVert = R"(#version 320 es
out highp vec2 uv;
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    uv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
})";

// Finest luma level (1/4 size): four bilinear taps average 4x4 pixels
inline constexpr const char* kLuma = R"(#version 320 es
#extension GL_EXT_YUV_target : require
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
in highp vec2 uv;
uniform highp vec2 px;
uniform __samplerExternal2DY2YEXT src;
out vec4 o;
void main() {
    o = vec4(0.25 * (texture(src, uv + px * vec2(-1.0, -1.0)).r + texture(src, uv + px * vec2(1.0, -1.0)).r +
                     texture(src, uv + px * vec2(-1.0, 1.0)).r + texture(src, uv + px * vec2(1.0, 1.0)).r));
})";

inline constexpr const char* kHalf = R"(#version 320 es
precision mediump float;
in highp vec2 uv;
uniform sampler2D src;
out vec4 o;
void main() { o = texture(src, uv); })";

// One search level. Cells are 4x4 pixels of the level, compared over 8x8 pixels (8 bilinear taps, chequered).
inline constexpr const char* kSearch = R"(#version 320 es
layout(local_size_x = 8, local_size_y = 8) in;
precision highp float;
precision highp int;
uniform mediump sampler2D A, B;
uniform highp sampler2D P, T;   // coarser level, last frame's result
uniform vec2 full;              // picture size
uniform int first;
uniform int useLast;
uniform float finest;           // last step of the refinement, level pixels
uniform float smoothness;
layout(rgba16f, binding = 0) writeonly uniform highp image2D M;
layout(std430, binding = 1) writeonly buffer Stats { uint moved; uint still; uint cells; uint rough; };
vec2 inv, scale, centre;
const vec2 at8[8] = vec2[8](vec2(-3, -3), vec2(1, -3), vec2(-1, -1), vec2(3, -1), vec2(-3, 1), vec2(1, 1), vec2(-1, 3), vec2(3, 3));
float cost(vec2 h) {            // h in level pixels
    mediump float s = 0.0;
    for (int i = 0; i < 8; i++) {
        vec2 p = (centre + at8[i]) * inv;
        s += abs(textureLod(A, p - h * inv, 0.0).r - textureLod(B, p + h * inv, 0.0).r);
    }
    return s * (1.0 / 8.0);
}
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy), grid = imageSize(M);
    if (c.x >= grid.x || c.y >= grid.y) return;
    if (first == 1 && c == ivec2(0)) { moved = 0u; still = 0u; cells = 0u; rough = 0u; }    // for kVote
    vec2 size = vec2(textureSize(A, 0));
    inv = 1.0 / size; scale = size / full; centre = vec2(c) * 4.0 + 2.0;
    vec2 best = vec2(0.0);
    float bestCost = cost(best) - 0.002;             // standing still wins a tie
    if (first == 1) {
        for (int y = -8; y <= 8; y++) for (int x = -8; x <= 8; x++) {
            vec2 h = vec2(x, y) * 0.5;
            float s = cost(h) + smoothness * length(h);
            if (s < bestCost) { bestCost = s; best = h; }
        }
    } else {
        vec2 u = (vec2(c) + 0.5) / vec2(grid), pp = 1.0 / vec2(textureSize(P, 0));
        const vec2 at[9] = vec2[9](vec2(0), vec2(-1, 0), vec2(1, 0), vec2(0, -1), vec2(0, 1), vec2(-1), vec2(1), vec2(-1, 1), vec2(1, -1));
        vec2 mid = textureLod(P, u, 0.0).xy * scale;
        for (int i = 0; i < 9; i++) {
            vec2 h = textureLod(P, u + at[i] * pp, 0.0).xy * scale;
            if (i > 0 && (h == mid || h == best)) continue;
            float s = cost(h) + smoothness * length(h - mid);
            if (s < bestCost) { bestCost = s; best = h; }
        }
        if (useLast == 1) {
            vec2 h = textureLod(T, u, 0.0).xy * scale;
            float s = cost(h) + smoothness * length(h - mid);
            if (s < bestCost) { bestCost = s; best = h; }
        }
        for (float r = 0.5; r >= finest && bestCost > 0.003; r *= 0.5) {
            vec2 o = best;
            for (int i = 1; i < 5; i++) {
                vec2 h = o + at[i] * r;
                float s = cost(h) + smoothness * length(h - mid);
                if (s < bestCost) { bestCost = s; best = h; }
            }
        }
    }
    imageStore(M, c, vec4(best / scale, bestCost, 0.0));
})";

// Takes the neighbour's vector that fits both the picture and the other neighbours; also sums the error for the cut check
inline constexpr const char* kVote = R"(#version 320 es
layout(local_size_x = 8, local_size_y = 8) in;
precision highp float;
precision highp int;
uniform mediump sampler2D A, B;
uniform highp sampler2D P;
uniform vec2 full;
uniform float smoothness;
layout(rgba16f, binding = 0) writeonly uniform highp image2D M;
layout(std430, binding = 1) coherent buffer Stats { uint moved; uint still; uint cells; uint rough; };
vec2 inv, centre;
const vec2 at8[8] = vec2[8](vec2(-3, -3), vec2(1, -3), vec2(-1, -1), vec2(3, -1), vec2(-3, 1), vec2(1, 1), vec2(-1, 3), vec2(3, 3));
float cost(vec2 h) {            // h in level pixels
    mediump float s = 0.0;
    for (int i = 0; i < 8; i++) {
        vec2 p = (centre + at8[i]) * inv;
        s += abs(textureLod(A, p - h * inv, 0.0).r - textureLod(B, p + h * inv, 0.0).r);
    }
    return s * (1.0 / 8.0);
}
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy), grid = imageSize(M);
    if (c.x >= grid.x || c.y >= grid.y) return;
    vec2 size = vec2(textureSize(A, 0)), scale = size / full;
    inv = 1.0 / size; centre = vec2(c) * 4.0 + 2.0;
    vec2 v[9];
    for (int i = 0; i < 9; i++)
        v[i] = texelFetch(P, clamp(c + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), grid - 1), 0).xy * scale;
    vec2 best = v[4]; float bestScore = 1e9, bestCost = 0.0, apart = 0.0;
    for (int i = 0; i < 9; i++) {
        if (i != 4 && v[i] == v[4]) continue;          // the same vector, the same score
        float far = 0.0;
        for (int j = 0; j < 9; j++) far += min(length(v[i] - v[j]), 4.0);
        if (i == 4) apart = far / 8.0;
        float k = cost(v[i]), s = k + smoothness * far;
        if (s < bestScore) { bestScore = s; best = v[i]; bestCost = k; }
    }
    imageStore(M, c, vec4(best / scale, bestCost, 0.0));
    atomicAdd(moved, uint(bestCost * 4096.0)); atomicAdd(still, uint(cost(vec2(0.0)) * 4096.0)); atomicAdd(cells, 1u);
    atomicAdd(rough, uint(apart * 256.0));
})";

// One vector per 4x4 pixels: the best of the surrounding cells and "not moving", so edges and HUD elements stay sharp
inline constexpr const char* kDense = R"(#version 320 es
precision highp float;
precision highp int;
in highp vec2 uv;
uniform mediump sampler2D A, B;
uniform highp sampler2D P;
uniform vec2 full;
out highp vec4 o;
void main() {
    vec2 size = vec2(textureSize(A, 0)), inv = 1.0 / size, scale = inv * size / full;   // full pixels -> uv
    vec2 g = vec2(textureSize(P, 0)), p = uv * g - 0.5; ivec2 i = ivec2(floor(p)), m = ivec2(g) - 1; vec2 f = p - vec2(i);
    vec2 v[5]; v[4] = vec2(0.0);
    for (int k = 0; k < 4; k++) v[k] = texelFetch(P, clamp(i + ivec2(k & 1, k >> 1), ivec2(0), m), 0).xy;
    bool agree = all(lessThan(max(max(abs(v[1] - v[0]), abs(v[2] - v[0])), abs(v[3] - v[0])), vec2(1.5)));
    if (agree) v[3] = mix(mix(v[0], v[1], f.x), mix(v[2], v[3], f.x), f.y);
    vec2 best = vec2(0.0); float bestCost = 1e9;
    const vec2 tap[5] = vec2[5](vec2(0), vec2(-1.3, -0.5), vec2(0.5, -1.3), vec2(1.3, 0.5), vec2(-0.5, 1.3));
    for (int k = agree ? 3 : 0; k < 5; k++) {
        vec2 h = v[k] * scale, d = abs(f - vec2(k & 1, k >> 1));
        mediump float s = 0.0;
        for (int j = 0; j < 5; j++) {
            vec2 q = uv + tap[j] * inv, pa = q - h, pb = q + h;
            s += abs(textureLod(A, pa, 0.0).r - textureLod(B, pb, 0.0).r);
        }
        s = s * 0.2 + (k < 4 && !agree ? 0.004 * (d.x + d.y) : 0.0);
        if (s < bestCost) { bestCost = s; best = v[k]; }
    }
    o = vec4(best, bestCost, 0.0);
})";

inline constexpr const char* kWarpVert = R"(#version 320 es
layout(std430, binding = 1) readonly buffer Stats { uint moved; uint still; uint cells; uint rough; };
out highp vec2 uv;
flat out mediump int cut;
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    uv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
    // Measured: moving scenes left <= 0.011, chaos <= 0.63; cuts left >= 0.034, chaos >= 1.58
    float n = float(max(cells, 1u)), left = float(moved) / (n * 4096.0), chaos = float(rough) / (n * 256.0);
    cut = left > 0.10 || (left > 0.02 && chaos > 1.1) ? 1 : 0;
})";

// The GPU stores the colour of 2x2 pixels from the first one, but it belongs in their middle: at() reads it from there
#define FRAMEGEN_OUT_YUV(o) "#define at(S, p) vec3(texture(S, p).r, texture(S, (p) + 0.5 / full).gb)\n" "layout(yuv) out mediump vec4 " #o ";\nuniform mediump vec4 range;\n" \
    "void show(mediump vec3 c) { " #o " = vec4(c * range.xyy + range.zww, 1.0); }\n"
#define FRAMEGEN_OUT_TEX(o) "#define at(S, p) texture(S, p).rgb\n" "out mediump vec4 " #o ";\nvoid show(mediump vec3 c) { " #o " = vec4(c, 1.0); }\n"

// The generated picture. Where the two sides disagree (something is covered or uncovered) the median keeps the result
// between what both pictures show. After a cut there is nothing between the pictures: show the nearer one.
#define FRAMEGEN_WARP(OUT)                                                                                   \
    "#version 320 es\n#extension GL_EXT_YUV_target : require\n"                                              \
    "#extension GL_OES_EGL_image_external_essl3 : require\n"                                                 \
    "precision highp float;\nin highp vec2 uv;\nuniform mediump __samplerExternal2DY2YEXT A, B;\n"           \
    "uniform highp sampler2D V;\nuniform vec2 full;\nuniform float t;\n"                                     \
    "flat in mediump int cut;\n"                                                                            \
    OUT(o) R"(
const vec2 ring[8] = vec2[8](vec2(-2, -2), vec2(2, -2), vec2(-2, 2), vec2(2, 2), vec2(-4, 0), vec2(4, 0), vec2(0, -4), vec2(0, 4));
void main() {
    if (cut == 1) { show(t < 0.5 ? at(A, uv) : at(B, uv)); return; }
    vec2 h = textureLod(V, uv, 0.0).xy * 2.0 / full, pa = uv - h * t, pb = uv + h * (1.0 - t);
    mediump vec3 a = at(A, pa), b = at(B, pb), m = mix(a, b, t);
    // The rest reads the same place in both pictures as well. Most pixels do not need that: nothing moves here, or the two
    // sides agree and the brightness alone says that this is no text.
    mediump float la = texture(A, uv).r, lb = texture(B, uv).r;
    if (h == vec2(0.0) || (abs(a.r - b.r) <= 0.03 && abs(la - lb) >= 0.012)) { show(m); return; }
    mediump vec3 a0 = at(A, uv), b0 = at(B, uv), c = mix(a0, b0, t), med = max(min(a, b), min(max(a, b), c));
    m = mix(m, med, smoothstep(0.03, 0.10, abs(a.r - b.r)));
    // Text and buttons drawn over the scene do not move with it: the same pixel in both pictures, next to the same edge.
    // (Without an edge it may just as well be the background that a small moving thing passes over.)
    mediump vec3 d = abs(a0 - b0);
    mediump float still = 1.0 - smoothstep(0.004, 0.012, max(d.r, max(d.g, d.b)));
    if (still > 0.0) {
        mediump float edge = 0.0;
        for (int i = 0; i < 8; i++) {
            vec2 q = uv + vec2(ring[i]) / full;
            edge = max(edge, min(abs(texture(A, q).r - a0.r), abs(texture(B, q).r - b0.r)));
        }
        m = mix(m, c, still * smoothstep(0.04, 0.10, edge));
    }
    show(m);
})"
inline constexpr const char* kWarpYuv = FRAMEGEN_WARP(FRAMEGEN_OUT_YUV);
inline constexpr const char* kWarpTex = FRAMEGEN_WARP(FRAMEGEN_OUT_TEX);

#define FRAMEGEN_COPY(OUT, PIXEL)                                                                       \
    "#version 320 es\n#extension GL_EXT_YUV_target : require\n"                                  \
    "#extension GL_OES_EGL_image_external_essl3 : require\n"                                     \
    "precision mediump float;\nin highp vec2 uv;\nuniform __samplerExternal2DY2YEXT src;\n" OUT(o) \
    "void main() { show(" PIXEL ".rgb); }"
// Bit for bit; filtering would soften the colours
inline constexpr const char* kCopyYuv = FRAMEGEN_COPY(FRAMEGEN_OUT_YUV, "texelFetch(src, ivec2(gl_FragCoord.xy), 0)");
// For the upscaler, colours at full resolution
inline constexpr const char* kCopyTex = FRAMEGEN_COPY(FRAMEGEN_OUT_TEX, "texture(src, uv)");

}  // namespace framegen
