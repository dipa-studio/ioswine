// SPDX-License-Identifier: MIT
#version 450
#extension GL_GOOGLE_include_directive : require
#include "mask.glsl"
layout(set=0, binding=0) uniform sampler2D blurred;
layout(location=0) out vec4 outColor;
void main() {
    vec2 coord = clamp((gl_FragCoord.xy - p.origin) / p.scale, vec2(0.5), p.workSize - 0.5);
    vec4 backdrop = texture(blurred, coord / textureSize(blurred, 0));
    // This matrix is linear, so it commutes with premultiplication. Clamp to
    // the blurred alpha (not 1); desaturation must not change alpha or leak RGB.
    if (p.saturation != 1.0) {
        const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
        vec3 off = (1.0 - p.saturation) * luma;
        // 23G90 CAColorMatrixMakeSaturation has 0.7873 (not 0.7874) in red's diagonal.
        vec3 diag = luma + p.saturation * vec3(0.7873, 0.2848, 0.9278);
        vec3 rgb = vec3(dot(backdrop.rgb, vec3(diag.r, off.g, off.b)),
                        dot(backdrop.rgb, vec3(off.r, diag.g, off.b)),
                        dot(backdrop.rgb, vec3(off.r, off.g, diag.b)));
        backdrop.rgb = clamp(rgb, vec3(0), vec3(backdrop.a));
    }
    outColor = (p.tint + (1.0 - p.tint.a) * backdrop) * coverage();
}
