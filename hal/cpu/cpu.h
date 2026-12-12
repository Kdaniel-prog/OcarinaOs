/* hal/cpu/cpu.h — per-CPU setup shared by the bootstrap CPU and every application processor (see docs/scheduler.md). */
#pragma once
#include <stdint.h>

/* GDT/TSS, IDT, EFER, CR4, GS base, syscall MSRs and the per-CPU setup hooks; runs once per CPU (again after resume). */
void cpu_initialize_current(uint32_t cpu_index);
