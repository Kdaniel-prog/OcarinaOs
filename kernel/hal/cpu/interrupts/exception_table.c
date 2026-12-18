/* kernel/hal/cpu/interrupts/exception_table.c — sorted table of (faulting instruction, fixup) pairs, see docs/kernel/kernel-hardening.md. */
#include "exception_table.h"
#include <stdint.h>

typedef struct {
    uint64_t instruction;
    uint64_t fixup;
} exception_table_entry_t;

/* Bounds of the .exception_table section (kernel/linker.ld). */
extern exception_table_entry_t exception_table_start[], exception_table_end[];

void exception_table_initialize(void) {
    uint64_t count = (uint64_t)(exception_table_end - exception_table_start);
    for (uint64_t sorted = 1; sorted < count; sorted++) {
        exception_table_entry_t entry = exception_table_start[sorted];
        uint64_t position = sorted;
        for (; position > 0 && exception_table_start[position - 1].instruction > entry.instruction; position--)
            exception_table_start[position] = exception_table_start[position - 1];
        exception_table_start[position] = entry;
    }
}

int exception_table_fixup(trap_frame_t *frame) {
    uint64_t low = 0, high = (uint64_t)(exception_table_end - exception_table_start);
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        const exception_table_entry_t *entry = &exception_table_start[middle];
        if (entry->instruction == frame->rip) { frame->rip = entry->fixup; return 1; }
        if (entry->instruction < frame->rip) low = middle + 1;
        else high = middle;
    }
    return 0;
}
