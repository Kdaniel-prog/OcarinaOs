#!/usr/bin/env bash
# make test step 30 (docs/drivers/sleep.md): S3 and s2idle on q35 with 4 CPUs, woken by the RTC alarm, QMP system_wakeup,
# a USB key and the power button; after every cycle the guest checks four disks, two NICs, every CPU and ALSA playback.
# Usage: system_sleep.sh <work directory> <QEMU CPU model>. Needs ocarina.iso (make iso).
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
directory="$1/sleep"
cpu="$2"
BOOT_TIMEOUT_SECONDS=420
log="$directory/sleep.log"
disks=(vda sda sdb nvme)
checks=(
    "OCARINA-SLEEP-BASELINE-OK|/sys/power/state 'freeze mem', mem_sleep 's2idle [deep]', disks, ping, CPUs and audio before sleeping"
    "OCARINA-SLEEP-S3-RTC-OK|S3 woken by the RTC alarm (wakealarm +4): virtio-blk, AHCI, USB and NVMe write+read, virtio-net and e1000e ping, 4 CPUs online, HDA and virtio-snd playback"
    "OCARINA-SLEEP-S3-RTC-AGAIN-OK|a second S3 cycle woken by the RTC alarm, the same checks"
    "OCARINA-SLEEP-TIMER-OK|a sleep armed on CPU 3 before S3 ends after the CPU went offline and came back"
    "OCARINA-SLEEP-S3-QMP-OK|S3 woken by QMP system_wakeup, the same checks"
    "OCARINA-SLEEP-USB-HOTPLUG-OK|H11: a USB disk attached during S3 is enumerated after the xHCI resume"
    "OCARINA-SLEEP-S2IDLE-RTC-OK|s2idle woken by the RTC alarm interrupt, the same checks"
    "OCARINA-SLEEP-S2IDLE-KEY-OK|s2idle woken by a USB keyboard key press, the same checks"
    "OCARINA-SLEEP-S2IDLE-BUTTON-OK|s2idle woken by the ACPI power button (no power-off), the same checks"
    "OCARINA-SYSTEM-SLEEP-OK|every sleep cycle passed"
)
mkdir -p "$directory"
rm -rf "$directory/tree"
cp -r iso "$directory/tree"
printf 'command=/boot/busybox sh /boot/check-sleep\n' >"$directory/tree/services/check-sleep"
cp tools/test/hardware/system_sleep_guest.sh "$directory/tree/userspace/check-sleep"
if ! make -s -f - WORK="$directory" sleep-image >"$directory/image.log" 2>&1 <<'MAKE'
include Makefile
sleep-image:
	$(call iso_add_module,$(WORK)/tree,/userspace/busybox,/boot/busybox)
	$(call iso_add_module,$(WORK)/tree,/userspace/check-sleep,/boot/check-sleep)
	$(call iso_add_module,$(WORK)/tree,/services/check-sleep,/etc/ocarina/services/check-sleep)
	$(call iso_create,$(WORK)/tree,$(WORK)/sleep.iso)
MAKE
then
    report FAIL "sleep test ISO (see $directory/image.log)"
    exit 1
fi
rm -rf "$directory/tree"
for disk in "${disks[@]}"; do truncate -s 16M "$directory/$disk.img"; done
printf HOTADD >"$directory/hotplug.img"
truncate -s 16M "$directory/hotplug.img"
printf '%s\n' "${checks[@]%%|*}" >"$directory/expected"
# Each action waits for the guest's line, then (S3) for QEMU's suspended state or (s2idle) for the kernel's own line.
python3 - "$log" "$directory/qmp.socket" "$directory/screen.ppm" "$BOOT_TIMEOUT_SECONDS" <<'PYTHON' &
import json, os, socket, sys, time
log, socket_path, screen, timeout = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
deadline = time.time() + timeout
key = lambda down: {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "a"}}}
actions = [
    ("OCARINA-SLEEP-ENTER-S3-QMP", "suspended", [
        {"execute": "device_add", "arguments": {"driver": "usb-storage", "bus": "xhci.0", "drive": "hotplug", "id": "hotplugusb"}},
        {"execute": "system_wakeup"}]),
    ("OCARINA-SLEEP-ENTER-S2IDLE-KEY", "[sleep] entering s2idle", [
        {"execute": "input-send-event", "arguments": {"events": [key(True)]}},
        {"execute": "input-send-event", "arguments": {"events": [key(False)]}}]),
    ("OCARINA-SLEEP-ENTER-S2IDLE-BUTTON", "[sleep] entering s2idle", [{"execute": "system_powerdown"}]),
    ("OCARINA-SLEEP-SCREEN", None, [{"execute": "screendump", "arguments": {"filename": screen}}]),
]
def text():
    try:
        with open(log, "rb") as handle: return handle.read().decode("latin-1")
    except OSError: return ""
def wait_for(condition):
    while time.time() < deadline:
        if condition(): return True
        if any(stop in text() for stop in ("[EXCEPTION]", "PANIC", "OCARINA-SLEEP-FAIL")): return False
        time.sleep(0.3)
    return False
if not wait_for(lambda: os.path.exists(socket_path)): sys.exit(1)
connection = socket.socket(socket.AF_UNIX)
connection.connect(socket_path)
stream = connection.makefile("rw")
stream.readline()
def command(request):
    stream.write(json.dumps(request) + "\n"); stream.flush()
    while True:
        reply = json.loads(stream.readline())
        if "event" not in reply: return reply
command({"execute": "qmp_capabilities"})
for marker, state, requests in actions:
    if not wait_for(lambda: marker in text()): sys.exit(1)
    offset = text().index(marker)
    if state == "suspended" and not wait_for(lambda: command({"execute": "query-status"})["return"]["status"] == "suspended"): sys.exit(1)
    if state and state != "suspended" and not wait_for(lambda: state in text()[offset:]): sys.exit(1)
    for request in requests: command(request)
PYTHON
monitor=$!
STOP_PATTERN="OCARINA-SLEEP-FAIL|check-sleep exited with status [1-9]|$CRASH_PATTERN" boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$directory/expected" -- \
    -machine q35 -cpu "$cpu" -smp 4 -m 1G -global ICH9-LPC.disable_s3=0 -cdrom "$directory/sleep.iso" \
    -qmp unix:"$directory/qmp.socket",server,nowait \
    -netdev user,id=network0 -device virtio-net-pci,netdev=network0 \
    -netdev user,id=network1,net=10.0.3.0/24 -device e1000e,netdev=network1 \
    -drive file="$directory/vda.img",if=none,id=disk0,format=raw -device virtio-blk-pci,drive=disk0 \
    -drive file="$directory/sda.img",if=none,id=disk1,format=raw -device ide-hd,drive=disk1,bus=ide.0 \
    -drive file="$directory/nvme.img",if=none,id=disk2,format=raw -device nvme,serial=sleep,drive=disk2 \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 \
    -drive file="$directory/sdb.img",if=none,id=disk3,format=raw -device usb-storage,bus=xhci.0,drive=disk3 \
    -drive file="$directory/hotplug.img",if=none,id=hotplug,format=raw \
    -audiodev none,id=audio0 -device intel-hda -device hda-duplex,audiodev=audio0 -device virtio-sound-pci,audiodev=audio0
wait "$monitor" || report FAIL "QMP monitor: a guest line or the suspended state never came"
for check in "${checks[@]}"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
expect_line_count "$log" "[sleep] resumed from S3" 3 "three S3 resumes in the kernel log"
expect_line_count "$log" "[sleep] resumed from s2idle" 3 "three s2idle resumes in the kernel log"
if grep -qE 'did not come back online|not restored after sleep|\[PM\].*failed|resume failed' "$log"; then report FAIL "no CPU or device failed to resume"
else report PASS "no CPU or device failed to resume"; fi
# The last cycle's marker reached every disk image.
for disk in "${disks[@]}"; do
    if [ "$(dd if="$directory/$disk.img" bs=512 skip=8 count=1 2>/dev/null | head -c 9)" = SLEEP0006 ]; then report PASS "host: $disk.img holds the marker written after the last resume"
    else report FAIL "host: $disk.img holds the marker written after the last resume"; fi
done
# A scanned-out frame after three S3 cycles: the screenshot is not one flat colour.
if [ -s "$directory/screen.ppm" ] && [ "$(tail -c +17 "$directory/screen.ppm" | od -An -v -tx1 -w3 | sort -u | head -2 | wc -l)" -ge 2 ]; then
    report PASS "display scans out the desktop after the resumes (QMP screendump)"
else report FAIL "display scans out the desktop after the resumes (QMP screendump)"; fi
expect_no_crash "$log" "no CPU exception (system sleep)"
grep -a 'OCARINA-SLEEP-FAIL' "$log" | sed 's/^/        /'
[ "$failures" -eq 0 ]
