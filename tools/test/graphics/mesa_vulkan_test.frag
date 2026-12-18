#version 450
// Constant color checked by tools/test/graphics/mesa_vulkan_test.c.
layout(location = 0) out vec4 color;

void main() {
    color = vec4(0.2, 0.6, 1.0, 1.0);
}
