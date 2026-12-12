#!/usr/bin/env bash
# Builds the step-9 disk in <directory>: memory.img (ext4) whose autostart is the leak test. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../.."
directory=$1
disk_root="$directory/memory-root"
mkdir -p "$disk_root"
gcc -static -O2 -pthread -o "$disk_root/ocarina-autostart" tools/test/memory_leak_test.c
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/memory.img" 16M >/dev/null
