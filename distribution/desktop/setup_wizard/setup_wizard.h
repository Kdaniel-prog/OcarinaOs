/* distribution/desktop/setup_wizard/setup_wizard.h — the first-boot setup wizard: page table, navigation, frame and shared parts (docs/desktop/setup-wizard.md). */
#pragma once
#include "answers.h"
#include "toolkit.h"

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
    toolkit_image_t *logo;
    setup_step_t     step;            /* the page on screen */
    setup_step_t     requested_step;  /* Back, Next or a sidebar click; applied before the next frame is drawn */
    int              entered;         /* the page's enter hook ran and its "[setup] page" line was logged */
} setup_wizard_t;

typedef struct {
    toolkit_rectangle_t body;         /* the page content, below the heading */
    toolkit_rectangle_t footer;       /* the bar with the note and the Back and Next buttons */
} setup_layout_t;

/* One row of the page table; every hook but draw may be NULL (docs/desktop/setup-wizard.md#adding-a-page). */
typedef struct {
    const char *title, *lead;         /* the heading under "Step N of 14"; NULL: the page draws its own */
    void (*draw)(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout);
    int  (*key)(setup_wizard_t *wizard, const toolkit_key_t *key);   /* returns 1 when the page used the key */
    int  (*can_continue)(const setup_wizard_t *wizard);              /* NULL: Next is always enabled */
    void (*enter)(setup_wizard_t *wizard);                           /* before the page's first frame */
    void (*leave)(setup_wizard_t *wizard);                           /* before the answers are saved and the next page shows */
} setup_page_t;

/* The page rows, one per page_<name>.c, listed in pages[] in navigation.c. */
extern const setup_page_t setup_page_language;
extern const setup_page_t setup_page_edition;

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
void setup_wizard_draw(toolkit_canvas_t *canvas, void *context);
int  setup_wizard_key(const toolkit_key_t *key, void *context);

/* frame.c: wallpaper, window, sidebar, heading with the read-aloud control; after the page, Back, Next and the step list. */
setup_layout_t setup_frame_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard);
void setup_frame_controls_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout);
/* The page's note at the left of the footer. */
void setup_footer_note(toolkit_canvas_t *canvas, const setup_layout_t *layout, const char *icon, const char *text);
/* Speaks the page's heading; until the voice service exists (UI-4) it goes to the log. */
void setup_read_aloud(const setup_wizard_t *wizard);

/* parts.c: small pieces several pages draw. */
typedef enum {
    SETUP_PILL_ACCENT,                /* "Recommended", "Free · recommended" */
    SETUP_PILL_BUSINESS,              /* "Business edition" */
} setup_pill_style_t;

typedef struct {
    const char        *text;
    float              x, y;          /* top left */
    setup_pill_style_t style;
} setup_pill_t;

/* A small rounded label ("Free · recommended") with its top left at x, y. */
void setup_pill_draw(toolkit_canvas_t *canvas, const setup_pill_t *pill);
float setup_pill_width(toolkit_canvas_t *canvas, const char *text);
float setup_pill_height(toolkit_canvas_t *canvas);
/* A secondary line with a 16 px icon in front ("Change it later in Settings"); returns its height. */
float setup_hint_draw(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *area);
