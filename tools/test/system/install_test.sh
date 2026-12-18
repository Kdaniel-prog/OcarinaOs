#!/usr/bin/env bash
# Step 23 (docs/desktop/installer.md): the live ISO installs onto an empty disk, the installed system boots from that disk alone (UEFI, OVMF).
# usage: install_test.sh <work directory> <OVMF code> <OVMF variables template> <qemu cpu>; prints one PASS/FAIL line per check.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
source tools/test/package_cache.sh
work_directory=$1 uefi_code=$2 uefi_variables_template=$3 cpu=$4
INSTALL_TIMEOUT_SECONDS=600
DISK_BYTES=2G
FIRST_FILE_TEXT="written during the installation session"
SECOND_FILE_TEXT="written by the installed system"
PREFORMATTED_VARIANT=nvme          # its disk starts as one whole-disk ext4 volume, which the kernel auto-mounts
REFUSAL_TEXT="the disk holds data, pass --erase to replace it"

tools_directory="$work_directory/install-tools"
if extract_packages "$tools_directory" dosfstools >/dev/null 2>&1; then
    fsck_fat=$(find "$tools_directory" -name fsck.fat -type f | head -1)
else
    fsck_fat=""
fi

# partition_extract <disk> <sector size> <partition number> <output>: the partition's sectors as a sparse file, found in the GPT entry array.
partition_extract() {
    local range
    range=$(python3 - "$1" "$2" "$3" <<'PYTHON'
import struct, sys
path, sector_size, number = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(path, "rb") as disk:
    disk.seek(sector_size)
    header = disk.read(92)
    entries_sector, entry_size = struct.unpack_from("<Q", header, 72)[0], struct.unpack_from("<I", header, 84)[0]
    disk.seek(entries_sector * sector_size + (number - 1) * entry_size)
    first, last = struct.unpack_from("<QQ", disk.read(entry_size), 32)
print(first, last)
PYTHON
    )
    local first=${range% *} last=${range#* }
    dd if="$1" of="$4" bs="$2" skip="$first" count=$((last - first + 1)) conv=sparse status=none
}

# disk_checks <variant> <sector size> <stage>: the host's view of the disk after a power-off (sgdisk reads 512-byte sectors only).
disk_checks() {
    local variant="$1" sector_size="$2" stage="$3" directory="$work_directory/install-$1"
    local disk="$directory/disk.img"
    partition_extract "$disk" "$sector_size" 1 "$directory/esp.img"
    partition_extract "$disk" "$sector_size" 2 "$directory/root.img"
    if [ "$sector_size" -eq 512 ]; then
        if sgdisk -v "$disk" 2>&1 | grep -q "No problems found"; then report PASS "$variant $stage: GPT valid, both headers and entry arrays (sgdisk -v)"; else report FAIL "$variant $stage: GPT valid (sgdisk -v)"; fi
        if sgdisk -p "$disk" | grep -q "EF00" && sgdisk -p "$disk" | grep -q "8304"; then report PASS "$variant $stage: partition types are the EFI System Partition and x86-64 root"; else report FAIL "$variant $stage: partition types"; fi
    fi
    if [ -n "$fsck_fat" ] && "$fsck_fat" -n "$directory/esp.img" >/dev/null 2>&1; then report PASS "$variant $stage: ESP is a clean FAT32 volume (host fsck.fat -n)"; else report FAIL "$variant $stage: ESP is a clean FAT32 volume (host fsck.fat -n)"; fi
    if e2fsck -fn "$directory/root.img" >"$directory/e2fsck-$stage.log" 2>&1; then report PASS "$variant $stage: root is a consistent ext4 volume (host e2fsck -fn)"; else report FAIL "$variant $stage: root is a consistent ext4 volume (host e2fsck -fn)"; tail -5 "$directory/e2fsck-$stage.log"; fi
    if dumpe2fs -h "$directory/root.img" 2>/dev/null | grep -q "Filesystem state: *clean" && ! dumpe2fs -h "$directory/root.img" 2>/dev/null | grep -q needs_recovery; then report PASS "$variant $stage: ext4 marked clean, journal needs no recovery after the orderly power-off"; else report FAIL "$variant $stage: ext4 marked clean, journal needs no recovery"; fi
}

root_file_is() {          # root_file_is <image> <path> <text>
    [ "$(debugfs -R "cat $2" "$1" 2>/dev/null)" = "$3" ]
}

# preformatted_checks <log>: the old volume blocks umount while in use, stops the installer without --erase, then is unmounted.
preformatted_checks() {
    expect_line "$1" "OCARINA-INSTALL-UMOUNT-BUSY-OK" "$PREFORMATTED_VARIANT live: umount2 says EBUSY while the volume is a working directory"
    expect_line "$1" "[installer] FAILED: $REFUSAL_TEXT" "$PREFORMATTED_VARIANT live: the installer refuses a disk with a mounted volume without --erase"
    expect_line "$1" "OCARINA-INSTALL-REFUSES-DATA-OK" "$PREFORMATTED_VARIANT live: the refusing installer exits non-zero"
    expect_line "$1" "[installer] unmounted /mnt/nvme0n1" "$PREFORMATTED_VARIANT live: with --erase the installer unmounts the old volume"
    expect_line "$1" "[ext2] unmounted nvme0n1" "$PREFORMATTED_VARIANT live: ext4 wrote back and freed the volume at umount"
}

# run_variant <name> <sector size> <qemu device arguments...>: two boots on one fresh disk.
run_variant() {
    local variant="$1" sector_size="$2" directory="$work_directory/install-$1"
    shift 2
    mkdir -p "$directory"
    truncate -s "$DISK_BYTES" "$directory/disk.img"
    [ "$variant" = "$PREFORMATTED_VARIANT" ] && mkfs.ext4 -q -F "$directory/disk.img"
    cp "$uefi_variables_template" "$directory/variables.fd"
    local common=(-machine q35 -cpu "$cpu" -smp 2 -m 1G -nic none
        -drive if=pflash,format=raw,readonly=on,file="$uefi_code" -drive if=pflash,format=raw,file="$directory/variables.fd"
        -drive file="$directory/disk.img",if=none,id=target0,format=raw)
    cat >"$directory/live.expected" <<'LINES'
[installer] root ready: ext4
OCARINA-INSTALL-FIRST-BOOT-FILE-OK
[ACPI] entering S5 (power off)
LINES
    boot_until "$directory/live.log" "$INSTALL_TIMEOUT_SECONDS" "$directory/live.expected" -- "${common[@]}" -cdrom ocarina-install-test.iso "$@"
    expect_line "$directory/live.log" "[installer] GPT written on" "$variant live: installer wrote the GPT and the kernel re-read it (BLKRRPART)"
    expect_line "$directory/live.log" "[installer] ESP ready: FAT32, Limine, kernel and boot entry copied" "$variant live: FAT32 ESP formatted, mounted with mount(2), Limine + kernel + config copied"
    expect_line "$directory/live.log" "[installer] root ready: ext4" "$variant live: ext4 root formatted, mounted and the system copied"
    expect_line "$directory/live.log" "OCARINA-INSTALL-INSTALLER-OK" "$variant live: installer exited 0"
    expect_line "$directory/live.log" "OCARINA-INSTALL-FIRST-BOOT-FILE-OK" "$variant live: a file written to the new root and fsynced"
    expect_line "$directory/live.log" "[ACPI] entering S5 (power off)" "$variant live: power-off after the install"
    expect_no_crash "$directory/live.log" "$variant live: no CPU exception"
    [ "$variant" = "$PREFORMATTED_VARIANT" ] && preformatted_checks "$directory/live.log"
    ! grep -aF "[installer] FAILED" "$directory/live.log" | grep -qvF "$REFUSAL_TEXT" && report PASS "$variant live: the boot-time installer service stayed idle without ocarina.install=" || report FAIL "$variant live: the boot-time installer service stayed idle without ocarina.install="
    disk_checks "$variant" "$sector_size" live
    root_file_is "$directory/root.img" /install-first-boot.txt "$FIRST_FILE_TEXT" && report PASS "$variant live: the first-boot file is on the ext4 volume (host debugfs)" || report FAIL "$variant live: the first-boot file is on the ext4 volume (host debugfs)"

    local partuuid
    partuuid=$(grep -ao 'installed: boot with root=PARTUUID=[0-9a-f-]*' "$directory/live.log" | head -1 | sed 's/.*PARTUUID=//')
    cat >"$directory/installed.expected" <<'LINES'
OCARINA-INSTALL-PERSISTENT-FILE-OK
OCARINA-INSTALL-SECOND-BOOT-FILE-OK
[ACPI] entering S5 (power off)
LINES
    boot_until "$directory/installed.log" "$INSTALL_TIMEOUT_SECONDS" "$directory/installed.expected" -- "${common[@]}" "$@"
    expect_line "$directory/installed.log" "[VFS] root on " "$variant installed: the kernel mounted the root partition as /"
    if [ -n "$partuuid" ] && grep -qF "(PARTUUID=$partuuid)" "$directory/installed.log"; then report PASS "$variant installed: root=PARTUUID= from the installer's boot entry picked the partition"; else report FAIL "$variant installed: root=PARTUUID= from the installer's boot entry picked the partition"; fi
    # the install-test service powers off before the splash hands the display to the compositor
    expect_line "$directory/installed.log" "[init] started splash" "$variant installed: init and its services run from the disk"
    expect_line "$directory/installed.log" "OCARINA-INSTALL-PERSISTENT-FILE-OK" "$variant installed: the file written in the live session survived the reboot"
    expect_line "$directory/installed.log" "OCARINA-INSTALL-SECOND-BOOT-FILE-OK" "$variant installed: the installed system writes its root"
    expect_line "$directory/installed.log" "[ACPI] entering S5 (power off)" "$variant installed: power-off"
    expect_no_crash "$directory/installed.log" "$variant installed: no CPU exception"
    disk_checks "$variant" "$sector_size" installed
    root_file_is "$directory/root.img" /install-second-boot.txt "$SECOND_FILE_TEXT" && report PASS "$variant installed: the second-boot file is on the ext4 volume (host debugfs)" || report FAIL "$variant installed: the second-boot file is on the ext4 volume (host debugfs)"
    rm -f "$directory/disk.img" "$directory/esp.img" "$directory/root.img"
}

# run_command_line_variant: the release ISO's boot entry says ocarina.install=/dev/vda, so the installer service installs and powers off alone.
run_command_line_variant() {
    local variant=command-line directory="$work_directory/install-command-line"
    mkdir -p "$directory"
    truncate -s "$DISK_BYTES" "$directory/disk.img"
    cp "$uefi_variables_template" "$directory/variables.fd"
    local common=(-machine q35 -cpu "$cpu" -smp 2 -m 1G -nic none
        -drive if=pflash,format=raw,readonly=on,file="$uefi_code" -drive if=pflash,format=raw,file="$directory/variables.fd"
        -drive file="$directory/disk.img",if=none,id=target0,format=raw -device virtio-blk-pci,drive=target0)
    printf '[installer] installed: boot with root=PARTUUID=\n[ACPI] entering S5 (power off)\n' >"$directory/live.expected"
    boot_until "$directory/live.log" "$INSTALL_TIMEOUT_SECONDS" "$directory/live.expected" -- "${common[@]}" -cdrom ocarina-install-command-line.iso
    expect_line "$directory/live.log" "[installer] installed: boot with root=PARTUUID=" "$variant live: the installer service read ocarina.install= from /proc/cmdline and installed"
    expect_line "$directory/live.log" "[ACPI] entering S5 (power off)" "$variant live: the service powered off after the install"
    expect_no_crash "$directory/live.log" "$variant live: no CPU exception"
    disk_checks "$variant" 512 live
    local partuuid
    partuuid=$(grep -ao 'installed: boot with root=PARTUUID=[0-9a-f-]*' "$directory/live.log" | head -1 | sed 's/.*PARTUUID=//')
    printf '[init] started compositor\n' >"$directory/installed.expected"
    boot_until "$directory/installed.log" "$INSTALL_TIMEOUT_SECONDS" "$directory/installed.expected" -- "${common[@]}"
    if [ -n "$partuuid" ] && grep -qF "(PARTUUID=$partuuid)" "$directory/installed.log"; then report PASS "$variant installed: boots from the disk alone with the installer's PARTUUID"; else report FAIL "$variant installed: boots from the disk alone with the installer's PARTUUID"; fi
    expect_line "$directory/installed.log" "[init] started compositor" "$variant installed: init and its services run from the disk"
    rm -f "$directory/disk.img" "$directory/esp.img" "$directory/root.img"
}

run_variant virtio-blk 512 -device virtio-blk-pci,drive=target0 >"$work_directory/install-virtio-blk.report" 2>&1 &
run_variant nvme 512 -device nvme,serial=install0,drive=target0 >"$work_directory/install-nvme.report" 2>&1 &
run_variant nvme-4kn 4096 -device nvme,serial=install1,drive=target0,logical_block_size=4096,physical_block_size=4096 >"$work_directory/install-nvme-4kn.report" 2>&1 &
run_command_line_variant >"$work_directory/install-command-line.report" 2>&1 &
wait
cat "$work_directory/install-virtio-blk.report" "$work_directory/install-nvme.report" "$work_directory/install-nvme-4kn.report" "$work_directory/install-command-line.report"
