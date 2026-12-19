#!/usr/bin/env bash
# make test step 32 (docs/testing.md): SATA hot-plug of a mounted AHCI disk through /sys/block/sdb/device/delete and
# /sys/class/scsi_host/host1/scan; old handles get EIO, the new disk gets fresh nodes. QEMU cannot hot-plug ide-hd on AHCI,
# so the PhyRdy/COMINIT path is a hardware check. Usage: sata_hotplug_test.sh <work directory> <QEMU CPU model>. Needs ocarina-block-test.iso.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
directory="$1/sata-hotplug"
cpu="$2"
BOOT_TIMEOUT_SECONDS=300
log="$directory/hotplug.log"
checks=(
    "OCARINA-HOTPLUG-MOUNTED-OK|H27: the ext4 partition on the SATA disk is mounted and read"
    "[AHCI] port 1: deleted through sysfs, removing sdb|H27: /sys/block/sdb/device/delete detaches the disk"
    "OCARINA-HOTPLUG-DELETE-OK|H27: the disk, its partition and /sys/block/sdb leave"
    "OCARINA-HOTPLUG-OLD-HANDLES-EIO-OK|H27: the old raw node, the mounted file and fsync fail with EIO"
    "OCARINA-HOTPLUG-RESCAN-OK|H27: scsi_host scan finds the disk again with new device and partition nodes"
    "OCARINA-HOTPLUG-NEW-DISK-OK|H27: the new node reads the partition, the old descriptor still gets EIO"
)
mkdir -p "$directory"
if ! bash tools/test/storage/make_block_disks.sh "$directory" hotplug >"$directory/disks.log" 2>&1; then
    report FAIL "SATA hot-plug test disks (tools/test/storage/make_block_disks.sh)"
    tail -5 "$directory/disks.log"
    exit 1
fi
printf '%s\n' "${checks[@]%%|*}" "OCARINA-HOTPLUG-TEST-DONE" >"$directory/expected"
boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$directory/expected" -- \
    -machine q35 -cpu "$cpu" -smp 2 -m 512M -nic none -cdrom ocarina-block-test.iso \
    -drive file="$directory/boot.img",if=none,id=boot,format=raw -device ide-hd,drive=boot,bus=ide.0 \
    -drive file="$directory/hotplug.img",if=none,id=hotplug,format=raw -device ide-hd,drive=hotplug,bus=ide.1
if ! grep -Fq 'OCARINA-HOTPLUG-TEST-DONE' "$log"; then
    report FAIL "SATA hot-plug guest did not complete"
    tail -n 4 "$log.qemu"
fi
for check in "${checks[@]}"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
report HARDWARE "H27: PhyRdy/COMINIT port change interrupts on a real hot-swap bay (QEMU: ide-hd on AHCI is not hot-pluggable)"
grep -aE 'OCARINA-HOTPLUG-[A-Z-]+-FAIL' "$log" | sed 's/^/        /'
expect_no_crash "$log" "no CPU exception (SATA hot-plug)"
rm -f "$directory"/*.img
[ "$failures" -eq 0 ]
