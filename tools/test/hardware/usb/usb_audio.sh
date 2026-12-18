#!/usr/bin/env bash
# make test step 31 (docs/testing.md): USB audio under QEMU, one PASS/FAIL line per check.
# Boot 1: QEMU usb-audio (UAC1 playback, multi=on) with a WAV backend the host checks for the guest's 1 kHz tone.
# Boot 2: two usb-redir devices from tools/test/hardware/usb/usb_redirect_device.py (UAC2 headset with feedback, UAC1 microphone);
# needs a QEMU built with usb-redir, else SKIP. Both boots unplug the devices while they stream.
# Usage: usb_audio.sh <work directory> <QEMU CPU model>. Needs ocarina-test.iso.
set -u
cd "$(dirname "$0")/../../../.."
source tools/test/boot_helpers.sh
directory="$1/usb_audio"
cpu="$2"
BOOT_TIMEOUT_SECONDS=300
QMP_TIMEOUT_SECONDS=60
TONE_HERTZ=1000
mkdir -p "$directory/root"
if ! gcc -static -O2 -pthread -o "$directory/root/ocarina-autostart" tools/test/hardware/usb/usb_audio_test.c >"$directory/build.log" 2>&1 \
    || ! /usr/sbin/mkfs.ext4 -q -F -d "$directory/root" "$directory/disk.img" 16M >>"$directory/build.log" 2>&1; then
    report FAIL "USB audio test disk (tools/test/hardware/usb/usb_audio_test.c)"
    tail -5 "$directory/build.log"
    exit 1
fi
cp "$directory/disk.img" "$directory/redirect-disk.img"

# The first QEMU on PATH or the distribution's one that has usb-redir.
redirect_qemu=""
for candidate in qemu-system-x86_64 /usr/bin/qemu-system-x86_64; do
    if command -v "$candidate" >/dev/null && "$candidate" -device help 2>/dev/null | grep -q '"usb-redir"'; then redirect_qemu=$candidate; break; fi
done

qemu_checks=(
    "[ALSA] card 0: QEMU USB Audio, playback, 2 mixer controls|UAC1: QEMU usb-audio is ALSA card 0 with a volume and a switch"
    "OCARINA-USB-AUDIO-QEMU-CARD-OK|UAC1: CARD_INFO names the product, the bus path and the speed like Linux"
    "OCARINA-USB-AUDIO-QEMU-MIXER-OK|UAC1: PCM Playback Volume range and dB scale from GET_MIN/MAX/RES, write and read back"
    "OCARINA-USB-AUDIO-QEMU-REFINE-OK|UAC1: HW_REFINE offers S16_LE at 48 kHz with 2 to 8 channels (multi=on alternate settings)"
    "OCARINA-USB-AUDIO-QEMU-NO-CAPTURE-OK|UAC1: no capture node on a playback-only device"
    "OCARINA-USB-AUDIO-QEMU-PLAYBACK-2CH-OK|UAC1: stereo playback with WRITEI and DRAIN on isochronous OUT"
    "OCARINA-USB-AUDIO-QEMU-PLAYBACK-6CH-OK|UAC1: 5.1 playback selects alternate setting 2"
    "OCARINA-USB-AUDIO-QEMU-PLAYBACK-8CH-OK|UAC1: 7.1 playback selects alternate setting 3"
    "OCARINA-USB-AUDIO-QEMU-UNPLUG-PLAYBACK-OK|UAC1: unplug during playback: WRITEI fails with ENODEV, poll reports POLLERR, the nodes go"
    "[ALSA] card 0 disconnected|UAC1: the card is disconnected at unplug"
    "[ALSA] card 0 freed|UAC1: the card is freed after the last open file is closed"
    "OCARINA-USB-AUDIO-TEST-DONE|UAC1: the guest test finished"
)
redirect_checks=(
    "OCARINA-USB-AUDIO-UAC2-CARD-OK|UAC2: the headset is an ALSA card named from its string descriptors"
    "OCARINA-USB-AUDIO-UAC1-CARD-OK|UAC1: the microphone is an ALSA card"
    "OCARINA-USB-AUDIO-UAC2-MIXER-OK|UAC2: PCM Playback Volume from the feature unit's RANGE, dB scale, write and read back"
    "OCARINA-USB-AUDIO-UAC2-CAPTURE-MIXER-OK|UAC2: Mic Capture Volume and Switch on the capture path"
    "OCARINA-USB-AUDIO-UAC1-MIXER-OK|UAC1: Mic Capture Volume -24..+6 dB in 1 dB steps"
    "OCARINA-USB-AUDIO-UAC2-REFINE-PLAYBACK-OK|UAC2: playback offers S16_LE and S24_3LE at the clock source's 44.1, 48 and 96 kHz"
    "OCARINA-USB-AUDIO-UAC2-REFINE-CAPTURE-OK|UAC2: capture offers mono S16_LE"
    "OCARINA-USB-AUDIO-UAC1-REFINE-OK|UAC1: the microphone offers its discrete 16 and 48 kHz rates"
    "OCARINA-USB-AUDIO-UAC2-PLAYBACK-16BIT-OK|UAC2: 16-bit playback at 48 kHz through asynchronous isochronous OUT"
    "OCARINA-USB-AUDIO-UAC2-PLAYBACK-24BIT-OK|UAC2: 24-bit playback at 96 kHz (alternate setting 2)"
    "OCARINA-USB-AUDIO-UAC2-CAPTURE-OK|UAC2: capture delivers the device's sample ramp in order"
    "OCARINA-USB-AUDIO-UAC1-CAPTURE-16K-OK|UAC1: capture at 16 kHz after SET_CUR on the endpoint"
    "OCARINA-USB-AUDIO-UAC1-CAPTURE-48K-OK|UAC1: capture at 48 kHz"
    "OCARINA-USB-AUDIO-UAC1-RACE-OK|UAC1: capture while three threads call STATUS, poll and the volume controls (lock-free files)"
    "OCARINA-USB-AUDIO-UAC2-UNPLUG-PLAYBACK-OK|UAC2: unplug during playback: ENODEV, POLLERR, nodes gone"
    "OCARINA-USB-AUDIO-UAC1-UNPLUG-CAPTURE-OK|UAC1: unplug during capture: ENODEV, POLLERR, nodes gone"
    "OCARINA-USB-AUDIO-TEST-DONE|usb-redir: the guest test finished"
)
device_checks=(
    "USB-REDIRECT-UAC2-PLAYBACK-16BIT-OK|UAC2 device: frames per packet follow the 1.001 feedback rate, the 16-bit ramp arrives unbroken"
    "USB-REDIRECT-UAC2-PLAYBACK-24BIT-OK|UAC2 device: the same at 96 kHz in 24-bit samples"
    "USB-REDIRECT-UAC2-RATES 48000 96000|UAC2 device: the clock source was set to each rate played"
    "USB-REDIRECT-UAC2-VOLUME unit 2 set to -30.0 dB|UAC2 device: the playback volume write reached the feature unit"
    "USB-REDIRECT-UAC2-VOLUME unit 5 set to 0.0 dB|UAC2 device: the capture volume write reached the feature unit"
    "USB-REDIRECT-UAC1-VOLUME set to -4.0 dB|UAC1 device: the volume write reached the feature unit"
    "USB-REDIRECT-UAC1-RATES 16000 48000|UAC1 device: SET_CUR sampling frequency on the endpoint for each capture rate"
)

# The most common run of same-sign loud samples in the first channel is the square wave's half period. QEMU's mixing engine
# only converts mono and stereo, so the 5.1 and 7.1 parts land stretched in the stereo WAV: the mode skips them.
tone_frequency() {
    python3 - "$1" <<'PYTHON'
import collections, struct, sys, wave
with wave.open(sys.argv[1]) as recording:
    channels, rate, frames = recording.getnchannels(), recording.getframerate(), recording.readframes(recording.getnframes())
runs, length, positive = [], 0, None
for sample in struct.unpack(f"<{len(frames) // 2}h", frames)[::channels]:
    if abs(sample) < 1000:
        continue
    if (sample > 0) == positive:
        length += 1
        continue
    if positive is not None:
        runs.append(length)
    positive, length = sample > 0, 1
if not runs:
    print(0)
    sys.exit()
mode = collections.Counter(runs).most_common(1)[0][0]
near = [run for run in runs if abs(run - mode) <= 1]
print(round(rate * len(near) / (2 * sum(near))))
PYTHON
}

write_expected_lines "$directory/qemu.expected" "${qemu_checks[@]}"
qmp_when_ready "$directory/qemu.log" "$directory/qemu-qmp.socket" "OCARINA-USB-AUDIO-UNPLUG-READY" \
    '{"execute": "device_del", "arguments": {"id": "usbaudio"}}' &
monitor=$!
boot_until "$directory/qemu.log" "$BOOT_TIMEOUT_SECONDS" "$directory/qemu.expected" -- \
    -machine q35 -cpu "$cpu" -m 512M -nic none -cdrom ocarina-test.iso -qmp unix:"$directory/qemu-qmp.socket",server,nowait \
    -drive file="$directory/disk.img",if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ide.0 \
    -device qemu-xhci,id=xhci -audiodev wav,id=audio0,path="$directory/playback.wav" \
    -device usb-audio,bus=xhci.0,audiodev=audio0,multi=on,id=usbaudio
wait "$monitor" || report FAIL "UAC1 unplug monitor"
report_checks "$directory/qemu.log" "${qemu_checks[@]}"
frequency=$(tone_frequency "$directory/playback.wav" 2>/dev/null || echo 0)
if [ "$frequency" -ge $((TONE_HERTZ * 95 / 100)) ] && [ "$frequency" -le $((TONE_HERTZ * 105 / 100)) ]; then
    report PASS "UAC1: the host's WAV recording holds the guest's $TONE_HERTZ Hz tone ($frequency Hz)"
else
    report FAIL "UAC1: the host's WAV recording holds the guest's $TONE_HERTZ Hz tone ($frequency Hz)"
fi
expect_no_crash "$directory/qemu.log" "no CPU exception (QEMU usb-audio)"
grep -aE 'OCARINA-USB-AUDIO-[A-Z0-9-]+-FAIL' "$directory/qemu.log" | sed 's/^/        /'

if [ -z "$redirect_qemu" ]; then
    report SKIP "UAC2 headset and UAC1 microphone over usb-redir: no QEMU with usb-redir (install qemu-system-x86 from the distribution)"
    [ "$failures" -eq 0 ]
    exit
fi
: >"$directory/device.report"
servers=()
for personality in uac2-headset uac1-microphone; do
    python3 tools/test/hardware/usb/usb_redirect_device.py "$directory/$personality.socket" "$personality" "$directory/device.report" &
    servers+=($!)
done
for personality in uac2-headset uac1-microphone; do
    for _ in $(seq 50); do [ -S "$directory/$personality.socket" ] && break; sleep 0.1; done
done
write_expected_lines "$directory/redirect.expected" "${redirect_checks[@]}"
qmp_when_ready "$directory/redirect.log" "$directory/redirect-qmp.socket" "OCARINA-USB-AUDIO-UNPLUG-READY" \
    '{"execute": "device_del", "arguments": {"id": "headset"}}' '{"execute": "device_del", "arguments": {"id": "microphone"}}' &
monitor=$!
QEMU_BINARY=$redirect_qemu boot_until "$directory/redirect.log" "$BOOT_TIMEOUT_SECONDS" "$directory/redirect.expected" -- \
    -machine q35 -cpu "$cpu" -m 512M -nic none -cdrom ocarina-test.iso -qmp unix:"$directory/redirect-qmp.socket",server,nowait \
    -drive file="$directory/redirect-disk.img",if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ide.0 \
    -device qemu-xhci,id=xhci \
    -chardev socket,id=headsetsocket,path="$directory/uac2-headset.socket" -device usb-redir,chardev=headsetsocket,id=headset,bus=xhci.0 \
    -chardev socket,id=microphonesocket,path="$directory/uac1-microphone.socket" -device usb-redir,chardev=microphonesocket,id=microphone,bus=xhci.0
wait "$monitor" || report FAIL "usb-redir unplug monitor"
for server in "${servers[@]}"; do
    run_bounded "$directory/server" "$QMP_TIMEOUT_SECONDS" tail --pid="$server" -f /dev/null
    kill "$server" 2>/dev/null
done
report_checks "$directory/redirect.log" "${redirect_checks[@]}"
report_checks "$directory/device.report" "${device_checks[@]}"
expect_no_crash "$directory/redirect.log" "no CPU exception (usb-redir audio)"
grep -aE 'OCARINA-USB-AUDIO-[A-Z0-9-]+-FAIL|usb-audio-test' "$directory/redirect.log" | sed 's/^/        /'
grep -aE 'FAIL' "$directory/device.report" | sed 's/^/        /'
[ "$failures" -eq 0 ]
