// SPDX-License-Identifier: MIT
#version 450
#extension GL_GOOGLE_include_directive : require
#include "quad.glsl"
layout(set=0,binding=0) uniform sampler2D image;
layout(location=0) out vec4 color;
void main() {
    vec2 st;
    float w;
    if (q.radius < 0.0) {
        // Affine image (op20 kind 9): the texture's uv rect spans the
        // parallelogram mask.xy + s*rgba.xy + t*rgba.zw, s,t in [0,1].
        // Edges get 1-px coverage from the pixel distance to each side.
        vec2 e1 = q.rgba.xy, e2 = q.rgba.zw;
        float det = e1.x * e2.y - e1.y * e2.x;
        vec2 d = gl_FragCoord.xy - q.mask.xy;
        st = vec2(d.x * e2.y - d.y * e2.x, e1.x * d.y - e1.y * d.x) / det;
        vec2 span = abs(det) / vec2(length(e2), length(e1));
        vec2 cover = clamp(min(st, 1.0 - st) * span + 0.5, 0.0, 1.0);
        w = q.opacity * cover.x * cover.y;
    } else {
        st = (gl_FragCoord.xy - q.dst.xy) / q.dst.zw;
        w = weight();
    }
    vec2 uv = q.uv.xy + st * q.uv.zw;
    // Clamp-to-edge at the source rectangle, not the texture: a 9-slice piece or
    // contentsRect never filters in texels outside it (a 1-texel stretched
    // center stays that texel's color instead of blending in the caps).
    vec2 half_texel = 0.5 / vec2(textureSize(image, 0));
    // The signed extents above set sampling direction; their magnitudes
    // set the clamp interval. A sub-texel interval samples its midpoint.
    vec2 midpoint = q.uv.xy + 0.5 * q.uv.zw;
    vec2 radius = max(0.5 * abs(q.uv.zw) - half_texel, vec2(0.0));
    uv = clamp(uv, midpoint - radius, midpoint + radius);
    color = textureLod(image, uv, 0) * w;
}
