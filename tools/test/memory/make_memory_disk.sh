#!/usr/bin/env bash
# Builds the step-9 disks in <directory>: memory.img (ext4) whose autostart is the leak test, and pressure.img whose
# autostart is the memory pressure test with a sparse 512 MiB file, and swap.img, a 512 MiB swap partition made by
# mkswap. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
disk_root="$directory/memory-root"
mkdir -p "$disk_root"
gcc -static -O2 -Itools/test -pthread -o "$disk_root/ocarina-autostart" tools/test/memory/memory_leak_test.c
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/memory.img" 16M >/dev/null
pressure_root="$directory/pressure-root"
mkdir -p "$pressure_root"
gcc -static -O2 -Itools/test -o "$pressure_root/ocarina-autostart" tools/test/memory/memory_pressure_test.c
truncate -s 512M "$pressure_root/pressure.bin"
/usr/sbin/mkfs.ext4 -q -F -d "$pressure_root" "$directory/pressure.img" 64M >/dev/null
rm -f "$directory/swap.img"
truncate -s 512M "$directory/swap.img"
/usr/sbin/mkswap "$directory/swap.img" >/dev/null
