// SPDX-License-Identifier: MIT
layout(push_constant) uniform Material {
    vec4 bounds; vec4 tint;
    vec2 origin; vec2 workSize;
    float scale; float radius; float opacity; float saturation;
} p;
float coverage() {
    vec2 halfSize = 0.5 * (p.bounds.zw - p.bounds.xy);
    vec2 q = abs(gl_FragCoord.xy - (p.bounds.xy + halfSize)) - halfSize + p.radius;
    float distance = length(max(q, vec2(0))) + min(max(q.x, q.y), 0.0) - p.radius;
    return p.opacity * clamp(0.5 - distance, 0.0, 1.0);
}
