/* distribution/desktop/setup_wizard/clock/time_zones.c — the zone table: loading, lookup, nearest city, search and the dropdown lists (docs/desktop/setup-wizard.md#time-zone-data).
   The table has about 420 rows and never grows past ZONE_LIMIT, so the nearest-city and search scans stay well under a millisecond. */
#include "time_zones.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZONE_LIMIT          512
#define REGION_LIMIT        16
#define FIELD_COUNT         9
#define FOLDED_CAPACITY     128
#define LABEL_POOL_SIZE     (ZONE_LIMIT * 48)
#define OFFSET_TEXT_SIZE    16
#define MINUTES_PER_HOUR    60
#define HOURS_PER_DAY       24             /* an offset is less than a day */
#define LATIN_FIRST         0xC0          /* À: the first letter the fold table knows */
#define LATIN_LAST          0x17F         /* ſ: the last letter of Latin Extended-A */
#define UTF8_TWO_BYTES      0xC0
#define UTF8_TWO_MASK       0xE0
#define UTF8_PAYLOAD_LEAD   0x1F
#define UTF8_PAYLOAD_TAIL   0x3F
#define FULL_CIRCLE         360.0f
#define SCORE_NONE          5

/* The base letter of U+00C0 to U+017F, so "Sao" finds "São Paulo"; '?' keeps signs that are no letters. */
static const char latin_fold[] =
    "aaaaaaaceeeeiiiidnooooo?ouuuuyts" "aaaaaaaceeeeiiiidnooooo?ouuuuyty"
    "aaaaaaccccccccddddeeeeeeeeeegggggggghhhhiiiiiiiiiijjjjkkklllllllll"
    "lnnnnnnnnnoooooooorrrrrrssssssssttttttuuuuuuuuuuuuwwyyyzzzzzzs";

static struct {
    setup_time_zone_t zones[ZONE_LIMIT];
    int               count;
    char             *text;
    toolkit_option_t  regions[REGION_LIMIT];
    int               region_first[REGION_LIMIT], region_count;
    toolkit_option_t  cities[ZONE_LIMIT];
    int               city_zones[ZONE_LIMIT], city_count, cities_region;
    toolkit_option_t  names[ZONE_LIMIT];
    int               name_zones[ZONE_LIMIT], name_count;
    char              label_pool[LABEL_POOL_SIZE];
    char              region_names[REGION_LIMIT][FOLDED_CAPACITY];
} table = { .cities_region = -1 };

/* Lower case without accents, for comparing names the way people type them. */
static void text_fold(const char *text, char *folded, size_t capacity) {
    size_t length = 0;
    for (const unsigned char *character = (const unsigned char *)text; *character && length + 1 < capacity; character++) {
        unsigned value = *character;
        if ((value & UTF8_TWO_MASK) == UTF8_TWO_BYTES && character[1]) {
            unsigned code = (value & UTF8_PAYLOAD_LEAD) << 6 | (character[1] & UTF8_PAYLOAD_TAIL);
            character++;
            if (code >= LATIN_FIRST && code <= LATIN_LAST && code - LATIN_FIRST < sizeof(latin_fold) - 1) folded[length++] = latin_fold[code - LATIN_FIRST];
            continue;
        }
        folded[length++] = (char)(value >= 'A' && value <= 'Z' ? value - 'A' + 'a' : value == '_' ? ' ' : value);
    }
    folded[length] = '\0';
}

static int fields_split(char *line, char *fields[FIELD_COUNT]) {
    for (int index = 0; index < FIELD_COUNT; index++) {
        fields[index] = line;
        char *tab = strchr(line, '\t');
        if (index < FIELD_COUNT - 1) {
            if (!tab) return -1;
            *tab = '\0';
            line = tab + 1;
        }
    }
    return 0;
}

static int region_add(const char *zone, int index) {
    const char *slash = strchr(zone, '/');
    size_t length = slash ? (size_t)(slash - zone) : strlen(zone);
    int last = table.region_count - 1;
    if (last >= 0 && strncmp(table.region_names[last], zone, length) == 0 && !table.region_names[last][length]) return 0;
    if (table.region_count == REGION_LIMIT || length >= FOLDED_CAPACITY) return -1;
    memcpy(table.region_names[table.region_count], zone, length);
    table.region_names[table.region_count][length] = '\0';
    table.regions[table.region_count] = (toolkit_option_t){ table.region_names[table.region_count], NULL };
    table.region_first[table.region_count++] = index;
    return 0;
}

static int row_parse(char *line) {
    char *fields[FIELD_COUNT];
    if (line[0] == '#' || !line[0]) return 0;
    if (table.count == ZONE_LIMIT || fields_split(line, fields) < 0) return -1;
    fields[FIELD_COUNT - 1][strcspn(fields[FIELD_COUNT - 1], "\r\n")] = '\0';
    setup_time_zone_t *zone = &table.zones[table.count];
    *zone = (setup_time_zone_t){ fields[0], fields[1], fields[5], fields[6], fields[7], strtof(fields[2], NULL), strtof(fields[3], NULL),
                                 atoi(fields[4]), atoi(fields[8]) };
    return region_add(zone->zone, table.count++);
}

static int name_order(const void *first, const void *second) {
    const setup_time_zone_t *a = &table.zones[*(const int *)first], *b = &table.zones[*(const int *)second];
    if (a->standard_offset != b->standard_offset) return a->standard_offset - b->standard_offset;
    return strcmp(a->name, b->name);
}

/* "Central European Time (UTC+01:00)", one per name and offset, ordered by offset as Windows lists them. */
static void names_build(void) {
    size_t used = 0;
    for (int index = 0; index < table.count; index++)
        if (table.zones[index].dropdown_target) table.name_zones[table.name_count++] = index;
    qsort(table.name_zones, (size_t)table.name_count, sizeof(int), name_order);
    for (int option = 0; option < table.name_count; option++) {
        const setup_time_zone_t *zone = &table.zones[table.name_zones[option]];
        char offset[OFFSET_TEXT_SIZE];
        setup_utc_offset_text(zone->standard_offset, offset, sizeof(offset));
        int length = snprintf(table.label_pool + used, sizeof(table.label_pool) - used, "%s (%s)", zone->name, offset);
        if (length < 0 || used + (size_t)length + 1 > sizeof(table.label_pool)) { table.name_count = option; return; }
        table.names[option] = (toolkit_option_t){ table.label_pool + used, NULL };
        used += (size_t)length + 1;
    }
}

int setup_time_zones_load(void) {
    if (table.count) return table.count;
    FILE *file = fopen(SETUP_TIME_ZONES_PATH, "re");
    if (!file) return 0;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    rewind(file);
    table.text = size > 0 ? malloc((size_t)size + 1) : NULL;
    int ok = table.text && fread(table.text, 1, (size_t)size, file) == (size_t)size;
    fclose(file);
    if (!ok) { free(table.text); table.text = NULL; return 0; }
    table.text[size] = '\0';
    for (char *line = strtok(table.text, "\n"); line; line = strtok(NULL, "\n"))
        if (row_parse(line) < 0) { fprintf(stderr, "[setup] %s is damaged\n", SETUP_TIME_ZONES_PATH); table.count = table.region_count = 0; return 0; }
    names_build();
    return table.count;
}

int setup_time_zone_count(void) {
    return table.count;
}

const setup_time_zone_t *setup_time_zone_at(int index) {
    return index >= 0 && index < table.count ? &table.zones[index] : NULL;
}

int setup_time_zone_find(const char *zone) {
    int low = 0, high = table.count;
    while (low < high) {
        int middle = low + (high - low) / 2, order = strcmp(zone, table.zones[middle].zone);
        if (order == 0) return middle;
        if (order < 0) high = middle; else low = middle + 1;
    }
    return -1;
}

int setup_time_zone_nearest(float latitude, float longitude) {
    int nearest = -1;
    float best = 0;
    for (int index = 0; index < table.count; index++) {
        const setup_time_zone_t *zone = &table.zones[index];
        float east = zone->longitude - longitude, north = zone->latitude - latitude;
        if (east < 0) east = -east;
        if (east > FULL_CIRCLE / 2) east = FULL_CIRCLE - east;
        float distance = east * east + north * north;
        if (nearest < 0 || distance < best) { nearest = index; best = distance; }
    }
    return nearest;
}

/* 0 the city starts with the text, 1 the country does, 2 and 3 they contain it, 4 the zone or its name does; SCORE_NONE: no match. */
static int search_score(const setup_time_zone_t *zone, const char *folded_text) {
    char city[FOLDED_CAPACITY], country[FOLDED_CAPACITY], zone_name[FOLDED_CAPACITY], name[FOLDED_CAPACITY];
    text_fold(zone->city, city, sizeof(city));
    text_fold(zone->country_name, country, sizeof(country));
    size_t length = strlen(folded_text);
    if (strncmp(city, folded_text, length) == 0) return 0;
    if (strncmp(country, folded_text, length) == 0) return 1;
    if (strstr(city, folded_text)) return 2;
    if (strstr(country, folded_text)) return 3;
    text_fold(zone->zone, zone_name, sizeof(zone_name));
    text_fold(zone->name, name, sizeof(name));
    return strstr(zone_name, folded_text) || strstr(name, folded_text) ? 4 : SCORE_NONE;
}

int setup_time_zone_search(const char *text, int results[SETUP_SEARCH_RESULTS]) {
    char folded[FOLDED_CAPACITY];
    int scores[SETUP_SEARCH_RESULTS], count = 0;
    text_fold(text, folded, sizeof(folded));
    if (!folded[0]) return 0;
    for (int index = 0; index < table.count; index++) {
        int score = search_score(&table.zones[index], folded);
        if (score == SCORE_NONE || (count == SETUP_SEARCH_RESULTS && score >= scores[count - 1])) continue;
        int position = count < SETUP_SEARCH_RESULTS ? count++ : count - 1;
        for (; position > 0 && scores[position - 1] > score; position--) { scores[position] = scores[position - 1]; results[position] = results[position - 1]; }
        scores[position] = score;
        results[position] = index;
    }
    return count;
}

void setup_utc_offset_text(int minutes, char *text, int capacity) {
    int magnitude = minutes < 0 ? -minutes : minutes;
    snprintf(text, (size_t)capacity, "UTC%s%02d:%02d", minutes < 0 ? "\u2212" : "+", magnitude / MINUTES_PER_HOUR % HOURS_PER_DAY, magnitude % MINUTES_PER_HOUR);
}

const toolkit_option_t *setup_region_options(int *count) {
    *count = table.region_count;
    return table.regions;
}

int setup_region_of(int zone_index) {
    int region = 0;
    while (region + 1 < table.region_count && table.region_first[region + 1] <= zone_index) region++;
    return region;
}

static int city_order(const void *first, const void *second) {
    char a[FOLDED_CAPACITY], b[FOLDED_CAPACITY];
    text_fold(table.zones[*(const int *)first].city, a, sizeof(a));
    text_fold(table.zones[*(const int *)second].city, b, sizeof(b));
    return strcmp(a, b);
}

const toolkit_option_t *setup_city_options(int region, int *count, const int **zone_of) {
    if (region != table.cities_region && region >= 0 && region < table.region_count) {
        int first = table.region_first[region], last = region + 1 < table.region_count ? table.region_first[region + 1] : table.count;
        table.city_count = 0;
        for (int index = first; index < last; index++) table.city_zones[table.city_count++] = index;
        qsort(table.city_zones, (size_t)table.city_count, sizeof(int), city_order);
        for (int option = 0; option < table.city_count; option++) {
            const setup_time_zone_t *zone = &table.zones[table.city_zones[option]];
            table.cities[option] = (toolkit_option_t){ zone->city, zone->country_name };
        }
        table.cities_region = region;
    }
    *count = table.city_count;
    *zone_of = table.city_zones;
    return table.cities;
}

const toolkit_option_t *setup_time_zone_name_options(int *count, const int **zone_of) {
    *count = table.name_count;
    *zone_of = table.name_zones;
    return table.names;
}

int setup_time_zone_name_option(int zone_index) {
    const setup_time_zone_t *zone = &table.zones[zone_index];
    for (int option = 0; option < table.name_count; option++) {
        const setup_time_zone_t *target = &table.zones[table.name_zones[option]];
        if (target->standard_offset == zone->standard_offset && strcmp(target->name, zone->name) == 0) return option;
    }
    return -1;
}
