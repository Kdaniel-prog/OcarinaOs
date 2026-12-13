#!/usr/bin/env bash
# Builds the step-12 test disks in <directory> (docs/testing.md): a whole-disk ext4 with the test program, a fresh lazy
# mkfs.ext4 volume to fill, a GPT disk (ext4 with an unreplayed journal, exFAT, NTFS, ext4 with the error flag, ext4 with a
# crafted extent root), an MBR disk with logical partitions, an MBR disk of corrupted volumes (FS-1), a 4Kn ext4 disk and a
# FAT32 disk with a 1 GiB file.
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
patch16() {  # patch16 <image> <byte offset> <value>: little-endian 16-bit write
    printf "$(printf '\\%03o\\%03o' $(($3 & 255)) $(($3 >> 8 & 255)))" | dd of="$1" bs=1 seek="$2" conv=notrunc status=none
}
read16() {  # read16 <image> <byte offset>
    od -An -tu2 -j"$2" -N2 "$1" | tr -d ' '
}

# sdb: fresh mkfs.ext4 with lazily initialized groups (BLOCK_UNINIT/INODE_UNINIT): 128 groups of 512 blocks, 16 inodes each.
/usr/sbin/mkfs.ext4 -q -F -b 1024 -g 512 -N 2048 "$directory/filesystem-sdb.img" 64M

# sda: whole-disk ext4 with the test program as autostart and a directory big enough for an htree index.
mkdir -p "$work/sda-root/many"
free_blocks=$(/usr/sbin/dumpe2fs -h "$directory/filesystem-sdb.img" 2>/dev/null | awk '/^Free blocks:/ { print $3 }')
echo $((free_blocks * 1024)) >"$work/sda-root/sdb-free-bytes.txt"   # the fill test must reach 95 % of it
gcc -static -O2 -o "$work/sda-root/ocarina-autostart" tools/test/filesystem_test.c
for number in $(seq -w 1 300); do printf 'entry %s\n' "$number" >"$work/sda-root/many/file-$number.txt"; done
/usr/sbin/mkfs.ext4 -q -F -d "$work/sda-root" "$directory/filesystem-sda.img" 32M
/usr/sbin/e2fsck -fyD "$directory/filesystem-sda.img" >/dev/null 2>&1 || [ $? -le 1 ]


# nvme1n1: whole-disk ext4 with 4096-byte blocks, attached as a 4096-byte-sector (4Kn) NVMe namespace.
mkdir -p "$work/sector-root"
printf 'OCARINA-4KN-OK\n' >"$work/sector-root/sector4k.txt"
/usr/sbin/mkfs.ext4 -q -F -b 4096 -d "$work/sector-root" "$directory/filesystem-4kn.img" 16M
truncate -s 4M "$directory/filesystem-64k.img"   # nvme2n1: 65536-byte sectors, which the block layer must reject

# nvme0n1: GPT with five partitions; the primary header is damaged on purpose, so the kernel must use the backup.
rm -f "$directory/filesystem-nvme.img" "$directory/filesystem-vda.img" "$directory/filesystem-vdb.img"   # sgdisk refuses to overwrite an old GPT
truncate -s 64M "$directory/filesystem-nvme.img"
/usr/sbin/sgdisk -n 1:2048:34815 -t 1:8300 -n 2:34816:67583 -t 2:0700 -n 3:67584:100351 -t 3:0700 \
    -n 4:100352:116735 -t 4:8300 -n 5:116736:124927 -t 5:8300 "$directory/filesystem-nvme.img" >/dev/null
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
# Partition 5: an unlinked file on the orphan list whose extent root claims 200 entries (4 fit): mount must refuse to write.
mkdir -p "$work/crafted-root"
printf 'crafted\n' >"$work/crafted-root/crafted.txt"
/usr/sbin/mkfs.ext4 -q -F -d "$work/crafted-root" "$work/crafted.img" 4M
crafted_inode=$(/usr/sbin/debugfs -R 'stat crafted.txt' "$work/crafted.img" 2>/dev/null | awk '/^Inode:/ { print $2; exit }')
printf 'sif crafted.txt block[0] 0x00C8F30A\nsif crafted.txt links_count 0\nssv last_orphan %s\n' "$crafted_inode" \
    >"$work/crafted-commands"
/usr/sbin/debugfs -w -f "$work/crafted-commands" "$work/crafted.img" >/dev/null 2>&1
place "$directory/filesystem-nvme.img" "$work/crafted.img" 116736
# Inverting the stored header CRC always breaks it; a fixed byte would be a no-op when the CRC already holds it.
gpt_header_crc_offset=$((sector_bytes + 16))
patch16 "$directory/filesystem-nvme.img" $gpt_header_crc_offset $(( $(read16 "$directory/filesystem-nvme.img" $gpt_header_crc_offset) ^ 0xFFFF ))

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

# vdb: corrupted volumes. 1: FAT16 whose FAT is too small, 2: FAT16 file with a cyclic cluster chain, 3: ext4 with a bad
# block size in the primary superblock (the backup is good), 4: ext4 whose root directory has name_len > rec_len.
truncate -s 40M "$directory/filesystem-vdb.img"
printf 'label: dos\nstart=2048, size=8192, type=6\nstart=10240, size=8192, type=6\nstart=18432, size=32768, type=83\nstart=51200, size=8192, type=83\n' |
    /usr/sbin/sfdisk -q "$directory/filesystem-vdb.img" >/dev/null
"$(tool mkfs.fat)" -F 16 -s 1 -C "$work/small-fat.img" 4096 >/dev/null
patch16 "$work/small-fat.img" 22 1
place "$directory/filesystem-vdb.img" "$work/small-fat.img" 2048
"$(tool mkfs.fat)" -F 16 -s 1 -C "$work/cyclic.img" 4096 >/dev/null
head -c 2048 /dev/zero | tr '\0' 'c' >"$work/cyclic.txt"
MTOOLS_SKIP_CHECK=1 "$(tool mtools)" -c mcopy -i "$work/cyclic.img" "$work/cyclic.txt" ::cyclic.txt
fat_start=$(( $(read16 "$work/cyclic.img" 14) * sector_bytes ))
fat_bytes=$(( $(read16 "$work/cyclic.img" 22) * sector_bytes ))
for copy in 0 1; do patch16 "$work/cyclic.img" $((fat_start + copy * fat_bytes + 5 * 2)) 2; done   # clusters 2..5, 5 -> 2
entry=$(grep -obUa 'CYCLIC  TXT' "$work/cyclic.img" | head -1 | cut -d: -f1)
patch16 "$work/cyclic.img" $((entry + 30)) 80   # size 5 MiB: more clusters than the volume has, so reading must detect the cycle
place "$directory/filesystem-vdb.img" "$work/cyclic.img" 10240
mkdir -p "$work/backup-root"
printf 'OCARINA-BACKUP-SUPERBLOCK-OK\n' >"$work/backup-root/backup.txt"
/usr/sbin/mkfs.ext4 -q -F -b 1024 -d "$work/backup-root" "$work/bad-block-size.img" 16M
patch16 "$work/bad-block-size.img" $((1024 + 24)) 20
place "$directory/filesystem-vdb.img" "$work/bad-block-size.img" 18432
mkdir -p "$work/bad-entry-root"
printf 'unreachable\n' >"$work/bad-entry-root/file.txt"
/usr/sbin/mkfs.ext4 -q -F -d "$work/bad-entry-root" "$work/bad-entry.img" 4M
root_block=$(/usr/sbin/debugfs -R 'bmap <2> 0' "$work/bad-entry.img" 2>/dev/null)
block_bytes=$(/usr/sbin/dumpe2fs -h "$work/bad-entry.img" 2>/dev/null | awk '/^Block size:/ { print $3 }')
printf '\310' | dd of="$work/bad-entry.img" bs=1 seek=$((root_block * block_bytes + 24 + 6)) conv=notrunc status=none   # third entry: name_len 200
place "$directory/filesystem-vdb.img" "$work/bad-entry.img" 51200

# vdc: FAT32 holding one contiguous 1 GiB file (zeros, then an end marker); the guest times reading it (REV-20).
truncate -s 1100M "$directory/filesystem-vdc.img"
"$(tool mkfs.fat)" -F 32 "$directory/filesystem-vdc.img" >/dev/null
truncate -s $((1024 * 1024 * 1024 - 16)) "$work/large.bin"
printf 'OCARINA-FAT-END\n' >>"$work/large.bin"
MTOOLS_SKIP_CHECK=1 "$(tool mtools)" -c mcopy -i "$directory/filesystem-vdc.img" "$work/large.bin" ::large.bin
fallocate --dig-holes "$directory/filesystem-vdc.img"

# vdd: empty ext4 with room for 100000 files in one directory and a 1 GiB file; the guest times both (REV-21).
truncate -s 1300M "$directory/filesystem-vdd.img"
/usr/sbin/mkfs.ext4 -q -F -N 120000 "$directory/filesystem-vdd.img"
rm -rf "$work"
