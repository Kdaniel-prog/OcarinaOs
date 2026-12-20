/* distribution/desktop/setup_wizard/clock/time_zones.h — the zone table (tools/make_time_zones.py): cities, countries, names, search (docs/desktop/setup-wizard.md#time-zone-data). */
#pragma once
#include "toolkit.h"

#define SETUP_TIME_ZONES_PATH  "/usr/share/ocarina/time-zones.table"
#define SETUP_SEARCH_RESULTS   6

typedef struct {
    const char *zone, *country, *city, *country_name, *name;   /* "Europe/Budapest", "HU", "Budapest", "Hungary", "Central European Time" */
    float       latitude, longitude;
    int         standard_offset;                               /* minutes east of UTC outside summer time */
    int         dropdown_target;                               /* the zone the "Time zone" dropdown picks for its name */
} setup_time_zone_t;

/* Reads the table once; returns the number of zones, 0 when the file is missing or damaged. */
int setup_time_zones_load(void);
int setup_time_zone_count(void);
const setup_time_zone_t *setup_time_zone_at(int index);
/* The index of the zone by its IANA name (binary search: the table is sorted), or -1. */
int setup_time_zone_find(const char *zone);
/* The zone city nearest to the point, or -1 when there are none. */
int setup_time_zone_nearest(float latitude, float longitude);
/* Up to SETUP_SEARCH_RESULTS zones whose city, country or zone name contains the text (accents ignored), best first; returns the count. */
int setup_time_zone_search(const char *text, int results[SETUP_SEARCH_RESULTS]);

/* "UTC+01:00", "UTC−03:30" (a real minus sign, as Windows writes it). */
void setup_utc_offset_text(int minutes, char *text, int capacity);

/* The dropdown lists: regions ("Europe"), the cities of one region, and the time zone names with their offsets. */
const toolkit_option_t *setup_region_options(int *count);
/* The region of a zone: its index in the region options. */
int setup_region_of(int zone_index);
/* The region's cities; zone_of[option] is the zone index of each. */
const toolkit_option_t *setup_city_options(int region, int *count, const int **zone_of);
const toolkit_option_t *setup_time_zone_name_options(int *count, const int **zone_of);
/* The time zone name option that shows the zone (the same name and offset). */
int setup_time_zone_name_option(int zone_index);
