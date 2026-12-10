// SPDX-License-Identifier: MIT
#version 450
#extension GL_GOOGLE_include_directive : require
#include "quad.glsl"
layout(location=0) out vec4 color;
void main() { color = vec4(q.rgba.rgb * q.rgba.a, q.rgba.a) * weight(); }
