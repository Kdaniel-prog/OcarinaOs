/* distribution/desktop/setup_wizard/clock/clock_settings.c — regional clock formats, local time in any zone, the time daemon's status (docs/desktop/setup-wizard.md#date-and-time). */
#include "setup_wizard.h"
#include "clock_settings.h"
#include "system_clock.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STATUS_FILE        "/run/ocarina/time-sync.status"
#define DAEMON_PID_FILE    "/run/ocarina/time-sync.pid"
#define LINE_CAPACITY      128
#define ZONE_VARIABLE_SIZE (SETUP_TIME_ZONE_CAPACITY + 2)
#define HOURS_PER_HALF_DAY 12
#define SECONDS_PER_MINUTE 60
#define TM_YEAR_BASE       1900
#define JANUARY            0
#define JULY               6
#define MIDDLE_OF_MONTH    15
#define NOON               12
#define LOCALE_COUNTRY_AT  3            /* "hu_HU": the country follows the underscore */

static const setup_regional_format_t regional_formats[] = {
    { "HU", SETUP_DATE_FORMAT_YEAR_FIRST_DOTS, 1, 1 },    { "US", SETUP_DATE_FORMAT_MONTH_FIRST, 0, 0 },
    { "GB", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 1 },  { "DE", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "FR", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 1 },  { "ES", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 1 },
    { "PL", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "RO", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "SK", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "CZ", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "HR", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "SI", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "RS", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "IT", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 1 },
    { "NL", SETUP_DATE_FORMAT_DAY_FIRST_DASHES, 1, 1 },   { "BR", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 0 },
    { "PT", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 1 },  { "DK", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "NO", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "SE", SETUP_DATE_FORMAT_ISO, 1, 1 },
    { "FI", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "TR", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "GR", SETUP_DATE_FORMAT_DAY_FIRST_SLASHES, 1, 1 },  { "BG", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
    { "UA", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },     { "RU", SETUP_DATE_FORMAT_DAY_FIRST_DOTS, 1, 1 },
};
static const setup_regional_format_t international = { "", SETUP_DATE_FORMAT_ISO, 1, 1 };

static const char *const date_format_names[SETUP_DATE_FORMAT_COUNT] = {
    "year_first_dots", "iso", "day_first_dots", "day_first_slashes", "day_first_dashes", "month_first",
};
static const char *const weekdays[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
                                      "October", "November", "December" };

const setup_regional_format_t *setup_regional_format(const setup_answers_t *answers) {
    const char *country = setup_languages[answers->language].locale + LOCALE_COUNTRY_AT;
    for (size_t index = 0; index < sizeof(regional_formats) / sizeof(regional_formats[0]); index++)
        if (strcmp(regional_formats[index].country, country) == 0) return &regional_formats[index];
    return &international;
}

void setup_clock_follow_language(setup_answers_t *answers) {
    const setup_regional_format_t *format = setup_regional_format(answers);
    answers->date_format = format->date_format;
    answers->clock_24_hour = format->clock_24_hour;
}

int setup_clock_settings_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "clock_automatic=%d\ntime_zone_automatic=%d\nclock_24_hour=%d\ndate_format=%s\nfirst_weekday=%s\n",
                    answers->clock_automatic, answers->time_zone_automatic, answers->clock_24_hour, date_format_names[answers->date_format],
                    setup_regional_format(answers)->week_starts_monday ? "monday" : "sunday");
}

int setup_time_zone_save(const setup_answers_t *answers) {
    setup_time_sync_status_t status;
    setup_time_sync_status_read(&status);
    const char *zone = answers->time_zone_automatic && status.time_zone[0] ? status.time_zone : answers->time_zone;
    return time_zone_apply(zone);
}

void setup_local_time(const char *zone, time_t moment, struct tm *local) {
    static char current[ZONE_VARIABLE_SIZE];
    char variable[ZONE_VARIABLE_SIZE];
    snprintf(variable, sizeof(variable), ":%s", zone);
    if (strcmp(variable, current) != 0) {
        snprintf(current, sizeof(current), "%s", variable);
        setenv("TZ", current, 1);
        tzset();
    }
    localtime_r(&moment, local);
}

void setup_time_text(const struct tm *local, int clock_24_hour, int seconds, char *text, size_t capacity) {
    int written = clock_24_hour ? snprintf(text, capacity, "%02d:%02d", local->tm_hour, local->tm_min)
                : snprintf(text, capacity, "%d:%02d", local->tm_hour % HOURS_PER_HALF_DAY ? local->tm_hour % HOURS_PER_HALF_DAY : HOURS_PER_HALF_DAY, local->tm_min);
    if (written < 0 || (size_t)written >= capacity) return;
    if (seconds) written += snprintf(text + written, capacity - (size_t)written, ":%02d", local->tm_sec);
    if (!clock_24_hour && (size_t)written < capacity) snprintf(text + written, capacity - (size_t)written, " %s", local->tm_hour < HOURS_PER_HALF_DAY ? "AM" : "PM");
}

void setup_long_date_text(const struct tm *local, setup_date_format_t format, char *text, size_t capacity) {
    const char *weekday = weekdays[local->tm_wday], *month = months[local->tm_mon];
    int year = local->tm_year + TM_YEAR_BASE;
    if (format == SETUP_DATE_FORMAT_MONTH_FIRST) snprintf(text, capacity, "%s, %s %d, %d", weekday, month, local->tm_mday, year);
    else snprintf(text, capacity, "%s, %d %s %d", weekday, local->tm_mday, month, year);
}

void setup_short_date_text(const struct tm *local, setup_date_format_t format, char *text, size_t capacity) {
    int year = local->tm_year + TM_YEAR_BASE, month = local->tm_mon + 1, day = local->tm_mday;
    switch (format) {
    case SETUP_DATE_FORMAT_YEAR_FIRST_DOTS:   snprintf(text, capacity, "%d. %02d. %02d.", year, month, day); break;
    case SETUP_DATE_FORMAT_ISO:               snprintf(text, capacity, "%d-%02d-%02d", year, month, day); break;
    case SETUP_DATE_FORMAT_DAY_FIRST_DOTS:    snprintf(text, capacity, "%02d.%02d.%d", day, month, year); break;
    case SETUP_DATE_FORMAT_DAY_FIRST_SLASHES: snprintf(text, capacity, "%02d/%02d/%d", day, month, year); break;
    case SETUP_DATE_FORMAT_DAY_FIRST_DASHES:  snprintf(text, capacity, "%02d-%02d-%d", day, month, year); break;
    default:                                  snprintf(text, capacity, "%02d/%02d/%d", month, day, year); break;
    }
}

const char *setup_date_order_name(setup_date_format_t format) {
    if (format == SETUP_DATE_FORMAT_YEAR_FIRST_DOTS || format == SETUP_DATE_FORMAT_ISO) return "Year first";
    return format == SETUP_DATE_FORMAT_MONTH_FIRST ? "Month first" : "Day first";
}

/* Mid-January and mid-July of the moment's year: if their offsets differ, the larger one is summer time, north or south. */
int setup_summer_time(const char *zone, time_t moment, char *abbreviation, size_t capacity, int *offset_minutes) {
    struct tm local, january, july;
    setup_local_time(zone, moment, &local);
    struct tm noon = { .tm_year = local.tm_year, .tm_mon = JANUARY, .tm_mday = MIDDLE_OF_MONTH, .tm_hour = NOON };
    time_t winter_moment = timegm(&noon);
    noon = (struct tm){ .tm_year = local.tm_year, .tm_mon = JULY, .tm_mday = MIDDLE_OF_MONTH, .tm_hour = NOON };
    time_t summer_moment = timegm(&noon);
    setup_local_time(zone, winter_moment, &january);
    setup_local_time(zone, summer_moment, &july);
    if (january.tm_gmtoff == july.tm_gmtoff) return 0;
    const struct tm *summer = july.tm_gmtoff > january.tm_gmtoff ? &july : &january;
    snprintf(abbreviation, capacity, "%s", summer->tm_zone);
    *offset_minutes = (int)(summer->tm_gmtoff / SECONDS_PER_MINUTE);
    return 1;
}

void setup_time_sync_status_read(setup_time_sync_status_t *status) {
    *status = (setup_time_sync_status_t){ .state = SETUP_TIME_SYNC_WAITING };
    FILE *file = fopen(STATUS_FILE, "re");
    char line[LINE_CAPACITY];
    while (file && fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\n")] = '\0';
        char *value = strchr(line, '=');
        if (!value) continue;
        *value++ = '\0';
        if (strcmp(line, "clock") == 0)
            status->state = strcmp(value, "synchronized") == 0 ? SETUP_TIME_SYNC_SYNCHRONIZED : strcmp(value, "unreachable") == 0 ? SETUP_TIME_SYNC_UNREACHABLE
                          : strcmp(value, "off") == 0 ? SETUP_TIME_SYNC_OFF : SETUP_TIME_SYNC_WAITING;
        else if (strcmp(line, "synchronized_at") == 0) status->synchronized_at = (time_t)atoll(value);
        else if (strcmp(line, "time_zone") == 0) snprintf(status->time_zone, sizeof(status->time_zone), "%s", value);
    }
    if (file) fclose(file);
}

void setup_time_sync_notify(void) {
    FILE *file = fopen(DAEMON_PID_FILE, "re");
    long pid = 0;
    if (file && fscanf(file, "%ld", &pid) == 1 && pid > 1) kill((pid_t)pid, SIGHUP);
    if (file) fclose(file);
}
