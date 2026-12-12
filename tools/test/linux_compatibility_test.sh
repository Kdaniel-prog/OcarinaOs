#!/usr/bin/env bash
# Linux driver compatibility proof: unmodified Linux virtio-pci + virtio-rng drive a QEMU virtio-rng device.
# Needs the fetched source (make linux-compatibility-fetch); see docs/drivers/linux-driver-compatibility.md.
set -u
cd "$(dirname "$0")/../.."

BOOT_SECONDS=40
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

if make linux-compatibility-iso >"$work_directory/build.log" 2>&1; then
    report PASS "Linux 6.12 virtio drivers build against the shim"
else
    report FAIL "Linux 6.12 virtio drivers build against the shim"
    grep -E 'error' "$work_directory/build.log" | head -20
    exit 1
fi

timeout "$BOOT_SECONDS" qemu-system-x86_64 -machine q35 -m 512M -display none -no-reboot \
    -cdrom third_party/linux/build/ocarina-linux-compatibility.iso -device virtio-rng-pci \
    -serial file:"$work_directory/linux.log" >/dev/null 2>&1
log="$work_directory/linux.log"
expect_line "$log" "[linux] driver compatibility layer (Linux 6.12 API)" "shim started with built-in Linux drivers"
expect_line "$log" ": bound to driver virtio-pci"                     "Linux virtio-pci probed the device"
expect_line "$log" ": bound to driver virtio_rng"                     "Linux virtio-rng probed the virtio device"
expect_line "$log" "registered, read 16 random bytes"                 "random bytes read through the Linux driver"
if grep -qE '\[EXCEPTION\]|PANIC' "$log"; then report FAIL "no CPU exception or panic"; else report PASS "no CPU exception or panic"; fi
exit $((failures > 0))
