#!/usr/bin/env bash
# GPU test suite (docs/drivers/gpu-testing.md): boots ocarina-gpu-self-test.iso on each QEMU GPU profile and sorts every result into
# PASS, FAIL, SKIP or PHYSICAL HARDWARE REQUIRED. QEMU results never stand in for a real AMD, NVIDIA or Intel GPU.
# Usage: tools/test/graphics/gpu_test.sh [--quick] [--vfio "<bdf> [<bdf>...]"]   (--quick: no virgl boot, smoke step 5 covers it)
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
source tools/gpu/qemu_gpu.sh

GPU_TEST_ISO=ocarina-gpu-self-test.iso
GPU_BOOT_TIMEOUT_SECONDS=360   # an upper bound for a loaded host; a healthy boot stops after its last expected line
VFIO_BOOT_TIMEOUT_SECONDS=180
GPU_CHECKS=(identify device-id config-space bars mmio interrupts vram command-submission reset error-handling)
PHYSICAL_PROFILES=(amd nvidia intel)
# A regression must not turn these into SKIP: "<profile> <check>" needs at least one PASS line.
SYNTHETIC_REQUIRED=("virtio identify" "virtio device-id" "virtio config-space" "virtio bars" "virtio mmio" "virtio interrupts"
                    "virtio vram" "virtio command-submission" "virtio reset" "virtio error-handling"
                    "synthetic identify" "synthetic mmio" "synthetic interrupts" "synthetic command-submission"
                    "synthetic dma" "synthetic error-handling" "synthetic vram")
IOMMU_REQUIRED=("synthetic interrupts" "synthetic dma")

quick=0
GPU_VFIO_DEVICES=${GPU_VFIO_DEVICES-}
while [ $# -gt 0 ]; do
    case "$1" in
        --quick) quick=1 ;;
        --vfio) GPU_VFIO_DEVICES="$2"; shift ;;
        *) echo "usage: $0 [--quick] [--vfio \"<bdf>...\"]" >&2; exit 2 ;;
    esac
    shift
done
[ -n "${OCARINA_TEST_SLOT_HELD-}" ] || acquire_test_slot
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT

# start_boot <name> <profile> <timeout> <expected lines...>: boots the profile in the background.
start_boot() {
    local name="$1" profile="$2" timeout_seconds="$3"
    shift 3
    printf '%s\n' "$@" >"$work/$name.expected"
    gpu_profile_arguments "$profile" "$GPU_TEST_ISO"
    boot_until "$work/$name.log" "$timeout_seconds" "$work/$name.expected" -- "${gpu_arguments[@]}" &
}

# report_gpu_lines <log> [statuses]: one result per GPU-TEST line the kernel printed (default: every status).
report_gpu_lines() {
    local status profile location check detail
    while read -r _ status profile location check detail; do
        report "$status" "$profile ${check%:} ($location): $detail"
    done < <(grep -aoE "GPU-TEST (${2:-PASS|FAIL|SKIP}) .*" "$1" | tr -d '\r')
}

# report_required <log> <"profile check"...>: FAIL for each pair without a PASS line.
report_required() {
    local log="$1" pair
    shift
    for pair in "$@"; do
        grep -aqE "GPU-TEST PASS ${pair% *} [0-9a-f:.]+ ${pair#* }:" "$log" || report FAIL "$pair: no PASS result (device missing or check regressed)"
    done
}

# report_stability <log> <name>: the boot reached userspace, finished the GPU tests and never crashed.
report_stability() {
    expect_line "$1" "[OcarinaOs] All subsystems ready." "$2: kernel initialization"
    expect_line "$1" "GPU-TEST DONE" "$2: GPU self-test finished"
    expect_line "$1" "[wayland] listening on wayland-0" "$2: userspace compositor started"
    expect_no_crash "$1" "$2: no CPU exception or panic"
}

report_physical_profiles() {
    local profile check
    for profile in "${PHYSICAL_PROFILES[@]}"; do
        if [ -f "$work/vfio.log" ] && grep -aqE "GPU-TEST [A-Z]+ $profile " "$work/vfio.log"; then continue; fi
        for check in "${GPU_CHECKS[@]}"; do
            report HARDWARE "$profile $check: needs a real $profile GPU (VFIO passthrough or a bare-metal boot)"
        done
    done
}

if [ ! -f "$GPU_TEST_ISO" ]; then report FAIL "$GPU_TEST_ISO missing (make iso-gpu-self-test)"; exit 1; fi
start_boot synthetic synthetic "$GPU_BOOT_TIMEOUT_SECONDS" "GPU-TEST DONE" "[wayland] listening on wayland-0"
start_boot iommu-intel iommu-intel "$GPU_BOOT_TIMEOUT_SECONDS" "GPU-TEST DONE" "[wayland] listening on wayland-0"
start_boot iommu-amd iommu-amd "$GPU_BOOT_TIMEOUT_SECONDS" "GPU-TEST DONE" "[wayland] listening on wayland-0"
virgl_available=0
if [ "$quick" -eq 0 ] && qemu-system-x86_64 -device help 2>/dev/null | grep -q '"virtio-vga-gl"'; then
    virgl_available=1
    write_expected_lines "$work/virgl.expected" "${virgl_checks[@]}"
    gpu_profile_arguments virgl "$GPU_TEST_ISO"
    EXCLUSIVE=1 SDL_VIDEODRIVER=offscreen boot_until "$work/virgl.log" "$GPU_BOOT_TIMEOUT_SECONDS" "$work/virgl.expected" -- "${gpu_arguments[@]}" &
fi
vfio_reason="no --vfio devices given"
if [ -n "$GPU_VFIO_DEVICES" ] && vfio_reason=$(vfio_ready); then
    start_boot vfio vfio "$VFIO_BOOT_TIMEOUT_SECONDS" "GPU-TEST DONE"
fi
wait

echo "== GPU profile: virtio + synthetic (virtio-vga, idle virtio-gpu, edu, ivshmem)"
report_stability "$work/synthetic.log" synthetic
report_gpu_lines "$work/synthetic.log"
report_required "$work/synthetic.log" "${SYNTHETIC_REQUIRED[@]}"
for vendor in intel amd; do
    table=DMAR; [ "$vendor" = amd ] && table=IVRS
    echo "== GPU profile: iommu-$vendor (edu DMA and MSI with an emulated IOMMU present)"
    report_stability "$work/iommu-$vendor.log" "iommu-$vendor"
    expect_line "$work/iommu-$vendor.log" "[ACPI] $table" "iommu-$vendor: firmware lists the IOMMU ($table table)"
    report_gpu_lines "$work/iommu-$vendor.log" FAIL
    report_required "$work/iommu-$vendor.log" "${IOMMU_REQUIRED[@]}"
    report SKIP "iommu-$vendor: DMA isolation through the IOMMU (no IOMMU driver yet, backlog GAP-1)"
done
echo "== GPU profile: virgl (3D command submission through host OpenGL)"
if [ "$virgl_available" -eq 1 ] && grep -qF "[OcarinaOs] All subsystems ready." "$work/virgl.log"; then
    report_checks "$work/virgl.log" "${virgl_checks[@]}"
    expect_no_crash "$work/virgl.log" "virgl: no CPU exception or panic"
else
    report SKIP "virgl: $([ "$quick" -eq 1 ] && echo "--quick (smoke step 5 covers it)" || echo "QEMU cannot host OpenGL here")"
fi
echo "== GPU profile: vfio (real GPU passed through)"
if [ -f "$work/vfio.log" ]; then
    expect_line "$work/vfio.log" "GPU-TEST DONE" "vfio: GPU self-test finished"
    expect_no_crash "$work/vfio.log" "vfio: no CPU exception or panic"
    report_gpu_lines "$work/vfio.log"
else
    report SKIP "vfio: $vfio_reason"
fi
echo "== Physical GPU profiles (amd, nvidia, intel)"
report_physical_profiles
report_stuck_processes "$work"
echo "GPU suite: $passes PASS, $failures FAIL, $skips SKIP, $hardware_required PHYSICAL HARDWARE REQUIRED"
exit $((failures > 0))
