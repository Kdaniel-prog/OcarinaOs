/* distribution/desktop/shell/clock_format/clock_format.h — dates and times the way /etc/ocarina/clock.conf asks (docs/desktop/shell.md#clock-format). */
#pragma once
#include <stddef.h>
#include <time.h>

#define CLOCK_FORMAT_FILE "/etc/ocarina/clock.conf"

typedef struct {
    int  clock_24_hour;
    char date_format[24];                  /* the date_format the setup wizard's date page wrote: "day_first_dots" */
} clock_format_t;

/* The settings, or 24-hour ISO dates when the file is missing. */
void clock_format_read(clock_format_t *format);
/* "2026-12-19", "19.12.2026", "12/19/2026" ... */
void clock_format_date(const clock_format_t *format, const struct tm *local, char *text, size_t capacity);
/* "14:32" or "2:32 PM". */
void clock_format_time(const clock_format_t *format, const struct tm *local, char *text, size_t capacity);
