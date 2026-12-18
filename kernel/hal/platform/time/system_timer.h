/* kernel/hal/platform/time/system_timer.h — monotonic clock (invariant TSC or HPET), wall-clock offset and per-CPU one-shot timer (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

#define SYSTEM_TIMER_NANOSECONDS_PER_TICK 10000000ULL   /* tick_count unit: 10 ms */
#define SYSTEM_TIMER_TICKS_PER_SECOND     (1000000000ULL / SYSTEM_TIMER_NANOSECONDS_PER_TICK)

/* Monotonic time in SYSTEM_TIMER_NANOSECONDS_PER_TICK units, kept for code that waits on ticks; see docs/kernel/scheduler.md. */
extern volatile uint64_t tick_count;

/* Calibrate the TSC and the LAPIC timer against the HPET (or the PIT), pick the clock source, read the CMOS clock.
   Needs the IOAPIC and the bootstrap LAPIC; briefly enables interrupts. */
void system_timer_initialize(void);
/* Put the calling application processor's LAPIC timer into the one-shot mode chosen at boot. */
void system_timer_initialize_application_processor(void);

uint64_t system_timer_nanoseconds(void);             /* monotonic, starts near 0 at boot */
/* Linux local_clock: the TSC in nanoseconds, cheap even when the clock source is the HPET; steady on one CPU only. */
uint64_t system_timer_cpu_clock(void);
typedef struct system_timer_tsc {
    uint64_t tsc_at_base, nanoseconds_at_base, tsc_to_nanoseconds;   /* 32.32 fixed point */
} system_timer_tsc_t;
/* 1 when the TSC is the clock source, with the line system_timer_nanoseconds() follows (the vDSO reads it in user mode). */
int      system_timer_tsc_parameters(system_timer_tsc_t *parameters);
int      system_timer_ready(void);                   /* the clock runs (calibration is done) */
int64_t  system_timer_realtime_offset(void);         /* Unix time in nanoseconds at monotonic 0 */
void     system_timer_set_realtime_offset(int64_t offset);   /* clock_settime, adjtimex (kernel/compatibility/linux/system/time/time.c) */
uint64_t system_timer_suspended_nanoseconds(void);  /* total time in S3 (RTC seconds): CLOCK_BOOTTIME = monotonic + this */
void     system_timer_update_ticks(uint64_t now);    /* advance tick_count to now */

/* Fire the calling CPU's timer interrupt at deadline (monotonic nanoseconds); 0 disarms it. */
void system_timer_set_event(uint64_t deadline);

/* Busy-waits for a short hardware delay on the clock; before calibration, on port 0x80 writes (about 1 us each). */
void     system_timer_delay_microseconds(uint32_t microseconds);

/* S3 on the bootstrap CPU: the clock stops, then continues; the wall clock moves on by the RTC time asleep. */
void system_timer_suspend(void);
void system_timer_resume(void);
/* Re-base the clock on the current counter values so monotonic time continues (boot, and resume after suspend). */
void system_timer_resynchronize(void);
