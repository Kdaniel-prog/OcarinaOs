#!/usr/bin/env bash
# Run after make iso. Exercise both KMS backends without a Mesa runtime image.
set -eu
cd "$(dirname "$0")/../../.."
if [[ ${1:-} == --hotplug ]]; then
    exec dbus-run-session -- bash tools/test/graphics/drm_kms.sh --isolated-bus
fi
source tools/test/boot_helpers.sh
work=$(mktemp -d)
cleanup() {
    if [[ -n ${monitor:-} ]]; then kill "$monitor" 2>/dev/null || true; fi
    rm -rf -- "$work"
}
trap cleanup EXIT
cp -r iso "$work/tree"
echo test > "$work/tree/userspace/kms-test"
hotplug=0
if [[ ${1:-} == --isolated-bus ]]; then hotplug=1; fi
make -s -f - WORK="$work" HOTPLUG="$hotplug" test-image <<'MAKE'
include Makefile
test-image:
	$(call iso_add_module,$(WORK)/tree,/userspace/kms-test,/boot/kms-test)
ifeq ($(HOTPLUG),1)
	$(call iso_add_module,$(WORK)/tree,/userspace/kms-test,/boot/kms-hotplug)
endif
	$(call iso_create,$(WORK)/tree,$(WORK)/kms.iso)
MAKE
for backend in std virtio; do
    log="$work/$backend"
    display=(-vga std)
    if [ "$backend" = virtio ]; then display=(-vga none -device virtio-vga,max_outputs=2); fi
    if [[ $backend == virtio && $hotplug == 1 ]]; then
        display+=(-display dbus)
        (
            for size in "800 600" "0 0"; do
                marker="request second output $size"
                until grep -Fq "$marker" "$log" 2>/dev/null; do
                    (( SECONDS < 90 )) || exit 1
                    sleep 0.1
                done
                read -r width height <<< "$size"
                gdbus call --session --dest org.qemu --object-path /org/qemu/Display1/Console_1 \
                    --method org.qemu.Display1.Console.SetUIInfo 300 200 1280 0 "$width" "$height" >/dev/null
            done
        ) &
        monitor=$!
    fi
    result='[drm-test] firmware KMS passed'
    if [ "$backend" = virtio ]; then result='[drm-test] KMS test passed, console restored'; fi
    printf '%s\n' "$result" > "$work/expected"
    STOP_PATTERN="drm-test.*FAIL|$CRASH_PATTERN" boot_until "$log" 60 "$work/expected" -- \
        -machine q35 -m 512M -cdrom "$work/kms.iso" "${display[@]}" -nic none
    if ! grep -Fq "$result" "$log" || ! grep -Fq '[drm-test] atomic KMS passed' "$log" ||
       grep -Eq "$CRASH_PATTERN|drm-test.*FAIL" "$log"; then
        grep -E "drm-test|DRM|$CRASH_PATTERN" "$log" | tail -15 || true
        tail -4 "$log.qemu"
        exit 1
    fi
    grep -Fq '[drm-test] CLOSEFB lifetime passed' "$log"
    grep -Fq '[drm-test] overlay passed' "$log"
    grep -Fq '[drm-test] atomic overlay and framebuffer lifetime passed' "$log"
    grep -Fq '[drm-test] software vblank and async flip passed' "$log"
    if [ "$backend" = virtio ]; then
        if ((hotplug)); then
            wait "$monitor"
            monitor=
            grep -Fq '[drm-test] secondary hotplug passed' "$log"
            echo 'PASS VirtIO hotplug and secondary scanout'
        fi
        grep -Fq '[drm-test] cursor queue passed' "$log"
        grep -Fq '[drm-test] cursor plane passed' "$log"
        grep -Fq '[drm-test] multiple outputs passed' "$log"
        grep -Fq '[drm-test] cross-output atomic commit passed' "$log"
    fi
    echo "PASS $backend legacy and atomic KMS"
done
