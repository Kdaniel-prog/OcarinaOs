/* distribution/desktop/setup_wizard/clock/page_date_time.c — page 5: automatic clock and time zone, clock and date formats, setting the clock by hand (docs/design/setup-datetime-mockup.png). */
#include "setup_wizard.h"
#include "clock_settings.h"
#include "system_clock.h"
#include "time_zones.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define COLUMN_GAP            24.0f
#define CLOCK_PADDING_X       24.0f
#define CLOCK_PADDING_Y       20.0f
#define CLOCK_RADIUS          10.0f
#define CLOCK_GAP             22.0f
#define CLOCK_BOTTOM          14.0f
#define CLOCK_TIME_SIZE       52.0f
#define CLOCK_SECONDS_SIZE    26.0f
#define CLOCK_TEXT_SIZE       16.0f
#define CLOCK_TINT_BLUE       0x244CC2FFu
#define CLOCK_TINT_VIOLET     0x1A8C52FFu
#define GRADIENT_ANGLE        135.0f
#define TOGGLE_WIDTH          78.0f
#define SEGMENTED_WIDTH       360.0f
#define SEGMENTED_HEIGHT      40.0f
#define DROPDOWN_WIDTH        238.0f
#define DROPDOWN_HEIGHT       40.0f
#define CLOCK_FORMAT_GROUP    1
#define MANUAL_PADDING_X      18.0f
#define MANUAL_PADDING_Y      16.0f
#define MANUAL_RADIUS         8.0f
#define MANUAL_STROKE         0x0DFFFFFFu
#define LABEL_SIZE            14.0f
#define LABEL_ICON_SIZE       22.0f
#define LABEL_GAP             8.0f
#define NOTICE_PADDING_X      12.0f
#define NOTICE_PADDING_Y      10.0f
#define NOTICE_RADIUS         6.0f
#define NOTICE_FILL           0x0DFFFFFFu
#define NOTICE_ICON_SIZE      18.0f
#define NOTICE_GAP            10.0f
#define SECTION_GAP           14.0f
#define TEXT_SIZE             14.0f
#define SMALL_SIZE            12.8f
#define HEADER_BOTTOM         8.0f
#define CHEVRON_SIZE          28.0f
#define WEEKDAY_HEIGHT        26.0f
#define DAY_HEIGHT            34.0f
#define DAY_GAP               2.0f
#define DAYS_PER_WEEK         7
#define TIME_FIELD_WIDTH      72.0f
#define TIME_FIELD_HEIGHT     44.0f
#define TIME_FIELD_TEXT       20.0f
#define TIME_FIELD_GAP        8.0f
#define DISABLED_ALPHA        0.38f
#define NUMBER_CAPACITY       4
#define TEXT_CAPACITY         160
#define OFFSET_CAPACITY       24
#define TM_YEAR_BASE          1900
#define MONTHS_PER_YEAR       12
#define HOURS_PER_DAY         24
#define HOURS_PER_HALF_DAY    12
#define MINUTES_PER_HOUR      60
#define SECONDS_PER_MINUTE    60
#define MILLISECONDS          1000
#define MICROSECONDS_PER_MILLISECOND 1000
#define LOCALE_COUNTRY_AT     3

static const char *const weekday_names[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const month_names[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October",
                                           "November", "December" };

typedef struct {
    int               view_year, view_month;     /* the calendar's month; month 0 is January */
    char              hour[NUMBER_CAPACITY], minute[NUMBER_CAPACITY];
    int               manual_shown;              /* the fields hold what the user typed since the clock went manual */
    char              country_name[SETUP_TIME_ZONE_CAPACITY];
    char              date_labels[SETUP_DATE_FORMAT_COUNT][TEXT_CAPACITY];
    toolkit_option_t  date_options[SETUP_DATE_FORMAT_COUNT];   /* outlive the frame: the open list is drawn after the page */
    int               date_format;               /* the dropdown's choice, written at the end of a frame */
    setup_scroll_t    scroll;
} date_time_page_t;

static date_time_page_t page_state;

typedef struct {
    toolkit_canvas_t *canvas;
    setup_wizard_t   *wizard;
    struct tm         local;                     /* now, in the chosen zone */
    int               manual;                    /* the clock is set by hand: the calendar and the fields take input */
} page_t;

static toolkit_color_t dimmed(toolkit_color_t color, int disabled) {
    if (!disabled) return color;
    return ((toolkit_color_t)((float)(color >> 24) * DISABLED_ALPHA) << 24) | (color & 0x00FFFFFFu);
}

/* The country of the language ("Hungary"), from the zone table: the name of the first zone of that country. */
static void country_name_find(const setup_answers_t *answers) {
    const char *country = setup_languages[answers->language].locale + LOCALE_COUNTRY_AT;
    snprintf(page_state.country_name, sizeof(page_state.country_name), "%s", country);
    for (int index = 0; index < setup_time_zone_count(); index++)
        if (!strcmp(setup_time_zone_at(index)->country, country)) {
            snprintf(page_state.country_name, sizeof(page_state.country_name), "%s", setup_time_zone_at(index)->country_name);
            return;
        }
}

static void numbers_from_clock(const struct tm *local) {
    snprintf(page_state.hour, sizeof(page_state.hour), "%02d", local->tm_hour);
    snprintf(page_state.minute, sizeof(page_state.minute), "%02d", local->tm_min);
}

static void date_time_enter(setup_wizard_t *wizard) {
    setup_time_zones_load();
    country_name_find(&wizard->answers);
    struct tm local;
    setup_local_time(wizard->answers.time_zone, time(NULL), &local);
    page_state.view_year = local.tm_year + TM_YEAR_BASE;
    page_state.view_month = local.tm_mon;
    page_state.manual_shown = 0;
    page_state.date_format = (int)wizard->answers.date_format;
}

/* Sets the system clock and /dev/rtc0 to the date and time in the chosen zone (seconds kept). */
static void clock_set(const page_t *page, int year, int month, int day) {
    int hour = atoi(page_state.hour), minute = atoi(page_state.minute);
    if (hour < 0 || hour >= HOURS_PER_DAY || minute < 0 || minute >= MINUTES_PER_HOUR) return;
    struct tm wanted = { .tm_year = year - TM_YEAR_BASE, .tm_mon = month, .tm_mday = day, .tm_hour = hour, .tm_min = minute, .tm_sec = page->local.tm_sec,
                         .tm_isdst = -1 };
    time_t moment = mktime(&wanted);   /* setup_local_time set TZ to the chosen zone */
    if (moment == (time_t)-1 || system_clock_set((int64_t)moment) < 0) perror("[setup] cannot set the clock");
}

static void settings_changed(setup_wizard_t *wizard) {
    setup_answers_save(&wizard->answers);
    setup_time_sync_notify();
}

/* The .big-clock: hours and minutes, the seconds smaller, the date and the zone; returns its height. */
static float big_clock_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    const setup_answers_t *answers = &page->wizard->answers;
    const struct tm *local = &page->local;
    char main_text[SETUP_TIME_TEXT_CAPACITY], seconds[SETUP_TIME_TEXT_CAPACITY], date[TEXT_CAPACITY], zone[TEXT_CAPACITY], offset[OFFSET_CAPACITY];
    setup_time_text(local, 1, 0, main_text, sizeof(main_text));
    int half_day_hour = local->tm_hour % HOURS_PER_HALF_DAY ? local->tm_hour % HOURS_PER_HALF_DAY : HOURS_PER_HALF_DAY;
    if (!answers->clock_24_hour) snprintf(main_text, sizeof(main_text), "%d:%02d", half_day_hour, local->tm_min);
    snprintf(seconds, sizeof(seconds), ":%02d%s", local->tm_sec, answers->clock_24_hour ? "" : local->tm_hour < HOURS_PER_HALF_DAY ? " AM" : " PM");
    setup_long_date_text(local, answers->date_format, date, sizeof(date));
    setup_utc_offset_text((int)(local->tm_gmtoff / SECONDS_PER_MINUTE), offset, sizeof(offset));
    const char *city = strrchr(answers->time_zone, '/');
    snprintf(zone, sizeof(zone), "%s · %s (%s)", city ? city + 1 : answers->time_zone, local->tm_zone ? local->tm_zone : "", offset);
    for (char *underscore = strchr(zone, '_'); underscore; underscore = strchr(underscore, '_')) *underscore = ' ';
    toolkit_text_t big = { main_text, area->x + CLOCK_PADDING_X, 0, CLOCK_TIME_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_text_t small = { seconds, 0, 0, CLOCK_SECONDS_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float big_width = toolkit_text_width(canvas, &big), small_width = toolkit_text_width(canvas, &small);
    float text_x = big.x + big_width + small_width + CLOCK_GAP, text_width = area->x + area->width - CLOCK_PADDING_X - text_x;
    toolkit_text_t date_text = { date, text_x, 0, CLOCK_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width };
    toolkit_text_t zone_text = { zone, text_x, 0, CLOCK_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, text_width };
    float big_line = toolkit_text_line_height(canvas, CLOCK_TIME_SIZE), date_height = toolkit_text_height(canvas, &date_text);
    float text_height = date_height + toolkit_text_height(canvas, &zone_text);
    float content = big_line > text_height ? big_line : text_height, height = content + 2 * CLOCK_PADDING_Y;
    const toolkit_gradient_stop_t stops[] = { { 0, CLOCK_TINT_BLUE }, { 1, CLOCK_TINT_VIOLET } };
    toolkit_gradient_t tint = { { area->x, area->y, area->width, height }, 0, 0, 0, 0, 0, 0, 0, stops, 2 };
    toolkit_gradient_set_angle(&tint, GRADIENT_ANGLE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ tint.area, CLOCK_RADIUS, 0, &tint, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float middle = area->y + height / 2;
    big.y = middle - big_line / 2;
    small.x = big.x + big_width;
    small.y = big.y + big_line - toolkit_text_line_height(canvas, CLOCK_SECONDS_SIZE) - (big_line - toolkit_text_line_height(canvas, CLOCK_SECONDS_SIZE)) / 4;
    toolkit_draw_text(canvas, &big);
    toolkit_draw_text(canvas, &small);
    date_text.y = middle - text_height / 2;
    zone_text.y = date_text.y + date_height;
    toolkit_draw_text(canvas, &date_text);
    toolkit_draw_text(canvas, &zone_text);
    return height;
}

static const char *sync_text(const setup_answers_t *answers, char *text, size_t capacity) {
    if (!answers->clock_automatic) return "Off: set the date and time on the right";
    setup_time_sync_status_t status;
    setup_time_sync_status_read(&status);
    if (status.state == SETUP_TIME_SYNC_UNREACHABLE) return "No time server answered yet";
    if (status.state != SETUP_TIME_SYNC_SYNCHRONIZED) return "Waiting for the internet";
    long minutes = (long)(time(NULL) - status.synchronized_at) / SECONDS_PER_MINUTE;
    if (minutes < 1) return "Synced from the internet a moment ago";
    snprintf(text, capacity, "Synced from the internet %ld minute%s ago", minutes, minutes == 1 ? "" : "s");
    return text;
}

/* A switch card of the group. */
typedef struct {
    setup_card_t          card;
    int                  *on;
    setup_card_position_t position;
} toggle_t;

static float toggle_card(const page_t *page, const toggle_t *toggle, const toolkit_rectangle_t *area) {
    float height = setup_card_height(page->canvas, &toggle->card, area->width);
    toolkit_rectangle_t control = setup_card_draw(page->canvas, &toggle->card, &(toolkit_rectangle_t){ area->x, area->y, area->width, height }, toggle->position);
    toolkit_next(page->canvas, &(toolkit_next_t){ .name = toggle->card.title });
    if (toolkit_toggle(page->canvas, &(toolkit_toggle_t){ control, toggle->on, 0 })) {
        page_state.manual_shown = 0;
        settings_changed(page->wizard);
    }
    return height;
}

static float clock_format_card(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_answers_t *answers = &page->wizard->answers;
    static char labels[2][TEXT_CAPACITY];
    char sample[SETUP_TIME_TEXT_CAPACITY];
    setup_time_text(&page->local, 1, 0, sample, sizeof(sample));
    snprintf(labels[0], sizeof(labels[0]), "24-hour · %s", sample);
    setup_time_text(&page->local, 0, 0, sample, sizeof(sample));
    snprintf(labels[1], sizeof(labels[1]), "12-hour · %s", sample);
    const toolkit_segment_t segments[] = { { labels[0], NULL }, { labels[1], NULL } };
    int regional = setup_regional_format(answers)->clock_24_hour == answers->clock_24_hour;
    setup_card_t card = { "ic_fluent_clock_24_regular", "Clock format", regional ? "From your region" : "Your choice", SETUP_CARD_SETTING, SEGMENTED_WIDTH, 0 };
    setup_card_fit(canvas, &card, area->width, SEGMENTED_HEIGHT);
    float height = setup_card_height(canvas, &card, area->width);
    toolkit_rectangle_t control = setup_card_draw(canvas, &card, &(toolkit_rectangle_t){ area->x, area->y, area->width, height }, SETUP_CARD_MIDDLE);
    int selected = answers->clock_24_hour ? 0 : 1;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Clock format" });
    if (toolkit_segmented(canvas, &(toolkit_segmented_t){ { control.x, control.y + (control.height - SEGMENTED_HEIGHT) / 2, control.width, SEGMENTED_HEIGHT },
                                                         segments, 2, &selected, CLOCK_FORMAT_GROUP })) {
        answers->clock_24_hour = selected == 0;
        settings_changed(page->wizard);
    }
    return height;
}

static float date_format_card(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_answers_t *answers = &page->wizard->answers;
    if (page_state.date_format != (int)answers->date_format) {   /* the list's choice from the last frame */
        answers->date_format = (setup_date_format_t)page_state.date_format;
        settings_changed(page->wizard);
    }
    for (int format = 0; format < SETUP_DATE_FORMAT_COUNT; format++) {
        setup_short_date_text(&page->local, (setup_date_format_t)format, page_state.date_labels[format], sizeof(page_state.date_labels[format]));
        page_state.date_options[format] = (toolkit_option_t){ page_state.date_labels[format], setup_date_order_name((setup_date_format_t)format) };
    }
    char text[TEXT_CAPACITY];
    const setup_regional_format_t *regional = setup_regional_format(answers);
    char order[OFFSET_CAPACITY];
    snprintf(order, sizeof(order), "%s", setup_date_order_name(answers->date_format));
    order[0] = (char)(order[0] - 'A' + 'a');
    snprintf(text, sizeof(text), "%s: %s, week starts on %s", page_state.country_name, order, regional->week_starts_monday ? "Monday" : "Sunday");
    setup_card_t card = { "ic_fluent_calendar_ltr_24_regular", "Date format", text, SETUP_CARD_SETTING, DROPDOWN_WIDTH, 0 };
    setup_card_fit(canvas, &card, area->width, DROPDOWN_HEIGHT);
    float height = setup_card_height(canvas, &card, area->width);
    toolkit_rectangle_t control = setup_card_draw(canvas, &card, &(toolkit_rectangle_t){ area->x, area->y, area->width, height }, SETUP_CARD_LAST);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Date format" });
    float width = control.width < DROPDOWN_WIDTH ? control.width : DROPDOWN_WIDTH;
    toolkit_dropdown(canvas, &(toolkit_dropdown_t){ { control.x, control.y + (control.height - DROPDOWN_HEIGHT) / 2, width, DROPDOWN_HEIGHT },
                                                    page_state.date_options, SETUP_DATE_FORMAT_COUNT, &page_state.date_format });
    return height;
}

/* Returns the bottom of the column. */
static float settings_column_draw(const page_t *page, const toolkit_rectangle_t *column) {
    setup_answers_t *answers = &page->wizard->answers;
    char status[TEXT_CAPACITY];
    float y = column->y + big_clock_draw(page, column) + CLOCK_BOTTOM;
    toolkit_rectangle_t area = { column->x, y, column->width, 0 };
    const toggle_t toggles[] = {
        { { "ic_fluent_arrow_sync_20_regular", "Set time automatically", sync_text(answers, status, sizeof(status)), SETUP_CARD_SETTING, TOGGLE_WIDTH, 0 },
          &answers->clock_automatic, SETUP_CARD_FIRST },
        { { "ic_fluent_globe_location_24_regular", "Set time zone automatically", "Uses your network location", SETUP_CARD_SETTING, TOGGLE_WIDTH, 0 },
          &answers->time_zone_automatic, SETUP_CARD_MIDDLE },
    };
    for (int index = 0; index < (int)(sizeof(toggles) / sizeof(toggles[0])); index++) area.y += toggle_card(page, &toggles[index], &area) + SETUP_CARD_GROUP_GAP;
    area.y += clock_format_card(page, &area) + SETUP_CARD_GROUP_GAP;
    return area.y + date_format_card(page, &area);
}

/* The month name with the previous and next month buttons; returns its height. */
static float calendar_header_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    char title[TEXT_CAPACITY];
    snprintf(title, sizeof(title), "%s %d", month_names[page_state.view_month], page_state.view_year);
    float height = CHEVRON_SIZE;
    toolkit_draw_text(canvas, &(toolkit_text_t){ title, area->x, area->y + (height - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2, TEXT_SIZE,
                                                 TOOLKIT_WEIGHT_SEMIBOLD, dimmed(TOOLKIT_COLOR_TEXT_PRIMARY, !page->manual), 0 });
    float x = area->x + area->width - 2 * CHEVRON_SIZE;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Previous month" });
    if (toolkit_button(canvas, &(toolkit_button_t){ { x, area->y, CHEVRON_SIZE, CHEVRON_SIZE }, NULL, "ic_fluent_chevron_up_16_regular", TOOLKIT_BUTTON_STANDARD, 0, 0,
                                                    !page->manual, 0 }) && --page_state.view_month < 0) {
        page_state.view_month = MONTHS_PER_YEAR - 1;
        page_state.view_year--;
    }
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Next month" });
    if (toolkit_button(canvas, &(toolkit_button_t){ { x + CHEVRON_SIZE, area->y, CHEVRON_SIZE, CHEVRON_SIZE }, NULL, "ic_fluent_chevron_down_16_regular",
                                                    TOOLKIT_BUTTON_STANDARD, 0, 0, !page->manual, 0 }) && ++page_state.view_month >= MONTHS_PER_YEAR) {
        page_state.view_month = 0;
        page_state.view_year++;
    }
    return height + HEADER_BOTTOM;
}

static void day_draw(const page_t *page, int day, const toolkit_rectangle_t *cell) {
    toolkit_canvas_t *canvas = page->canvas;
    const struct tm *local = &page->local;
    int today = day == local->tm_mday && page_state.view_month == local->tm_mon && page_state.view_year == local->tm_year + TM_YEAR_BASE;
    char label[OFFSET_CAPACITY];
    snprintf(label, sizeof(label), "%d", day);
    toolkit_rectangle_t circle = { cell->x + (cell->width - DAY_HEIGHT) / 2, cell->y, DAY_HEIGHT, DAY_HEIGHT };
    toolkit_next(canvas, &(toolkit_next_t){ .name = label });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ circle, page->manual ? TOOLKIT_REGION_FOCUSABLE : TOOLKIT_REGION_DISABLED, NULL, 0 });
    if (state & TOOLKIT_ACTIVATED) clock_set(page, page_state.view_year, page_state.view_month, day);
    toolkit_color_t fill = today ? (page->manual ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_CONTROL_HOVER) : state & TOOLKIT_HOVERED ? TOOLKIT_COLOR_CARD_HOVER : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ circle, DAY_HEIGHT / 2, fill, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &circle, DAY_HEIGHT / 2);
    toolkit_color_t color = today && page->manual ? TOOLKIT_COLOR_TEXT_ON_ACCENT : dimmed(TOOLKIT_COLOR_TEXT_PRIMARY, !page->manual);
    toolkit_text_t text = { label, 0, cell->y + (DAY_HEIGHT - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2, TEXT_SIZE,
                            today ? TOOLKIT_WEIGHT_BOLD : TOOLKIT_WEIGHT_REGULAR, color, 0 };
    text.x = cell->x + (cell->width - toolkit_text_width(canvas, &text)) / 2;
    toolkit_draw_text(canvas, &text);
}

/* Weekday names and the days of the shown month, the week starting as the region does; returns the height. */
static float calendar_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    int monday_first = setup_regional_format(&page->wizard->answers)->week_starts_monday;
    float cell_width = (area->width - (DAYS_PER_WEEK - 1) * DAY_GAP) / DAYS_PER_WEEK;
    for (int column = 0; column < DAYS_PER_WEEK; column++) {
        toolkit_text_t name = { weekday_names[(column + monday_first) % DAYS_PER_WEEK], 0, area->y + (WEEKDAY_HEIGHT - toolkit_text_line_height(canvas, SMALL_SIZE)) / 2,
                                SMALL_SIZE, TOOLKIT_WEIGHT_REGULAR, dimmed(TOOLKIT_COLOR_TEXT_SECONDARY, !page->manual), 0 };
        name.x = area->x + column * (cell_width + DAY_GAP) + (cell_width - toolkit_text_width(canvas, &name)) / 2;
        toolkit_draw_text(canvas, &name);
    }
    struct tm first = { .tm_year = page_state.view_year - TM_YEAR_BASE, .tm_mon = page_state.view_month, .tm_mday = 1, .tm_hour = 12 };
    struct tm last = { .tm_year = page_state.view_year - TM_YEAR_BASE, .tm_mon = page_state.view_month + 1, .tm_mday = 0, .tm_hour = 12 };
    time_t first_moment = timegm(&first), last_moment = timegm(&last);
    gmtime_r(&first_moment, &first);
    gmtime_r(&last_moment, &last);
    int offset = (first.tm_wday - monday_first + DAYS_PER_WEEK) % DAYS_PER_WEEK, rows = 0;
    float top = area->y + WEEKDAY_HEIGHT;
    for (int day = 1; day <= last.tm_mday; day++) {
        int cell = offset + day - 1, row = cell / DAYS_PER_WEEK, column = cell % DAYS_PER_WEEK;
        day_draw(page, day, &(toolkit_rectangle_t){ area->x + column * (cell_width + DAY_GAP), top + row * (DAY_HEIGHT + DAY_GAP), cell_width, DAY_HEIGHT });
        rows = row + 1;
    }
    return WEEKDAY_HEIGHT + rows * (DAY_HEIGHT + DAY_GAP);
}

static void number_field(const page_t *page, char *text, const char *name, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    if (page->manual) {
        toolkit_next(canvas, &(toolkit_next_t){ .name = name });
        if (toolkit_text_field(canvas, &(toolkit_text_field_t){ *area, text, NUMBER_CAPACITY, NULL, NULL, TIME_FIELD_TEXT }))
            clock_set(page, page->local.tm_year + TM_YEAR_BASE, page->local.tm_mon, page->local.tm_mday);
        return;
    }
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, 4, dimmed(TOOLKIT_COLOR_CONTROL, 1), NULL, dimmed(TOOLKIT_COLOR_STROKE_CONTROL, 1), 1 });
    toolkit_text_t label = { text, 0, area->y + (area->height - toolkit_text_line_height(canvas, TIME_FIELD_TEXT)) / 2, TIME_FIELD_TEXT, TOOLKIT_WEIGHT_SEMIBOLD,
                             dimmed(TOOLKIT_COLOR_TEXT_PRIMARY, 1), 0 };
    label.x = area->x + (area->width - toolkit_text_width(canvas, &label)) / 2;
    toolkit_draw_text(canvas, &label);
}

/* Hour and minute fields; typing a valid number sets the clock at once. */
static float time_fields_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    if (!page->manual || !page_state.manual_shown) numbers_from_clock(&page->local);
    page_state.manual_shown = page->manual;
    float x = area->x;
    number_field(page, page_state.hour, "Hour", &(toolkit_rectangle_t){ x, area->y, TIME_FIELD_WIDTH, TIME_FIELD_HEIGHT });
    x += TIME_FIELD_WIDTH + TIME_FIELD_GAP;
    toolkit_text_t colon = { ":", x, area->y + (TIME_FIELD_HEIGHT - toolkit_text_line_height(canvas, TIME_FIELD_TEXT)) / 2, TIME_FIELD_TEXT, TOOLKIT_WEIGHT_SEMIBOLD,
                             dimmed(TOOLKIT_COLOR_TEXT_PRIMARY, !page->manual), 0 };
    toolkit_draw_text(canvas, &colon);
    x += toolkit_text_width(canvas, &colon) + TIME_FIELD_GAP;
    number_field(page, page_state.minute, "Minute", &(toolkit_rectangle_t){ x, area->y, TIME_FIELD_WIDTH, TIME_FIELD_HEIGHT });
    x += TIME_FIELD_WIDTH + 2 * TIME_FIELD_GAP;
    toolkit_draw_text(canvas, &(toolkit_text_t){ "hour : minute (24-hour)", x, area->y + (TIME_FIELD_HEIGHT - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2,
                                                 TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, dimmed(TOOLKIT_COLOR_TEXT_SECONDARY, !page->manual), area->x + area->width - x });
    return TIME_FIELD_HEIGHT;
}

static float notice_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    toolkit_text_t text = { "Turn off “Set time automatically” to change these.", area->x + NOTICE_PADDING_X + NOTICE_ICON_SIZE + NOTICE_GAP, area->y + NOTICE_PADDING_Y,
                            TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, area->width - 2 * NOTICE_PADDING_X - NOTICE_ICON_SIZE - NOTICE_GAP };
    float height = toolkit_text_height(canvas, &text) + 2 * NOTICE_PADDING_Y;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, height }, NOTICE_RADIUS, NOTICE_FILL, NULL, 0, 0 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_info_20_regular", { area->x + NOTICE_PADDING_X, area->y + (height - NOTICE_ICON_SIZE) / 2, NOTICE_ICON_SIZE,
                                                 NOTICE_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    toolkit_draw_text(canvas, &text);
    return height;
}

/* The .manual-time card; returns its bottom. */
static float manual_column_draw(const page_t *page, const toolkit_rectangle_t *column, float height) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { column->x, column->y, column->width, height }, MANUAL_RADIUS, TOOLKIT_COLOR_CARD, NULL, MANUAL_STROKE, 1 });
    toolkit_rectangle_t inner = { column->x + MANUAL_PADDING_X, column->y + MANUAL_PADDING_Y, column->width - 2 * MANUAL_PADDING_X, 0 };
    float line = toolkit_text_line_height(canvas, LABEL_SIZE), y = inner.y;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_calendar_ltr_24_regular", { inner.x, y + (line - LABEL_ICON_SIZE) / 2, LABEL_ICON_SIZE, LABEL_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &(toolkit_text_t){ "Set the date and time manually", inner.x + LABEL_ICON_SIZE + LABEL_GAP, y, LABEL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD,
                                                 TOOLKIT_COLOR_TEXT_PRIMARY, inner.width - LABEL_ICON_SIZE - LABEL_GAP });
    y += line + LABEL_GAP;
    if (!page->manual) y += notice_draw(canvas, &(toolkit_rectangle_t){ inner.x, y, inner.width, 0 }) + SECTION_GAP;
    y += calendar_header_draw(page, &(toolkit_rectangle_t){ inner.x, y, inner.width, 0 });
    y += calendar_draw(page, &(toolkit_rectangle_t){ inner.x, y, inner.width, 0 }) + SECTION_GAP;
    y += time_fields_draw(page, &(toolkit_rectangle_t){ inner.x, y, inner.width, 0 });
    return y + MANUAL_PADDING_Y;
}

static void date_time_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    static float manual_height;   /* the manual card's height from the last frame: its box is drawn before its content */
    const toolkit_rectangle_t *body = &layout->body;
    page_t page = { canvas, wizard, { 0 }, !wizard->answers.clock_automatic };
    struct timeval now;
    gettimeofday(&now, NULL);
    setup_local_time(wizard->answers.time_zone, now.tv_sec, &page.local);
    float width = (body->width - COLUMN_GAP) / 2, top = setup_scroll_begin(canvas, &page_state.scroll, body);
    float left = settings_column_draw(&page, &(toolkit_rectangle_t){ body->x, top, width, 0 });
    float right = manual_column_draw(&page, &(toolkit_rectangle_t){ body->x + width + COLUMN_GAP, top, width, 0 }, manual_height);
    if (right - top != manual_height) toolkit_redraw_after(canvas, 0);
    manual_height = right - top;
    setup_scroll_end(canvas, &page_state.scroll, body, left > right ? left : right);
    toolkit_redraw_after(canvas, MILLISECONDS - (int)(now.tv_usec / MICROSECONDS_PER_MILLISECOND));   /* the seconds tick */
}

const setup_page_t setup_page_date_time = {
    .title = "Check the date and time",
    .lead = "OcarinaOs keeps the clock right by itself while you are online.",
    .draw = date_time_draw,
    .enter = date_time_enter,
};
