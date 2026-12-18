#!/usr/bin/env bash
# Builds the step-13 Mesa disk <directory>/mesa.img: unmodified Ubuntu Mesa (virgl GL, Venus Vulkan), the GLES and Vulkan tests, autostart. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
extract_root="$directory/mesa-packages"
disk_root="$directory/mesa-root"
mkdir -p "$extract_root" "$disk_root/bin" "$disk_root/lib" "$disk_root/share"

source distribution/graphics/mesa.sh
extract_packages "$extract_root" "${mesa_packages[@]}" libegl-dev libgles-dev libgl-dev libvulkan-dev glslang-tools dash
mesa_libraries "$extract_root" "$disk_root/lib"
mesa_manifests "$extract_root" "$disk_root/share" /mnt/sda/lib
bash tools/test/graphics/build_mesa_tests.sh "$extract_root" "$disk_root/bin" "$disk_root/lib"

cp "$(find "$extract_root" -name dash -type f | head -1)" "$disk_root/bin/sh"   # not busybox-static: make_linux_disks.sh fetches it at the same time
cat >"$disk_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export LD_LIBRARY_PATH=/mnt/sda/lib
export __EGL_VENDOR_LIBRARY_FILENAMES=/mnt/sda/share/glvnd/egl_vendor.d/50_mesa.json
if [ -c /dev/dri/renderD128 ]; then
    export VK_DRIVER_FILES=/mnt/sda/share/vulkan/icd.d/virtio_icd.json
else
    export VK_DRIVER_FILES=/mnt/sda/share/vulkan/icd.d/lvp_icd.json
    export LIBGL_ALWAYS_SOFTWARE=true GALLIUM_DRIVER=llvmpipe LP_NUM_THREADS=2
fi
export MESA_SHADER_CACHE_DISABLE=true
/mnt/sda/bin/mesa_gles_test
/mnt/sda/bin/mesa_vulkan_test
EOF
chmod +x "$disk_root/ocarina-autostart"
disk_megabytes=$(( $(du -sm "$disk_root" | cut -f1) * 5 / 4 + 32 ))
/usr/sbin/mkfs.ext4 -q -F -b 4096 -d "$disk_root" "$directory/mesa.img" "${disk_megabytes}M" >/dev/null
rm -rf "$extract_root" "$disk_root"
