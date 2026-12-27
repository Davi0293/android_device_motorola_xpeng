#version 450
// SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
// UBWC-friendly fragment warp consuming refined midpoint flow + ZeroFG 1.3.0 HUD S.H.I.E.L.D. & cut decision.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D realA;
layout(set = 0, binding = 1) uniform sampler2D realB;
layout(set = 0, binding = 2) uniform sampler2D midFlow; // rg = bestM (level px), b = blendT, a = stillText
layout(std430, set = 0, binding = 3) readonly buffer CleanBuf {
  uvec4 c_args;
  uint c_count;
  uint c_pad[3];
  uint c_corr[6];
  int c_cut;
  uint c_pad2;
};
layout(std430, set = 0, binding = 4) readonly buffer HudBuf {
  float dens[];
};
layout(set = 0, binding = 5) uniform sampler2D midFail; // r = flowFail (0..1)

layout(push_constant) uniform Push {
  int W, H, flowW, flowH;
  int scale;
  int hudCW, hudCH, flags; // bit 0: hud shield, bit 1: flow-fail fallback, bit 2: stillText guard, bit 3: use blendT
  float t;
  float disThresh;
  float disWidth;
  float slow;
} pc;

const vec3 kY = vec3(0.299, 0.587, 0.114);

float hudWeight(vec2 p) {
  if (pc.hudCW <= 0 || pc.hudCH <= 0) return 0.0;
  int CW = pc.hudCW, CH = pc.hudCH, n = CW * CH;
  vec2 sc = max((p + 0.5) * 0.25 - 0.5, vec2(0.0));
  ivec2 i0 = min(ivec2(floor(sc)), ivec2(CW - 1, CH - 1));
  ivec2 i1 = min(i0 + 1, ivec2(CW - 1, CH - 1));
  vec2 l = sc - vec2(i0);
  return mix(mix(dens[n + i0.y * CW + i0.x], dens[n + i0.y * CW + i1.x], l.x),
             mix(dens[n + i1.y * CW + i0.x], dens[n + i1.y * CW + i1.x], l.x), l.y);
}

void main() {
  if (c_cut != 0) {
    outColor = vec4(pc.t < 0.5 ? textureLod(realA, vUv, 0.0).rgb : textureLod(realB, vUv, 0.0).rgb, 1.0);
    return;
  }

  vec2 size = vec2(pc.W, pc.H);
  vec2 inv = 1.0 / size;
  vec2 p = vUv * size - 0.5;
  vec2 mUv = (p / float(pc.scale) + 0.5) / vec2(pc.flowW, pc.flowH);
  vec4 mf = textureLod(midFlow, mUv, 0.0);

  float t = pc.t;
  vec2 mo = mf.xy * float(pc.scale);
  vec2 pa = p - t * mo;
  vec2 pb = p + (1.0 - t) * mo;
  vec3 ca = textureLod(realA, (pa + 0.5) * inv, 0.0).rgb;
  vec3 cb = textureLod(realB, (pb + 0.5) * inv, 0.0).rgb;

  bool inA = all(greaterThanEqual(pa, vec2(-0.5))) && all(lessThanEqual(pa, size - 0.5));
  bool inB = all(greaterThanEqual(pb, vec2(-0.5))) && all(lessThanEqual(pb, size - 0.5));

  float bt = (pc.flags & 8) != 0 ? mf.z : t;
  vec3 col;
  if (inA && !inB) col = ca;
  else if (!inA && inB) col = cb;
  else col = mix(ca, cb, bt);

  vec3 diffAB = abs(ca - cb);
  float disY = abs(dot(ca - cb, kY));
  float disRgb = max(diffAB.r, max(diffAB.g, diffAB.b));
  float dis = max(disY, disRgb * 0.75);
  float flowFail = textureLod(midFail, mUv, 0.0).r;
  float w4 = (pc.flags & 1) != 0 ? hudWeight(p) : 0.0;
  float stillHint = (pc.flags & 4) != 0 ? mf.w : 0.0;

  if (dis > pc.disThresh || flowFail > 0.02 || w4 > 1.0 / 1024.0 || stillHint > 0.01) {
    vec3 hereA = textureLod(realA, vUv, 0.0).rgb;
    vec3 hereB = textureLod(realB, vUv, 0.0).rgb;
    vec3 c0 = mix(hereA, hereB, t);
    vec3 cNear = (t < 0.5) ? hereA : hereB;
    vec3 d = abs(hereA - hereB);
    float mx = max(d.x, max(d.y, d.z));

    // Graceful color-preserving fallback when flow breaks down (whip-pans / camera snaps / false-color warps).
    // Preserves clean single-sided disocclusions (where blendT is confident and flowFail is low).
    if ((pc.flags & 2) != 0 && inA && inB) {
      float occKeep = clamp(abs(bt - t) * 2.2, 0.0, 0.85) * (1.0 - flowFail);
      float disFall = smoothstep(pc.disThresh, pc.disThresh + pc.disWidth * 2.0, dis) * (1.0 - occKeep);
      float fail = clamp(max(flowFail, disFall), 0.0, 1.0);
      if (fail > 0.001) {
        float snap = smoothstep(0.45, 0.90, fail) * smoothstep(0.12, 0.30, mx);
        vec3 fb = mix(c0, cNear, snap);
        col = mix(col, fb, fail);
      }
    }

    float lock = 0.0;
    if (w4 > 1.0 / 1024.0) {
      lock = max(lock, exp(-mx / 0.06) * w4);
    }
    if (stillHint > 0.01) {
      float agree = 1.0 - smoothstep(0.005, 0.02, mx);
      lock = max(lock, stillHint * max(agree, smoothstep(0.03, 0.08, dis) * max(pc.slow, 0.5)));
    }
    if (dis > 0.14 && mx < 0.02) {
      lock = max(lock, smoothstep(0.02, 0.005, mx));
    }
    col = mix(col, c0, clamp(lock, 0.0, 1.0));
  }

  col = clamp(col, vec3(0.0), vec3(1.0));
  if (any(isnan(col))) col = mix(ca, cb, t);
  outColor = vec4(col, 1.0);
}
