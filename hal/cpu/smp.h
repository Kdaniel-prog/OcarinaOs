/* hal/cpu/smp.h — application processor startup through the Limine MP request (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

#define SMP_MAXIMUM_CPUS 64

/* Start every application processor; they set up GDT/TSS, IDT, per-CPU data and LAPIC, then idle in hlt. */
void smp_initialize(void);
