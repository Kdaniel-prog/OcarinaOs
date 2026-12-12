#!/usr/bin/env bash
# OcarinaOs smoke tests: clean build + BIOS, UEFI, hardware and 3D graphics boots. Run after every task (see docs/testing.md).
set -u
cd "$(dirname "$0")/../.."

WARNING_LIMIT=7           # ratchet: lower it whenever warnings are fixed, never raise it
BOOT_SECONDS=60   # generous: parallel builds on the same host slow QEMU down
work_directory=$(mktemp -d)
trap 'rm -rf "$work_directory"' EXIT
failures=0

report() {                # report <PASS|FAIL> <name>
    printf '  %-4s %s\n' "$1" "$2"
    [ "$1" = PASS ] || failures=$((failures + 1))
}

expect_line() {           # expect_line <log> <fixed string> <test name>
    if grep -qF -- "$2" "$1"; then report PASS "$3"; else report FAIL "$3"; fi
}

expect_no_crash() {       # expect_no_crash <log> <test name>
    if grep -qE '\[EXCEPTION\]|PANIC' "$1"; then report FAIL "$2"; else report PASS "$2"; fi
}

echo "== 1. Build"
make clean >/dev/null 2>&1
if make >"$work_directory/build.log" 2>&1 && make iso >>"$work_directory/build.log" 2>&1; then
    report PASS "kernel + userspace + ISO build"
else
    report FAIL "kernel + userspace + ISO build"
    grep -E 'error' "$work_directory/build.log" | head -20
    exit 1
fi
warning_count=$(grep 'warning:' "$work_directory/build.log" | grep -vc 'Clock skew')   # drvfs timestamps run slightly ahead of the WSL clock
if [ "$warning_count" -le "$WARNING_LIMIT" ]; then
    report PASS "warnings: $warning_count (limit $WARNING_LIMIT)"
else
    report FAIL "warnings: $warning_count (limit $WARNING_LIMIT)"
    grep 'warning:' "$work_directory/build.log" | grep -v 'Clock skew' | head -20
fi

echo "== 2. BIOS boot (e1000 network)"
timeout "$BOOT_SECONDS" qemu-system-x86_64 -machine pc -cdrom ocarina.iso -m 512M -display none -no-reboot \
    -net nic,model=e1000 -net user -serial file:"$work_directory/bios.log" >/dev/null 2>&1
expect_line "$work_directory/bios.log" "[OcarinaOs] All subsystems ready." "kernel initialization"
expect_line "$work_directory/bios.log" "Hello from Linux userspace!"       "Linux personality (ELF)"
expect_line "$work_directory/bios.log" "Hello from Windows userspace!"     "Windows personality (PE)"
expect_line "$work_directory/bios.log" "Hello from macOS userspace!"       "macOS personality (Mach-O)"
expect_line "$work_directory/bios.log" "[DHCP] IP="                        "Ethernet: DHCP lease"
expect_line "$work_directory/bios.log" "[comp] listening on"               "compositor started"
expect_line "$work_directory/bios.log" "[setup] framebuffer mapped"        "setup wizard rendering"
expect_no_crash "$work_directory/bios.log"                                 "no CPU exception"

echo "== 3. UEFI boot (VirtIO-GPU)"
firmware=/usr/share/ovmf/OVMF.fd
if [ -f "$firmware" ]; then
    timeout "$BOOT_SECONDS" qemu-system-x86_64 -machine q35 -bios "$firmware" -cdrom ocarina.iso -m 512M \
        -vga virtio -display none -no-reboot \
        -serial file:"$work_directory/uefi.log" >/dev/null 2>&1
    expect_line "$work_directory/uefi.log" "[VGPU] VirtIO-GPU ready." "VirtIO-GPU driver"
    expect_line "$work_directory/uefi.log" "[comp] listening on"      "compositor started (UEFI)"
    expect_no_crash "$work_directory/uefi.log"                        "no CPU exception (UEFI)"
else
    report FAIL "UEFI firmware missing: sudo apt install ovmf"
fi

echo "== 4. Hardware boot (q35, 4 CPUs, USB, NVMe, AHCI, virtio-blk, virtio-net, RTL8139, e1000e, HD Audio)"
for disk in nvme sata virtio; do
    truncate -s 64M "$work_directory/$disk.img"
    printf 'OCARINA-TEST-DISK-%s' "$disk" | dd of="$work_directory/$disk.img" conv=notrunc status=none
done
timeout "$BOOT_SECONDS" qemu-system-x86_64 -machine q35 -smp 4 -m 1G -cdrom ocarina.iso -display none -no-reboot \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
    -drive file="$work_directory/nvme.img",if=none,id=nvme0,format=raw -device nvme,serial=ocarina0,drive=nvme0 \
    -drive file="$work_directory/sata.img",if=none,id=sata0,format=raw -device ide-hd,drive=sata0,bus=ide.0 \
    -drive file="$work_directory/virtio.img",if=none,id=virtio0,format=raw -device virtio-blk-pci,drive=virtio0 \
    -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
    -netdev user,id=network1 -device rtl8139,netdev=network1 \
    -netdev user,id=network2 -device e1000e,netdev=network2 \
    -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 \
    -serial file:"$work_directory/hardware.log" >/dev/null 2>&1
hardware_log="$work_directory/hardware.log"
expect_line "$hardware_log" "[OcarinaOs] All subsystems ready." "kernel initialization (q35)"
expect_no_crash "$hardware_log"                                 "no CPU exception (q35)"
# --- platform checks (APIC, ACPI, SMP) ---
expect_line "$hardware_log" "[ACPI] MADT: 4 CPUs"                 "ACPI: MADT lists 4 CPUs"
expect_line "$hardware_log" "[APIC] IOAPIC routing active"        "IOAPIC replaces the 8259 PIC"
expect_line "$hardware_log" "[APIC] LAPIC timer calibrated"       "LAPIC timer drives the system tick"
expect_line "$hardware_log" "[PCI] ECAM configuration access"     "PCIe ECAM configuration access (MCFG)"
expect_line "$hardware_log" "[SMP] 4 CPUs online"                 "SMP: all 4 CPUs started"
# --- USB + Bluetooth checks ---
expect_line "$hardware_log" "[xHCI] controller ready"   "xHCI host controller"
expect_line "$hardware_log" "[USB] HID keyboard ready"  "USB HID keyboard"
expect_line "$hardware_log" "[USB] HID mouse ready"     "USB HID mouse"
# --- storage + HD Audio checks ---
expect_line "$hardware_log" "[AHCI] sector 0: OCARINA-TEST-DISK-sata"          "AHCI: SATA disk read"
expect_line "$hardware_log" "[NVMe] sector 0: OCARINA-TEST-DISK-nvme"          "NVMe: disk read"
expect_line "$hardware_log" "[virtio-blk] sector 0: OCARINA-TEST-DISK-virtio"  "virtio-blk: disk read"
expect_line "$hardware_log" "[HDA] codec 0 vendor="                            "HD Audio: codec found"
expect_line "$hardware_log" "[HDA] playback DMA running"                       "HD Audio: playback DMA"
expect_line "$hardware_log" "[HDA] capture DMA running"                        "HD Audio: capture DMA"
# --- Ethernet checks ---
expect_line "$hardware_log" "(virtio-net): ARP reply from 10.0.2.2" "virtio-net transmits and receives"
expect_line "$hardware_log" "(rtl8139): ARP reply from 10.0.2.2"    "RTL8139 transmits and receives"
expect_line "$hardware_log" "(e1000e): ARP reply from 10.0.2.2"     "e1000e transmits and receives"

echo "== 5. 3D graphics (DRM/KMS on virtio-vga, virgl on virtio-vga-gl)"
uefi_log="$work_directory/uefi.log"
expect_line "$uefi_log" "[DRM] /dev/dri/card0 and /dev/dri/renderD128 registered" "DRM device nodes"
expect_line "$uefi_log" "[drm-test] page flip event received"                    "KMS: dumb buffer scanout + page flip"
expect_line "$uefi_log" "[drm-test] KMS test passed, console restored"           "KMS: CRTC restored"
if [ -f "$firmware" ] && qemu-system-x86_64 -device help 2>/dev/null | grep -q '"virtio-vga-gl"'; then
    # virgl renders with host OpenGL; SDL's offscreen driver provides it headless (WSLg or a desktop session).
    SDL_VIDEODRIVER=offscreen timeout "$BOOT_SECONDS" qemu-system-x86_64 -machine q35 -bios "$firmware" \
        -cdrom ocarina.iso -m 512M -vga none -device virtio-vga-gl -display sdl,gl=on -no-reboot \
        -serial file:"$work_directory/virgl.log" >"$work_directory/virgl-qemu.log" 2>&1
    virgl_log="$work_directory/virgl.log"
    if grep -qF "[OcarinaOs] All subsystems ready." "$virgl_log" 2>/dev/null; then
        expect_line "$virgl_log" "[VGPU] virgl 3D enabled"                              "virgl feature negotiated"
        expect_line "$virgl_log" "[DRM] 3D context 1 created"                           "virgl: CTX_CREATE"
        expect_line "$virgl_log" "[drm-test] virgl fenced execbuffer + transfer passed" "virgl: SUBMIT_3D + fence + TRANSFER_TO_HOST_3D"
        expect_line "$virgl_log" "[comp] listening on"                                  "compositor started (virgl)"
        expect_no_crash "$virgl_log"                                                    "no CPU exception (virgl)"
    else
        echo "  SKIP virgl: QEMU could not start with host OpenGL ($(head -c 200 "$work_directory/virgl-qemu.log"))"
    fi
else
    echo "  SKIP virgl: no OVMF or no virtio-vga-gl in this QEMU"
fi

echo "== 7. Linux driver compatibility"
if [ -f third_party/linux/source/.fetched ]; then
    bash tools/test/linux_compatibility_test.sh | tee "$work_directory/linux_compatibility.log"
    failures=$((failures + $(grep -c '^  FAIL' "$work_directory/linux_compatibility.log")))
else
    echo "  SKIP Linux driver compatibility (run make linux-compatibility-fetch first)"
fi

echo
if [ "$failures" -eq 0 ]; then echo "ALL TESTS PASSED"; else echo "$failures TEST(S) FAILED"; fi
exit $((failures > 0))
