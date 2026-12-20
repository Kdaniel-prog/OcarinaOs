/* distribution/desktop/setup_wizard/clock/page_time_zone.c — page 4: the time zone on a world map, by search or by dropdowns (docs/design/setup-timezone-mockup.png). */
#include "setup_wizard.h"
#include "clock_settings.h"
#include "time_zones.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define WORLD_MAP_PATH        "/usr/share/ocarina/world-map.svg"
#define MAP_WIDTH             1000.0f       /* the drawing's units (tools/make_time_zones.py) */
#define MAP_HEIGHT            395.0f
#define DEGREES_PER_UNIT      0.36f
#define TOP_LATITUDE          84.0f
#define DEGREES_PER_HOUR      15.0f
#define MINUTES_PER_HOUR      60
#define TOOLBAR_HEIGHT        40.0f
#define TOOLBAR_GAP           14.0f
#define TOOLBAR_BOTTOM        12.0f
#define CHIP_PADDING_LEFT     14.0f
#define CHIP_PADDING_RIGHT    6.0f
#define CHIP_ICON_SIZE        18.0f
#define CHIP_GAP              10.0f
#define CHIP_LINK_PADDING_X   10.0f
#define CHIP_LINK_HEIGHT      28.0f
#define TEXT_SIZE             14.0f
#define MAP_RADIUS            12.0f
#define MAP_STROKE            0x1AFFFFFFu
#define BAND_FILL             0x334CC2FFu
#define BAND_STROKE           0x994CC2FFu
#define LAND_CHOSEN           0xFF2E95D3u
#define PIN_SIZE              36.0f
#define PIN_COLOR             0xFFF0605Au
#define PIN_RING              18.0f
#define TOOLTIP_FILL          0xEB181A20u
#define TOOLTIP_STROKE        0x24FFFFFFu
#define TOOLTIP_PADDING_X     16.0f
#define TOOLTIP_PADDING_Y     10.0f
#define TOOLTIP_RADIUS        10.0f
#define TOOLTIP_OFFSET_X      26.0f
#define TOOLTIP_OFFSET_Y      58.0f
#define TOOLTIP_TITLE_SIZE    17.0f
#define TOOLTIP_LINE_TOP      3.0f
#define TOOLTIP_GAP           8.0f
#define TOOLTIP_CLOCK_SIZE    16.0f
#define ABBREVIATION_COLOR    0xFFA8E2FFu
#define ZOOM_SIZE             36.0f
#define ZOOM_INSET            12.0f
#define ZOOM_FILL             0xD9181A20u
#define ZOOM_STROKE           0x1FFFFFFFu
#define ZOOM_LIMIT            4.0f
#define RULER_HEIGHT          26.0f
#define RULER_FILL            0xBF040A14u
#define RULER_TEXT_SIZE       11.0f
#define RULER_TEXT_COLOR      0x8CFFFFFFu
#define RULER_BOTTOM          5.0f
#define RULER_PILL_PADDING_X  7.0f
#define RULER_FIRST_HOUR      (-11)
#define RULER_LAST_HOUR       11
#define PICKERS_TOP           14.0f
#define PICKER_GAP            16.0f
#define PICKER_LABEL_SIZE     12.8f
#define PICKER_LABEL_GAP      6.0f
#define PICKER_HEIGHT         40.0f
#define REGION_WIDTH          220.0f
#define CITY_WIDTH            260.0f
#define NAME_WIDTH            330.0f
#define NOW_TIME_SIZE         24.0f
#define RESULTS_ROW_HEIGHT    44.0f
#define RESULTS_RADIUS        8.0f
#define RESULTS_FILL          0xF52C2C30u
#define RESULTS_PADDING       6.0f
#define TEXT_CAPACITY         160
#define OFFSET_CAPACITY       24            /* "UTC−03:30", "CEST" */
#define SEARCH_CAPACITY       64
#define COUNTRY_SLOTS         (26 * 26)
#define COUNTRY_OFFSET_LIMIT  2
#define DETECT_INTERVAL       2000
#define MILLISECONDS          1000
#define SECONDS_PER_MINUTE    60

/* The standard offsets a country's zones use, to colour the countries of the chosen zone (two at most: Spain, not Russia). */
typedef struct {
    int offsets[COUNTRY_OFFSET_LIMIT];
    int count;                         /* COUNTRY_OFFSET_LIMIT + 1: more than the limit */
} country_offsets_t;

typedef struct {
    toolkit_vector_t *map;
    toolkit_image_t  *image;           /* the map drawn for the zone, size and zoom below */
    int               image_zone;
    float             image_width, image_height, image_zoom;
    float             zoom;            /* 1, 2 or 4: the view centres on the chosen city */
    char              search[SEARCH_CAPACITY];
    int               region, city, name;            /* the dropdowns' choices */
    int               applied_region, applied_city, applied_name;
    setup_scroll_t    scroll;
    country_offsets_t countries[COUNTRY_SLOTS];
} time_zone_page_t;

static time_zone_page_t page_state = { .image_zone = -1, .zoom = 1 };

typedef struct {
    toolkit_canvas_t *canvas;
    setup_wizard_t   *wizard;
    int               zone;            /* the chosen zone's index, -1 when the table has none */
} page_t;

static int country_slot(const char *country) {
    if (country[0] < 'A' || country[0] > 'Z' || country[1] < 'A' || country[1] > 'Z') return -1;
    return (country[0] - 'A') * 26 + (country[1] - 'A');
}

static void countries_collect(void) {
    memset(page_state.countries, 0, sizeof(page_state.countries));
    for (int index = 0; index < setup_time_zone_count(); index++) {
        const setup_time_zone_t *zone = setup_time_zone_at(index);
        int slot = country_slot(zone->country);
        if (slot < 0) continue;
        country_offsets_t *country = &page_state.countries[slot];
        int known = 0;
        for (int offset = 0; offset < country->count && offset < COUNTRY_OFFSET_LIMIT; offset++) known |= country->offsets[offset] == zone->standard_offset;
        if (known || country->count > COUNTRY_OFFSET_LIMIT) continue;
        if (country->count < COUNTRY_OFFSET_LIMIT) country->offsets[country->count] = zone->standard_offset;
        country->count++;
    }
}

static int country_in_offset(const char *country, int offset) {
    int slot = country_slot(country);
    if (slot < 0) return 0;
    const country_offsets_t *entry = &page_state.countries[slot];
    if (entry->count > COUNTRY_OFFSET_LIMIT) return 0;
    for (int index = 0; index < entry->count; index++)
        if (entry->offsets[index] == offset) return 1;
    return 0;
}

static void zone_choose(setup_wizard_t *wizard, int zone, int automatic) {
    setup_answers_t *answers = &wizard->answers;
    snprintf(answers->time_zone, sizeof(answers->time_zone), "%s", setup_time_zone_at(zone)->zone);
    answers->time_zone_automatic = automatic;
    page_state.search[0] = 0;
}

/* While "detected" is on, the zone follows what ocarina-time-sync found from the network location. */
static void detection_follow(toolkit_canvas_t *canvas, setup_wizard_t *wizard) {
    if (!wizard->answers.time_zone_automatic) return;
    setup_time_sync_status_t status;
    setup_time_sync_status_read(&status);
    int zone = status.time_zone[0] ? setup_time_zone_find(status.time_zone) : -1;
    if (zone >= 0 && strcmp(wizard->answers.time_zone, status.time_zone)) zone_choose(wizard, zone, 1);
    if (zone < 0) toolkit_redraw_after(canvas, DETECT_INTERVAL);
}

static void time_zone_enter(setup_wizard_t *wizard) {
    (void)wizard;
    if (setup_time_zones_load() && !page_state.map) {
        page_state.map = toolkit_vector_open(WORLD_MAP_PATH);
        countries_collect();
    }
    page_state.search[0] = 0;
    page_state.applied_region = page_state.applied_city = page_state.applied_name = -1;
}

static int city_option_of(int region, int zone) {
    int count;
    const int *zone_of;
    setup_city_options(region, &count, &zone_of);
    for (int option = 0; option < count; option++)
        if (zone_of[option] == zone) return option;
    return 0;
}

/* The dropdowns write their choice at the end of a frame: a changed one picks the zone, then all three follow it. */
static void pickers_apply(setup_wizard_t *wizard, int zone) {
    int count;
    const int *zone_of;
    if (page_state.applied_region >= 0) {
        if (page_state.region != page_state.applied_region) {
            setup_city_options(page_state.region, &count, &zone_of);
            if (count) zone_choose(wizard, zone = zone_of[0], 0);
        } else if (page_state.city != page_state.applied_city) {
            setup_city_options(page_state.region, &count, &zone_of);
            if (page_state.city < count) zone_choose(wizard, zone = zone_of[page_state.city], 0);
        } else if (page_state.name != page_state.applied_name) {
            setup_time_zone_name_options(&count, &zone_of);
            if (page_state.name < count) zone_choose(wizard, zone = zone_of[page_state.name], 0);
        }
    }
    page_state.applied_region = page_state.region = setup_region_of(zone);
    page_state.applied_city = page_state.city = city_option_of(page_state.region, zone);
    page_state.applied_name = page_state.name = setup_time_zone_name_option(zone);
}

static int map_paint(const char *id, toolkit_vector_paint_t *paint, void *context) {
    const setup_time_zone_t *zone = context;
    int minutes;
    if (sscanf(id, "zone:%d", &minutes) == 1 && minutes == zone->standard_offset) { paint->fill = BAND_FILL; paint->stroke = BAND_STROKE; }
    else if (!strncmp(id, "land:", 5) && country_in_offset(id + 5, zone->standard_offset)) paint->fill = LAND_CHOSEN;
    return 1;
}

/* The part of the drawing on screen: all of it, or a zoomed part around the city, kept inside the drawing. */
static toolkit_rectangle_t map_view(const setup_time_zone_t *zone) {
    float width = MAP_WIDTH / page_state.zoom, height = MAP_HEIGHT / page_state.zoom;
    float x = (zone->longitude + 180.0f) / DEGREES_PER_UNIT - width / 2, y = (TOP_LATITUDE - zone->latitude) / DEGREES_PER_UNIT - height / 2;
    x = x < 0 ? 0 : x > MAP_WIDTH - width ? MAP_WIDTH - width : x;
    y = y < 0 ? 0 : y > MAP_HEIGHT - height ? MAP_HEIGHT - height : y;
    return (toolkit_rectangle_t){ x, y, width, height };
}

static void map_image_update(const page_t *page, const toolkit_rectangle_t *area) {
    if (page_state.image && page_state.image_zone == page->zone && page_state.image_width == area->width && page_state.image_height == area->height &&
        page_state.image_zoom == page_state.zoom) return;
    if (page_state.image) toolkit_image_close(page_state.image);
    page_state.image = toolkit_image_create(page->canvas, area->width, area->height);
    if (!page_state.image) return;
    const setup_time_zone_t *zone = setup_time_zone_at(page->zone);
    toolkit_vector_draw(page_state.image, page_state.map, &(toolkit_vector_style_t){ map_view(zone), map_paint, (void *)zone });
    page_state.image_zone = page->zone;
    page_state.image_width = area->width;
    page_state.image_height = area->height;
    page_state.image_zoom = page_state.zoom;
}

static void map_point(const toolkit_rectangle_t *area, const toolkit_rectangle_t *view, float longitude, float latitude, float *x, float *y) {
    *x = area->x + ((longitude + 180.0f) / DEGREES_PER_UNIT - view->x) / view->width * area->width;
    *y = area->y + ((TOP_LATITUDE - latitude) / DEGREES_PER_UNIT - view->y) / view->height * area->height;
}

/* A click picks the zone city nearest to it. */
static void map_click(const page_t *page, const toolkit_rectangle_t *area, const toolkit_rectangle_t *view) {
    float pointer_x, pointer_y;
    toolkit_pointer_position(page->canvas, &pointer_x, &pointer_y);
    float longitude = (view->x + (pointer_x - area->x) / area->width * view->width) * DEGREES_PER_UNIT - 180.0f;
    float latitude = TOP_LATITUDE - (view->y + (pointer_y - area->y) / area->height * view->height) * DEGREES_PER_UNIT;
    int zone = setup_time_zone_nearest(latitude, longitude);
    if (zone >= 0) zone_choose(page->wizard, zone, 0);
}

static void tooltip_draw(const page_t *page, float pin_x, float pin_y) {
    toolkit_canvas_t *canvas = page->canvas;
    const setup_time_zone_t *zone = setup_time_zone_at(page->zone);
    time_t now = time(NULL);
    struct tm local;
    setup_local_time(zone->zone, now, &local);
    char title[TEXT_CAPACITY], offset[TEXT_CAPACITY], utc[OFFSET_CAPACITY], clock[SETUP_TIME_TEXT_CAPACITY];
    snprintf(title, sizeof(title), "%s, %s", zone->city, zone->country_name);
    setup_utc_offset_text((int)(local.tm_gmtoff / SECONDS_PER_MINUTE), utc, sizeof(utc));
    snprintf(offset, sizeof(offset), "(%s) ·", utc);
    setup_time_text(&local, page->wizard->answers.clock_24_hour, 0, clock, sizeof(clock));
    toolkit_text_t heading = { title, 0, 0, TOOLTIP_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_text_t abbreviation = { local.tm_zone ? local.tm_zone : "", 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, ABBREVIATION_COLOR, 0 };
    toolkit_text_t offset_text = { offset, 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_text_t clock_text = { clock, 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float line_width = toolkit_text_width(canvas, &abbreviation) + toolkit_text_width(canvas, &offset_text) + toolkit_text_width(canvas, &clock_text) +
                       TOOLTIP_CLOCK_SIZE + 3 * TOOLTIP_GAP;
    float content_width = toolkit_text_width(canvas, &heading) > line_width ? toolkit_text_width(canvas, &heading) : line_width;
    float title_line = toolkit_text_line_height(canvas, TOOLTIP_TITLE_SIZE), line = toolkit_text_line_height(canvas, TEXT_SIZE);
    toolkit_rectangle_t box = { pin_x + TOOLTIP_OFFSET_X, pin_y - TOOLTIP_OFFSET_Y, content_width + 2 * TOOLTIP_PADDING_X,
                                2 * TOOLTIP_PADDING_Y + title_line + TOOLTIP_LINE_TOP + line };
    toolkit_draw_box(canvas, &(toolkit_box_t){ box, TOOLTIP_RADIUS, TOOLTIP_FILL, NULL, TOOLTIP_STROKE, 1 });
    heading.x = box.x + TOOLTIP_PADDING_X;
    heading.y = box.y + TOOLTIP_PADDING_Y;
    toolkit_draw_text(canvas, &heading);
    float x = heading.x, y = heading.y + title_line + TOOLTIP_LINE_TOP;
    toolkit_text_t *pieces[] = { &abbreviation, &offset_text };
    for (int index = 0; index < 2; index++) {
        pieces[index]->x = x;
        pieces[index]->y = y;
        toolkit_draw_text(canvas, pieces[index]);
        x += toolkit_text_width(canvas, pieces[index]) + TOOLTIP_GAP;
    }
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_clock_24_regular", { x, y + (line - TOOLTIP_CLOCK_SIZE) / 2, TOOLTIP_CLOCK_SIZE, TOOLTIP_CLOCK_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
    clock_text.x = x + TOOLTIP_CLOCK_SIZE + TOOLTIP_GAP;
    clock_text.y = y;
    toolkit_draw_text(canvas, &clock_text);
}

static void zoom_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_rectangle_t panel = { area->x + area->width - ZOOM_INSET - ZOOM_SIZE, area->y + ZOOM_INSET, ZOOM_SIZE, 2 * ZOOM_SIZE };
    toolkit_draw_box(canvas, &(toolkit_box_t){ panel, ZOOM_INSET * 2 / 3, ZOOM_FILL, NULL, ZOOM_STROKE, 1 });
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Zoom in" });
    if (toolkit_button(canvas, &(toolkit_button_t){ { panel.x, panel.y, ZOOM_SIZE, ZOOM_SIZE }, NULL, "ic_fluent_add_20_regular", TOOLKIT_BUTTON_STANDARD, 0, 0,
                                                    page_state.zoom >= ZOOM_LIMIT, 0 }))
        page_state.zoom *= 2;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Zoom out" });
    if (toolkit_button(canvas, &(toolkit_button_t){ { panel.x, panel.y + ZOOM_SIZE, ZOOM_SIZE, ZOOM_SIZE }, NULL, "ic_fluent_subtract_16_regular",
                                                    TOOLKIT_BUTTON_STANDARD, 0, 0, page_state.zoom <= 1, 0 }))
        page_state.zoom /= 2;
}

/* The hours under the map, at the middle of each zone band; the chosen zone's hour on an accent pill. */
static void ruler_draw(const page_t *page, const toolkit_rectangle_t *area, const toolkit_rectangle_t *view) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_rectangle_t ruler = { area->x, area->y + area->height - RULER_HEIGHT, area->width, RULER_HEIGHT };
    const toolkit_gradient_stop_t stops[] = { { 0, RULER_FILL & 0x00FFFFFFu }, { 1, RULER_FILL } };
    toolkit_gradient_t shade = { ruler, 0, 0.5f, 0, 0.5f, 1, 0, 0, stops, 2 };
    toolkit_draw_gradient(canvas, &shade);
    int chosen = setup_time_zone_at(page->zone)->standard_offset;
    float line = toolkit_text_line_height(canvas, RULER_TEXT_SIZE);
    for (int hour = RULER_FIRST_HOUR; hour <= RULER_LAST_HOUR; hour++) {
        char label[TEXT_CAPACITY];
        if (hour) snprintf(label, sizeof(label), "%s%d", hour < 0 ? "−" : "+", hour < 0 ? -hour : hour);
        else snprintf(label, sizeof(label), "UTC");
        float x, y;
        map_point(area, view, hour * DEGREES_PER_HOUR, 0, &x, &y);
        int selected = chosen == hour * MINUTES_PER_HOUR;
        toolkit_text_t text = { label, 0, ruler.y + ruler.height - RULER_BOTTOM - line, RULER_TEXT_SIZE, selected ? TOOLKIT_WEIGHT_BOLD : TOOLKIT_WEIGHT_REGULAR,
                                selected ? TOOLKIT_COLOR_TEXT_ON_ACCENT : RULER_TEXT_COLOR, 0 };
        float width = toolkit_text_width(canvas, &text);
        if (x - width / 2 < area->x || x + width / 2 > area->x + area->width) continue;
        text.x = x - width / 2;
        if (selected)
            toolkit_draw_box(canvas, &(toolkit_box_t){ { text.x - RULER_PILL_PADDING_X, text.y - 1, width + 2 * RULER_PILL_PADDING_X, line + 2 }, (line + 2) / 2,
                                                       TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        toolkit_draw_text(canvas, &text);
    }
}

/* The .timezone-map: countries and zone bands, the pin with its tooltip, zoom buttons and the hour ruler; returns its height. */
static float map_draw(const page_t *page, const toolkit_rectangle_t *column) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_rectangle_t area = { column->x, column->y, column->width, column->width * MAP_HEIGHT / MAP_WIDTH };
    if (!page_state.map || page->zone < 0) return area.height;
    const setup_time_zone_t *zone = setup_time_zone_at(page->zone);
    toolkit_rectangle_t view = map_view(zone);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "World map: click your city" });
    if (toolkit_region(canvas, &(toolkit_region_t){ area, 0, NULL, 0 }) & TOOLKIT_ACTIVATED) map_click(page, &area, &view);
    map_image_update(page, &area);
    if (page_state.image) toolkit_draw_image(canvas, page_state.image, &area);
    ruler_draw(page, &area, &view);
    float pin_x, pin_y;
    map_point(&area, &view, zone->longitude, zone->latitude, &pin_x, &pin_y);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { pin_x - PIN_RING / 2, pin_y - PIN_RING / 4, PIN_RING, PIN_RING / 2 }, PIN_RING / 4, 0, NULL, PIN_COLOR, 2 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_location_24_filled", { pin_x - PIN_SIZE / 2, pin_y - PIN_SIZE * 0.92f, PIN_SIZE, PIN_SIZE }, PIN_COLOR });
    tooltip_draw(page, pin_x, pin_y);
    zoom_draw(page, &area);
    toolkit_draw_box(canvas, &(toolkit_box_t){ area, MAP_RADIUS, 0, NULL, MAP_STROKE, 1 });
    return area.height;
}

/* "Detected from your network · Change", or "Chosen by you · Detect" once the user picked a zone. */
static float chip_draw(const page_t *page, float right, float y) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_answers_t *answers = &page->wizard->answers;
    int automatic = answers->time_zone_automatic;
    toolkit_text_t text = { automatic ? "Detected from your network" : "Chosen by you", 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_text_t link = { automatic ? "Change" : "Detect", 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_ACCENT, 0 };
    float link_width = toolkit_text_width(canvas, &link) + 2 * CHIP_LINK_PADDING_X;
    float width = CHIP_PADDING_LEFT + CHIP_ICON_SIZE + CHIP_GAP + toolkit_text_width(canvas, &text) + CHIP_GAP + link_width + CHIP_PADDING_RIGHT;
    toolkit_rectangle_t chip = { right - width, y, width, TOOLBAR_HEIGHT };
    toolkit_draw_box(canvas, &(toolkit_box_t){ chip, TOOLBAR_HEIGHT / 2, TOOLKIT_COLOR_CARD, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float middle = y + TOOLBAR_HEIGHT / 2, line = toolkit_text_line_height(canvas, TEXT_SIZE);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_location_24_regular", { chip.x + CHIP_PADDING_LEFT, middle - CHIP_ICON_SIZE / 2, CHIP_ICON_SIZE,
                                                 CHIP_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    text.x = chip.x + CHIP_PADDING_LEFT + CHIP_ICON_SIZE + CHIP_GAP;
    text.y = middle - line / 2;
    toolkit_draw_text(canvas, &text);
    toolkit_rectangle_t button = { right - CHIP_PADDING_RIGHT - link_width, middle - CHIP_LINK_HEIGHT / 2, link_width, CHIP_LINK_HEIGHT };
    toolkit_next(canvas, &(toolkit_next_t){ .name = automatic ? "Change the time zone" : "Detect the time zone from the network" });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ button, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ button, CHIP_LINK_HEIGHT / 2, state & TOOLKIT_HOVERED ? TOOLKIT_COLOR_CONTROL_HOVER : TOOLKIT_COLOR_CARD_HOVER, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &button, CHIP_LINK_HEIGHT / 2);
    if (state & TOOLKIT_ACTIVATED) {
        answers->time_zone_automatic = !automatic;
        if (automatic) toolkit_focus_next(canvas);
    }
    link.x = button.x + CHIP_LINK_PADDING_X;
    link.y = middle - line / 2;
    toolkit_draw_text(canvas, &link);
    return width;
}

/* The search matches under the field, over the map. */
static void results_draw(const page_t *page, const toolkit_rectangle_t *field) {
    int results[SETUP_SEARCH_RESULTS], count = setup_time_zone_search(page_state.search, results);
    if (!count) return;
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_rectangle_t list = { field->x, field->y + field->height + 2, field->width, 2 * RESULTS_PADDING + count * RESULTS_ROW_HEIGHT };
    toolkit_draw_box(canvas, &(toolkit_box_t){ list, RESULTS_RADIUS, RESULTS_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    for (int index = 0; index < count; index++) {
        const setup_time_zone_t *zone = setup_time_zone_at(results[index]);
        char label[TEXT_CAPACITY];
        snprintf(label, sizeof(label), "%s, %s · %s", zone->city, zone->country_name, zone->name);
        toolkit_rectangle_t row = { list.x + RESULTS_PADDING, list.y + RESULTS_PADDING + index * RESULTS_ROW_HEIGHT, list.width - 2 * RESULTS_PADDING, RESULTS_ROW_HEIGHT };
        toolkit_next(canvas, &(toolkit_next_t){ .name = label });
        if (toolkit_card(canvas, &(toolkit_card_t){ row, TOOLKIT_CARD_ROW, 0, 0, RESULTS_RADIUS * 3 / 4, 0 }) & TOOLKIT_ACTIVATED) zone_choose(page->wizard, results[index], 0);
        toolkit_draw_text(canvas, &(toolkit_text_t){ label, row.x + RESULTS_PADDING * 2, row.y + (row.height - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2,
                                                     TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    }
}

static float picker_draw(const page_t *page, const char *label, const toolkit_dropdown_t *dropdown) {
    toolkit_canvas_t *canvas = page->canvas;
    float line = toolkit_text_line_height(canvas, PICKER_LABEL_SIZE);
    toolkit_draw_text(canvas, &(toolkit_text_t){ label, dropdown->area.x, dropdown->area.y - PICKER_LABEL_GAP - line, PICKER_LABEL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                 TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    toolkit_next(canvas, &(toolkit_next_t){ .name = label });
    toolkit_dropdown(canvas, dropdown);
    return dropdown->area.width + PICKER_GAP;
}

/* Region, City and Time zone dropdowns, and the zone's time and date at the right; returns the height. */
static float pickers_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    float y = area->y + toolkit_text_line_height(canvas, PICKER_LABEL_SIZE) + PICKER_LABEL_GAP, x = area->x;
    int region_count, city_count, name_count;
    const int *zone_of;
    const toolkit_option_t *regions = setup_region_options(&region_count);
    const toolkit_option_t *cities = setup_city_options(page_state.region, &city_count, &zone_of);
    const toolkit_option_t *names = setup_time_zone_name_options(&name_count, &zone_of);
    x += picker_draw(page, "Region", &(toolkit_dropdown_t){ { x, y, REGION_WIDTH, PICKER_HEIGHT }, regions, region_count, &page_state.region });
    x += picker_draw(page, "City", &(toolkit_dropdown_t){ { x, y, CITY_WIDTH, PICKER_HEIGHT }, cities, city_count, &page_state.city });
    float name_width = area->x + area->width - x;
    picker_draw(page, "Time zone", &(toolkit_dropdown_t){ { x, y, name_width < NAME_WIDTH ? name_width : NAME_WIDTH, PICKER_HEIGHT }, names, name_count,
                                                          &page_state.name });
    x += NAME_WIDTH + PICKER_GAP;
    const setup_answers_t *answers = &page->wizard->answers;
    time_t now = time(NULL);
    struct tm local;
    char clock[SETUP_TIME_TEXT_CAPACITY], date[TEXT_CAPACITY];
    setup_local_time(answers->time_zone, now, &local);
    setup_time_text(&local, answers->clock_24_hour, 0, clock, sizeof(clock));
    setup_long_date_text(&local, answers->date_format, date, sizeof(date));
    toolkit_text_t date_text = { date, 0, 0, PICKER_LABEL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_text_t time_text = { clock, 0, 0, NOW_TIME_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float right = area->x + area->width, bottom = y + PICKER_HEIGHT;
    if (x + toolkit_text_width(canvas, &date_text) <= right) {
        date_text.x = right - toolkit_text_width(canvas, &date_text);
        date_text.y = bottom - toolkit_text_line_height(canvas, PICKER_LABEL_SIZE);
        time_text.x = right - toolkit_text_width(canvas, &time_text);
        time_text.y = date_text.y - toolkit_text_line_height(canvas, NOW_TIME_SIZE);
        toolkit_draw_text(canvas, &time_text);
        toolkit_draw_text(canvas, &date_text);
    }
    toolkit_redraw_after(canvas, (int)(SECONDS_PER_MINUTE - now % SECONDS_PER_MINUTE) * MILLISECONDS);
    return bottom - area->y;
}

static void summer_note(const page_t *page, const setup_layout_t *layout) {
    char abbreviation[OFFSET_CAPACITY], offset[OFFSET_CAPACITY], note[TEXT_CAPACITY];
    int minutes;
    const setup_time_zone_t *zone = setup_time_zone_at(page->zone);
    if (setup_summer_time(zone->zone, time(NULL), abbreviation, sizeof(abbreviation), &minutes)) {
        setup_utc_offset_text(minutes, offset, sizeof(offset));
        snprintf(note, sizeof(note), "Summer time (%s, %s) switches automatically.", abbreviation, offset);
    } else snprintf(note, sizeof(note), "%s has no summer time.", zone->city);
    setup_footer_note(page->canvas, layout, "ic_fluent_info_20_regular", note);
}

static void time_zone_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    detection_follow(canvas, wizard);
    page_t page = { canvas, wizard, setup_time_zone_find(wizard->answers.time_zone) };
    if (page.zone < 0) {
        toolkit_draw_text(canvas, &(toolkit_text_t){ "The time zone list is missing.", body->x, body->y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
        return;
    }
    pickers_apply(wizard, page.zone);
    page.zone = setup_time_zone_find(wizard->answers.time_zone);
    float top = setup_scroll_begin(canvas, &page_state.scroll, body);
    float chip_width = chip_draw(&page, body->x + body->width, top);
    toolkit_rectangle_t field = { body->x, top, body->width - chip_width - TOOLBAR_GAP, TOOLBAR_HEIGHT };
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Search for a city or country" });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ field, page_state.search, SEARCH_CAPACITY, "Search for a city or country", "ic_fluent_search_20_regular", 0 });
    float y = top + TOOLBAR_HEIGHT + TOOLBAR_BOTTOM;
    y += map_draw(&page, &(toolkit_rectangle_t){ body->x, y, body->width, 0 }) + PICKERS_TOP;
    y += pickers_draw(&page, &(toolkit_rectangle_t){ body->x, y, body->width, 0 });
    if (page_state.search[0]) results_draw(&page, &field);
    setup_scroll_end(canvas, &page_state.scroll, body, y);
    summer_note(&page, layout);
}

static int time_zone_can_continue(const setup_wizard_t *wizard) {
    return setup_time_zone_find(wizard->answers.time_zone) >= 0;
}

const setup_page_t setup_page_time_zone = {
    .title = "Select your time zone",
    .lead = "Click your city on the map, or search for it.",
    .draw = time_zone_draw,
    .can_continue = time_zone_can_continue,
    .enter = time_zone_enter,
};
