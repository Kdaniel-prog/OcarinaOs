/* distribution/desktop/settings/settings.h — ocarina-settings, the Settings program of docs/design/settings-*-mockup.png (docs/desktop/settings.md). */
#pragma once
#include "toolkit.h"
#include "session/session.h"

#define ACCESSIBILITY_FILE   "/etc/ocarina/accessibility.conf"
#define CLOCK_FILE           "/etc/ocarina/clock.conf"
#define KEYBOARD_FILE        "/etc/ocarina/keyboard.conf"
#define LAYOUT_TABLE         "/usr/share/ocarina/keyboard-layouts.table"
#define LAYOUT_LIMIT         64
#define LAYOUT_NAME_CAPACITY 48
#define PAGE_TITLE_SIZE      28.0f
#define SECTION_TITLE_SIZE   15.0f
#define ROW_TITLE_SIZE       14.0f
#define ROW_DETAIL_SIZE      12.8f
#define CARD_FILL            0x0DFFFFFFu
#define CARD_RADIUS          6.0f
#define DATE_FORMAT_COUNT    6
#define VOICE_COUNT          3
#define TEXT_SIZE_COUNT      3

/* Standard, Large and Extra large: the text_scale values of accessibility.conf. */
extern const float settings_text_scales[TEXT_SIZE_COUNT];

/* clock.conf's date_format names, in the order the Time & language page lists them. */
extern const char *const settings_date_formats[DATE_FORMAT_COUNT];

typedef struct {
    const char *name, *description, *variant;   /* "Anna", "Female · calm", the eSpeak NG variant the setup wizard also offers */
} settings_voice_t;

extern const settings_voice_t settings_voices[VOICE_COUNT];

typedef enum {
    PAGE_DISPLAY,
    PAGE_NETWORK,
    PAGE_TIME_LANGUAGE,
    PAGE_ACCESSIBILITY,
    PAGE_ABOUT,
    PAGE_COUNT,
} settings_page_t;

typedef struct {
    char name[LAYOUT_NAME_CAPACITY];       /* "hu-101_qwerty_comma_dead": the XKB layout and variant */
    char label[LAYOUT_NAME_CAPACITY + 16]; /* "Hungarian (101 keys, QWERTY)" */
} keyboard_layout_t;

typedef struct {
    int   scale;                           /* 0 Standard, 1 Large, 2 Extra large */
    int   high_contrast, reduce_motion, read_aloud;
    int   voice;                           /* index into settings_voices */
    float speed;
} accessibility_choice_t;

typedef struct {
    toolkit_window_t      *window;
    session_user_t         user;
    settings_page_t        page;
    char                   search[64];
    float                  scroll, navigation_scroll;
    accessibility_choice_t accessibility;
    int                    clock_24_hour, date_format;
    keyboard_layout_t      layouts[LAYOUT_LIMIT];
    toolkit_option_t       layout_options[LAYOUT_LIMIT + 1];   /* for the dropdowns; the second list starts with "None" */
    int                    layout_count, layout, second_layout;
    char                   status[160];    /* the last save's error, shown under the page title */
} settings_t;

/* parts/parts.c: the setting rows every page draws. */
typedef struct {
    toolkit_canvas_t *canvas;
    settings_t       *settings;
    float             x, width;            /* the page column */
    float             y;                   /* where the next row goes; rows add their height */
} page_t;

void  page_section(page_t *page, const char *title);
/* A card row with an icon, a title and an optional detail line; returns the area at its right end for the control. */
toolkit_rectangle_t page_row(page_t *page, const char *icon, const char *title, const char *detail);
/* Writes one key and reports a failure under the title; 0 or -1. */
int   settings_save(settings_t *settings, const char *path, const char *key, const char *value);

/* One function per page, in its folder under pages/. */
void display_page_draw(page_t *page);
void network_page_draw(page_t *page);
void time_language_page_draw(page_t *page);
void accessibility_page_draw(page_t *page);
void about_page_draw(page_t *page);
/* Reads every page's current values from the files. */
void settings_load(settings_t *settings);
/* The text size control of the Display and Accessibility pages; saves text_scale when changed. */
void text_size_choice_draw(page_t *page, const toolkit_rectangle_t *area);
