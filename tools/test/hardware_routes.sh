#!/usr/bin/env bash
# Run after make iso. Physical jack switching and PCH PHY validation still need hardware.
set -eu
cd "$(dirname "$0")/../.."
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Ikernel -Ikernel/hal -Ikernel/compatibility -DMEMORY_TAG=MEMORY_TAG_DRIVERS tools/test/hda_routes.c -o "$work/routes"
"$work/routes"
echo 'PASS HDA headphone and microphone switching (simulated pin sense)'
BOOT_TIMEOUT_SECONDS=45
QMP_TIMEOUT_SECONDS=10
log="$work/serial"
printf '%s\n' '[alsa-test] all checks passed' '(e1000e): confirmed, IP=10.0.2.15' >"$work/expected"
qmp_when_ready "$log" "$work/control" '(e1000e): IP=10.0.2.15' \
    '{"execute":"set_link","arguments":{"name":"network0","up":false}}' 2 \
    '{"execute":"set_link","arguments":{"name":"network0","up":true}}' &
monitor=$!
boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$work/expected" -- -machine q35 -m 512M -cdrom ocarina.iso \
    -qmp unix:"$work/control",server,nowait -netdev user,id=network0 -device e1000e,netdev=network0 \
    -audiodev none,id=silent -device intel-hda,id=sound -device hda-duplex,audiodev=silent,bus=sound.0
wait "$monitor"
if ! grep -Fq '[alsa-test] all checks passed' "$log" || ! grep -Fq '(e1000e): confirmed, IP=10.0.2.15' "$log" ||
   grep -Eq "$CRASH_PATTERN" "$log"; then
    grep -E "alsa-test|e1000e|$CRASH_PATTERN" "$log" | tail -15
    exit 1
fi
echo 'PASS QEMU HDA playback and e1000e DHCP recovery after link down/up'
