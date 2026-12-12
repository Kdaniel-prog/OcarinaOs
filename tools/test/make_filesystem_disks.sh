#!/usr/bin/env bash
# Builds the step-12 test disks in <directory> (docs/testing.md): a whole-disk ext4 with the test program, a GPT disk
# (ext4 with an unreplayed journal, exFAT, NTFS, ext4 with the error flag) and an MBR disk with logical partitions.
set -eu
cd "$(dirname "$0")/../.."
directory=$1
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
tools_root="$directory/filesystem-tools"
work="$directory/filesystem-work"
mkdir -p "$package_cache" "$tools_root" "$work"

# Downloads go to a private directory and are renamed into the cache, so a parallel make_linux_disks.sh never sees half a file.
download_directory=$(mktemp -d "$package_cache/.download-XXXXXX")
for package in dosfstools exfatprogs mtools ntfs-3g libntfs-3g89t64; do
    if ! ls "$package_cache/${package}_"*.deb >/dev/null 2>&1; then
        (cd "$download_directory" && apt-get download "$package" >/dev/null)
        mv -n "$download_directory/${package}_"*.deb "$package_cache/"
    fi
    for archive in "$package_cache/${package}_"*.deb; do dpkg-deb -x "$archive" "$tools_root"; done
done
rm -rf "$download_directory"
tool() { find "$tools_root" -name "$1" -type f | head -1; }
export LD_LIBRARY_PATH="$tools_root/lib/x86_64-linux-gnu:$tools_root/usr/lib/x86_64-linux-gnu"
sector_bytes=512
place() {  # place <image> <partition image> <first sector>
    dd if="$2" of="$1" bs=$sector_bytes seek="$3" conv=notrunc status=none
}

# sda: whole-disk ext4 with the test program as autostart and a directory big enough for an htree index.
mkdir -p "$work/sda-root/many"
gcc -static -O2 -o "$work/sda-root/ocarina-autostart" tools/test/filesystem_test.c
for number in $(seq -w 1 300); do printf 'entry %s\n' "$number" >"$work/sda-root/many/file-$number.txt"; done
/usr/sbin/mkfs.ext4 -q -F -d "$work/sda-root" "$directory/filesystem-sda.img" 32M
/usr/sbin/e2fsck -fyD "$directory/filesystem-sda.img" >/dev/null 2>&1 || [ $? -le 1 ]

# nvme0n1: GPT with four partitions; the primary header is damaged on purpose, so the kernel must use the backup.
rm -f "$directory/filesystem-nvme.img" "$directory/filesystem-vda.img"   # sgdisk refuses to overwrite an old GPT
truncate -s 64M "$directory/filesystem-nvme.img"
/usr/sbin/sgdisk -n 1:2048:34815 -t 1:8300 -n 2:34816:67583 -t 2:0700 -n 3:67584:100351 -t 3:0700 \
    -n 4:100352:116735 -t 4:8300 "$directory/filesystem-nvme.img" >/dev/null
mkdir -p "$work/replay-root"
printf 'OCARINA-JOURNAL-REPLAY-NO\n' >"$work/replay-root/replay.txt"
/usr/sbin/mkfs.ext4 -q -F -d "$work/replay-root" "$work/replay.img" 16M
replay_block=$(/usr/sbin/debugfs -R 'bmap replay.txt 0' "$work/replay.img" 2>/dev/null)
printf 'OCARINA-JOURNAL-REPLAY-OK\n' >"$work/replay-block"
truncate -s 4096 "$work/replay-block"
printf 'jo -c\njw -b %s %s\njc\n' "$replay_block" "$work/replay-block" >"$work/journal-commands"
/usr/sbin/debugfs -w -f "$work/journal-commands" "$work/replay.img" >/dev/null 2>&1
place "$directory/filesystem-nvme.img" "$work/replay.img" 2048
truncate -s 16M "$work/exfat.img"
"$(tool mkfs.exfat)" "$work/exfat.img" >/dev/null
place "$directory/filesystem-nvme.img" "$work/exfat.img" 34816
truncate -s 16M "$work/ntfs.img"
"$(tool mkntfs)" -F -q -Q "$work/ntfs.img" >/dev/null 2>&1
printf 'OCARINA-NTFS-READ-OK\n' >"$work/hello.txt"
"$work/sda-root/ocarina-autostart" --write-pattern "$work/large.bin"
"$(tool ntfscp)" -q "$work/ntfs.img" "$work/hello.txt" hello.txt
"$(tool ntfscp)" -q "$work/ntfs.img" "$work/large.bin" large.bin
for number in $(seq -w 1 40); do "$(tool ntfscp)" -q "$work/ntfs.img" "$work/hello.txt" "game-file-$number.txt"; done
place "$directory/filesystem-nvme.img" "$work/ntfs.img" 67584
/usr/sbin/mkfs.ext4 -q -F "$work/errors.img" 8M
/usr/sbin/debugfs -w -R 'ssv state 2' "$work/errors.img" >/dev/null 2>&1
place "$directory/filesystem-nvme.img" "$work/errors.img" 100352
printf 'X' | dd of="$directory/filesystem-nvme.img" bs=1 seek=$((sector_bytes + 16)) conv=notrunc status=none

# vda: MBR with a primary FAT16 partition and an extended partition holding two logical ext2 partitions.
truncate -s 40M "$directory/filesystem-vda.img"
printf 'label: dos\nstart=2048, size=32768, type=6\nstart=34816, type=5\nsize=8192, type=83\nsize=8192, type=83\n' |
    /usr/sbin/sfdisk -q "$directory/filesystem-vda.img" >/dev/null
partition_start() { /usr/sbin/sfdisk -d "$directory/filesystem-vda.img" | awk -v name="filesystem-vda.img$1" '$1 ~ name"$" { gsub(",", "", $4); print $4 }'; }
"$(tool mkfs.fat)" -F 16 -C "$work/fat16.img" 16384 >/dev/null
place "$directory/filesystem-vda.img" "$work/fat16.img" 2048
mkdir -p "$work/logical-root"
printf 'OCARINA-MBR-LOGICAL-OK\n' >"$work/logical-root/logical.txt"
/usr/sbin/mkfs.ext2 -q -F -d "$work/logical-root" "$work/logical.img" 4M
place "$directory/filesystem-vda.img" "$work/logical.img" "$(partition_start 5)"
/usr/sbin/mkfs.ext2 -q -F "$work/second-logical.img" 4M
place "$directory/filesystem-vda.img" "$work/second-logical.img" "$(partition_start 6)"
rm -rf "$work"
