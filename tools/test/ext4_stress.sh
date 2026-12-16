#!/usr/bin/env bash
# Boot just the two ext4 stress operations with the same disk numbering and geometry as step 12.
set -eu
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
gcc -std=c11 -O2 -Wall -Wextra -Werror -DMEMORY_TAG=0 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Ikernel -Ikernel/hal -Ikernel/compatibility -Ikernel/include -Ikernel/hal/platform -Ikernel/block \
    tools/test/block_timeout_test.c kernel/block/block.c -o "$work/block-timeout"
"$work/block-timeout"
report PASS "delayed timer, missed device interrupt and stuck device"
mkdir "$work/root"
gcc -Wall -Wextra -O2 -static -DEXT4_STRESS_ONLY tools/test/filesystem_test.c -o "$work/root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$work/root" "$work/boot.img" 32M >/dev/null
drives=()
for disk in vda vdb vdc vdd; do
    truncate -s 1M "$work/$disk.img"
    drives+=(-drive "file=$work/$disk.img,if=none,id=$disk,format=raw" -device "virtio-blk-pci,drive=$disk")
done
truncate -s 1300M "$work/vdd.img"
/usr/sbin/mkfs.ext4 -q -F -N 120000 "$work/vdd.img"
echo OCARINA-FILESYSTEM-TEST-DONE >"$work/expected"
set +e
EXCLUSIVE=1 boot_until "$work/boot.log" 600 "$work/expected" -- \
    -machine q35 -cpu qemu64,+smep,+smap,+umip,+rdrand,+rdseed,+ssse3,+sse4.1,+sse4.2,+popcnt \
    -smp 2 -cdrom ocarina-test.iso -m 512M -nic none \
    -drive "file=$work/boot.img,if=none,id=bootdisk,format=raw" -device ide-hd,drive=bootdisk,bus=ide.0 \
    "${drives[@]}"
expect_line "$work/boot.log" OCARINA-EXT4-MANY-FILES-OK "100000 entries in one htree"
expect_line "$work/boot.log" OCARINA-EXT4-LARGE-WRITE-OK "1 GiB write, fsync, readback and journal commits"
expect_line "$work/boot.log" OCARINA-FILESYSTEM-TEST-DONE "sync completed"
expect_no_crash "$work/boot.log" "no guest crash"
report_stuck_processes "$work"
if ((failures)); then
    tail -n 35 "$work/boot.log" "$work/boot.log.qemu"
    exit 1
fi
set -e
/usr/sbin/e2fsck -fn "$work/vdd.img" >"$work/check" 2>&1 || { cat "$work/check"; exit 1; }
report PASS "host e2fsck"
