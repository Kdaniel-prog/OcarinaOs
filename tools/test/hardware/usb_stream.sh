#!/usr/bin/env bash
# Run after make iso. QEMU usb-audio provides an isochronous OUT endpoint.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
BOOT_TIMEOUT_SECONDS=40
QMP_TIMEOUT_SECONDS=8
log="$work/serial"
make iso-usb-stream-self-test >"$work/build" 2>&1 || { tail -5 "$work/build"; exit 1; }
echo '[USB] stream self-test passed' > "$work/expected"
qmp_when_ready "$log" "$work/control" 'streaming, unplug the device now' '{"execute":"device_del","arguments":{"id":"headset"}}' &
monitor=$!
STOP_PATTERN="stream self-test FAILED|$CRASH_PATTERN" boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$work/expected" -- \
    -machine q35 -m 512M -nic none -cdrom ocarina-usb-stream-self-test.iso \
    -qmp unix:"$work/control",server,nowait -device qemu-xhci,id=xhci -audiodev none,id=silent \
    -device usb-audio,id=headset,bus=xhci.0,audiodev=silent
if ! grep -Fq '[USB] stream self-test passed' "$log" || grep -Eq "$CRASH_PATTERN" "$log"; then
    kill "$monitor" 2>/dev/null || true
    grep -Ei 'stream|usb|xhci|exception|panic' "$log" | tail -18
    tail -4 "$log.qemu"
    exit 1
fi
wait "$monitor" || exit 1
grep 'stream self-test' "$log"
