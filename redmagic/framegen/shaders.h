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

// Where the camera's turn (axis and angle of half a step) takes the thing at uv after s half steps: 1 = in the newer picture
#define FRAMEGEN_CAMERA R"(
const float WHIP = 0.06, STIFF = 3.0;     // a turn of more than 7 degrees a picture: neighbouring vectors stick together more
vec2 turned(vec2 uv, float s, vec4 rot, float f, vec2 wide) {
    vec3 d = vec3((uv - 0.5) * wide, f), v = rot.xyz * s;
    float q = dot(v, v);
    vec3 c = cross(v, d);
    d += c * (1.0 - q / 6.0) + cross(v, c) * (0.5 - q / 24.0);
    return d.xy * (f / d.z) / wide + 0.5;
}
)"

// How badly the half vector h (level pixels) fits around "centre": 8 or 16 bilinear taps, chequered. "bend": while the camera
// turns, things move on curves, so the way back to A is a bit shorter or longer than the way on to B.
// What leaves the picture is in one of the two only. Such a motion is judged next to the edge, where both show it ("back"); a bit
// worse than others, or text at the edge would follow the scenery beside it.
#define FRAMEGEN_COST R"(
const vec2 at16[16] = vec2[16](vec2(-4.8, -4.8), vec2(1.6, -4.8), vec2(-1.6, -1.6), vec2(4.8, -1.6), vec2(-4.8, 1.6), vec2(1.6, 1.6),
                               vec2(-1.6, 4.8), vec2(4.8, 4.8), vec2(-1.6, -4.8), vec2(4.8, -4.8), vec2(-4.8, -1.6), vec2(1.6, -1.6),
                               vec2(-1.6, 1.6), vec2(4.8, 1.6), vec2(-4.8, 4.8), vec2(1.6, 4.8));
vec2 inv, centre; float bend;
float cost(vec2 h) {
    mediump float s = 0.0;
    vec2 a = (centre - h * (1.0 - bend)) * inv, b = (centre + h * (1.0 + bend)) * inv, lo = min(centre, 4.8) * inv, hi = max(centre * inv, 1.0 - 4.8 * inv);
    vec2 back = clamp(a, lo, hi) - a + clamp(b, lo, hi) - b;
    float far = back == vec2(0.0) ? 0.0 : 0.01;
    a += back; b += back;
    for (int i = 0; i < 8; i++) s += abs(textureLod(A, a + at16[i] * inv, 0.0).r - textureLod(B, b + at16[i] * inv, 0.0).r);
    if (taps == 8) return s * 0.125 + far;
    for (int i = 8; i < 16; i++) s += abs(textureLod(A, a + at16[i] * inv, 0.0).r - textureLod(B, b + at16[i] * inv, 0.0).r);
    return s * 0.0625 + far;
}
)"

// The same where the HUD is near: it does not count
#define FRAMEGEN_COST_HUD R"(
const vec2 at16[16] = vec2[16](vec2(-4.8, -4.8), vec2(1.6, -4.8), vec2(-1.6, -1.6), vec2(4.8, -1.6), vec2(-4.8, 1.6), vec2(1.6, 1.6),
                               vec2(-1.6, 4.8), vec2(4.8, 4.8), vec2(-1.6, -4.8), vec2(4.8, -4.8), vec2(-4.8, -1.6), vec2(1.6, -1.6),
                               vec2(-1.6, 1.6), vec2(4.8, 1.6), vec2(-4.8, 4.8), vec2(1.6, 4.8));
const float UNKNOWN = 0.02;         // everything there is HUD: worse than a good fit, better than a bad one
bool hud(vec2 uv) { return textureLod(H, uv, 0.0).g > 0.5; }
vec2 inv, centre; float bend;
bool mask = true;                           // is there any HUD near this cell
float cost(vec2 h) {
    mediump float s = 0.0;
    vec2 a = (centre - h * (1.0 - bend)) * inv, b = (centre + h * (1.0 + bend)) * inv, lo = min(centre, 4.8) * inv, hi = max(centre * inv, 1.0 - 4.8 * inv);
    vec2 back = clamp(a, lo, hi) - a + clamp(b, lo, hi) - b;
    float far = back == vec2(0.0) ? 0.0 : 0.01;
    a += back; b += back;
    if (mask && textureLod(H, a, around).g + textureLod(H, b, around).g > 0.01) {
        mediump float n = 0.0;
        for (int i = 0; i < 16; i++) {
            vec2 p = a + at16[i] * inv, q = b + at16[i] * inv;
            if (hud(p) || hud(q)) continue;
            s += abs(textureLod(A, p, 0.0).r - textureLod(B, q, 0.0).r); n += 1.0;
        }
        return n < 4.0 ? UNKNOWN : s / n + far;
    }
    for (int i = 0; i < 16; i++) s += abs(textureLod(A, a + at16[i] * inv, 0.0).r - textureLod(B, b + at16[i] * inv, 0.0).r);
    return s * 0.0625 + far;
}
)"

inline constexpr const char* kVert = R"(#version 320 es
out highp vec2 uv;
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    uv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
})";

// Finest luma level (1/4 or 1/2 size): four bilinear taps average all of its pixels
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

// Finds how the camera turned, before anything else, by trying turns on the whole picture: step 0, 29 x 13 turns on the smallest
// level; step 1, 8 x 8 finer ones around the best on the next one. A workgroup tries one turn, its threads share the points. The
// last one to finish stores the result.
inline constexpr const char* kAim = "#version 320 es\nprecision highp float;\nprecision highp int;\n" FRAMEGEN_CAMERA R"(
layout(local_size_x = 64) in;
layout(std430, binding = 2) coherent buffer Camera { vec4 rot; float f; float share; uint best[2]; uint done; float poor; };
layout(std430, binding = 1) readonly buffer Stats { uint moved; uint still; uint cells; uint rough; };
uniform mediump sampler2D A, B;
uniform vec2 full;
uniform int step_;
shared uint sum, all;
// A landscape game comes turned by 90 degrees: the screen is built in upright. Its horizon is along the longer side.
vec2 along(vec2 c) { return full.y > full.x ? c.yx : c; }
vec2 coarse(uint i) { return along((vec2(int(i) % 29, int(i) / 29) - vec2(14.0, 6.0)) * 0.0226); }        // up to 36 degrees a picture
vec2 fine(uint i) { return (vec2(int(i) % 8, int(i) / 8) - 3.5) * 0.0064; }
void main() {
    uint me = gl_LocalInvocationIndex, try_ = gl_WorkGroupID.x;
    vec2 aim = step_ == 0 ? coarse(try_) : coarse(best[0] & 1023u) + fine(try_), wide = vec2(full.x / full.y, 1.0);
    vec4 v = vec4(aim.y, aim.x, 0.0, 0.0);
    if (me == 0u) { sum = 0u; all = 0u; }
    memoryBarrierShared(); barrier();
    float s = 0.0, n = 0.0;
    for (uint i = me; i < 576u; i += 64u) {
        vec2 uv = along((vec2(i % 36u, i / 36u) + 0.5) / vec2(36.0, 16.0)), a = turned(uv, -1.0, v, f, wide), b = turned(uv, 1.0, v, f, wide);
        if (any(greaterThan(abs(vec4(a, b) - 0.5), vec4(0.5)))) continue;
        // What does not change (HUD, the character in the middle, sky) has no say
        float w = min(abs(textureLod(A, uv, 0.0).r - textureLod(B, uv, 0.0).r), 0.1);
        s += w * min(abs(textureLod(A, a, 0.0).r - textureLod(B, b, 0.0).r), 0.12); n += w;
    }
    atomicAdd(sum, uint(s * 1048576.0)); atomicAdd(all, uint(n * 1048576.0));
    memoryBarrierShared(); barrier();
    if (me != 0u) return;
    float score = float(sum) / max(float(all), 1048576.0) + 0.05 * min(length(aim), length(aim - rot.yx) + 0.02);      // no turn, or one like the last
    if (step_ == 0 && try_ == 188u) share = score;                       // no turn at all
    atomicMin(best[step_], (uint(score * 4000000.0) << 10) | try_);
    memoryBarrierBuffer();
    if (step_ == 0) return;
    uint before = atomicAdd(done, 1u);            // on its own: in one line with step_, the driver counted in step 0 as well
    if (before != 63u) return;
    float count = float(max(cells, 1u));
    poor = float(moved) / (count * 4096.0) * float(rough) / (count * 256.0);       // how badly last time's vectors fitted, as in kWarpVert
    // Only a turn that explains the picture much better than none
    aim = coarse(best[0] & 1023u) + fine(best[1] & 1023u);
    rot = float(best[1] >> 10) / 4000000.0 < 0.85 * share ? vec4(aim.y, aim.x, 0.0, 0.0) : vec4(0.0);
    best[0] = 0xffffffffu; best[1] = 0xffffffffu; done = 0u;
})";

// The smallest level: every vector up to 4 of its pixels. A workgroup does one cell, its threads share the vectors.
inline constexpr const char* kFirst = "#version 320 es\nprecision highp float;\nprecision highp int;\n" FRAMEGEN_CAMERA R"(
layout(local_size_x = 64) in;
layout(std430, binding = 2) readonly buffer Camera { vec4 rot; float f; float share; uint best_[2]; uint done; float poor; };
uniform mediump sampler2D A, B;
uniform vec2 full;                  // picture size
uniform highp sampler2D T;
uniform int useLast;
uniform float limit;
uniform float smoothness;
layout(rgba16f, binding = 0) writeonly uniform highp image2D M;
layout(std430, binding = 1) buffer Stats { uint moved; uint still; uint cells; uint rough; float before; };
shared uint best;
const int taps = 16;
uniform mediump sampler2D H;
uniform float around;
)" FRAMEGEN_COST_HUD R"(
void main() {
    uint me = gl_LocalInvocationIndex;
    ivec2 c = ivec2(gl_WorkGroupID.xy);
    if (me == 0u) {
        best = 0xffffffffu;
        if (c == ivec2(0)) {            // for kVote; the last picture's value for the decision in kWarpVert
            before = float(moved) / 4096.0 * float(rough) / 256.0 / float(max(cells * cells, 1u));
            moved = 0u; still = 0u; cells = 0u; rough = 0u;
        }
    }
    memoryBarrierShared(); barrier();
    vec2 size = vec2(textureSize(A, 0));
    inv = 1.0 / size; centre = vec2(c) * 4.0 + 2.0; bend = 0.0; mask = true;
    // A fast turn: everything moves along its line, how far depends on the distance only
    if (length(rot) > WHIP) {
        vec2 middle = centre * inv, wide = vec2(full.x / full.y, 1.0), turn = (turned(middle, 1.0, rot, f, wide) - turned(middle, -1.0, rot, f, wide)) * 0.5 * size;
        bend = dot((middle - 0.5) * wide, vec2(rot.y, -rot.x) / f);
        float s = float(me) / 48.0, score = cost(turn * s) + 0.01 * abs(s - 1.0);
        atomicMin(best, (uint(score * 1048576.0) << 10) | me);
        memoryBarrierShared(); barrier();
        if (me == 0u) imageStore(M, c, vec4(turn * (float(best & 1023u) / 48.0) * full / size, float(best >> 10) / 1048576.0, 0.0));
        return;
    }
    for (uint k = me; k < 81u; k += 64u) {
        vec2 h = vec2(k % 9u, k / 9u) - 4.0;
        float score = cost(h) + (h == vec2(0.0) ? 0.0 : 0.002 + smoothness * length(h));       // standing still wins a tie
        atomicMin(best, (uint(score * 1048576.0) << 10) | k);
    }
    memoryBarrierShared(); barrier();
    if (me != 0u) return;
    vec2 h = vec2((best & 1023u) % 9u, (best & 1023u) / 9u) - 4.0;
    if (useLast == 1 && poor < 0.5 * limit) {
        vec2 l = textureLod(T, (vec2(c) + 0.5) / vec2(gl_NumWorkGroups.xy), 0.0).xy * size / full;
        if (cost(l) - 0.01 < float(best >> 10) / 1048576.0) h = l;
    }
    imageStore(M, c, vec4(h * full / size, float(best >> 10) / 1048576.0, 0.0));
})";

// The other levels. Cells are 4x4 pixels of the level. Tried are the vectors around it on the coarser level, the way the camera's
// turn takes things there (nearer ones go further: the camera circles around the character), and last time's result. Near walls move
// half a window per picture: only last time tells which way. After pictures that did not fit it is no guide.
#define FRAMEGEN_SEARCH_IN "#version 320 es\nprecision highp float;\nprecision highp int;\n" FRAMEGEN_CAMERA R"(
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 2) readonly buffer Camera { vec4 rot; float f; float share; uint best_[2]; uint done; float poor; };
uniform mediump sampler2D A, B;
uniform highp sampler2D P, T;       // coarser level, last time's result
uniform vec2 full;
uniform int useLast;
uniform float limit;
uniform float finest;               // last step of the refinement, level pixels; the finest level is the one below 0.1
uniform float smoothness;
uniform int taps;
layout(rgba16f, binding = 0) writeonly uniform highp image2D M;
uniform mediump sampler2D H;
uniform float around;                // mipmap of H for the area of all taps
)"
#define FRAMEGEN_SEARCH_MAIN R"(
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy), grid = imageSize(M);
    if (c.x >= grid.x || c.y >= grid.y) return;
    vec2 size = vec2(textureSize(A, 0)), scale = size / full, wide = vec2(full.x / full.y, 1.0);
    inv = 1.0 / size; centre = vec2(c) * 4.0 + 2.0; bend = dot((centre * inv - 0.5) * wide, vec2(rot.y, -rot.x) / f);
    bool whip = length(rot) > WHIP;
    float stiff = whip ? smoothness * STIFF : smoothness;
    vec2 best = vec2(0.0);
    // A place in the HUD is compared as it is
    bool inHud = finest < 0.1 && textureLod(H, centre * inv, 0.0).r > 0.5;
    if ((!inHud && textureLod(H, centre * inv, around + 2.0).g > 0.0) != NEAR) return;        // the other program does it
    float bestCost = cost(best);
    bestCost += NEAR && bestCost == 0.02 ? 0.001 : -0.002;             // standing still wins a tie
    vec2 u = (vec2(c) + 0.5) / vec2(grid), pp = 1.0 / vec2(textureSize(P, 0));
    const vec2 at[9] = vec2[9](vec2(0), vec2(-1, 0), vec2(1, 0), vec2(0, -1), vec2(0, 1), vec2(-1), vec2(1), vec2(-1, 1), vec2(1, -1));
    vec2 mid = textureLod(P, u, 0.0).xy * scale;
    for (int i = 0; i < 9; i++) {
        vec2 h = textureLod(P, u + at[i] * pp, 0.0).xy * scale;
        if (i > 0 && (h == mid || h == best)) continue;
        float s = cost(h) + stiff * length(h - mid);
        if (s < bestCost) { bestCost = s; best = h; }
    }
    if (finest > 0.1 && rot != vec4(0.0)) {
        vec2 middle = centre * inv, turn = (turned(middle, 1.0, rot, f, wide) - turned(middle, -1.0, rot, f, wide)) * 0.625 * size;
        float n = min(ceil(length(turn)), 32.0);
        for (float i = 1.0; i <= n; i += 1.0) {
            vec2 h = turn * (i / n);
            float s = cost(h) + (whip ? stiff * length(h - mid) : smoothness * min(length(h - mid), 2.0));
            if (s < bestCost) { bestCost = s; best = h; }
        }
    }
    if (useLast == 1) {
        vec2 h = textureLod(T, u, 0.0).xy * scale;
        float s = cost(h) + (poor < 0.5 * limit ? 0.0 : stiff * length(h - mid));
        if (s < bestCost) { bestCost = s; best = h; mid = h; }
    }
    for (float r = 0.5; r >= finest && bestCost > 0.003; r *= 0.5) {
        vec2 o = best;
        for (int i = 1; i < 5; i++) {
            vec2 h = o + at[i] * r;
            float s = cost(h) + stiff * length(h - mid);
            if (s < bestCost) { bestCost = s; best = h; }
        }
    }
    imageStore(M, c, vec4(best / scale, bestCost, 0.0));
})"
inline constexpr const char* kSearch = FRAMEGEN_SEARCH_IN FRAMEGEN_COST "const bool NEAR = false;" FRAMEGEN_SEARCH_MAIN;
inline constexpr const char* kSearchHud = FRAMEGEN_SEARCH_IN FRAMEGEN_COST_HUD "const bool NEAR = true;" FRAMEGEN_SEARCH_MAIN;

// Takes the search's result over, except in the HUD
inline constexpr const char* kHold = R"(#version 320 es
precision highp float;
precision highp int;
layout(local_size_x = 8, local_size_y = 8) in;
uniform mediump sampler2D A, B;
uniform highp sampler2D P, T;       // the finest level's result, the next smaller level's
uniform vec2 full;
layout(std430, binding = 2) readonly buffer Camera { vec4 rot; float f; };
layout(rgba16f, binding = 0) writeonly uniform highp image2D M;
const int taps = 8;
uniform mediump sampler2D H;
)" FRAMEGEN_COST R"(
// It has to stay inside of the HUD, next to it is scenery that always fits, and show something: black on black fits everywhere
bool shows(vec2 h) {
    vec2 a = (centre - h) * inv, b = (centre + h) * inv;
    if (min(textureLod(H, a, 0.0).r, textureLod(H, b, 0.0).r) < 0.5) return false;
    mediump float lo = 1.0, hi = 0.0;
    for (int i = 0; i < taps; i++) { mediump float y = textureLod(A, a + at16[i] * inv, 0.0).r; lo = min(lo, y); hi = max(hi, y); }
    return hi - lo > 0.1;
}
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy);
    vec2 cells = vec2(imageSize(M)), u = (vec2(c) + 0.5) / cells;
    if (any(greaterThanEqual(vec2(c), cells))) return;
    vec4 found = texelFetch(P, c, 0);
    if (textureLod(H, u, 0.0).r < 0.5) { imageStore(M, c, found); return; }
    vec2 size = vec2(textureSize(A, 0)), scale = size / full, best = found.xy * scale;
    inv = 1.0 / size; centre = vec2(c) * 4.0 + 2.0; bend = dot((centre * inv - 0.5) * vec2(full.x / full.y, 1.0), vec2(rot.y, -rot.x) / f);
    // The HUD: something changed in place (a number, a bar), and neither the scene's motion nor a small one of its own explains it. A
    // big one would be a wrong guess: a square that turned black is not its neighbour that moved here
    float held = 0.0;
    float asIs = cost(vec2(0.0));
    if (asIs > 0.15) {
        vec2 scene = textureLod(T, u, 0.0).xy * scale;
        float good = clamp(0.5 * asIs, 0.02, 0.05);
        bool fits = cost(best) < good && min(length(best), distance(best, scene)) < 8.0 * scale.x && shows(best);
        if (!fits && cost(scene) < good && shows(scene)) { fits = true; best = scene; }
        held = fits ? -1.0 : 1.0;
        if (!fits) best = vec2(0.0);
    }
    imageStore(M, c, vec4(best / scale, found.z, held));
})";

// Takes the neighbour's vector that fits both the picture and the other neighbours; also sums the error for the cut check
inline constexpr const char* kVote = "#version 320 es\nprecision highp float;\nprecision highp int;\n" FRAMEGEN_CAMERA R"(
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 2) readonly buffer Camera { vec4 rot; float f; };
uniform mediump sampler2D A, B;
uniform highp sampler2D P;
uniform vec2 full;
uniform float smoothness;
layout(rgba16f, binding = 0) writeonly uniform highp image2D M;
layout(std430, binding = 1) coherent buffer Stats { uint moved; uint still; uint cells; uint rough; float before; };
const int taps = 16;
uniform mediump sampler2D H;
uniform float around;
)" FRAMEGEN_COST_HUD R"(
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy), grid = imageSize(M);
    if (c.x >= grid.x || c.y >= grid.y) return;
    vec2 size = vec2(textureSize(A, 0)), scale = size / full;
    inv = 1.0 / size; centre = vec2(c) * 4.0 + 2.0; bend = dot((centre * inv - 0.5) * vec2(full.x / full.y, 1.0), vec2(rot.y, -rot.x) / f);
    float held = texelFetch(P, c, 0).w;
    if (held > 0.5) { imageStore(M, c, vec4(0.0, 0.0, 0.0, 1.0)); return; }
    mask = textureLod(H, centre * inv, 0.0).r < 0.5 && textureLod(H, centre * inv, around + 2.0).g > 0.0;
    vec2 v[9];
    for (int i = 0; i < 9; i++)
        v[i] = texelFetch(P, clamp(c + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), grid - 1), 0).xy * scale;
    vec2 best = v[4]; float bestScore = 1e9, bestCost = 0.0, apart = 0.0;
    for (int i = 0; i < 9; i++) {
        if (i != 4 && v[i] == v[4]) continue;          // the same vector, the same score
        float far = 0.0;
        for (int j = 0; j < 9; j++) far += min(length(v[i] - v[j]), 4.0);
        if (i == 4) apart = far / 8.0;
        float k = cost(v[i]), s = k + smoothness * (length(rot) > WHIP ? STIFF : 1.0) * far;
        if (s < bestScore) { bestScore = s; best = v[i]; bestCost = k; }
    }
    imageStore(M, c, vec4(best / scale, bestCost, held));
    atomicAdd(moved, uint(bestCost * 4096.0)); atomicAdd(still, uint(cost(vec2(0.0)) * 4096.0)); atomicAdd(cells, 1u);
    atomicAdd(rough, uint(apart * 256.0));
})";

// Where the HUD is, one value per 8x8 pixels: edges that stay in the same place, picture after picture, while the scene moves. The
// contrast may change (a square that turns black), the place may not: compared is the middle of the slope, to a part of a pixel.
inline constexpr const char* kHud = R"(#version 320 es
precision highp float;
precision highp int;
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 1) readonly buffer Stats { uint moved; uint still; uint cells; uint rough; };
uniform mediump sampler2D A, B;
uniform int useLast;
layout(r32ui, binding = 0) uniform highp uimage2D M;                // how sure (12 bits), which edge of the 8 (3 bits), where it is (16 bits)
layout(rgba8, binding = 1) writeonly uniform mediump image2D O;
// Where the edge at p is, from -1 to 1 pixel; 9: there is none, 8: it is not straight
float place(sampler2D S, ivec2 p, ivec2 way) {
    ivec2 m = textureSize(S, 0) - 1, side = way.yx;
    vec2 w;
    for (int k = 0; k < 2; k++) {
        vec4 l;
        for (int i = 0; i < 4; i++) l[i] = texelFetch(S, clamp(p + side * k + way * (i - 1), ivec2(0), m), 0).r;
        vec3 d = abs(l.yzw - l.xyz);
        if (d.y < 0.05 || d.y < max(d.x, d.z)) return k == 0 ? 9.0 : 8.0;
        w[k] = (d.z - d.x) / (d.x + d.y + d.z);
    }
    return abs(w.x - w.y) < 0.2 ? w.x : 8.0;
}
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(c, imageSize(M)))) return;
    uint was = useLast == 1 ? imageLoad(M, c).r : 0u;
    float sure = float(was >> 19) / 4095.0, at = float(was & 0xffffu) / 32767.0 - 1.0;
    int edge = int(was >> 16) & 7;
    bool moving = float(still) > 0.01 * 4096.0 * float(max(cells, 1u));
    if (moving) {
        ivec2 p = c * 2 + ivec2(edge & 1, (edge >> 1) & 1), way = edge > 3 ? ivec2(0, 1) : ivec2(1, 0);
        float a = place(A, p, way), b = place(B, p, way);
        if (sure > 0.0 && max(abs(a - at), abs(b - at)) < 0.12) sure = min(sure + 0.12, 1.0);
        else if (sure > 0.0 && (a == 9.0 || b == 9.0)) sure *= 0.98;                // nothing to see right now, e.g. black on black
        else {
            sure *= 0.8;
            if (sure < 0.2) {                                                   // another one: the first that is in both pictures
                sure = 0.0;
                for (int e = 0; e < 8; e++) {
                    p = c * 2 + ivec2(e & 1, (e >> 1) & 1); way = e > 3 ? ivec2(0, 1) : ivec2(1, 0);
                    a = place(A, p, way);
                    if (a > 2.0) continue;
                    b = place(B, p, way);
                    if (abs(a - b) < 0.12) { sure = 0.12; at = b; edge = e; break; }
                }
            }
        }
    }
    imageStore(M, c, uvec4(uint(sure * 4095.0 + 0.5) << 19 | uint(edge) << 16 | uint((clamp(at, -1.0, 1.0) + 1.0) * 32767.0)));
    imageStore(O, c, vec4(sure > 0.45 ? 1.0 : 0.0));
})";

// Fills what is between those edges: grows by 4 (grow 1), then shrinks by 4
inline constexpr const char* kFill = R"(#version 320 es
precision highp float;
precision highp int;
layout(local_size_x = 8, local_size_y = 8) in;
uniform mediump sampler2D P;
uniform mediump sampler2D V;        // before growing
uniform highp sampler2D T;          // last time's result
uniform int grow, useLast;
layout(rgba8, binding = 0) writeonly uniform mediump image2D M;
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy), size = imageSize(M);
    if (any(greaterThanEqual(c, size))) return;
    vec2 inv = 1.0 / vec2(size), first = vec2(c) + (grow == 1 ? -3.0 : -4.0);          // four pixels at a time: from 4 before to 5 after, then the other way round
    bool found = false;
    for (int i = 0; i < 25 && !found; i++) {
        if (grow == 0 && (i == 0 || i == 4 || i == 20 || i == 24)) continue;              // or corners would be cut off
        vec4 p = textureGather(P, (first + vec2(i % 5, i / 5) * 2.0) * inv);
        found = grow == 1 ? any(greaterThan(p, vec4(0.5))) : any(lessThan(p, vec4(0.5)));
    }
    float hud = found == (grow == 1) ? 1.0 : 0.0;
    // The search leaves out only what is not see-through: there the scene's motion did not fit last time
    imageStore(M, c, vec4(hud, hud * max(texelFetch(V, c, 0).r, useLast == 1 && textureLod(T, (vec2(c) + 0.5) * inv, 0.0).w > 0.5 ? 1.0 : 0.0), 0.0, 0.0));
})";

// One vector per pixel of the finest level, for the time t: the best of the surrounding cells and "not moving", so edges and HUD
// elements stay sharp. The third value is the contrast that both pictures have right here, the fourth says whether that is something
// that does not move (text and buttons, see kWarp).
inline constexpr const char* kDenseVert = R"(#version 320 es
layout(std430, binding = 2) readonly buffer Camera { vec4 rot; float f; };
out highp vec2 uv;
flat out highp vec2 kappa;
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    uv = p * 0.5 + 0.5; kappa = vec2(rot.y, -rot.x) / f;
    gl_Position = vec4(p, 0.0, 1.0);
})";
inline constexpr const char* kDense = R"(#version 320 es
precision highp float;
precision highp int;
in highp vec2 uv;
uniform mediump sampler2D A, B;
uniform highp sampler2D P;
flat in highp vec2 kappa;
uniform vec2 full;
uniform float t;
out highp vec4 o;
void main() {
    vec2 size = vec2(textureSize(A, 0)), inv = 1.0 / size, scale = 1.0 / full;   // full pixels -> uv
    float bend = dot((uv - 0.5) * vec2(full.x / full.y, 1.0), kappa), toA = 2.0 * t * (1.0 - 2.0 * (1.0 - t) * bend), toB = 2.0 * (1.0 - t) * (1.0 + 2.0 * t * bend);
    vec2 g = vec2(textureSize(P, 0)), p = uv * g - 0.5; ivec2 i = ivec2(floor(p)), m = ivec2(g) - 1; vec2 f = p - vec2(i);
    vec2 v[9]; v[4] = vec2(0.0);
    float held = 0.0;
    for (int k = 0; k < 4; k++) {
        vec4 cell = texelFetch(P, clamp(i + ivec2(k & 1, k >> 1), ivec2(0), m), 0);
        v[k] = cell.xy;
        if (cell.w > 0.5) held += abs(float(1 - (k & 1)) - f.x) * abs(float(1 - (k >> 1)) - f.y);
    }
    if (held > 0.5) { o = vec4(0.0, 0.0, 2.0, 1.0); return; }         // the HUD, see kSearch
    bool agree = all(lessThan(max(max(abs(v[1] - v[0]), abs(v[2] - v[0])), abs(v[3] - v[0])), vec2(1.5)));
    if (agree) v[3] = mix(mix(v[0], v[1], f.x), mix(v[2], v[3], f.x), f.y);
    vec2 best = vec2(0.0); float bestCost = 1e9;
    mediump vec2 y, lo = vec2(1.0), hi = vec2(0.0);
    const vec2 tap[5] = vec2[5](vec2(0), vec2(-1.3, -0.5), vec2(0.5, -1.3), vec2(1.3, 0.5), vec2(-0.5, 1.3));
    // At other times than halfway, things are not where their cell is: look for them further away
    int last = 5;
    if (abs(t - 0.5) > 0.05) for (int k = 0; k < 4; k++) {
        const vec2 way[4] = vec2[4](vec2(-1, 0), vec2(1, 0), vec2(0, -1), vec2(0, 1));
        v[last++] = texelFetch(P, clamp(ivec2(floor(uv * g + way[k] * 3.0)), ivec2(0), m), 0).xy;
    }
    float still = 1.0;
    vec2 lowest = min(uv, 1.5 * inv), highest = max(uv, 1.0 - 1.5 * inv);
    for (int k = agree ? 3 : 0; k < last; k++) {
        vec2 h = v[k] * scale, d = k < 4 ? abs(f - vec2(k & 1, k >> 1)) : vec2(0.5), a = uv - h * toA, b = uv + h * toB;
        vec2 back = clamp(a, lowest, highest) - a + clamp(b, lowest, highest) - b;     // as in cost()
        a += back; b += back;
        mediump float s = 0.0;
        for (int j = 0; j < 5; j++) {
            vec2 pa = a + tap[j] * inv, pb = b + tap[j] * inv;
            y = vec2(textureLod(A, pa, 0.0).r, textureLod(B, pb, 0.0).r);
            s += abs(y.x - y.y);
            if (k == 4) { lo = min(lo, y); hi = max(hi, y); }
        }
        if (k == 4) still = s * 0.2;
        s = s * 0.2 + (k > 4 ? 0.006 : k < 4 && !agree ? 0.004 * (d.x + d.y) : 0.0);
        if (s < bestCost) { bestCost = s; best = v[k]; }
    }
    hi -= lo;
    // Something still with contrast, like text: the difference is small against the contrast
    float both = min(hi.x, hi.y);
    o = vec4(best, both, smoothstep(0.04, 0.10, both - 1.5 * still));
})";

inline constexpr const char* kWarpVert = R"(#version 320 es
layout(std430, binding = 1) readonly buffer Stats { uint moved; uint still; uint cells; uint rough; float before; };
layout(std430, binding = 2) readonly buffer Camera { vec4 rot; float f; };
out highp vec2 uv;
flat out mediump int cut;
flat out highp vec2 kappa;
uniform float limit;
void main() {
    kappa = vec2(rot.y, -rot.x) / f;
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    uv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
    // How badly the vectors fit times how mixed they are. Above the limit the pictures in between would be in shreds: a camera
    // whipped around too fast, or a cut. Once above it, it takes a good bit less to go on, or it would go back and forth.
    float n = float(max(cells, 1u)), left = float(moved) / (n * 4096.0), poor = left * float(rough) / (n * 256.0);
    cut = left > 0.10 || poor > limit || (before > limit && poor > 0.7 * limit) ? 1 : 0;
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
    "uniform highp sampler2D V;\nuniform vec2 full;\nuniform float t, slow;\n"                                     \
    "flat in mediump int cut;\nflat in highp vec2 kappa;\n"                                                  \
    OUT(o) R"(
void main() {
    if (cut == 1) { show(t < 0.5 ? at(A, uv) : at(B, uv)); return; }
    vec4 v = textureLod(V, uv, 0.0);
    bool held = v.z > 1.5;              // HUD, it stays where it is
    vec2 h = held ? vec2(0.0) : v.xy * 2.0 / full;
    float bend = 2.0 * dot((uv - 0.5) * vec2(full.x / full.y, 1.0), kappa);
    vec2 pa = uv - h * t * (1.0 - (1.0 - t) * bend), pb = uv + h * (1.0 - t) * (1.0 + t * bend);
    mediump vec3 a = at(A, pa), b = at(B, pb);
    // What is outside of one picture comes from the other. Text that is there does not come along
    bool noA = pa != clamp(pa, 0.0, 1.0), noB = pb != clamp(pb, 0.0, 1.0);
    if (noA != noB) a = b = mix(noA ? b : a, mix(at(A, uv), at(B, uv), t), textureLod(V, noA ? pb : pa, 0.0).w);
    // What changes in the HUD (a number, a bar) changes at once, halfway
    mediump vec3 m = mix(a, b, held && abs(a.r - b.r) > 0.1 ? step(0.5, t) : t);
    // The rest reads the same place in both pictures as well. Most pixels do not need that: nothing moves here, or the two
    // sides agree and there is no contrast that text would have.
    if (h == vec2(0.0) || (abs(a.r - b.r) <= 0.03 && v.z <= 0.03 && v.w == 0.0)) { show(m); return; }
    mediump vec3 a0 = at(A, uv), b0 = at(B, uv), c = mix(a0, b0, t), med = max(min(a, b), min(max(a, b), c));
    m = mix(m, med, smoothstep(0.03, 0.10, abs(a.r - b.r)));
    // Text and buttons drawn over the scene do not move with it: the same pixel in both pictures, next to the same edge.
    // (Without an edge it may just as well be the background that a small moving thing passes over.)
    mediump vec3 d = abs(a0 - b0);
    mediump float still = 1.0 - smoothstep(0.004, 0.012, max(d.r, max(d.g, d.b)));
    still *= smoothstep(0.03, 0.08, v.z);
    // And everything around such an edge, or letters over a moving scene fall apart. In fast games only where the two sides
    // disagree: there a wrong guess would show more than the letters do.
    still = max(still, v.w * max(slow, smoothstep(0.02, 0.06, abs(a.r - b.r))));
    m = mix(m, c, still);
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
