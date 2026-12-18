#!/usr/bin/env bash
# make_block_disks.sh <directory> <queue|power-cut|hotplug|health>: the boot disk (ext4, the test as autostart) and data disks of make test steps 30-33 (docs/testing.md).
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
kind=$2
root="$directory/boot-root"
disk_bytes=$((64 * 1024 * 1024))
rm -rf "$root"
mkdir -p "$root"
gcc -O2 -Wall -Wextra -o "$directory/block-tool" tools/test/storage/block_queue_test.c -pthread
case "$kind" in
    queue)
        gcc -static -O2 -Wall -Wextra -pthread -o "$root/ocarina-autostart" tools/test/storage/block_queue_test.c
        for disk in sata-ncq sata-plain nvme; do "$directory/block-tool" generate "$directory/$disk.img" "$disk_bytes"; done ;;
    power-cut)
        gcc -static -O2 -Wall -Wextra -pthread -o "$root/ocarina-autostart" tools/test/storage/block_queue_test.c
        printf 'power-cut\n' >"$root/mode"
        for disk in power-sata power-nvme; do rm -f "$directory/$disk.img"; truncate -s 32M "$directory/$disk.img"; done ;;
    hotplug)
        gcc -static -O2 -Wall -Wextra -o "$root/ocarina-autostart" tools/test/storage/sata_hotplug_test.c
        mkdir -p "$directory/hotplug-data"
        "$directory/block-tool" generate "$directory/hotplug-data/data.bin" $((4 * 1024 * 1024))
        rm -f "$directory/hotplug.img"
        truncate -s 32M "$directory/hotplug.img"
        printf 'label: dos\nstart=2048, type=83\n' | /usr/sbin/sfdisk -q "$directory/hotplug.img"
        /usr/sbin/mkfs.ext4 -q -F -E offset=1048576 -d "$directory/hotplug-data" "$directory/hotplug.img" 30M >/dev/null
        rm -rf "$directory/hotplug-data" ;;
    health)
        gcc -static -O2 -Wall -Wextra -o "$root/ocarina-autostart" tools/test/storage/disk_health_test.c
        for disk in health-sata health-nvme; do rm -f "$directory/$disk.img"; truncate -s 16M "$directory/$disk.img"; done ;;
    *) echo "unknown disk set $kind" >&2; exit 2 ;;
esac
/usr/sbin/mkfs.ext4 -q -F -d "$root" "$directory/boot.img" 16M >/dev/null
rm -rf "$root"
