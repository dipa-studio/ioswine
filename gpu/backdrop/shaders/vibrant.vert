// SPDX-License-Identifier: MIT
#version 450
layout(location = 0) flat out int snapshotY;
void main() {
    vec2 corner = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(2.0 * corner - 1.0, 0.0, 1.0);
    snapshotY = gl_InstanceIndex;
}
