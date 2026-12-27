#version 450
// SPDX-License-Identifier: Apache-2.0
// Fast UBWC passthrough copy forcing opaque alpha (handles RGBX_8888, RGBA_1010102, etc.).
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D src;
void main() {
  outColor = vec4(textureLod(src, vUv, 0.0).rgb, 1.0);
}
