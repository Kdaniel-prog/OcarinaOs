#!/usr/bin/env bash
# Seed corpora for the fuzz targets (docs/testing.md, "Fuzzing"): the images of tools/test/storage/make_filesystem_disks.sh, cut to
# their first 1 MiB (the metadata), plus small partition tables made with the same tools. Usage: make_seeds.sh <seed directory>
set -eu
cd "$(dirname "$0")/../.."
seeds=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$seeds"/{partition,ext4,fat,exfat,ntfs,usb}

bash tools/test/storage/make_filesystem_disks.sh "$work" >"$work/disks.log" 2>&1 || { tail -5 "$work/disks.log"; exit 1; }
head_of() {  # head_of <image> <first sector> <sector count> <seed file>: the first 1 MiB of one partition (or disk)
    dd if="$1" of="$4" bs=512 skip="$2" count="$3" status=none
    truncate -s "$(( $(stat -c %s "$4") < 1048576 ? $(stat -c %s "$4") : 1048576 ))" "$4"
}
head_of "$work/filesystem-sda.img" 0 65536 "$seeds/ext4/whole-disk-htree"
head_of "$work/filesystem-nvme.img" 2048 32768 "$seeds/ext4/journal-replay"
head_of "$work/filesystem-nvme.img" 34816 32768 "$seeds/exfat/volume"
head_of "$work/filesystem-nvme.img" 67584 32768 "$seeds/ntfs/volume"
head_of "$work/filesystem-nvme.img" 100352 16384 "$seeds/ext4/error-flag"
head_of "$work/filesystem-vda.img" 2048 32768 "$seeds/fat/fat16"
head_of "$work/filesystem-vdb.img" 2048 8192 "$seeds/fat/fat-too-small"
head_of "$work/filesystem-vdb.img" 10240 8192 "$seeds/fat/cyclic-chain"
head_of "$work/filesystem-vdb.img" 18432 32768 "$seeds/ext4/bad-block-size"
head_of "$work/filesystem-vdb.img" 51200 8192 "$seeds/ext4/bad-directory-entry"

# Partition tables: small disks, so the backup GPT header at the last sector stays inside the fuzzer's input limit.
for number in 1 2 3; do truncate -s 128K "$seeds/partition/gpt-$number"; done
/usr/sbin/sgdisk -n 1:34:100 -t 1:8300 "$seeds/partition/gpt-1" >/dev/null
/usr/sbin/sgdisk -n 1:34:100 -t 1:8300 -n 2:101:200 -t 2:0700 -n 3:201:220 "$seeds/partition/gpt-2" >/dev/null
/usr/sbin/sgdisk -n 1:34:100 -t 1:8300 -n 2:101:200 -t 2:0700 "$seeds/partition/gpt-3" >/dev/null
dd if=/dev/zero of="$seeds/partition/gpt-3" bs=512 seek=1 count=1 conv=notrunc status=none   # primary header damaged: the backup is used
truncate -s 512K "$seeds/partition/mbr"
printf 'label: dos\nstart=8, size=64, type=83\nstart=80, size=900, type=5\nstart=88, size=100, type=83\nstart=200, size=100, type=83\n' |
    /usr/sbin/sfdisk -q "$seeds/partition/mbr" >/dev/null
# USB configuration descriptors: the UAC1, UAC2 and UVC devices of the usb-redir test device.
python3 - "$seeds/usb" <<'PYTHON'
import sys
sys.path.insert(0, "tools/test/hardware/usb")
import usb_redirect_device
for name, (create, *_) in usb_redirect_device.PERSONALITIES.items():
    with open(f"{sys.argv[1]}/{name}", "wb") as seed:
        seed.write(create(lambda line: None).descriptors())
PYTHON
touch "$seeds/.complete"
