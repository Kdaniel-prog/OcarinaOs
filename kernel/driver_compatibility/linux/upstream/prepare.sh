#!/usr/bin/env bash
# Usage: prepare.sh <linux source> <output directory> <linux.config> <shim include directory> <compiler>
# Generates the headers Kbuild's "make prepare" would generate, without Kconfig (see docs/drivers/linux-driver-compatibility.md).
set -eu
source_directory=$1
output=$2
config=$3
shim_include=$4
compiler=$5
generated_asm="$output/arch/x86/include/generated/asm"
generated_uapi_asm="$output/arch/x86/include/generated/uapi/asm"
mkdir -p "$output/include/generated/uapi/linux" "$output/include/config" "$generated_asm" "$generated_uapi_asm"

grep '^CONFIG_' "$config" >"$output/.config"
awk -F= '{
    value = substr($0, index($0, "=") + 1)
    if (value == "y") print "#define " $1 " 1"; else print "#define " $1 " " value
}' "$output/.config" >"$output/include/generated/autoconf.h"

version=$(sed -n 's/^VERSION = //p' "$source_directory/Makefile")
patchlevel=$(sed -n 's/^PATCHLEVEL = //p' "$source_directory/Makefile")
sublevel=$(sed -n 's/^SUBLEVEL = //p' "$source_directory/Makefile")
printf '#define UTS_RELEASE "%s.%s.%s-ocarina"\n' "$version" "$patchlevel" "$sublevel" >"$output/include/generated/utsrelease.h"
{
    printf '#define LINUX_VERSION_CODE %d\n' $(((version << 16) + (patchlevel << 8) + sublevel))
    printf '#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + ((c) > 255 ? 255 : (c)))\n'
    printf '#define LINUX_VERSION_MAJOR %d\n#define LINUX_VERSION_PATCHLEVEL %d\n#define LINUX_VERSION_SUBLEVEL %d\n' \
        "$version" "$patchlevel" "$sublevel"
} >"$output/include/generated/uapi/linux/version.h"

# Only migrate_disable() reads it; under the kernel lock there is no migration (see docs/drivers/linux-driver-compatibility.md).
echo '#define RQ_nr_pinned 0' >"$output/include/generated/rq-offsets.h"

hz=$(sed -n 's/^CONFIG_HZ=//p' "$output/.config")
echo "$hz" | bc -q "$source_directory/kernel/time/timeconst.bc" >"$output/include/generated/timeconst.h"

# asm/<name>.h wrappers for every header the architecture takes from asm-generic (scripts/Makefile.asm-headers).
wrap_generic_headers() {  # wrap_generic_headers <arch directory> <asm-generic Kbuild> <arch Kbuild> <output directory>
    local names
    names=$( (sed -n 's/^mandatory-y += //p' "$2"; sed -n 's/^generic-y += //p' "$3") | sort -u)
    local generated
    generated=$(sed -n 's/^generated-y += //p' "$3")
    for name in $names; do
        if [ -e "$1/$name" ] || echo "$generated" | grep -qx "$name"; then continue; fi
        echo "#include <asm-generic/$name>" >"$4/$name"
    done
}
wrap_generic_headers "$source_directory/arch/x86/include/asm" "$source_directory/include/asm-generic/Kbuild" \
    "$source_directory/arch/x86/include/asm/Kbuild" "$generated_asm"
wrap_generic_headers "$source_directory/arch/x86/include/uapi/asm" "$source_directory/include/uapi/asm-generic/Kbuild" \
    "$source_directory/arch/x86/include/uapi/asm/Kbuild" "$generated_uapi_asm"

awk -f "$source_directory/arch/x86/tools/cpufeaturemasks.awk" "$source_directory/arch/x86/include/asm/cpufeatures.h" \
    "$output/.config" >"$generated_asm/cpufeaturemasks.h"
syscall_tables="$source_directory/arch/x86/entry/syscalls"
bash "$source_directory/scripts/syscallhdr.sh" --emit-nr --abis common,64 "$syscall_tables/syscall_64.tbl" \
    "$generated_uapi_asm/unistd_64.h"
bash "$source_directory/scripts/syscallhdr.sh" --emit-nr --abis common,x32 --prefix x32_ "$syscall_tables/syscall_64.tbl" \
    "$generated_asm/unistd_64_x32.h"
bash "$source_directory/scripts/syscallhdr.sh" --emit-nr --abis i386 --prefix ia32_ "$syscall_tables/syscall_32.tbl" \
    "$generated_asm/unistd_32_ia32.h"

# include/generated/bounds.h: constants computed by compiling kernel/bounds.c, as Kbuild does.
include_flags=(-I"$shim_include" -I"$source_directory/arch/x86/include" -I"$output/arch/x86/include/generated" -I"$source_directory/include"
               -I"$output/include" -I"$source_directory/arch/x86/include/uapi" -I"$output/arch/x86/include/generated/uapi"
               -I"$source_directory/include/uapi" -I"$output/include/generated/uapi"
               -include "$source_directory/include/linux/kconfig.h" -include "$source_directory/include/linux/compiler_types.h")
"$compiler" -std=gnu11 -O2 -D__KERNEL__ -mcmodel=kernel -fno-pic "${include_flags[@]}" -S \
    "$source_directory/kernel/bounds.c" -o "$output/bounds.s"
{
    echo "#ifndef __LINUX_BOUNDS_H__"
    echo "#define __LINUX_BOUNDS_H__"
    sed -ne 's:^[[:space:]]*\.ascii[[:space:]]*"\(.*\)".*:\1:; /^->/{s:->#\(.*\):/* \1 */:; s:^->\([^ ]*\) [\$#]*\([^ ]*\) \(.*\):#define \1 \2 /* \3 */:; s:->::; p;}' \
        "$output/bounds.s"
    echo "#endif"
} >"$output/include/generated/bounds.h"
rm "$output/bounds.s"

# lib/crc/crc32table.h: CRC tables printed by the host program gen_crc32table, as Kbuild does.
mkdir -p "$output/lib/crc"
"$compiler" -O2 -iquote "$output/lib/crc" "$source_directory/lib/crc/gen_crc32table.c" -o "$output/lib/crc/gen_crc32table"
"$output/lib/crc/gen_crc32table" >"$output/lib/crc/crc32table.h"
rm "$output/lib/crc/gen_crc32table"
