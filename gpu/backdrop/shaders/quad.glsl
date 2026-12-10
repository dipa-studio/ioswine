// SPDX-License-Identifier: MIT
layout(push_constant) uniform LayerQuad {
    vec4 dst; vec4 mask; vec4 uv; vec4 rgba; float opacity; float radius;
} q;
float weight() {
    if (q.radius == 0.0) return q.opacity;
    vec2 halfSize = q.mask.zw * 0.5;
    float radius = min(q.radius, min(halfSize.x, halfSize.y));
    vec2 d = abs(gl_FragCoord.xy - (q.mask.xy + halfSize)) - halfSize + radius;
    float sdf = length(max(d, vec2(0))) + min(max(d.x, d.y), 0.0) - radius;
    return q.opacity * clamp(0.5 - sdf, 0.0, 1.0);
}
