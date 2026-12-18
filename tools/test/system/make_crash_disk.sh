#!/usr/bin/env bash
# Builds the step-17 disk in <directory>: crash.img (ext4) whose autostart is the crash-capture and kexec test. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
disk_root="$directory/crash-root"
mkdir -p "$disk_root"
gcc -static -O2 -Wall -o "$disk_root/ocarina-autostart" tools/test/system/crash_capture_test.c
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/crash.img" 16M >/dev/null
