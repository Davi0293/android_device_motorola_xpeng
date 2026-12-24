// Snapdragon Game Super Resolution 1 (github.com/SnapdragonStudios/snapdragon-gsr), changed to work on Y'CbCr: the edge
// filter runs on Y (red channel), Cb and Cr stay bilinear. Output goes to a YUV render target.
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
#pragma once

namespace framegen {

inline constexpr const char* kSgsrYuv = R"(#version 320 es
#extension GL_EXT_YUV_target : require
precision mediump float;
precision highp int;
in highp vec2 uv;
uniform highp vec4 view;        // 1/w, 1/h, w, h of the input
uniform highp vec2 colour;      // see Engine::upscale
uniform sampler2D src;
layout(yuv) out vec4 o;
uniform mediump vec4 range;    // see shaders.h
float fastLanczos2(float x) { float wA = x - 4.0, wB = x * wA - wA; wA *= wA; return wB * wA; }
vec2 weightY(float dx, float dy, float c, float std) {
    float x = (dx * dx + dy * dy) * 0.55 + clamp(abs(c) * std, 0.0, 1.0), w = fastLanczos2(x);
    return vec2(w, w * c);
}
void main() {
    vec3 color = textureLod(src, uv, 0.0).rgb;
    color.gb = textureLod(src, uv + colour, 0.0).gb;
    highp vec2 imgCoord = uv * view.zw + vec2(-0.5, 0.5), imgCoordPixel = floor(imgCoord), coord = imgCoordPixel * view.xy;
    vec2 pl = imgCoord - imgCoordPixel;
    vec4 left = textureGather(src, coord, 0);
    float edgeVote = abs(left.z - left.y) + abs(color.r - left.y) + abs(color.r - left.z);
    if (edgeVote > 8.0 / 255.0) {
        coord.x += view.x;
        vec4 right = textureGather(src, coord + highp vec2(view.x, 0.0), 0), upDown;
        upDown.xy = textureGather(src, coord + highp vec2(0.0, -view.y), 0).wz;
        upDown.zw = textureGather(src, coord + highp vec2(0.0, view.y), 0).yx;
        float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left -= mean; right -= mean; upDown -= mean;
        float centre = color.r - mean;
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
        float finalY = aWY.y / aWY.x;
        float maxY = max(max(left.y, left.z), max(right.x, right.w)), minY = min(min(left.y, left.z), min(right.x, right.w));
        finalY = clamp(2.0 * finalY, minY, maxY);
        color.r = clamp(color.r + clamp(finalY - centre, -23.0 / 255.0, 23.0 / 255.0), 0.0, 1.0);
    }
    o = vec4(color.rgb * range.xyy + range.zww, 1.0);
})";

}  // namespace framegen
