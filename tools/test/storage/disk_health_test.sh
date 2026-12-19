#!/usr/bin/env bash
# make test step 33 (docs/testing.md): disk health like smartctl and nvme-cli read it: SMART through SG_IO and HDIO_DRIVE_CMD on
# AHCI, the NVMe health log through NVME_IOCTL_ADMIN_CMD, a critical warning set over QMP; write commands are refused.
# Usage: disk_health_test.sh <work directory> <QEMU CPU model>. Needs ocarina-block-test.iso.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
directory="$1/disk-health"
cpu="$2"
BOOT_TIMEOUT_SECONDS=300
QMP_TIMEOUT_SECONDS=60
log="$directory/health.log"
checks=(
    "OCARINA-HEALTH-INQUIRY-OK|H29: SG_IO INQUIRY names vendor ATA and the model (libata SAT)"
    "OCARINA-HEALTH-ATA-IDENTIFY-OK|H29: ATA PASS-THROUGH (16) IDENTIFY DEVICE"
    "OCARINA-HEALTH-SMART-STATUS-OK|H29: SMART RETURN STATUS with the ATA status return descriptor (CK_COND)"
    "OCARINA-HEALTH-SMART-DATA-OK|H29: SMART READ DATA: checksum and the QEMU temperature attribute 190"
    "OCARINA-HEALTH-SMART-THRESHOLDS-OK|H29: SMART READ THRESHOLDS"
    "OCARINA-HEALTH-SMART-WRITE-REFUSED-OK|H29: SMART ENABLE (a state change) is refused with ILLEGAL REQUEST"
    "OCARINA-HEALTH-HDIO-SMART-DATA-OK|H29: HDIO_DRIVE_CMD SMART READ DATA matches SG_IO"
    "OCARINA-HEALTH-HDIO-STATUS-OK|H29: HDIO_DRIVE_CMD SMART status, SET FEATURES refused with EPERM"
    "OCARINA-HEALTH-SATA-NO-NVME-IOCTL-OK|H29: NVME_IOCTL_ID on a SATA disk is ENOTTY"
    "OCARINA-HEALTH-NVME-ID-OK|H29: NVME_IOCTL_ID returns namespace 1"
    "OCARINA-HEALTH-NVME-IDENTIFY-OK|H29: NVME_IOCTL_ADMIN_CMD Identify Controller"
    "OCARINA-HEALTH-NVME-HEALTH-OK|H29: SMART / Health Information log: temperature, no warning"
    "OCARINA-HEALTH-NVME-WRITE-REFUSED-OK|H29: Set Features through NVME_IOCTL_ADMIN_CMD is refused with EPERM"
    "OCARINA-HEALTH-NVME-WARNING-OK|H29: the critical warning set over QMP shows in the health log"
    "OCARINA-HEALTH-NVME-NO-SG-IO-OK|H29: SG_IO on an NVMe namespace is ENOTTY"
)
mkdir -p "$directory"
if ! bash tools/test/storage/make_block_disks.sh "$directory" health >"$directory/disks.log" 2>&1; then
    report FAIL "disk health test disks (tools/test/storage/make_block_disks.sh)"
    tail -5 "$directory/disks.log"
    exit 1
fi
printf '%s\n' "${checks[@]%%|*}" "OCARINA-HEALTH-TEST-DONE" >"$directory/expected"
qmp_when_ready "$log" "$directory/qmp.socket" "OCARINA-HEALTH-NVME-READY" \
    '{"execute": "qom-set", "arguments": {"path": "/machine/peripheral/healthnvme", "property": "smart_critical_warning", "value": 2}}' &
monitor=$!
boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$directory/expected" -- \
    -machine q35 -cpu "$cpu" -smp 2 -m 512M -nic none -cdrom ocarina-block-test.iso -qmp unix:"$directory/qmp.socket",server,nowait \
    -drive file="$directory/boot.img",if=none,id=boot,format=raw -device ide-hd,drive=boot,bus=ide.0 \
    -drive file="$directory/health-sata.img",if=none,id=sata,format=raw -device ide-hd,drive=sata,bus=ide.1 \
    -drive file="$directory/health-nvme.img",if=none,id=nvme,format=raw -device nvme,serial=ocarinahealth,drive=nvme,id=healthnvme
if ! grep -Fq 'OCARINA-HEALTH-TEST-DONE' "$log"; then
    kill "$monitor" 2>/dev/null || true
    report FAIL "disk health guest did not complete"
    tail -n 4 "$log.qemu"
fi
wait "$monitor" || report FAIL "disk health QMP monitor"
for check in "${checks[@]}"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
grep -aE 'OCARINA-HEALTH-[A-Z-]+-FAIL|^SMART attribute|^NVMe health log' "$log" | sed 's/^/        /'
expect_no_crash "$log" "no CPU exception (disk health)"
rm -f "$directory"/*.img
[ "$failures" -eq 0 ]
