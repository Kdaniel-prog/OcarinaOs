/* kernel/hal/cpu/smp/per_cpu.h — one data block per CPU, reached through GS in kernel mode (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "smp.h"
#include "hal/cpu/msr.h"

struct thread;

#define KERNEL_SPACE_START 0xFFFF800000000000ULL   /* lowest higher-half address */

/* The first two fields are read by kernel/arch/x86_64/syscall.asm, the third by per_cpu_current(): keep their offsets. */
typedef struct per_cpu {
    uint64_t           user_rsp;               // +0: user RSP scratch slot on syscall entry
    uint64_t           kernel_rsp;             // +8: kernel RSP loaded on every syscall entry
    struct per_cpu    *self;                   // +16
    uint32_t           index;                  // 0 = bootstrap CPU
    uint32_t           local_apic_id;
    struct thread     *current_thread;
    volatile uint32_t  reschedule_requested;   // set by the timer, a wake-up or a reschedule IPI
    volatile uint32_t  idle;                   // in hlt with the tick stopped
    volatile uint64_t  active_pagemap;         // CR3 of the running thread, read by TLB shootdown
} per_cpu_t;

_Static_assert(offsetof(per_cpu_t, kernel_rsp) == 8, "syscall.asm reads kernel_rsp at gs:8");
_Static_assert(offsetof(per_cpu_t, self) == 16, "per_cpu_current reads self at gs:16");

extern per_cpu_t per_cpu_blocks[SMP_MAXIMUM_CPUS];
extern volatile uint64_t per_cpu_online_mask;   /* bit n = CPU n has finished cpu_initialize_current */

/* Volatile so the compiler re-reads GS after every call: a blocked thread can resume on another CPU. */
static inline per_cpu_t *per_cpu_current(void) {
    per_cpu_t *cpu;
    __asm__ volatile("mov %%gs:16, %0" : "=r"(cpu));
    return cpu;
}

/* Through MSR_GS_BASE: also right in an NMI before swapgs and before the CPU is set up (NULL then). */
static inline per_cpu_t *per_cpu_from_msr(void) {
    uint64_t base = msr_read(MSR_GS_BASE);
    return base >= KERNEL_SPACE_START ? (per_cpu_t *)base : NULL;
}
