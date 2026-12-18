/* kernel/compatibility/linux/vdso/vdso_data.h — the clock page the kernel writes and the vDSO reads (Linux vvar); see docs/kernel/linux-abi.md ("vDSO"). */
#pragma once
#include <stdint.h>

#define VDSO_DATA_BYTES 4096   /* one page, mapped read-only right below the vDSO image */

typedef struct vdso_data {
    uint32_t sequence;               /* odd while the kernel writes; a reader retries when it changed */
    uint32_t tsc_clock;              /* 1: the monotonic clock is the TSC, so the vDSO reads it; 0: system call */
    uint32_t realtime_linear;        /* 1: no NTP phase or adjtime slew runs, so CLOCK_REALTIME is a line */
    uint32_t processor_id_in_tsc_aux; /* 1: RDTSCP gives the CPU number (getcpu) */
    uint64_t tsc_at_base;            /* monotonic = nanoseconds_at_base + (TSC - tsc_at_base) * tsc_to_nanoseconds >> 32 */
    uint64_t nanoseconds_at_base;
    uint64_t tsc_to_nanoseconds;
    int64_t  realtime_offset;        /* realtime = monotonic + realtime_offset + correction since realtime_epoch */
    uint64_t realtime_epoch;
    int64_t  realtime_rate;          /* NTP frequency: nanoseconds per nanosecond << 48, as kernel/.../system/time.c */
    int32_t  timezone_minutes_west;
    int32_t  timezone_daylight_saving;
    uint64_t boottime_offset;        /* CLOCK_BOOTTIME = monotonic + time spent suspended */
} vdso_data_t;

_Static_assert(sizeof(vdso_data_t) <= VDSO_DATA_BYTES, "the clock data fits in one page");
