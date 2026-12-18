#!/usr/bin/env bash
# Arguments: extracted packages, binary output directory and staged libraries.
set -eu
mkdir -p "$2"
compile_directory="$1/mesa-build"
mkdir -p "$compile_directory"
for stage in vertex fragment; do   # the shader file extensions are the first four letters: .vert, .frag
    "$1/usr/bin/glslangValidator" -V --quiet --vn "mesa_vulkan_test_$stage" \
        -o "$compile_directory/mesa_vulkan_test_$stage.h" "tools/test/graphics/mesa_vulkan_test.${stage:0:4}"
done
gcc -O2 -Wall -Wextra -I"$1/usr/include" -o "$2/mesa_gles_test" tools/test/graphics/mesa_gles_test.c \
    -L"$3" -l:libEGL.so.1 -l:libGLESv2.so.2
gcc -O2 -Wall -Wextra -I"$1/usr/include" -I"$compile_directory" -o "$2/mesa_vulkan_test" \
    tools/test/graphics/mesa_vulkan_test.c -L"$3" -l:libvulkan.so.1
