#!/usr/bin/env bash
# Run after make iso. Exercise the real bus callbacks on virtual devices, without platform sleep.
set -eu
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Ikernel -Ikernel/hal -Ikernel/compatibility -DMEMORY_TAG=MEMORY_TAG_DRIVERS \
    tools/test/pci_resume.c -o "$work/pci_resume"
"$work/pci_resume"
echo 'PASS PCI power fault injection'
cp -r iso "$work/tree"
printf 'command=/boot/busybox sh /boot/check-pci\n' > "$work/tree/services/check-pci"
cat > "$work/tree/userspace/check-pci" <<'GUEST'
set -e
check_network() {
    for attempt in 1 2 3 4 5; do
        /boot/busybox ping -c 1 -W 2 -I eth0 10.0.2.2 >/dev/null 2>&1 && return 0
        /boot/busybox sleep 1
    done
    echo "check-pci: e1000e unreachable $1"
    return 1
}
check_network "before suspend"
echo devices > /sys/power/pm_test
for cycle in 1 2; do
    echo mem > /sys/power/state
    [ "$(/boot/busybox head -c 4 /dev/nvme0n1)" = NVME ]
    [ "$(/boot/busybox head -c 4 /dev/sda)" = AHCI ]
    check_network "after cycle $cycle"
done
echo none > /sys/power/pm_test
echo OCARINA-PCI-RESUME-OK
GUEST
make -s -f - WORK="$work" test-image <<'MAKE'
include Makefile
test-image:
	$(call iso_add_module,$(WORK)/tree,/userspace/busybox,/boot/busybox)
	$(call iso_add_module,$(WORK)/tree,/userspace/check-pci,/boot/check-pci)
	$(call iso_add_module,$(WORK)/tree,/services/check-pci,/etc/ocarina/services/check-pci)
	$(call iso_create,$(WORK)/tree,$(WORK)/test.iso)
MAKE
printf NVME > "$work/nvme"
printf AHCI > "$work/ahci"
truncate -s 16M "$work/nvme" "$work/ahci"
echo OCARINA-PCI-RESUME-OK > "$work/expected"
STOP_PATTERN="check-pci exited with status [1-9]|$CRASH_PATTERN" boot_until "$work/serial" 50 "$work/expected" -- \
    -machine q35 -m 512M -cdrom "$work/test.iso" -nic user,model=e1000e \
    -drive file="$work/nvme",if=none,id=drive1,format=raw -device nvme,serial=test,drive=drive1 \
    -drive file="$work/ahci",if=none,id=drive2,format=raw -device ide-hd,drive=drive2,bus=ide.0
if ! grep -q OCARINA-PCI-RESUME-OK "$work/serial" || grep -Eq "$CRASH_PATTERN|\[PM\].*failed" "$work/serial" ||
   [ "$(grep -c 'entered D3hot' "$work/serial")" -lt 2 ]; then
    grep -E "check-pci|\[PM\]|$CRASH_PATTERN|head:" "$work/serial" || true
    tail -n 4 "$work/serial.qemu"
    exit 1
fi
echo 'PASS two PCI power cycles with NVMe and AHCI readback and e1000e ping'
