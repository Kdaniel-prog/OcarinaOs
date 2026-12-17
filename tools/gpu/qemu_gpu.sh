#!/usr/bin/env bash
# QEMU GPU machines for OcarinaOs (docs/drivers/gpu-testing.md). Sourced by the tests for gpu_profile_arguments; run it to boot one profile.
# Usage: tools/gpu/qemu_gpu.sh <profile> [iso]
#   virtio       UEFI, virtio-vga (2D, KMS)              virgl / venus  3D through host OpenGL / Vulkan (needs a GL display)
#   synthetic    virtio-vga + idle virtio-gpu + edu + ivshmem
#   iommu-intel / iommu-amd   synthetic edu behind an emulated VT-d / AMD-Vi
#   vfio         real GPU passed through (Linux host only): GPU_VFIO_DEVICES="0000:0b:00.0 0000:0b:00.1"; std VGA stays the console
#   vfio-display the passed-through GPU is the only display (OVMF runs its GOP; GPU_VFIO_ROMFILE=<vbios.rom> if needed)

OVMF_FIRMWARE=${OVMF_FIRMWARE:-/usr/share/ovmf/OVMF.fd}
VENUS_DEVICE="virtio-vga-gl,blob=true,hostmem=1G,venus=true"
SYNTHETIC_VRAM_SIZE=256M
VFIO_MEMORY=4G
VFIO_MMIO64_MEBIBYTES=65536   # 64 GiB above 4 GiB: room for a 16 GiB Resizable BAR (RX 9070) next to the other BARs

# "expected line|test name" pairs of a virgl boot (smoke step 5 and the GPU suite).
virgl_checks=(
    "[VGPU] virgl 3D enabled|virgl feature negotiated"
    "[DRM] 3D context 1 created|virgl: CTX_CREATE"
    "[drm-test] virgl fenced execbuffer + transfer passed|virgl: SUBMIT_3D + fence + TRANSFER_TO_HOST_3D"
    "[wayland] listening on wayland-0|compositor started (virgl)"
)

# The emulated devices that stand in for a GPU: an idle second virtio GPU behind a PCIe port (FLR), edu (MSI, DMA) and ivshmem (large BAR).
synthetic_devices=(
    -device pcie-root-port,id=gpu_test_port,chassis=1 -device virtio-gpu-pci,bus=gpu_test_port
    -device edu,dma_mask=0xffffffff
    -object memory-backend-ram,id=gpu_test_vram,size=$SYNTHETIC_VRAM_SIZE -device ivshmem-plain,memdev=gpu_test_vram
)

# One root port per GPU, its functions (VGA, HDMI audio) kept together as on the host.
vfio_devices() {
    local device function=0 first=1
    gpu_arguments+=(-device pcie-root-port,id=vfio_port,chassis=2,slot=0)
    for device in $GPU_VFIO_DEVICES; do
        local options="host=$device,bus=vfio_port,addr=00.$function"
        if [ "$first" -eq 1 ]; then
            options+=",multifunction=on"
            [ "$1" = idle ] && options+=",rombar=0"
            [ "$1" = display ] && [ -n "${GPU_VFIO_ROMFILE-}" ] && options+=",romfile=$GPU_VFIO_ROMFILE"
        fi
        gpu_arguments+=(-device "vfio-pci,$options")
        first=0
        function=$((function + 1))
    done
}

# gpu_profile_arguments <profile> <iso>: fills gpu_arguments with the QEMU command line (no -serial, no -display for 2D profiles).
gpu_profile_arguments() {
    local profile="$1" iso="$2"
    gpu_arguments=(-machine q35 -bios "$OVMF_FIRMWARE" -cdrom "$iso" -m 1G)
    case "$profile" in
        virtio) gpu_arguments+=(-vga none -device virtio-vga) ;;
        synthetic) gpu_arguments+=(-vga none -device virtio-vga "${synthetic_devices[@]}") ;;
        iommu-intel) gpu_arguments+=(-device intel-iommu -vga none -device virtio-vga -device edu,dma_mask=0xffffffff) ;;
        iommu-amd) gpu_arguments+=(-device amd-iommu -vga none -device virtio-vga -device edu,dma_mask=0xffffffff) ;;
        virgl) gpu_arguments+=(-vga none -device virtio-vga-gl -display sdl,gl=on) ;;
        venus) gpu_arguments=(-machine q35 -bios "$OVMF_FIRMWARE" -cdrom "$iso" -m 2G -vga none -device "$VENUS_DEVICE" -display sdl,gl=on) ;;
        vfio|vfio-display)
            gpu_arguments=(-machine q35 -accel kvm -cpu host -smp 4 -m "$VFIO_MEMORY" -bios "$OVMF_FIRMWARE" -cdrom "$iso"
                           -fw_cfg "name=opt/ovmf/X-PciMmio64Mb,string=$VFIO_MMIO64_MEBIBYTES")
            if [ "$profile" = vfio ]; then gpu_arguments+=(-vga std); vfio_devices idle
            else gpu_arguments+=(-vga none); vfio_devices display; fi ;;
        *) echo "unknown GPU profile: $profile" >&2; return 1 ;;
    esac
}

# vfio_ready: prints why passthrough cannot run here and returns 1, or returns 0 (Linux host, IOMMU on, every device on vfio-pci).
vfio_ready() {
    if grep -qi microsoft /proc/version 2>/dev/null; then echo "WSL2 has no IOMMU and cannot pass a PCI device through; boot a Linux host"; return 1; fi
    if [ -z "${GPU_VFIO_DEVICES-}" ]; then echo "GPU_VFIO_DEVICES is empty"; return 1; fi
    if [ -z "$(ls /sys/kernel/iommu_groups 2>/dev/null)" ]; then echo "no IOMMU groups: enable SVM/IOMMU (AMD) or VT-d (Intel) in the firmware and boot with iommu=pt"; return 1; fi
    local device driver group
    for device in $GPU_VFIO_DEVICES; do
        driver=$(basename "$(readlink "/sys/bus/pci/devices/$device/driver" 2>/dev/null)")
        if [ "$driver" != vfio-pci ]; then echo "$device is bound to '${driver:-nothing}', not vfio-pci (tools/gpu/vfio_bind.sh $device)"; return 1; fi
        group=$(basename "$(readlink "/sys/bus/pci/devices/$device/iommu_group")")
        if [ ! -w "/dev/vfio/$group" ]; then echo "/dev/vfio/$group is not writable by $(id -un)"; return 1; fi
    done
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    set -eu
    cd "$(dirname "$0")/../.."
    profile=${1:?usage: tools/gpu/qemu_gpu.sh <profile> [iso]}
    iso=${2:-ocarina-gpu-self-test.iso}
    if [ "${profile#vfio}" != "$profile" ] && ! reason=$(vfio_ready); then echo "$reason" >&2; exit 1; fi
    gpu_profile_arguments "$profile" "$iso"
    case "$profile" in vfio|vfio-display) gpu_arguments+=(-display none) ;; esac   # a single-GPU host has no screen of its own
    exec qemu-system-x86_64 "${gpu_arguments[@]}" -serial stdio
fi
