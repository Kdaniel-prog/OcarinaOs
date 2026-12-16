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
