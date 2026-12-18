#!/usr/bin/env bash
# make test step 28 (docs/testing.md): storage hot-unplug and request queues under QEMU, one PASS/FAIL line per check.
# Usage: storage_test.sh <work directory> <QEMU CPU model>. Needs ocarina-test.iso.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
directory="$1/storage"
cpu="$2"
BOOT_TIMEOUT_SECONDS=480
QMP_TIMEOUT_SECONDS=60
log="$directory/storage.log"
checks=(
    "OCARINA-STORAGE-REMOVAL-OK|H24: a mounted USB disk is unplugged and another disk takes its slot (sdb, 8:16); the old raw node, file, fsync and new file all fail, the new disk reads back unchanged"
)
mkdir -p "$directory"
if ! bash tools/test/storage/make_storage_disks.sh "$directory" >"$directory/disks.log" 2>&1; then
    report FAIL "storage test disks (tools/test/storage/make_storage_disks.sh)"
    tail -5 "$directory/disks.log"
    exit 1
fi
printf '%s\n' "${checks[@]%%|*}" "OCARINA-STORAGE-TEST-DONE" >"$directory/expected"
{
    qmp_when_ready "$log" "$directory/qmp.socket" "OCARINA-STORAGE-UNPLUG-READY" '{"execute": "device_del", "arguments": {"id": "storageusb"}}'
    qmp_when_ready "$log" "$directory/qmp.socket" "[USB-storage] sdb removed" \
        '{"execute": "device_add", "arguments": {"driver": "usb-storage", "bus": "xhci.0", "drive": "storagenew", "id": "storageusbnew"}}'
} &
monitor=$!
boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$directory/expected" -- \
    -machine q35 -cpu "$cpu" -smp 2 -m 512M -nic none -cdrom ocarina-test.iso -qmp unix:"$directory/qmp.socket",server,nowait \
    -drive file="$directory/storage.img",if=none,id=storage0,format=raw -device ide-hd,drive=storage0,bus=ide.0 \
    -device qemu-xhci,id=xhci \
    -drive file="$directory/storage-old.img",if=none,id=storageold,format=raw -device usb-storage,bus=xhci.0,drive=storageold,id=storageusb \
    -drive file="$directory/storage-new.img",if=none,id=storagenew,format=raw
if ! grep -Fq 'OCARINA-STORAGE-TEST-DONE' "$log"; then
    kill "$monitor" 2>/dev/null || true
    report FAIL "storage guest did not complete"
    tail -n 4 "$log.qemu"
fi
wait "$monitor" || report FAIL "storage hotplug monitor"
for check in "${checks[@]}"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
if cmp -s "$directory/storage-new.img" "$directory/storage-new.pristine"; then report PASS "H24: host: the disk plugged into the freed slot is byte-identical after the boot"
else report FAIL "H24: host: the disk plugged into the freed slot is byte-identical after the boot"; fi
expect_no_crash "$log" "no CPU exception (storage)"
grep -aE 'OCARINA-STORAGE-[A-Z-]+-FAIL' "$log" | sed 's/^/        /'
[ "$failures" -eq 0 ]
