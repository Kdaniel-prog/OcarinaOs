/* kernel/hal/cpu/suspend/cpu_suspend.h — the bootstrap CPU's way into S3 and back (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>

/* Bootstrap CPU alone, interrupts off: saves the CPU state, calls enter(waking vector); 0 after the wake, else enter's error. */
int cpu_suspend(int (*enter)(uint64_t waking_vector));
