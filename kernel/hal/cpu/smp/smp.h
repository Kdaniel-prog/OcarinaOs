/* kernel/hal/cpu/smp/smp.h — application processor startup through the Limine MP request (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

#define SMP_MAXIMUM_CPUS 64

/* Start every application processor; each one does the per-CPU setup and then runs idle (the scheduler's idle loop). */
void smp_initialize(void (*idle)(void));

/* Panic and kexec: halt every other online CPU through an NMI and wait (bounded) until each has stopped. */
void smp_stop_other_cpus(void);
/* 1 while a stop is under way: the NMI handler then parks its CPU with smp_stopped_cpu_halt. */
int  smp_stop_requested(void);
void __attribute__((noreturn)) smp_stopped_cpu_halt(void);
