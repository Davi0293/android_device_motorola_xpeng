#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// Snapdragon Game Super Resolution 1 (https://github.com/SnapdragonStudios/snapdragon-gsr)
// Fast fp16 Vulkan GLSL 450 RGBA8 shader: official 4-gather green-channel edge-directed Lanczos2 (3x fewer gathers).
//
//                  Copyright (c) 2025, Qualcomm Innovation Center, Inc. All rights reserved.
//                              SPDX-License-Identifier: BSD-3-Clause
//
// Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
// following conditions are met: redistributions keep the above copyright notice, this list of conditions and the
// disclaimer (source: in the file; binary: in the documentation); neither the name of the copyright holder nor the names
// of its contributors may be used to endorse or promote products derived from this software without specific prior
// written permission. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR
// IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
// PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
// INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D src;

layout(push_constant) uniform Push {
  vec4 view;   // 1/inW, 1/inH, inW, inH
  vec4 params; // x = edgeSharpness (default 2.0), y = maxDeltaY (default 23/255)
} pc;

float16_t fastLanczos2(float16_t x) {
  float16_t wA = x - 4.0hf;
  float16_t wB = x * wA - wA;
  wA *= wA;
  return wB * wA;
}

f16vec2 weightY(float16_t dx, float16_t dy, float16_t c, float16_t std) {
  float16_t x = (dx * dx + dy * dy) * 0.55hf + clamp(abs(c) * std, 0.0hf, 1.0hf);
  float16_t w = fastLanczos2(x);
  return f16vec2(w, w * c);
}

void main() {
  f16vec3 color = f16vec3(textureLod(src, vUv, 0.0).rgb);
  float16_t centerY = color.g;

  vec2 imgCoord = vUv * pc.view.zw + vec2(-0.5, 0.5);
  vec2 imgCoordPixel = floor(imgCoord);
  vec2 coord = imgCoordPixel * pc.view.xy;
  f16vec2 pl = f16vec2(imgCoord - imgCoordPixel);

  f16vec4 left = f16vec4(textureGather(src, coord, 1));
  float16_t edgeVote = abs(left.z - left.y) + abs(centerY - left.y) + abs(centerY - left.z);
  if (edgeVote > float16_t(8.0 / 255.0)) {
    coord.x += pc.view.x;
    f16vec4 right = f16vec4(textureGatherOffset(src, coord, ivec2(1, 0), 1));
    f16vec4 upDown;
    upDown.xy = f16vec2(textureGatherOffset(src, coord, ivec2(0, -1), 1).wz);
    upDown.zw = f16vec2(textureGatherOffset(src, coord, ivec2(0, 1), 1).yx);

    float16_t mean = (left.y + left.z + right.x + right.w) * 0.25hf;
    left -= mean;
    right -= mean;
    upDown -= mean;
    float16_t centre = centerY - mean;

    f16vec4 s4 = abs(left) + abs(right) + abs(upDown);
    float16_t std = 2.181818hf / max(s4.x + s4.y + s4.z + s4.w, 1e-3hf);

    f16vec2 aWY = weightY(pl.x, pl.y + 1.0hf, upDown.x, std);
    aWY += weightY(pl.x - 1.0hf, pl.y + 1.0hf, upDown.y, std);
    aWY += weightY(pl.x - 1.0hf, pl.y - 2.0hf, upDown.z, std);
    aWY += weightY(pl.x, pl.y - 2.0hf, upDown.w, std);
    aWY += weightY(pl.x + 1.0hf, pl.y - 1.0hf, left.x, std);
    aWY += weightY(pl.x, pl.y - 1.0hf, left.y, std);
    aWY += weightY(pl.x, pl.y, left.z, std);
    aWY += weightY(pl.x + 1.0hf, pl.y, left.w, std);
    aWY += weightY(pl.x - 1.0hf, pl.y - 1.0hf, right.x, std);
    aWY += weightY(pl.x - 2.0hf, pl.y - 1.0hf, right.y, std);
    aWY += weightY(pl.x - 2.0hf, pl.y, right.z, std);
    aWY += weightY(pl.x - 1.0hf, pl.y, right.w, std);

    float16_t finalY = aWY.y / max(aWY.x, 1e-4hf);
    float16_t maxY = max(max(left.y, left.z), max(right.x, right.w));
    float16_t minY = min(min(left.y, left.z), min(right.x, right.w));
    float16_t sharp = pc.params.x > 0.0 ? float16_t(pc.params.x) : 2.0hf;
    float16_t maxDelta = pc.params.y > 0.0 ? float16_t(pc.params.y) : float16_t(23.0 / 255.0);
    finalY = clamp(sharp * finalY, minY, maxY);
    float16_t deltaY = clamp(finalY - centre, -maxDelta, maxDelta);
    color = clamp(color + f16vec3(deltaY), f16vec3(0.0hf), f16vec3(1.0hf));
  }
  outColor = vec4(vec3(color), 1.0);
}
