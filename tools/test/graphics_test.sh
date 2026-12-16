#!/usr/bin/env bash
# Boot the graphics edition without a virtual 3D GPU or auxiliary disk.
set -u
source tools/test/boot_helpers.sh
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
checks=(
    "[DRM] firmware scanout on card0 (display only)"
    "[drm-test] firmware KMS passed"
    "[graphics] Linux framebuffer geometry and pitch passed"
    "graphics_runtime exited with status 0"
    "GL_RENDERER: llvmpipe"
    "[vulkan-test] device: llvmpipe"
    "[gles-test] triangle rendered and read back correctly"
    "[vulkan-test] triangle rendered and read back correctly"
    "mesa_gles_test exited with status 0"
    "mesa_vulkan_test exited with status 0"
)
printf '%s\n' "graphics_runtime exited" "mesa_gles_test exited" "mesa_vulkan_test exited" "[drm-test] firmware KMS passed" >"$work/expected"
boot_until "$work/boot" 180 "$work/expected" -- -machine q35 -m 2G -nic none -vga std \
    -cpu qemu64,+smep,+smap,+umip,+rdrand,+rdseed,+ssse3,+sse4.1,+sse4.2,+popcnt -cdrom "$1"
for check in "${checks[@]}"; do expect_line "$work/boot" "$check" "$check"; done
expect_no_crash "$work/boot" "firmware graphics boot"
report_stuck_processes "$work"
if ((failures)); then tail -n 40 "$work/boot" "$work/boot.qemu"; exit 1; fi
