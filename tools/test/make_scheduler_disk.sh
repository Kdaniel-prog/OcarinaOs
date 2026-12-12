#!/usr/bin/env bash
# Builds the step-10 test disk in <directory>: scheduler.img (ext4, scheduler_test as autostart). See docs/testing.md.
set -eu
cd "$(dirname "$0")/../.."
directory=$1
disk_root="$directory/scheduler-root"
mkdir -p "$disk_root"
gcc -static -O2 -pthread -o "$disk_root/ocarina-autostart" tools/test/scheduler_test.c
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/scheduler.img" 16M >/dev/null
