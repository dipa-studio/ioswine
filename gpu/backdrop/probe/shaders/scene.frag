// SPDX-License-Identifier: MIT
#version 450
layout(push_constant) uniform Frame { ivec2 size; int frame; int mode; ivec4 bar; } p;
layout(location=0) out vec4 outColor;
void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    if (p.mode == 1) {
        // Fine, fixed marks and a colored thumbnail: any foreground blur changes them.
        ivec2 extent = p.bar.zw - p.bar.xy;
        ivec2 q = pixel - p.bar.xy - ivec2(extent.x / 3, extent.y / 2 - 6);
        bool glyph = q.x >= 0 && q.x < 26 && q.y >= 0 && q.y < 14 &&
            (q.x == 0 || q.x == 8 || (q.x < 8 && q.y == 6) ||
             (q.x == 14 && q.y >= 3) || (q.x == 22 && q.y != 2));
        ivec2 icon = q - ivec2(32, 0);
        bool thumbnail = all(greaterThanEqual(icon, ivec2(0))) && all(lessThan(icon, ivec2(16,14)));
        if (glyph) outColor = vec4(0.043,0.09,0.18,1.0);
        else if (thumbnail) outColor = (icon.x < 8) != (icon.y < 7) ? vec4(0.96,0.17,0.25,1) : vec4(0.08,0.50,0.30,0.65);
        else discard;
        return;
    }
    // Independent input: colored sections + fine checks moving vertically under a fixed bar.
    int scroll = p.frame * 7 + p.frame / 3;
    int y = pixel.y + scroll;
    int band = ((y / 23) + pixel.x / 51) % 4;
    vec3 rgb = band == 0 ? vec3(.91,.18,.07) : band == 1 ? vec3(.06,.75,.79) :
               band == 2 ? vec3(.23,.14,.90) : vec3(.96,.73,.16);
    float alpha = ((y / 29 + pixel.x / 37) % 3 == 0) ? .48 : .94;
    if (((pixel.x / 2 + y / 2) & 1) == 0) rgb *= .36;
    outColor = vec4(rgb * alpha, alpha);
}
