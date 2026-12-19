/* distribution/desktop/setup_wizard/clock/clock_settings.h — regional clock formats, local time in any zone, the time daemon's status (docs/desktop/setup-wizard.md#date-and-time). */
#pragma once
#include "answers.h"
#include <stddef.h>
#include <time.h>

#define SETUP_TIME_TEXT_CAPACITY 64

typedef enum {
    SETUP_TIME_SYNC_WAITING,          /* no answer yet */
    SETUP_TIME_SYNC_SYNCHRONIZED,
    SETUP_TIME_SYNC_UNREACHABLE,      /* no server answered */
    SETUP_TIME_SYNC_OFF,
} setup_time_sync_state_t;

typedef struct {
    setup_time_sync_state_t state;
    time_t                  synchronized_at;          /* 0: never */
    char                    time_zone[SETUP_TIME_ZONE_CAPACITY];   /* the zone the network location gave, "" none */
} setup_time_sync_status_t;

/* What the language's country writes: date order, clock, first day of the week. */
typedef struct {
    const char         *country;      /* ISO 3166 code: the second half of the locale */
    setup_date_format_t date_format;
    int                 clock_24_hour, week_starts_monday;
} setup_regional_format_t;

const setup_regional_format_t *setup_regional_format(const setup_answers_t *answers);
/* Sets the clock and date formats the language's country uses (setup_answers_follow_language calls it). */
void setup_clock_follow_language(setup_answers_t *answers);
/* /etc/ocarina/clock.conf for answers.c. */
int  setup_clock_settings_format(const setup_answers_t *answers, char *buffer, size_t capacity);
/* Points /etc/timezone and /etc/localtime at the zone: the detected one while "Set time zone automatically" is on. */
int  setup_time_zone_save(const setup_answers_t *answers);

/* The local time of the moment in the zone (glibc reads /usr/share/zoneinfo). */
void setup_local_time(const char *zone, time_t moment, struct tm *local);
/* "14:32" or "2:32 PM"; with seconds "14:32:05". */
void setup_time_text(const struct tm *local, int clock_24_hour, int seconds, char *text, size_t capacity);
/* "Saturday, 12 December 2026", or "Saturday, December 12, 2026" when the month comes first. */
void setup_long_date_text(const struct tm *local, setup_date_format_t format, char *text, size_t capacity);
/* "2026. 12. 12.", "12/12/2026"... */
void setup_short_date_text(const struct tm *local, setup_date_format_t format, char *text, size_t capacity);
/* "Year first", "Day first", "Month first". */
const char *setup_date_order_name(setup_date_format_t format);
/* The summer time of the zone this year ("CEST", UTC offset in minutes); 0 when it has none. */
int  setup_summer_time(const char *zone, time_t moment, char *abbreviation, size_t capacity, int *offset_minutes);

void setup_time_sync_status_read(setup_time_sync_status_t *status);
/* Tells ocarina-time-sync that clock.conf changed (SIGHUP), so it syncs or stops at once. */
void setup_time_sync_notify(void);
