// SPDX-License-Identifier: MIT
#version 450
layout(push_constant) uniform Vibrant {
    // 4x5 row-major CAColorMatrix m11..m45 split into 4 linear rows + bias column.
    vec4 row0;
    vec4 row1;
    vec4 row2;
    vec4 row3;
    vec4 bias;
    vec4 uv_xform; // (uv_base.x, uv_base.y, uv_step.x, uv_step.y) relative to area origin
    vec4 mask;     // (mask.x, mask.y, mask.w, mask.h)
    vec4 params;   // (origin.x, origin.y, opacity, radius); opacity < 0: source-over
} v;
layout(set = 0, binding = 0) uniform sampler2D icon;
layout(set = 1, binding = 0) uniform sampler2D base_copy;
layout(location = 0) flat in int snapshotY;
layout(location = 0) out vec4 outColor;

float weight() {
    float opacity = abs(v.params.z);
    if (v.params.w == 0.0) return opacity;
    vec2 halfSize = v.mask.zw * 0.5;
    float radius = min(v.params.w, min(halfSize.x, halfSize.y));
    vec2 d = abs(gl_FragCoord.xy - (v.mask.xy + halfSize)) - halfSize + radius;
    float sdf = length(max(d, vec2(0.0))) + min(max(d.x, d.y), 0.0) - radius;
    return opacity * clamp(0.5 - sdf, 0.0, 1.0);
}

void main() {
    vec2 origin = v.params.xy;
    ivec2 local = ivec2(gl_FragCoord.xy) - ivec2(origin);
    vec4 base = texelFetch(base_copy, local + ivec2(0, snapshotY), 0);
    vec2 uv = v.uv_xform.xy + (gl_FragCoord.xy - origin) * v.uv_xform.zw;
    float k = clamp(textureLod(icon, uv, 0.0).a * weight(), 0.0, 1.0);
    if (k == 0.0) {
        outColor = base;
        return;
    }
    vec3 straight_rgb = base.a > 0.0 ? min(base.rgb / base.a, vec3(1.0)) : vec3(0.0);
    vec4 straight = vec4(straight_rgb, base.a);
    vec4 t = vec4(
        dot(v.row0, straight),
        dot(v.row1, straight),
        dot(v.row2, straight),
        dot(v.row3, straight)
    ) + v.bias;
    float out_a = clamp(t.a, 0.0, 1.0);
    vec4 transformed = vec4(clamp(t.rgb, 0.0, 1.0) * out_a, out_a);
    // Mode 1 replaces the backdrop by M(backdrop) inside the coverage; mode 2
    // composites the filtered layer, whose alpha comes from M, over it.
    outColor = v.params.z < 0.0 ? transformed * k + base * (1.0 - k * out_a) : mix(base, transformed, k);
}
