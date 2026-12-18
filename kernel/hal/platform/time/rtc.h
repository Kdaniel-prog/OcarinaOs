/* kernel/hal/platform/time/rtc.h — CMOS real-time clock: wall-clock time and the wake alarm (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>

/* Seconds since 1970-01-01 UTC as read from the CMOS clock (the firmware keeps it in UTC on our targets). */
int64_t rtc_read_unix_seconds(void);
/* /sys/class/rtc/rtc0 with wakealarm, and IRQ 8: the alarm interrupt wakes the system from s2idle, the ACPI RTC event from S3. */
void rtc_device_initialize(void);
/* After S3, interrupts off: forgets an alarm that has passed (it woke the machine) and re-arms one still ahead. */
void rtc_resume(void);
