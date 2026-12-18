#!/usr/bin/env bash
# make test step 30 (docs/testing.md): request queues on NCQ SATA, non-NCQ SATA (libata.force) and per-CPU NVMe queues with -smp 4:
# concurrent reads and writes, an injected NCQ read error, io-timeout-fail timeouts, data checked against the host images.
# Usage: block_queue_test.sh <work directory> <QEMU CPU model>. Needs ocarina-block-test.iso.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
directory="$1/block-queue"
cpu="$2"
BOOT_TIMEOUT_SECONDS=480
log="$directory/block.log"
error_sector=$((56 * 2048 + 300))   # inside the guest's ERROR_REGION_OFFSET (block_queue_test.c)
throttle_bytes_per_second=$((4 * 1024 * 1024))   # QEMU holds requests back long enough for 16 to queue even on a loaded host
checks=(
    "[AHCI] port 1: 32 NCQ slots|H26: the SATA disk runs NCQ with 32 slots (CAP.NCS and IDENTIFY word 75)"
    "[AHCI] port 3: NCQ turned off by libata.force|H26: libata.force=4:noncq falls back to one command at a time"
    "[AHCI] port 1: 16 NCQ commands in flight|H26: READ/WRITE FPDMA QUEUED keep 16 commands in flight at once"
    "[AHCI] port 1: NCQ commands completed out of order|H26: NCQ commands complete out of order"
    "[block] nvme0n1: 2 requests in flight|H25: NVMe requests overlap on the disk's queue"
    "[NVMe] controller 0: 4 I/O queue pairs of 32 entries, one MSI-X vector per queue|H28: one I/O queue pair and MSI-X vector per CPU"
    "[NVMe] controller 0: I/O queue 4 in use, submitted on CPU 3|H28: the fourth CPU submits on its own queue"
    "[NVMe] controller 0: I/O queue 4 interrupts on CPU 3|H28: the fourth queue's MSI-X vector interrupts its own CPU"
    "[NVMe] controller 0: I/O queue 1 wrapped, entries: 32|H28: the queues wrap (the phase bit flips)"
    "[AHCI] port 1: device error, status 0x|H26: the injected read error stops the NCQ queue"
    "[AHCI] port 1: NCQ error, reading log page 10h|H26: NCQ error handling reads log page 10h"
    "[AHCI] port 1: log page 10h unavailable|H26: QEMU has no log page 10h, so the link is reset"
    "[AHCI] port 1: COMRESET|H26: COMRESET cancels the outstanding NCQ commands"
    "OCARINA-BLOCK-NCQ-ERROR-OK|H26: every command of the failed queue is retried and reads the right data"
    "[AHCI] port 1: io-timeout-fail: a command is not issued|H26: io-timeout-fail drops one NCQ command"
    "[AHCI] port 1: command timed out|H26: the dropped NCQ command times out after queue/io_timeout"
    "OCARINA-BLOCK-TIMEOUT-SATA-NCQ-OK|H26: the timed-out NCQ slot is recovered and its data read"
    "[AHCI] port 3: command timed out|H26: a timed-out command on the non-NCQ port is recovered"
    "OCARINA-BLOCK-TIMEOUT-SATA-PLAIN-OK|H26: the non-NCQ port reads on after the timeout"
    "[NVMe] command timed out, resetting the controller|H28: a timed-out NVMe command resets the controller"
    "[NVMe] controller reset done, queues rebuilt|H28: the reset rebuilds every per-CPU queue"
    "OCARINA-BLOCK-TIMEOUT-NVME-OK|H28: the command retried after the reset reads the right data"
    "OCARINA-BLOCK-SINGLE-DISK-READ-OK|H25: reads on each disk alone (16 threads) match the host pattern"
    "OCARINA-BLOCK-READ-OK|H25: concurrent reads on three disks (48 threads on 4 CPUs) match the host pattern"
    "OCARINA-BLOCK-WRITE-OK|H25: concurrent writes, flush and read-back on three disks"
    "OCARINA-BLOCK-QUEUE-DEPTH-OK|H26: /sys/block/sdX/device/queue_depth reads 32 and 1, turns NCQ off and on, refuses 33"
)
mkdir -p "$directory"
if ! bash tools/test/storage/make_block_disks.sh "$directory" queue >"$directory/disks.log" 2>&1; then
    report FAIL "block queue test disks (tools/test/storage/make_block_disks.sh)"
    tail -5 "$directory/disks.log"
    exit 1
fi
printf '%s\n' "${checks[@]%%|*}" "OCARINA-BLOCK-TEST-DONE" >"$directory/expected"
boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$directory/expected" -- \
    -machine q35 -cpu "$cpu" -smp 4 -m 1G -nic none -cdrom ocarina-block-test.iso \
    -drive file="$directory/boot.img",if=none,id=boot,format=raw -device ide-hd,drive=boot,bus=ide.0 \
    -object throttle-group,id=slow,x-bps-total=$throttle_bytes_per_second \
    -blockdev driver=throttle,node-name=ncq,throttle-group=slow,file.driver=raw,file.file.driver=blkdebug,file.file.image.driver=file,file.file.image.filename="$directory/sata-ncq.img",file.file.inject-error.0.event=read_aio,file.file.inject-error.0.errno=5,file.file.inject-error.0.sector=$error_sector,file.file.inject-error.0.once=on \
    -device ide-hd,drive=ncq,bus=ide.1 \
    -drive file="$directory/sata-plain.img",if=none,id=plain,format=raw -device ide-hd,drive=plain,bus=ide.3 \
    -drive file="$directory/nvme.img",if=none,id=nvme,format=raw -device nvme,serial=ocarinablock,drive=nvme
if ! grep -Fq 'OCARINA-BLOCK-TEST-DONE' "$log"; then
    report FAIL "block queue guest did not complete"
    tail -n 4 "$log.qemu"
fi
for check in "${checks[@]}"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
for disk in sata-ncq sata-plain nvme; do
    if "$directory/block-tool" verify "$directory/$disk.img" $((64 * 1024 * 1024)) 2>"$directory/$disk.verify"; then
        report PASS "H25: host: $disk.img holds the guest's writes and the untouched pattern"
    else
        report FAIL "H25: host: $disk.img holds the guest's writes and the untouched pattern"
        sed 's/^/        /' "$directory/$disk.verify"
    fi
done
grep -aE 'OCARINA-BLOCK-[A-Z-]+-FAIL|^timeout |^queue_depth|^throughput |requests in flight|NCQ commands in flight' "$log" | sed 's/^/        /'
expect_no_crash "$log" "no CPU exception (block queues)"
[ "$failures" -eq 0 ]
