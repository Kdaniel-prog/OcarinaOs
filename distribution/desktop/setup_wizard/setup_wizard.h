/* distribution/desktop/setup_wizard/setup_wizard.h — the first-boot setup wizard: page table, navigation, frame and shared parts (docs/desktop/setup-wizard.md). */
#pragma once
#include "answers.h"
#include "toolkit.h"
#include <stddef.h>
#include <stdint.h>

#define SETUP_LOGO_PATH "/usr/share/ocarina/ocarina-logo.image"

/* The steps of the sidebar, in the mockup's order; each has at most one page in the page table (navigation.c). */
typedef enum {
    SETUP_STEP_LANGUAGE,
    SETUP_STEP_TEXT_SIZE,
    SETUP_STEP_KEYBOARD,
    SETUP_STEP_TIME_ZONE,
    SETUP_STEP_DATE_TIME,
    SETUP_STEP_NETWORK,
    SETUP_STEP_EDITION,
    SETUP_STEP_DISK,
    SETUP_STEP_ACCOUNT,
    SETUP_STEP_PRIVACY,
    SETUP_STEP_APPS,
    SETUP_STEP_SUMMARY,
    SETUP_STEP_INSTALL,
    SETUP_STEP_DONE,
    SETUP_STEP_COUNT,
} setup_step_t;

typedef struct {
    setup_answers_t  answers;
    toolkit_window_t *window;
    toolkit_image_t *logo;
    setup_step_t     step;            /* the page on screen */
    setup_step_t     requested_step;  /* Back, Next or a sidebar click; applied before the next frame is drawn */
    int              entered;         /* the page's enter hook ran and its "[setup] page" line was logged */
} setup_wizard_t;

typedef struct {
    toolkit_rectangle_t body;         /* the page content, below the heading */
    toolkit_rectangle_t footer;       /* the bar with the note and the Back and Next buttons */
    float               controls_width;   /* what the buttons or the read-aloud control take at the footer's right end */
} setup_layout_t;

/* What the footer offers besides the page's note (docs/desktop/setup-wizard.md#footer-styles). */
typedef enum {
    SETUP_FOOTER_BACK_NEXT,           /* Back and Next; Enter is Next */
    SETUP_FOOTER_INSTALL,             /* Back and "Install", which opens the next page; Enter is Install */
    SETUP_FOOTER_READ_ALOUD,          /* no way back: the read-aloud control instead of the buttons, the step list is not clickable */
} setup_footer_style_t;

/* One row of the page table; every hook but draw may be NULL (docs/desktop/setup-wizard.md#adding-a-page). */
typedef struct {
    const char *title, *lead;         /* the heading under "Step N of 14"; NULL: the page draws its own */
    setup_footer_style_t footer;
    void (*draw)(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout);
    int  (*key)(setup_wizard_t *wizard, const toolkit_key_t *key);   /* returns 1 when the page used the key */
    int  (*can_continue)(const setup_wizard_t *wizard);              /* NULL: Next is always enabled */
    void (*enter)(setup_wizard_t *wizard);                           /* before the page's first frame */
    void (*leave)(setup_wizard_t *wizard);                           /* before the answers are saved and the next page shows */
    void (*heading)(const setup_wizard_t *wizard, const char **title, const char **lead);   /* NULL: title and lead; a view of its own */
    int  (*back)(setup_wizard_t *wizard);                            /* Back: returns 1 when the page went back inside itself */
} setup_page_t;

/* The page rows, one per page_<name>.c, listed in pages[] in navigation.c. */
extern const setup_page_t setup_page_language;
extern const setup_page_t setup_page_accessibility;
extern const setup_page_t setup_page_keyboard;
extern const setup_page_t setup_page_time_zone;
extern const setup_page_t setup_page_date_time;
extern const setup_page_t setup_page_network;
extern const setup_page_t setup_page_edition;
extern const setup_page_t setup_page_disk;
extern const setup_page_t setup_page_account;
extern const setup_page_t setup_page_privacy;
extern const setup_page_t setup_page_apps;
extern const setup_page_t setup_page_summary;
extern const setup_page_t setup_page_install;
extern const setup_page_t setup_page_done;

typedef struct {
    const char *native_name, *english_name, *locale;
    const char *keyboard_layout, *time_zone;   /* the defaults this language brings */
} setup_language_t;

extern const setup_language_t setup_languages[];
extern const int setup_language_count;

/* navigation.c: the page table and moving between pages. */
const char *setup_step_name(setup_step_t step);
const setup_page_t *setup_page(setup_step_t step);
/* The nearest step with a page before (direction -1) or after (+1) the current one; SETUP_STEP_COUNT if none. */
setup_step_t setup_neighbour_step(const setup_wizard_t *wizard, int direction);
int  setup_can_continue(const setup_wizard_t *wizard);
/* The heading the page shows now: its own view's (heading hook), or its title and lead. */
void setup_page_heading(const setup_wizard_t *wizard, const char **title, const char **lead);
void setup_wizard_draw(toolkit_canvas_t *canvas, void *context);
int  setup_wizard_key(const toolkit_key_t *key, void *context);

/* frame.c: wallpaper, window, sidebar, heading with the read-aloud control; after the page, Back, Next and the step list. */
setup_layout_t setup_frame_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard);
void setup_frame_controls_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout);
/* The page's note at the left of the footer. */
void setup_footer_note(toolkit_canvas_t *canvas, const setup_layout_t *layout, const char *icon, const char *text);
/* Speaks the step and the page's heading through the voice service. */
void setup_read_aloud(const setup_wizard_t *wizard);

/* accessibility/page_accessibility.c: the voices, and the page's answers applied to the window. */
typedef struct {
    const char *name, *description, *variant;   /* "Anna", "Female · calm", the eSpeak NG variant "f1" */
} setup_voice_option_t;

extern const setup_voice_option_t setup_voices[SETUP_VOICE_COUNT];
/* Text size, high contrast and the voice of the answers, from the next frame on. */
void setup_accessibility_apply(setup_wizard_t *wizard);

/* parts.c: small pieces several pages draw. */
typedef enum {
    SETUP_PILL_ACCENT,                /* "Recommended", "Free · recommended" */
    SETUP_PILL_BUSINESS,              /* "Business edition" */
    SETUP_PILL_LINUX,                 /* "● Linux": the personality an app runs on (.personality.linux) */
    SETUP_PILL_NATIVE,                /* "● Native" */
    SETUP_PILL_QUIET,                 /* "Advanced" */
} setup_pill_style_t;

typedef struct {
    const char        *text;
    float              x, y;          /* top left */
    setup_pill_style_t style;
} setup_pill_t;

/* A small rounded label ("Free · recommended") with its top left at x, y. */
void setup_pill_draw(toolkit_canvas_t *canvas, const setup_pill_t *pill);
float setup_pill_width(toolkit_canvas_t *canvas, const setup_pill_t *pill);
float setup_pill_height(toolkit_canvas_t *canvas);
/* Draws text centred on the x coordinate centre, wrapped at text.maximum_width (0: one line), each line centred; returns its height. */
float setup_centred_text(toolkit_canvas_t *canvas, toolkit_text_t text, float centre);
/* The same, measuring only unless draw is set. */
float setup_centred_lines(toolkit_canvas_t *canvas, const toolkit_text_t *text, float centre, int draw);

typedef struct {
    toolkit_rectangle_t area;         /* the logo or icon it glows behind */
    float               spread, drop; /* how far it reaches past the area, and how far it sits lower */
    toolkit_color_t     color;
} setup_glow_t;

/* A soft round glow behind an image, like a CSS box-shadow "0 <drop> <blur> <color>". */
void  setup_glow_draw(toolkit_canvas_t *canvas, const setup_glow_t *glow);

#define SETUP_SIZE_TEXT_CAPACITY 24   /* "999 MB", "9.9 GB" */
#define SETUP_NAMES_CAPACITY     64   /* the short names of every app of the catalogue */

/* "112 MB", "2.1 GB", "1 TB": decimal units like the disk and package sizes people know. */
void  setup_size_format(uint64_t bytes, char *buffer, size_t capacity);
/* A secondary line with a 16 px icon in front ("Change it later in Settings"); returns its height. */
float setup_hint_draw(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *area);

/* A page body taller than the window scrolls with the wheel, and follows the keyboard focus; scrolled areas nest. */
typedef struct {
    float          offset, content_height;
    toolkit_clip_t saved;             /* the clip around the scrolled area, restored by setup_scroll_end */
} setup_scroll_t;

/* Clips to the area, takes the wheel and returns the y the content starts at. */
float setup_scroll_begin(toolkit_canvas_t *canvas, setup_scroll_t *scroll, const toolkit_rectangle_t *area);
/* content_bottom: the y below the last content; scrolls a control the keyboard focus moved to into view. */
void  setup_scroll_end(toolkit_canvas_t *canvas, setup_scroll_t *scroll, const toolkit_rectangle_t *area, float content_bottom);

/* A settings card of a .card-group: icon, title, description and a control at the right, or a control below (.card.stacked). */
typedef enum {
    SETUP_CARD_SETTING,               /* .card: 24 px icon, 14 px title */
    SETUP_CARD_QUESTION,              /* .privacy-choices .card: 28 px icon, 16 px semibold title */
} setup_card_style_t;

typedef enum {
    SETUP_CARD_ALONE,
    SETUP_CARD_FIRST,
    SETUP_CARD_MIDDLE,
    SETUP_CARD_LAST,
} setup_card_position_t;

#define SETUP_CARD_GROUP_GAP 2.0f

typedef struct {
    const char        *icon, *title, *text;
    setup_card_style_t style;
    float              control_width;   /* room at the right for a toggle (78) or a field */
    float              below;           /* > 0: a stacked card with a control this tall under the heading */
} setup_card_t;

float setup_card_height(toolkit_canvas_t *canvas, const setup_card_t *card, float width);
/* Stacks the control (control_height tall) under the heading when beside it the text would get narrower than its title or 160 px. */
void  setup_card_fit(toolkit_canvas_t *canvas, setup_card_t *card, float width, float control_height);
/* Draws the card and returns the area of its control: at the right, or below the heading of a stacked card. */
toolkit_rectangle_t setup_card_draw(toolkit_canvas_t *canvas, const setup_card_t *card, const toolkit_rectangle_t *area, setup_card_position_t position);
