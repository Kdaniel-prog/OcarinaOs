#!/usr/bin/env bash
# Add the runtime to the normal entry only. Safe mode and recovery keep the minimal image.
set -eu
source distribution/graphics/mesa.sh
stage=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root="$stage/graphics"
libraries="$root/lib/x86_64-linux-gnu"
extra=()
if [ "${2-}" = --test ]; then extra=(libegl-dev libgles-dev libgl-dev libvulkan-dev glslang-tools); fi
extract_packages "$work" "${mesa_packages[@]}" "${extra[@]}"
mesa_libraries "$work" "$libraries"
mesa_manifests "$work" "$root/usr/share" /lib/x86_64-linux-gnu

if [ "${2-}" = --test ]; then
    bash tools/test/graphics/build_mesa_tests.sh "$work" "$root/boot" "$libraries"
    gcc -O2 -Wall -Wextra -o "$root/boot/graphics_runtime" tools/test/graphics/graphics_runtime.c -ldl
    mkdir -p "$root/etc/ocarina/services"
    for test in graphics_runtime mesa_gles_test mesa_vulkan_test; do
        printf 'command=/boot/%s\n' "$test" >"$root/etc/ocarina/services/$test"
    done
fi

config="$stage/boot/limine/limine.conf"
while IFS= read -r path; do
    printf '    module_path: boot():/graphics/%s\n    module_cmdline: /%s\n' "$path" "$path"
done < <(find "$root" -type f -printf '%P\n' | LC_ALL=C sort) >"$work/modules"
sed -i "/^\/OcarinaOs$/,/^$/ { /module_cmdline: \\/boot\\/limine-bootx64.efi/r $work/modules
}" "$config"
grep -q 'module_cmdline: /lib/x86_64-linux-gnu/libvulkan_lvp.so' "$config"
grep -q 'module_cmdline: /lib/x86_64-linux-gnu/libvulkan_virtio.so' "$config"
