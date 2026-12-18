#!/usr/bin/env bash
# Run after make iso. All test writes go to a disposable sparse image in QEMU.
set -eu
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
disk="$work/usb.raw"
truncate -s 3T "$disk"
printf 'ocarina-usb-low' > "$work/low"
dd if="$work/low" of="$disk" conv=notrunc status=none
printf 'ocarina-usb-high' | dd of="$disk" bs=512 seek=4294967296 conv=notrunc status=none
cp -r iso "$work/tree"
printf 'command=/boot/busybox sh /boot/check-usb\n' > "$work/tree/services/check-usb"
cat > "$work/tree/userspace/check-usb" <<'GUEST'
set -e
disk=/dev/sda
while [ ! -e "$disk" ]; do /boot/busybox sleep 1; done
read_marker() {
    /boot/busybox dd if="$disk" bs=512 skip="$1" count=1 2>/dev/null | /boot/busybox head -c "$2"
}
[ "$(read_marker 0 15)" = ocarina-usb-low ]
[ "$(read_marker 4294967296 16)" = ocarina-usb-high ]
printf 'ocarina-usb-pass' | /boot/busybox dd of="$disk" bs=512 seek=4294967296 conv=notrunc
[ "$(read_marker 4294967296 16)" = ocarina-usb-pass ]
[ "$(read_marker 0 15)" = ocarina-usb-low ]
exec 3< "$disk"
echo OCARINA-USB-UNPLUG
while [ -e "$disk" ]; do /boot/busybox sleep 1; done
if /boot/busybox dd bs=512 count=1 of=/dev/null <&3; then exit 1; fi
echo OCARINA-USB-LARGE-OK
GUEST
make -s -f - WORK="$work" test-image <<'MAKE'
include Makefile
test-image:
	$(call iso_add_module,$(WORK)/tree,/userspace/busybox,/boot/busybox)
	$(call iso_add_module,$(WORK)/tree,/userspace/check-usb,/boot/check-usb)
	$(call iso_add_module,$(WORK)/tree,/services/check-usb,/etc/ocarina/services/check-usb)
	$(call iso_create,$(WORK)/tree,$(WORK)/test.iso)
MAKE
printf '%s\n' '6442450944 sectors of 512 bytes' 'OCARINA-USB-LARGE-OK' > "$work/expected"
python3 - "$work" <<'PYTHON' &
import json, socket, sys, time
from pathlib import Path

directory = Path(sys.argv[1])
serial = directory / 'serial'
deadline = time.monotonic() + 45
while not (serial.exists() and b'OCARINA-USB-UNPLUG' in serial.read_bytes()):
    if time.monotonic() >= deadline or (serial.exists() and b'check-usb exited' in serial.read_bytes()):
        sys.exit('Guest did not reach USB unplug')
    time.sleep(0.2)
with socket.socket(socket.AF_UNIX) as monitor:
    monitor.settimeout(5)
    monitor.connect(str(directory / 'qmp'))
    replies = monitor.makefile('rb')
    for command in [{'execute': 'qmp_capabilities'}, {'execute': 'device_del', 'arguments': {'id': 'usbdisk'}}]:
        monitor.sendall(json.dumps(command).encode() + b'\n')
        while True:
            response = json.loads(replies.readline())
            if 'error' in response:
                sys.exit(str(response))
            if 'return' in response:
                break
PYTHON
unplug=$!
STOP_PATTERN="check-usb exited with status [1-9]|$CRASH_PATTERN" boot_until "$work/serial" 45 "$work/expected" -- -machine q35 -m 512M -nic none -cdrom "$work/test.iso" \
    -qmp unix:"$work/qmp",server,nowait -device qemu-xhci,id=xhci -drive file="$disk",if=none,id=storage,format=raw -device usb-storage,bus=xhci.0,drive=storage,id=usbdisk
if ! wait "$unplug" || ! grep -Fq '[USB-storage] sda: 6442450944 sectors of 512 bytes' "$work/serial" ||
   ! grep -Fq 'OCARINA-USB-LARGE-OK' "$work/serial" || grep -Eq "$CRASH_PATTERN" "$work/serial" ||
   ! cmp -n 15 "$work/low" "$disk" || [ "$(dd if="$disk" bs=512 skip=4294967296 count=1 status=none | head -c 16)" != ocarina-usb-pass ]; then
    grep -E 'USB-storage|check-usb|EXCEPTION|PANIC|OCARINA-USB|busybox' "$work/serial" || true
    tail -n 10 "$work/serial" "$work/serial.qemu"
    exit 1
fi
echo 'PASS USB 3 TiB capacity and read/write above the 32-bit LBA limit, hot-unplug and stale descriptor rejection'
