/* kernel/hal/cpu/smp/real_mode_trampoline.h — the page below 1 MiB that takes a CPU from real mode into the kernel (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>

/* Where a CPU goes in long mode: entry(argument) on stack_top, still on the trampoline page map, interrupts off. */
typedef struct {
    uint64_t entry;
    uint64_t stack_top;
    uint64_t argument;
} real_mode_trampoline_target_t;

/* Copies the trampoline below 1 MiB with its page map; returns the real-mode start address (page aligned), 0 without memory. */
uint64_t real_mode_trampoline_prepare(const real_mode_trampoline_target_t *target);
/* Frees the page map once no CPU runs on it any more. */
void real_mode_trampoline_release(void);
