// SPDX-License-Identifier: MIT
#version 450
layout(push_constant) uniform Clip { vec4 dst; vec4 origin_opacity; } p;
layout(set=0, binding=0) uniform sampler2D coverage;
layout(set=1, binding=0) uniform sampler2D original;
layout(set=2, binding=0) uniform sampler2D painted;
layout(location=0) out vec4 result;
void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy) - ivec2(p.origin_opacity.xy);
    vec2 uv = (gl_FragCoord.xy - p.dst.xy) / p.dst.zw;
    if (p.origin_opacity.w != 0.0) uv = 1.0 - uv;
    float k = textureLod(coverage, uv, 0.0).a * p.origin_opacity.z;
    result = mix(texelFetch(original, pixel, 0), texelFetch(painted, pixel, 0), k);
}
