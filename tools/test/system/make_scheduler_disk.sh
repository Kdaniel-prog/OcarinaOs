#!/usr/bin/env bash
# Builds the step-10 test disks in <directory>: scheduler.img and drm_stress.img (ext4, the test as autostart). See docs/testing.md.
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
for source in system/scheduler graphics/drm_stress; do
    test=${source#*/}
    disk_root="$directory/$test-root"
    mkdir -p "$disk_root"
    gcc -static -O2 -Itools/test -pthread -o "$disk_root/ocarina-autostart" "tools/test/${source}_test.c"
    /usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/$test.img" 16M >/dev/null
done
