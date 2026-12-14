/* hal/cpu/smp.h — application processor startup through the Limine MP request (see docs/scheduler.md). */
#pragma once
#include <stdint.h>

#define SMP_MAXIMUM_CPUS 64

/* Start every application processor; each one does the per-CPU setup and then runs idle (the scheduler's idle loop). */
void smp_initialize(void (*idle)(void));
/* Shutdown: halts every other CPU (Linux stop_other_cpus) and waits up to 1 s for them to leave the online mask. */
void smp_stop_other_cpus(void);
