/* distribution/desktop/shell/clock_format/clock_format.c — the date orders of the setup wizard's date and time page. */
#include "clock_format/clock_format.h"
#include <stdio.h>
#include <string.h>

#define TM_YEAR_BASE        1900
#define HOURS_PER_HALF_DAY  12

void clock_format_read(clock_format_t *format) {
    format->clock_24_hour = 1;
    snprintf(format->date_format, sizeof(format->date_format), "iso");
    FILE *file = fopen(CLOCK_FORMAT_FILE, "re");
    if (!file) return;
    char line[128];
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, "clock_24_hour=", 14) == 0) format->clock_24_hour = line[14] != '0';
        else if (strncmp(line, "date_format=", 12) == 0) snprintf(format->date_format, sizeof(format->date_format), "%.23s", line + 12);
    }
    fclose(file);
}

void clock_format_date(const clock_format_t *format, const struct tm *local, char *text, size_t capacity) {
    int year = local->tm_year + TM_YEAR_BASE, month = local->tm_mon + 1, day = local->tm_mday;
    const char *order = format->date_format;
    if (strcmp(order, "year_first_dots") == 0) snprintf(text, capacity, "%d. %02d. %02d.", year, month, day);
    else if (strcmp(order, "day_first_dots") == 0) snprintf(text, capacity, "%02d.%02d.%d", day, month, year);
    else if (strcmp(order, "day_first_slashes") == 0) snprintf(text, capacity, "%02d/%02d/%d", day, month, year);
    else if (strcmp(order, "day_first_dashes") == 0) snprintf(text, capacity, "%02d-%02d-%d", day, month, year);
    else if (strcmp(order, "month_first") == 0) snprintf(text, capacity, "%02d/%02d/%d", month, day, year);
    else snprintf(text, capacity, "%d-%02d-%02d", year, month, day);
}

void clock_format_time(const clock_format_t *format, const struct tm *local, char *text, size_t capacity) {
    if (format->clock_24_hour) { snprintf(text, capacity, "%02d:%02d", local->tm_hour, local->tm_min); return; }
    int hour = local->tm_hour % HOURS_PER_HALF_DAY ? local->tm_hour % HOURS_PER_HALF_DAY : HOURS_PER_HALF_DAY;
    snprintf(text, capacity, "%d:%02d %s", hour, local->tm_min, local->tm_hour < HOURS_PER_HALF_DAY ? "AM" : "PM");
}
