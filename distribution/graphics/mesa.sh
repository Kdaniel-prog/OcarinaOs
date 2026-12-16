#!/usr/bin/env bash
# Sourced from the repository root by the graphics image and test disk builders.
source tools/test/package_cache.sh

# Mesa EGL, GLES and Vulkan drivers. The base ISO supplies glibc and zlib.
mesa_drivers=(virtio lvp radeon nouveau intel intel_hasvk)
mesa_packages=(
    libegl1 libgles2 libglvnd0 libegl-mesa0 mesa-libgallium libgbm1 libvulkan1 mesa-vulkan-drivers
    libdrm2 libdrm-amdgpu1 libdrm-intel1 libpciaccess0 libexpat1 libzstd1 libllvm20 libsensors5 libelf1t64
    libstdc++6 libgcc-s1 libffi8 libedit2 libxml2 libicu74 liblzma5 libtinfo6 libbsd0 libmd0 libwayland-client0
    libxcb1 libxau6 libxdmcp6 libxcb-randr0 libxcb-sync1 libxcb-present0 libxcb-xfixes0 libxcb-dri3-0 libxcb-shm0
    libxshmfence1 libx11-xcb1
)

# Copy each shared object once under its runtime name. Limine boot modules cannot carry symlinks.
mesa_libraries() {
    local root=$1 destination=$2 library name driver
    mkdir -p "$destination"
    for library in "$root"/{usr/,}lib/x86_64-linux-gnu/*.so*; do
        [ -f "$library" ] && [ ! -L "$library" ] || continue
        name=$(LC_ALL=C readelf -d "$library" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p')
        case "$name" in
            libvulkan_virtio.so|libvulkan_lvp.so|libvulkan_radeon.so|libvulkan_nouveau.so|libvulkan_intel*.so) ;;
            libvulkan_*.so|libVkLayer*|"") continue ;;
        esac
        cp "$library" "$destination/$name"
    done
    for driver in "${mesa_drivers[@]}"; do
        test -s "$destination/libvulkan_$driver.so" || { echo "Missing Vulkan driver $driver" >&2; return 1; }
    done
}

mesa_manifests() {
    local root=$1 share=$2 library_path=$3 driver
    mkdir -p "$share/glvnd/egl_vendor.d" "$share/vulkan/icd.d"
    cp "$root/usr/share/glvnd/egl_vendor.d/50_mesa.json" "$share/glvnd/egl_vendor.d/"
    for driver in "${mesa_drivers[@]}"; do
        sed "s|\"library_path\": *\"[^\"]*\"|\"library_path\": \"$library_path/libvulkan_$driver.so\"|" \
            "$root/usr/share/vulkan/icd.d/${driver}_icd.json" >"$share/vulkan/icd.d/${driver}_icd.json"
    done
}
