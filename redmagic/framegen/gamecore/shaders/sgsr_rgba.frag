#version 450
// Snapdragon Game Super Resolution 1 (https://github.com/SnapdragonStudios/snapdragon-gsr)
// Adapted to Vulkan GLSL 450 on RGBA8 textures (edge-directed Lanczos2 on luminance, preserving full RGB chroma).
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

float fastLanczos2(float x) {
  float wA = x - 4.0;
  float wB = x * wA - wA;
  wA *= wA;
  return wB * wA;
}

vec2 weightY(float dx, float dy, float c, float std) {
  float x = (dx * dx + dy * dy) * 0.55 + clamp(abs(c) * std, 0.0, 1.0);
  float w = fastLanczos2(x);
  return vec2(w, w * c);
}

// Compute luminance of a 2x2 gather using green-weighted approx (exact SGSR1 uses green or luma; RGB gather avoids NV12 artifacts)
vec4 gatherLuma(vec2 uv) {
  vec4 r = textureGather(src, uv, 0);
  vec4 g = textureGather(src, uv, 1);
  vec4 b = textureGather(src, uv, 2);
  return 0.299 * r + 0.587 * g + 0.114 * b;
}

void main() {
  vec3 color = textureLod(src, vUv, 0.0).rgb;
  float centerY = dot(color, vec3(0.299, 0.587, 0.114));

  vec2 imgCoord = vUv * pc.view.zw + vec2(-0.5, 0.5);
  vec2 imgCoordPixel = floor(imgCoord);
  vec2 coord = imgCoordPixel * pc.view.xy;
  vec2 pl = imgCoord - imgCoordPixel;

  vec4 left = gatherLuma(coord);
  float edgeVote = abs(left.z - left.y) + abs(centerY - left.y) + abs(centerY - left.z);
  if (edgeVote > 8.0 / 255.0) {
    coord.x += pc.view.x;
    vec4 right = gatherLuma(coord + vec2(pc.view.x, 0.0));
    vec4 upDown;
    upDown.xy = gatherLuma(coord + vec2(0.0, -pc.view.y)).wz;
    upDown.zw = gatherLuma(coord + vec2(0.0, pc.view.y)).yx;

    float mean = (left.y + left.z + right.x + right.w) * 0.25;
    left -= mean;
    right -= mean;
    upDown -= mean;
    float centre = centerY - mean;

    vec4 s4 = abs(left) + abs(right) + abs(upDown);
    float std = 2.181818 / max(s4.x + s4.y + s4.z + s4.w, 1e-3);

    vec2 aWY = weightY(pl.x, pl.y + 1.0, upDown.x, std);
    aWY += weightY(pl.x - 1.0, pl.y + 1.0, upDown.y, std);
    aWY += weightY(pl.x - 1.0, pl.y - 2.0, upDown.z, std);
    aWY += weightY(pl.x, pl.y - 2.0, upDown.w, std);
    aWY += weightY(pl.x + 1.0, pl.y - 1.0, left.x, std);
    aWY += weightY(pl.x, pl.y - 1.0, left.y, std);
    aWY += weightY(pl.x, pl.y, left.z, std);
    aWY += weightY(pl.x + 1.0, pl.y, left.w, std);
    aWY += weightY(pl.x - 1.0, pl.y - 1.0, right.x, std);
    aWY += weightY(pl.x - 2.0, pl.y - 1.0, right.y, std);
    aWY += weightY(pl.x - 2.0, pl.y, right.z, std);
    aWY += weightY(pl.x - 1.0, pl.y, right.w, std);

    float finalY = aWY.y / max(aWY.x, 1e-5);
    float maxY = max(max(left.y, left.z), max(right.x, right.w));
    float minY = min(min(left.y, left.z), min(right.x, right.w));
    float sharp = pc.params.x > 0.0 ? pc.params.x : 2.0;
    float maxDelta = pc.params.y > 0.0 ? pc.params.y : (23.0 / 255.0);
    finalY = clamp(sharp * finalY, minY, maxY);
    float deltaY = clamp(finalY - centre, -maxDelta, maxDelta);
    color = clamp(color + vec3(deltaY), 0.0, 1.0);
  }
  outColor = vec4(color, 1.0);
}
