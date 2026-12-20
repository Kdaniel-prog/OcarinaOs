#!/usr/bin/env bash
# Builds and runs the libFuzzer targets (docs/testing.md, "Fuzzing"): fuzz.sh <partition|ext4|fat|exfat|ntfs|usb|smoke> [seconds]
set -u
cd "$(dirname "$0")/../.."
target=${1:?target}
seconds=${2:-30}
output=.tmp/fuzz
crashes_saved=tools/fuzz/crashes
targets="partition ext4 fat exfat ntfs usb"
common_sources="tools/fuzz/memory_disk.c tools/fuzz/host_kernel.c tools/fuzz/host_memory.c kernel/block/block.c kernel/block/queue/request_queue.c kernel/block/partition.c kernel/lib/checksum/crc32.c kernel/lib/text/unicode.c kernel/lib/text/text.c kernel/vfs/cache/node_hash.c kernel/vfs/disk_filesystems/fat/cluster_cache.c"

target_arguments() {  # target_arguments <target>: the harness, the filesystem under test and the longest input
    case "$1" in
        partition) echo "tools/fuzz/fuzz_partition.c|262144" ;;
        ext4)  echo "tools/fuzz/fuzz_filesystem.c kernel/vfs/disk_filesystems/ext4/ext2.c -DMOUNT_FUNCTION=ext2_mount '-DMOUNT_HEADER=\"vfs/disk_filesystems/ext4/ext2.h\"'|1048576" ;;
        fat)   echo "tools/fuzz/fuzz_filesystem.c kernel/vfs/disk_filesystems/fat/fat.c -DMOUNT_FUNCTION=fat_mount '-DMOUNT_HEADER=\"vfs/disk_filesystems/fat/fat.h\"'|1048576" ;;
        exfat) echo "tools/fuzz/fuzz_filesystem.c kernel/vfs/disk_filesystems/exfat/exfat.c -DMOUNT_FUNCTION=exfat_mount '-DMOUNT_HEADER=\"vfs/disk_filesystems/exfat/exfat.h\"'|1048576" ;;
        ntfs)  echo "tools/fuzz/fuzz_filesystem.c kernel/vfs/disk_filesystems/ntfs/ntfs.c -DMOUNT_FUNCTION=ntfs_mount '-DMOUNT_HEADER=\"vfs/disk_filesystems/ntfs/ntfs.h\"'|1048576" ;;
        usb)   echo "tools/fuzz/fuzz_usb_descriptors.c kernel/drivers/usb/usb_descriptors.c kernel/drivers/audio/usb/usb_audio_descriptors.c kernel/drivers/audio/alsa/sound_format.c kernel/drivers/camera/uvc/uvc_descriptors.c|65535" ;;
        *) echo "unknown target $1" >&2; exit 2 ;;
    esac
}

build() {  # build <target>
    local arguments
    arguments=$(target_arguments "$1")
    mkdir -p "$output"
    eval clang -std=gnu11 -Ulinux -g -O1 -fno-omit-frame-pointer -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined \
        -DHEAP_DEBUG=0 -DMEMORY_TAG=MEMORY_TAG_FILESYSTEM -Ikernel -Itools/fuzz \
        "${arguments%|*}" $common_sources -o "$output/$1"
}

ensure_seeds() {
    [ -f "$output/seeds/.complete" ] && [ -d "$output/seeds/usb" ] || bash tools/fuzz/make_seeds.sh "$output/seeds"
}

run() {  # run <target> <seconds>: fuzzes with the seed corpus; a crash leaves its input in the artifact directory
    local name=$1 maximum_length
    maximum_length=$(target_arguments "$name"); maximum_length=${maximum_length#*|}
    mkdir -p "$output/corpus/$name" "$output/artifacts/$name"
    "$output/$name" "$output/corpus/$name" "$output/seeds/$name" -max_total_time="$2" -max_len="$maximum_length" \
        -artifact_prefix="$output/artifacts/$name/" -timeout=20 -rss_limit_mb=4096 -print_final_stats=1 >"$output/$name.log" 2>&1
}

report() {  # report <target> <exit status>: one line, and the log tail on a crash
    if [ "$2" -eq 0 ]; then
        echo "  PASS fuzz-$1: $(grep -a 'stat::number_of_executed_units' "$output/$1.log" | awk '{print $2}') executions, no crash"
    else
        echo "  FAIL fuzz-$1: crash, input in $output/artifacts/$1/ (log $output/$1.log)"
        grep -a -m1 -B2 -A12 'ERROR: \(AddressSanitizer\|libFuzzer\)\|runtime error' "$output/$1.log" | head -24
    fi
}

if [ "$target" = smoke ]; then
    ensure_seeds || exit 1
    for name in $targets; do build "$name" & done
    wait
    for name in $targets; do [ -x "$output/$name" ] || exit 1; done
    for name in $targets; do ( run "$name" "$seconds"; echo $? >"$output/$name.status" ) & done
    wait
    failed=0
    for name in $targets; do status=$(cat "$output/$name.status"); report "$name" "$status"; [ "$status" -eq 0 ] || failed=1; done
    exit $failed
fi
ensure_seeds || exit 1
build "$target" || exit 1
run "$target" "$seconds"
status=$?
report "$target" "$status"
exit $status
