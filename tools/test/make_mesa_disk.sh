#!/usr/bin/env bash
# Builds the step-13 Mesa disk <directory>/mesa.img: unmodified Ubuntu Mesa (virgl GL, Venus Vulkan), the GLES and Vulkan tests, autostart. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../.."
directory=$1
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
extract_root="$directory/mesa-packages"
disk_root="$directory/mesa-root"
mkdir -p "$package_cache" "$extract_root" "$disk_root/bin" "$disk_root/lib" "$disk_root/share"

# Runtime closure of libEGL/libGLESv2 (glvnd) + libEGL_mesa + libgallium and of libvulkan + the Venus ICD; glibc and zlib come from the ISO.
runtime_packages=(
    libegl1 libgles2 libglvnd0 libegl-mesa0 mesa-libgallium libgbm1 libvulkan1 mesa-vulkan-drivers
    libdrm2 libdrm-amdgpu1 libdrm-intel1 libpciaccess0 libexpat1 libzstd1 libllvm20 libsensors5 libelf1t64
    libstdc++6 libgcc-s1 libffi8 libedit2 libxml2 libicu74 liblzma5 libtinfo6 libbsd0 libmd0 libwayland-client0
    libxcb1 libxau6 libxdmcp6 libxcb-randr0 libxcb-sync1 libxcb-present0 libxcb-xfixes0 libxcb-dri3-0 libxcb-shm0
    libxshmfence1 libx11-xcb1
)
build_packages=(libegl-dev libgles-dev libgl-dev libvulkan-dev glslang-tools dash)

for package in "${runtime_packages[@]}" "${build_packages[@]}"; do
    if ! ls "$package_cache/${package}_"*.deb >/dev/null 2>&1; then
        (cd "$package_cache" && apt-get download "$package" >/dev/null)
    fi
    for archive in "$package_cache/${package}_"*.deb; do dpkg-deb -x "$archive" "$extract_root"; done
done

for library_directory in "$extract_root/lib/x86_64-linux-gnu" "$extract_root/usr/lib/x86_64-linux-gnu"; do
    [ -d "$library_directory" ] && find "$library_directory" -maxdepth 1 -name '*.so*' -exec cp -a {} "$disk_root/lib/" \;
done
# The Vulkan ICDs other than Venus are not needed and would only make the disk larger.
find "$disk_root/lib" -name 'libvulkan_*.so' ! -name 'libvulkan_virtio.so' -delete
mkdir -p "$disk_root/share/glvnd" "$disk_root/share/vulkan"
cp "$extract_root/usr/share/glvnd/egl_vendor.d/50_mesa.json" "$disk_root/share/glvnd/"
sed 's|"library_path": *"[^"]*"|"library_path": "/mnt/sda/lib/libvulkan_virtio.so"|' \
    "$extract_root/usr/share/vulkan/icd.d/virtio_icd.json" >"$disk_root/share/vulkan/virtio_icd.json"

compile_directory="$directory/mesa-build"
mkdir -p "$compile_directory"
for stage in vertex fragment; do   # the shader file extensions are the first four letters: .vert, .frag
    "$extract_root/usr/bin/glslangValidator" -V --quiet --vn "mesa_vulkan_test_$stage" \
        -o "$compile_directory/mesa_vulkan_test_$stage.h" "tools/test/mesa_vulkan_test.${stage:0:4}"
done
gcc -O2 -Wall -Wextra -I"$extract_root/usr/include" -o "$disk_root/bin/mesa_gles_test" tools/test/mesa_gles_test.c \
    -L"$disk_root/lib" -l:libEGL.so.1 -l:libGLESv2.so.2
gcc -O2 -Wall -Wextra -I"$extract_root/usr/include" -I"$compile_directory" -o "$disk_root/bin/mesa_vulkan_test" \
    tools/test/mesa_vulkan_test.c -L"$disk_root/lib" -l:libvulkan.so.1

cp "$(find "$extract_root" -name dash -type f | head -1)" "$disk_root/bin/sh"   # not busybox-static: make_linux_disks.sh fetches it at the same time
cat >"$disk_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export LD_LIBRARY_PATH=/mnt/sda/lib
export __EGL_VENDOR_LIBRARY_FILENAMES=/mnt/sda/share/glvnd/50_mesa.json
export VK_DRIVER_FILES=/mnt/sda/share/vulkan/virtio_icd.json
export MESA_SHADER_CACHE_DISABLE=true
/mnt/sda/bin/mesa_gles_test
/mnt/sda/bin/mesa_vulkan_test
EOF
chmod +x "$disk_root/ocarina-autostart"
disk_megabytes=$(( $(du -sm "$disk_root" | cut -f1) * 5 / 4 + 32 ))
/usr/sbin/mkfs.ext4 -q -F -b 4096 -d "$disk_root" "$directory/mesa.img" "${disk_megabytes}M" >/dev/null
rm -rf "$extract_root" "$disk_root" "$compile_directory"
