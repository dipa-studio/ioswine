/* The only difference between the two libraries is the literal in the
 * fragment function body. Both use exactly the same constant-buffer ABI. */
#define TRIANGLE_SOURCE(scale) \
    "#include <metal_stdlib>\nusing namespace metal;\n" \
    "vertex float4 position(uint id [[vertex_id]], constant float4 *positions [[buffer(0)]])" \
    " { return positions[id]; }\n" \
    "fragment float4 color(constant float4 &tint [[buffer(0)]])" \
    " { return tint * " scale "; }\n"
