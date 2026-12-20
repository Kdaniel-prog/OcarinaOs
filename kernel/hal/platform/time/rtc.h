/* kernel/hal/platform/time/rtc.h — CMOS real-time clock: wall-clock time, setting it, /dev/rtc0 and the wake alarm (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>
#include "vfs/vfs.h"

/* A calendar date and time of day in UTC; month 1 to 12. */
typedef struct {
    int64_t  year;
    uint32_t month, day, hours, minutes, seconds;
} rtc_date_t;

/* Seconds since 1970-01-01 UTC as read from the CMOS clock (the firmware keeps it in UTC on our targets). */
int64_t rtc_read_unix_seconds(void);
/* Writes the time into the CMOS clock in UTC; 0, or -1 outside 2000 to 2099. */
int     rtc_write_unix_seconds(int64_t seconds);
rtc_date_t rtc_date_from_unix_seconds(int64_t seconds);
int64_t    rtc_unix_seconds_from_date(const rtc_date_t *date);
/* /dev/rtc0 and /dev/rtc, the Linux RTC character device (rtc_device.c). */
void rtc_device_node_create(vnode_t *device_directory);
/* /sys/class/rtc/rtc0 with wakealarm, and IRQ 8: the alarm interrupt wakes the system from s2idle, the ACPI RTC event from S3. */
void rtc_device_initialize(void);
/* After S3, interrupts off: forgets an alarm that has passed (it woke the machine) and re-arms one still ahead. */
void rtc_resume(void);
