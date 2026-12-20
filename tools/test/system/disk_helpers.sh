#!/usr/bin/env bash
# Shared helpers for the install tests: a GPT partition copied out of a disk image, and a file read from an ext4 image.

# partition_extract <disk> <sector size> <partition number> <output>: the partition's sectors as a sparse file, found in the GPT entry array.
partition_extract() {
    local range
    range=$(python3 - "$1" "$2" "$3" <<'PYTHON'
import struct, sys
path, sector_size, number = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(path, "rb") as disk:
    disk.seek(sector_size)
    header = disk.read(92)
    entries_sector, entry_size = struct.unpack_from("<Q", header, 72)[0], struct.unpack_from("<I", header, 84)[0]
    disk.seek(entries_sector * sector_size + (number - 1) * entry_size)
    first, last = struct.unpack_from("<QQ", disk.read(entry_size), 32)
print(first, last)
PYTHON
    )
    local first=${range% *} last=${range#* }
    dd if="$1" of="$4" bs=4M iflag=skip_bytes,count_bytes skip=$((first * $2)) count=$(((last - first + 1) * $2)) conv=sparse status=none
}

root_file_is() {          # root_file_is <image> <path> <text>
    [ "$(debugfs -R "cat $2" "$1" 2>/dev/null)" = "$3" ]
}
