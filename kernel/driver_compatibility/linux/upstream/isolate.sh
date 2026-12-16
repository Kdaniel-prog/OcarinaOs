#!/usr/bin/env bash
# Usage: isolate.sh <relocatable Linux object> <output object> <kernel object>...
# Keeps the Linux and OcarinaOs symbol worlds apart (see docs/drivers/linux-driver-compatibility.md, "Symbol isolation").
set -eu
input=$1
output=$2
shift 2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

x86_64-linux-gnu-nm --defined-only --extern-only "$@" | awk 'NF == 3 { print $3 }' | sort -u >"$work/kernel"
x86_64-linux-gnu-nm --defined-only --extern-only "$input" | awk 'NF == 3 { print $3 }' | sort -u >"$work/linux"
x86_64-linux-gnu-nm --undefined-only "$input" | awk '{ print $2 }' | sort -u >"$work/needed"

# Linux code reaches the kernel only through the bridge, except GCC's runtime symbols (stack protector, memset).
comm -23 "$work/needed" "$work/linux" | comm -12 - "$work/kernel" |
    grep -vE '^(linux_compatibility_.*|__stack_chk_fail|__stack_chk_guard|memset)$' >"$work/leaks" || true
if [ -s "$work/leaks" ]; then
    echo "isolate.sh: Linux code would call these OcarinaOs functions directly; implement them in the shim:" >&2
    cat "$work/leaks" >&2
    exit 1
fi

# A name both worlds define (kfree, kmalloc) is renamed on the Linux side.
comm -12 "$work/kernel" "$work/linux" | awk '{ print $1 " linux_" $1 }' >"$work/renames"
x86_64-linux-gnu-objcopy --redefine-syms="$work/renames" "$input" "$output"
