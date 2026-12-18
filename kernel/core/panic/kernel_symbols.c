/* kernel/core/panic/kernel_symbols.c — binary search in the function-symbol table embedded by tools/link_kernel.sh. */
#include "kernel_symbols.h"
#include <stddef.h>

/* Weak: the first link pass has no table yet, so these resolve to address 0 there. */
extern const uint64_t kernel_symbol_base __attribute__((weak));
extern const uint64_t kernel_symbol_count __attribute__((weak));
extern const uint32_t kernel_symbol_offsets[] __attribute__((weak));       /* count + 1 entries, the last ends .text */
extern const uint32_t kernel_symbol_name_offsets[] __attribute__((weak));
extern const char     kernel_symbol_names[] __attribute__((weak));

const char *kernel_symbols_lookup(uint64_t address, uint64_t *offset, uint64_t *size) {
    if (!&kernel_symbol_count || kernel_symbol_count == 0 || address < kernel_symbol_base) return NULL;
    uint64_t relative = address - kernel_symbol_base;
    if (relative >= kernel_symbol_offsets[kernel_symbol_count]) return NULL;
    uint64_t low = 0, high = kernel_symbol_count;   /* the answer lies in [low, high) */
    while (high - low > 1) {
        uint64_t middle = low + (high - low) / 2;
        if (kernel_symbol_offsets[middle] <= relative) low = middle;
        else high = middle;
    }
    *offset = relative - kernel_symbol_offsets[low];
    *size = kernel_symbol_offsets[low + 1] - kernel_symbol_offsets[low];
    return &kernel_symbol_names[kernel_symbol_name_offsets[low]];
}
