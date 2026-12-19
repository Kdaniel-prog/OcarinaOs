#!/usr/bin/env bash
# make test step 30 (docs/testing.md): Bluetooth on the Linux-compat ISO, two BlueZ btvirt controllers on hci_vhci; one PASS/FAIL line per check.
# Usage: bluetooth_test.sh <work directory> <QEMU CPU model>. Needs third_party/linux/build/ocarina-linux-compatibility.iso.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
source tools/test/package_cache.sh
directory="$1/bluetooth"
cpu="$2"
BOOT_TIMEOUT_SECONDS=480
log="$directory/bluetooth.log"
checks=(
    "OCARINA-BT-VHCI-OK|H34: /dev/vhci exists (hci_vhci, Linux 6.18)"
    "OCARINA-BT-CONTROLLERS-OK|H34: btvirt's two controllers register with the HCI core and appear in mgmt"
    "OCARINA-BT-POWER-OK|H34: both controllers power on (SSP, bondable, connectable, discoverable)"
    "OCARINA-BT-DISCOVERY-OK|H35: discovery on hci0 finds hci1"
    "OCARINA-BT-PAIR-REJECTED-OK|H35: pairing the user rejects fails and stores no key"
    "OCARINA-BT-PAIR-OK|H35: pairing the user confirms on both sides succeeds and stores a link key"
    "OCARINA-BT-L2CAP-OK|H35: L2CAP data both ways at medium security"
    "OCARINA-BT-RFCOMM-OK|H35: RFCOMM 64 KiB each way, checksums match"
    "OCARINA-BT-RACE-OK|KLOCK-1: two threads on two L2CAP channels at once (2 CPUs), every packet intact"
    "OCARINA-BT-RECONNECT-OK|H35: reconnect with the stored key asks for no new consent"
    "OCARINA-BT-UNPAIR-OK|H35: after unpairing, a secure connection needs consent again"
    "OCARINA-BT-HID-DEVICE-OK|H36: an HIDP keyboard appears as /dev/input/event*"
    "OCARINA-BT-HID-KEY-OK|H36: an HID report arrives as a key press"
    "OCARINA-BT-HID-RELEASE-OK|H36: disconnecting the keyboard releases the held key"
    "OCARINA-BT-HID-MOUSE-OK|H36: an HIDP mouse clicks and moves; disconnecting it releases the held button"
)
skippable_checks=(
    "OCARINA-BT-SCO-CONNECT-|H37: a SCO (HFP voice) link connects"
    "OCARINA-BT-SCO-AUDIO-|H37: SCO voice frames both ways"
)

build_disk() {
    local root="$directory/root" tools="$directory/tools"
    rm -rf "$root" && mkdir -p "$root/bin" "$tools"
    # BlueZ's btvirt is an unmodified Ubuntu package, fetched here and never committed; it needs only glibc, which the ISO has.
    extract_packages "$tools" busybox-static bluez-test-tools || return 1
    cp "$(find "$tools" -name busybox -type f | head -1)" "$root/bin/busybox"
    for applet in sh echo kill test sleep; do ln -s busybox "$root/bin/$applet"; done
    cp "$tools/usr/bin/btvirt" "$root/bin/"
    gcc -static -O2 -Wall -Wextra -pthread -o "$root/bin/bluetooth_guest_test" tools/test/bluetooth/bluetooth_guest_test.c || return 1
    cat >"$root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin
for attempt in 1 2 3 4 5 6 7 8 9 10; do test -c /dev/vhci && break; sleep 1; done   # the Linux initcalls run in parallel
test -c /dev/vhci && echo OCARINA-BT-VHCI-OK
btvirt -l2 >/tmp/btvirt.log 2>&1 &
virtual_controllers=$!
bluetooth_guest_test
kill $virtual_controllers
echo OCARINA-BT-TEST-DONE
EOF
    chmod +x "$root/ocarina-autostart"
    /usr/sbin/mkfs.ext4 -q -F -d "$root" "$directory/bluetooth.img" 64M >/dev/null
}

mkdir -p "$directory"
if ! build_disk >"$directory/disk.log" 2>&1; then
    report FAIL "Bluetooth test disk (BlueZ packages, bluetooth_guest_test)"
    tail -5 "$directory/disk.log"
    exit 1
fi
printf '%s\n' "OCARINA-BT-TEST-DONE" >"$directory/expected"
boot_until "$log" "$BOOT_TIMEOUT_SECONDS" "$directory/expected" -- \
    -machine q35 -cpu "$cpu" -smp 2 -m 1G -nic none -cdrom third_party/linux/build/ocarina-linux-compatibility.iso \
    -drive file="$directory/bluetooth.img",if=none,id=bluetooth0,format=raw -device ide-hd,drive=bluetooth0,bus=ide.0
grep -Fq 'OCARINA-BT-TEST-DONE' "$log" || { report FAIL "Bluetooth guest did not complete"; tail -n 4 "$log.qemu"; }
for check in "${checks[@]}"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
report_skippable_checks "$log" "${skippable_checks[@]}"
report SKIP "BlueZ l2cap-, rfcomm-, smp- and sco-tester: their emulator needs AF_UNIX SOCK_SEQPACKET socketpairs (backlog UNIX-SEQPACKET)"
report HARDWARE "H34: btusb on a real adapter (Intel AX201 8087:0026): firmware load, power, reset, removal (docs/hardware-test-checklist.md)"
expect_no_crash "$log" "no CPU exception or panic (Bluetooth)"
grep -a 'OCARINA-BT-FAILED' "$log" | sed 's/^/        /'
[ "$failures" -eq 0 ]
