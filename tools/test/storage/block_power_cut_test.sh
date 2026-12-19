#!/usr/bin/env bash
# make test step 31 (docs/testing.md): a power cut (SIGKILL of QEMU) while NCQ SATA and NVMe write data, flush, then a commit record;
# every record a commit sector names must have its data on the image. Usage: block_power_cut_test.sh <work directory> <QEMU CPU model>.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
directory="$1/block-power-cut"
cpu="$2"
BOOT_TIMEOUT_SECONDS=480
CUT_AFTER_RECORDS=1000
log="$directory/power-cut.log"
mkdir -p "$directory"
if ! bash tools/test/storage/make_block_disks.sh "$directory" power-cut >"$directory/disks.log" 2>&1; then
    report FAIL "power cut test disks (tools/test/storage/make_block_disks.sh)"
    tail -5 "$directory/disks.log"
    exit 1
fi
: >"$log"
qemu-system-x86_64 -machine q35 -cpu "$cpu" -smp 4 -m 1G -nic none -cdrom ocarina-block-test.iso -display none -no-reboot \
    -drive file="$directory/boot.img",if=none,id=boot,format=raw -device ide-hd,drive=boot,bus=ide.0 \
    -drive file="$directory/power-sata.img",if=none,id=sata,format=raw -device ide-hd,drive=sata,bus=ide.1 \
    -drive file="$directory/power-nvme.img",if=none,id=nvme,format=raw -device nvme,serial=ocarinapower,drive=nvme \
    -serial file:"$log" >"$log.qemu" 2>&1 &
qemu_process=$!
deadline=$((SECONDS + BOOT_TIMEOUT_SECONDS))
until grep -qF "OCARINA-POWER-CUT-COMMIT sdb $CUT_AFTER_RECORDS" "$log" && grep -qF "OCARINA-POWER-CUT-COMMIT nvme0n1 $CUT_AFTER_RECORDS" "$log"; do
    if ! kill -0 "$qemu_process" 2>/dev/null || [ "$SECONDS" -ge "$deadline" ] || grep -qE "$CRASH_PATTERN|OCARINA-POWER-CUT-.*-FAIL" "$log"; then break; fi
    sleep 0.2
done
kill -KILL "$qemu_process" 2>/dev/null
wait "$qemu_process" 2>/dev/null
if grep -qF "OCARINA-POWER-CUT-COMMIT nvme0n1 $CUT_AFTER_RECORDS" "$log" && grep -qF "OCARINA-POWER-CUT-COMMIT sdb $CUT_AFTER_RECORDS" "$log" &&
    ! grep -qF "OCARINA-POWER-CUT-UNCUT" "$log"; then
    report PASS "H25: power cut: QEMU is killed with SIGKILL while both disks still write"
else
    report FAIL "H25: power cut: QEMU is killed with SIGKILL while both disks still write"
    grep -aE 'OCARINA-POWER-CUT-.*-FAIL' "$log" | sed 's/^/        /'
    tail -n 4 "$log.qemu"
fi
for disk in sata nvme; do
    if "$directory/block-tool" verify-power-cut "$directory/power-$disk.img" >"$directory/$disk.verify" 2>&1; then
        report PASS "H25: power cut on $disk: every committed record's data is on the image (flush before commit)"
    else
        report FAIL "H25: power cut on $disk: every committed record's data is on the image (flush before commit)"
    fi
    sed 's/^/        /' "$directory/$disk.verify"
done
expect_no_crash "$log" "no CPU exception (power cut)"
[ "$failures" -eq 0 ]
