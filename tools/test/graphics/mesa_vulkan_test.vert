#version 450
// Triangle for tools/test/graphics/mesa_vulkan_test.c; positions come from the vertex index, so no vertex buffer is needed.
const vec2 positions[3] = vec2[](vec2(-0.8, 0.8), vec2(0.8, 0.8), vec2(0.0, -0.8));

void main() {
    gl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);
}
