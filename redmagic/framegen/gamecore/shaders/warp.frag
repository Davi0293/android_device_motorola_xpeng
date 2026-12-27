#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
// Ultra-fast zero-SSBO fp16 UBWC fragment warp (enables Adreno hardware initial_tex prefetch on midFlow/midAux!).
// Scene cut, out-of-bounds blendT, disocclusion, flowFail, HUD S.H.I.E.L.D., and stillText are pre-baked in midflow.comp.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D realA;
layout(set = 0, binding = 1) uniform sampler2D realB;
layout(set = 0, binding = 2) uniform sampler2D midFlow; // rg = bestM (level px)
layout(set = 0, binding = 3) uniform sampler2D midAux;  // r = blendT, g = flowFail, b = hudW, a = stillText

layout(push_constant) uniform Push {
  vec2 flowToUvA; // -t * scale / vec2(W, H)
  vec2 flowToUvB; // (1 - t) * scale / vec2(W, H)
  float t;
  float disThresh;
  float invDisSpan; // 1.0 / (disWidth * 2.0)
  float slow;
} pc;

const f16vec3 kY = f16vec3(0.299hf, 0.587hf, 0.114hf);

void main() {
  // Pure vUv prefetchable samples on tiny L2-resident flow maps (zero divisions, zero SSBO!).
  // Keep mf in fp16 so full-precision register pressure stays <= 4 -> 200% wave occupancy on Adreno 660!
  f16vec2 mf = f16vec2(textureLod(midFlow, vUv, 0.0).xy);
  f16vec4 aux = f16vec4(textureLod(midAux, vUv, 0.0));

  bool isCut = mf.x > 4096.0hf;
  f16vec2 m = isCut ? f16vec2(0.0hf) : mf;
  bool hasMo = (abs(m.x) + abs(m.y)) > 0.02hf;

  f16vec3 ca = f16vec3(textureLod(realA, vUv + vec2(m) * pc.flowToUvA, 0.0).rgb);
  f16vec3 cb = f16vec3(textureLod(realB, vUv + vec2(m) * pc.flowToUvB, 0.0).rgb);

  float16_t th = float16_t(pc.t);
  float16_t bt = aux.x;
  f16vec3 col = mix(ca, cb, bt);

  f16vec3 diffAB = abs(ca - cb);
  float16_t dis = max(abs(dot(ca - cb, kY)), max(diffAB.r, max(diffAB.g, diffAB.b)) * 0.75hf);
  float16_t flowFail = aux.y;
  float16_t w4 = aux.z;
  float16_t stillHint = aux.w;
  float16_t disThresh = float16_t(pc.disThresh);

  if (!isCut && (dis > disThresh || flowFail > 0.03hf || (hasMo && (w4 > 0.015hf || stillHint > 0.04hf)))) {
    f16vec3 hereA = hasMo ? f16vec3(textureLod(realA, vUv, 0.0).rgb) : ca;
    f16vec3 hereB = hasMo ? f16vec3(textureLod(realB, vUv, 0.0).rgb) : cb;
    f16vec3 c0 = mix(hereA, hereB, th);
    f16vec3 d = abs(hereA - hereB);
    float16_t mx = max(d.x, max(d.y, d.z));

    float16_t occKeep = clamp(abs(bt - th) * 2.2hf, 0.0hf, 0.85hf) * (1.0hf - flowFail);
    float16_t disFall = clamp((dis - disThresh) * float16_t(pc.invDisSpan), 0.0hf, 1.0hf) * (1.0hf - occKeep);
    float16_t fail = max(flowFail, disFall);
    if (fail > 0.005hf) {
      float16_t snap = smoothstep(0.45hf, 0.90hf, fail) * smoothstep(0.12hf, 0.30hf, mx);
      col = mix(col, mix(c0, (pc.t < 0.5) ? hereA : hereB, snap), fail);
    }

    float16_t lock = exp(-mx * 16.6667hf) * w4;
    if (stillHint > 0.04hf) {
      float16_t agree = 1.0hf - smoothstep(0.005hf, 0.02hf, mx);
      lock = max(lock, stillHint * max(agree, smoothstep(0.03hf, 0.08hf, dis) * max(float16_t(pc.slow), 0.5hf)));
    }
    if (dis > 0.14hf && mx < 0.02hf) {
      lock = max(lock, smoothstep(0.02hf, 0.005hf, mx));
    }
    col = mix(col, c0, clamp(lock, 0.0hf, 1.0hf));
  }

  outColor = vec4(vec3(col), 1.0);
}
