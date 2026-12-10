// SPDX-License-Identifier: MIT
#version 450
#extension GL_GOOGLE_include_directive : require
#include "mask.glsl"
layout(location=0) out vec4 outColor;
void main() { outColor = vec4(0.0, 0.0, 0.0, coverage()); }
