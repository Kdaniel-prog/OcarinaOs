#!/usr/bin/env bash
# make test step 31: usb-redir UVC cameras through V4L2, unplugged while streaming (docs/drivers/camera.md "Proof").
# Usage: webcam.sh <work directory> <QEMU CPU model>. Needs ocarina-test.iso and a QEMU with usb-redir, else SKIP.
set -u
cd "$(dirname "$0")/../../../.."
source tools/test/boot_helpers.sh
directory="$1/webcam"
cpu="$2"
BOOT_TIMEOUT_SECONDS=300
QMP_TIMEOUT_SECONDS=60
personalities=(uvc-camera-isochronous uvc-camera-bulk uvc-camera-invalid)
mkdir -p "$directory/root"

redirect_qemu=""
for candidate in qemu-system-x86_64 /usr/bin/qemu-system-x86_64; do
    if command -v "$candidate" >/dev/null && "$candidate" -device help 2>/dev/null | grep -q '"usb-redir"'; then redirect_qemu=$candidate; break; fi
done
if [ -z "$redirect_qemu" ]; then
    report SKIP "UVC cameras over usb-redir: no QEMU with usb-redir (install qemu-system-x86 from the distribution)"
    exit 0
fi
if ! gcc -static -O2 -pthread -o "$directory/root/ocarina-autostart" tools/test/hardware/usb/v4l2_test.c >"$directory/build.log" 2>&1 \
    || ! /usr/sbin/mkfs.ext4 -q -F -d "$directory/root" "$directory/disk.img" 16M >>"$directory/build.log" 2>&1; then
    report FAIL "webcam test disk (tools/test/hardware/usb/v4l2_test.c)"
    tail -5 "$directory/build.log"
    exit 1
fi

guest_checks=(
    "[V4L2] video0: UvcCamera|the first camera is /dev/video0 with its product string as card name"
    "OCARINA-V4L2-ISOCHRONOUS-QUERYCAP-OK|isochronous: QUERYCAP names uvcvideo, the card and the USB bus path"
    "OCARINA-V4L2-ISOCHRONOUS-FORMATS-OK|isochronous: ENUM_FMT YUYV and MJPEG, two frame sizes, 30 and 15 frames per second"
    "OCARINA-V4L2-ISOCHRONOUS-FORMAT-OK|isochronous: TRY_FMT rounds to the nearest size, S_FMT and S_PARM negotiate through probe"
    "OCARINA-V4L2-ISOCHRONOUS-CONTROLS-OK|isochronous: processing-unit controls listed in id order, clamped, set and read back"
    "OCARINA-V4L2-ISOCHRONOUS-STREAM-YUYV-160-OK|isochronous: 160x120 YUYV frames arrive whole and in order (alternate setting 1)"
    "OCARINA-V4L2-ISOCHRONOUS-STREAM-YUYV-320-OK|isochronous: 320x240 YUYV frames on the high-bandwidth alternate setting 3"
    "OCARINA-V4L2-ISOCHRONOUS-STREAM-MJPEG-OK|isochronous: MJPEG frames from SOI to EOI"
    "OCARINA-V4L2-ISOCHRONOUS-EXPBUF-OK|isochronous: EXPBUF dma-buf maps the same frame and outlives REQBUFS 0"
    "OCARINA-V4L2-ISOCHRONOUS-OWNER-OK|isochronous: a second open file gets EBUSY on the owner's queue"
    "OCARINA-V4L2-ISOCHRONOUS-RACE-OK|isochronous: streaming while three threads set controls, QUERYBUF, mmap and poll (lock-free file)"
    "OCARINA-V4L2-BULK-QUERYCAP-OK|bulk: QUERYCAP"
    "OCARINA-V4L2-BULK-FORMATS-OK|bulk: formats, frame sizes and intervals"
    "OCARINA-V4L2-BULK-FORMAT-OK|bulk: format and frame rate negotiation"
    "OCARINA-V4L2-BULK-CONTROLS-OK|bulk: controls"
    "OCARINA-V4L2-BULK-STREAM-YUYV-160-OK|bulk: 160x120 YUYV frames from payloads that span transfers"
    "OCARINA-V4L2-BULK-STREAM-YUYV-320-OK|bulk: 320x240 YUYV frames"
    "OCARINA-V4L2-BULK-STREAM-MJPEG-OK|bulk: MJPEG frames"
    "OCARINA-V4L2-BULK-EXPBUF-OK|bulk: dma-buf export"
    "OCARINA-V4L2-BULK-OWNER-OK|bulk: queue owner"
    "OCARINA-V4L2-BULK-RACE-OK|bulk: streaming with three threads on the same file"
    "OCARINA-V4L2-INVALID-FORMATS-OK|malformed descriptors: the frame without a size is skipped, the camera still works"
    "OCARINA-V4L2-ISOCHRONOUS-UNPLUG-OK|isochronous: unplug while streaming: the wait fails, POLLERR, ENODEV, the node goes"
    "OCARINA-V4L2-BULK-UNPLUG-OK|bulk: unplug while streaming"
    "OCARINA-V4L2-TEST-DONE|the guest test finished"
)
device_checks=(
    "USB-REDIRECT-UVC-ISOCHRONOUS-COMMIT format 1 frame 2|isochronous device: 320x240 YUYV was committed"
    "USB-REDIRECT-UVC-ISOCHRONOUS-COMMIT format 2 frame 1|isochronous device: MJPEG was committed"
    "USB-REDIRECT-UVC-ISOCHRONOUS-CONTROL selector 2 set to 10|isochronous device: the brightness write reached the processing unit"
    "USB-REDIRECT-UVC-BULK-COMMIT format 1 frame 2|bulk device: 320x240 YUYV was committed"
    "USB-REDIRECT-UVC-BULK-CONTROL selector 7 set to 70|bulk device: S_EXT_CTRLS reached the processing unit"
    "USB-REDIRECT-UVC-ISOCHRONOUS-FRAMES|isochronous device: frames sent"
    "USB-REDIRECT-UVC-BULK-FRAMES|bulk device: frames sent"
)

: >"$directory/device.report"
servers=()
for personality in "${personalities[@]}"; do
    python3 tools/test/hardware/usb/usb_redirect_device.py "$directory/$personality.socket" "$personality" "$directory/device.report" &
    servers+=($!)
done
for personality in "${personalities[@]}"; do
    for _ in $(seq 50); do [ -S "$directory/$personality.socket" ] && break; sleep 0.1; done
done
redirect_arguments=()
for personality in "${personalities[@]}"; do
    redirect_arguments+=(-chardev socket,id="$personality-socket",path="$directory/$personality.socket"
                         -device usb-redir,chardev="$personality-socket",id="$personality",bus=xhci.0)
done
write_expected_lines "$directory/webcam.expected" "${guest_checks[@]}"
qmp_when_ready "$directory/webcam.log" "$directory/qmp.socket" "OCARINA-V4L2-UNPLUG-READY" \
    '{"execute": "device_del", "arguments": {"id": "uvc-camera-isochronous"}}' '{"execute": "device_del", "arguments": {"id": "uvc-camera-bulk"}}' &
monitor=$!
QEMU_BINARY=$redirect_qemu boot_until "$directory/webcam.log" "$BOOT_TIMEOUT_SECONDS" "$directory/webcam.expected" -- \
    -machine q35 -cpu "$cpu" -m 512M -nic none -cdrom ocarina-test.iso -qmp unix:"$directory/qmp.socket",server,nowait \
    -drive file="$directory/disk.img",if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ide.0 \
    -device qemu-xhci,id=xhci "${redirect_arguments[@]}"
wait "$monitor" || report FAIL "webcam unplug monitor"
for server in "${servers[@]}"; do
    run_bounded "$directory/server" "$QMP_TIMEOUT_SECONDS" tail --pid="$server" -f /dev/null
    kill "$server" 2>/dev/null
done
report_checks "$directory/webcam.log" "${guest_checks[@]}"
report_checks "$directory/device.report" "${device_checks[@]}"
for event in "disconnected|both unplugged cameras' video devices are disconnected" "freed|both are freed after their last open file is closed"; do
    if [ "$(grep -caE "\[V4L2\] video[0-9]+ ${event%%|*}" "$directory/webcam.log")" -ge 2 ]; then report PASS "${event#*|}"; else report FAIL "${event#*|}"; fi
done
expect_no_crash "$directory/webcam.log" "no CPU exception (usb-redir webcams)"
grep -aE 'OCARINA-V4L2-[A-Z0-9-]+-FAIL|v4l2-test' "$directory/webcam.log" | sed 's/^/        /'
[ "$failures" -eq 0 ]
