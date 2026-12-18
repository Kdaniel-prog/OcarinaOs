/* kernel/hal/platform/time/rtc.h — CMOS real-time clock: wall-clock time at boot (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

/* Seconds since 1970-01-01 UTC as read from the CMOS clock (the firmware keeps it in UTC on our targets). */
int64_t rtc_read_unix_seconds(void);
