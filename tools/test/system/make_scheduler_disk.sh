#!/usr/bin/env bash
# Builds the step-10 test disks in <directory>: scheduler.img and drm_stress.img (ext4, the test as autostart), and for the
# mount races an empty ext4 volume (mount_races.img) and a swap partition (swap_races.img). See docs/testing.md.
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
/usr/sbin/mkfs.ext4 -q -F "$directory/mount_races.img" 4M >/dev/null
rm -f "$directory/swap_races.img"
truncate -s 2M "$directory/swap_races.img"
/usr/sbin/mkswap "$directory/swap_races.img" >/dev/null
