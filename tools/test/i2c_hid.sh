#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Ikernel -Ikernel/hal -Ikernel/compatibility -Ithird_party/uacpi/include -DUACPI_USE_BUILTIN_STRING \
    -DMEMORY_TAG=MEMORY_TAG_DRIVERS tools/test/i2c_hid.c kernel/drivers/i2c/i2c_{core,hid}.c -o "$work/test"
"$work/test"
echo 'PASS I2C HID combined transaction, malformed descriptor, short transfer, timeout, NACK and retry (host adapter)'
if [ "${1-}" = --qemu ]; then
    source tools/test/boot_helpers.sh
    bash tools/test/make_acpi_tables.sh "$work"
    tr -d '\r' <tools/test/i2c_hid.asl >"$work/i2c.asl"
    "$work/acpi-tools/usr/bin/iasl" -p "$work/i2c" "$work/i2c.asl" >/dev/null
    printf '%s\n' '[I2C] ACPI: 1 device on 1 controller' '[OcarinaOs] All subsystems ready.' >"$work/expected"
    boot_until "$work/serial" 35 "$work/expected" -- -machine q35 -m 512M -nic none \
        -cdrom ocarina.iso -acpitable file="$work/i2c.aml"
    if ! grep -Fq '[I2C] ACPI: 1 device on 1 controller' "$work/serial" ||
       ! grep -Fq '[OcarinaOs] All subsystems ready.' "$work/serial" || grep -Eq "$CRASH_PATTERN" "$work/serial"; then
        grep -E "I2C|$CRASH_PATTERN" "$work/serial" || true
        tail -n 4 "$work/serial.qemu"
        exit 1
    fi
    echo 'PASS I2C ACPI discovery, absent client filtered (synthetic SSDT)'
fi
