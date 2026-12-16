#!/usr/bin/env bash
# Hands PCI functions to vfio-pci for QEMU passthrough, or back to their host driver; Linux host, as root (docs/drivers/gpu-testing.md).
# Usage: vfio_bind.sh --list | <bdf>... | --restore <bdf>...
set -eu

list_display_groups() {
    local device
    for device in /sys/bus/pci/devices/*; do
        case "$(cat "$device/class")" in 0x03*|0x0403*) ;; *) continue ;; esac
        local group driver
        group=$(basename "$(readlink "$device/iommu_group" 2>/dev/null)" 2>/dev/null || true)
        driver=$(basename "$(readlink "$device/driver" 2>/dev/null)" 2>/dev/null || true)
        printf '%s  %s:%s  class %s  IOMMU group %s  driver %s\n' "$(basename "$device")" \
            "$(cut -c3- "$device/vendor")" "$(cut -c3- "$device/device")" "$(cat "$device/class")" "${group:-none}" "${driver:-none}"
        [ -n "$group" ] && for member in /sys/kernel/iommu_groups/"$group"/devices/*; do
            [ "$(basename "$member")" = "$(basename "$device")" ] || printf '    shares the group with %s\n' "$(basename "$member")"
        done
    done
}

# rebind <bdf> <driver override, empty for the default driver>
rebind() {
    local device=/sys/bus/pci/devices/$1
    [ -d "$device" ] || { echo "no PCI function $1" >&2; exit 1; }
    printf '%s' "$2" >"$device/driver_override"
    [ -e "$device/driver" ] && printf '%s' "$1" >"$device/driver/unbind"
    printf '%s' "$1" >/sys/bus/pci/drivers_probe
    echo "$1 -> $(basename "$(readlink "$device/driver" 2>/dev/null)" 2>/dev/null || echo none)"
}

case "${1:-}" in
    ""|-h|--help) sed -n '2,3p' "$0"; exit 0 ;;
    --list) list_display_groups; exit 0 ;;
esac
[ "$(id -u)" -eq 0 ] || { echo "run as root" >&2; exit 1; }
if [ "$1" = --restore ]; then
    shift
    for function in "$@"; do rebind "$function" ""; done
else
    modprobe vfio-pci
    for function in "$@"; do rebind "$function" vfio-pci; done
fi
