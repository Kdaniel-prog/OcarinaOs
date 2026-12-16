#!/usr/bin/env bash
# Run after make iso. Exercise both KMS backends without a Mesa runtime image.
set -eu
cd "$(dirname "$0")/../.."
source tools/test/boot_helpers.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cp -r iso "$work/tree"
echo test > "$work/tree/userspace/kms-test"
make -s -f - WORK="$work" test-image <<'MAKE'
include Makefile
test-image:
	$(call iso_add_module,$(WORK)/tree,/userspace/kms-test,/boot/kms-test)
	$(call iso_create,$(WORK)/tree,$(WORK)/kms.iso)
MAKE
for backend in std virtio; do
    log="$work/$backend"
    result='[drm-test] firmware KMS passed'
    if [ "$backend" = virtio ]; then result='[drm-test] KMS test passed, console restored'; fi
    printf '%s\n' "$result" > "$work/expected"
    STOP_PATTERN="drm-test.*FAIL|$CRASH_PATTERN" boot_until "$log" 60 "$work/expected" -- \
        -machine q35 -m 512M -cdrom "$work/kms.iso" -vga "$backend" -nic none
    if ! grep -Fq "$result" "$log" || ! grep -Fq '[drm-test] atomic KMS passed' "$log" ||
       grep -Eq "$CRASH_PATTERN|drm-test.*FAIL" "$log"; then
        grep -E "drm-test|DRM|$CRASH_PATTERN" "$log" | tail -15 || true
        tail -4 "$log.qemu"
        exit 1
    fi
    echo "PASS $backend legacy and atomic KMS"
done
