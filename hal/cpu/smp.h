/* hal/cpu/smp.h — application processor startup through the Limine MP request (see docs/scheduler.md). */
#pragma once
#include <stdint.h>

#define SMP_MAXIMUM_CPUS 64

/* Start every application processor; each one does the per-CPU setup and then runs idle (the scheduler's idle loop). */
void smp_initialize(void (*idle)(void));
