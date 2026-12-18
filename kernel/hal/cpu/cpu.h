/* kernel/hal/cpu/cpu.h — per-CPU setup shared by the bootstrap CPU and every application processor (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

/* GDT/TSS, IDT, EFER, CR4, GS base, syscall MSRs and the per-CPU setup hooks; runs once per CPU (again after resume). */
void cpu_initialize_current(uint32_t cpu_index);
/* After S3, once cpu_control_state_restore has put CR0, CR4 and EFER back: microcode, GDT/TSS, IDT, GS base, syscall MSRs, machine checks. */
void cpu_resume_current(uint32_t cpu_index);

/* 1 once CR4.SMAP is on: the user-copy helpers (user_copy.asm) and kernel entries then use STAC/CLAC. */
extern uint8_t user_access_smap_enabled;
