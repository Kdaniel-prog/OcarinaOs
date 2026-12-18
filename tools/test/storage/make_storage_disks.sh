#!/usr/bin/env bash
# Builds the step-28 storage disks in <directory>: storage.img (ext4, the test as autostart), storage-old.img (ext4 with a
# 4 MiB pattern file, unplugged while mounted) and storage-new.img (8 MiB raw pattern, plugged into the freed slot). See docs/testing.md.
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
mkdir -p "$directory/storage-root" "$directory/storage-old-root"
gcc -static -O2 -pthread -o "$directory/storage-root/ocarina-autostart" tools/test/storage/storage_test.c
pattern() {  # pattern <file> <bytes> <seed>: the byte at offset is (offset / 512) * 7 + offset % 251 + seed, as in storage_test.c
    python3 - "$@" <<'PYTHON'
import sys
path, length, seed = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(path, "wb") as output:
    output.write(bytes(((offset // 512) * 7 + offset % 251 + seed) & 0xFF for offset in range(length)))
PYTHON
}
pattern "$directory/storage-old-root/old.txt" $((4 * 1024 * 1024)) 1
pattern "$directory/storage-new.img" $((8 * 1024 * 1024)) 2
cp "$directory/storage-new.img" "$directory/storage-new.pristine"
/usr/sbin/mkfs.ext4 -q -F -d "$directory/storage-root" "$directory/storage.img" 16M >/dev/null
/usr/sbin/mkfs.ext4 -q -F -d "$directory/storage-old-root" "$directory/storage-old.img" 16M >/dev/null
rm -rf "$directory/storage-root" "$directory/storage-old-root"
