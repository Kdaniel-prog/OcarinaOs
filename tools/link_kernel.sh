#!/usr/bin/env bash
# Usage: link_kernel.sh <output ELF> <ld arguments...>: links twice, the second time with the function-symbol table for backtraces (docs/kernel/logging.md).
set -eu
output=$1
shift
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# NASM source of the sorted table: offsets from the first function, a sentinel at the end of .text, then the names.
symbol_table() {
    local text_section
    text_section=$(x86_64-linux-gnu-objdump -h "$1" | awk '$2 == ".text" { print $4, $3 }')
    x86_64-linux-gnu-nm -n --defined-only "$1" | python3 -c '
import sys
text_address, text_size = (int(field, 16) for field in sys.argv[1].split())
symbols = []
for line in sys.stdin:
    fields = line.split()
    if len(fields) == 3 and fields[1] in "tTwW" and (not symbols or symbols[-1][0] != int(fields[0], 16)):
        symbols.append((int(fields[0], 16), fields[2]))
base = symbols[0][0]
print("section .rodata\nalign 8")
print("global kernel_symbol_base, kernel_symbol_count, kernel_symbol_offsets, kernel_symbol_name_offsets, kernel_symbol_names")
print(f"kernel_symbol_base: dq 0x{base:x}\nkernel_symbol_count: dq {len(symbols)}\nkernel_symbol_offsets:")
for address, _ in symbols: print(f"    dd 0x{address - base:x}")
print(f"    dd 0x{text_address + text_size - base:x}\nkernel_symbol_name_offsets:")
offset = 0
for _, name in symbols:
    print(f"    dd {offset}")
    offset += len(name) + 1
print("kernel_symbol_names:")
for _, name in symbols: print(f"    db \"{name}\", 0")
print("section .note.GNU-stack noalloc noexec nowrite progbits")
' "$text_section"
}

x86_64-linux-gnu-ld "$@" -o "$work/first_pass.elf"
symbol_table "$work/first_pass.elf" >"$work/symbols.asm"
nasm -f elf64 "$work/symbols.asm" -o "$work/symbols.o"
x86_64-linux-gnu-ld "$@" "$work/symbols.o" -o "$output"
if ! symbol_table "$output" | cmp -s - "$work/symbols.asm"; then
    echo "link_kernel.sh: function addresses moved between the two passes" >&2
    exit 1
fi
