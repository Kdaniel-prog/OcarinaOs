#!/usr/bin/env bash
# Run after make iso. Build a disposable boot image without changing the shared staging tree.
set -eu
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cp -r iso "$work/tree"
printf 'command=/boot/busybox sh /boot/check-freezer\n' > "$work/tree/services/check-freezer"
cat > "$work/tree/userspace/check-freezer" <<'GUEST'
set -e
echo OCARINA-FREEZER-START
echo freezer > /sys/power/pm_test
/boot/busybox grep -F '[freezer]' /sys/power/pm_test
/boot/busybox grep -Fx 'freeze mem' /sys/power/state
/boot/busybox sleep 30 &
worker=$!
echo mem > /sys/power/state
echo mem > /sys/power/state
kill -0 "$worker"
echo devices > /sys/power/pm_test
echo mem > /sys/power/state
kill -0 "$worker"
kill "$worker"
wait "$worker" || :
echo none > /sys/power/pm_test
if echo disk > /sys/power/state; then exit 1; fi
echo OCARINA-FREEZER-OK
GUEST
make -s -f - WORK="$work" test-image <<'MAKE'
include Makefile
test-image:
	$(call iso_add_module,$(WORK)/tree,/userspace/busybox,/boot/busybox)
	$(call iso_add_module,$(WORK)/tree,/userspace/check-freezer,/boot/check-freezer)
	$(call iso_add_module,$(WORK)/tree,/services/check-freezer,/etc/ocarina/services/check-freezer)
	$(call iso_create,$(WORK)/tree,$(WORK)/test.iso)
MAKE
echo OCARINA-FREEZER-OK > "$work/expected"
STOP_PATTERN="check-freezer killed|check-freezer exited with status [1-9]|$CRASH_PATTERN" boot_until "$work/serial" 45 "$work/expected" -- \
    -machine q35 -m 512M -smp 2 -nic none -cdrom "$work/test.iso"
if ! grep -Fq '[PM] devices resumed' "$work/serial" || ! grep -Fq OCARINA-FREEZER-OK "$work/serial" || grep -Eq "$CRASH_PATTERN" "$work/serial"; then
    grep -E 'check-freezer|OCARINA-FREEZER|EXCEPTION|PANIC|busybox|freezer|error' "$work/serial" || true
    tail -n 10 "$work/serial" "$work/serial.qemu"
    exit 1
fi
echo 'PASS Linux task freezer, repeat thaw, combined device cycle and unsupported sleep state'
