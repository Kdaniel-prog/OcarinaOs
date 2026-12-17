/* distribution/desktop/setup_wizard/setup_wizard.h — the first-boot setup wizard (docs/ui-design.md#setup-wizard). */
#pragma once
#include "toolkit.h"

#define SETUP_LOGO_PATH        "/usr/share/ocarina/ocarina-logo.image"
#define SETUP_SEARCH_CAPACITY  64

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
    const char *native_name, *english_name, *locale;
} setup_language_t;

extern const setup_language_t setup_languages[];
extern const int setup_language_count;

typedef struct {
    toolkit_image_t *logo;
    setup_step_t     step;
    int              shown_step;                          /* the page last logged, so each page is logged once */
    int              language;                            /* index into setup_languages */
    char             language_search[SETUP_SEARCH_CAPACITY];
    float            language_scroll;
    int              language_reveal;                     /* scroll the selected row into view on the next frame */
} setup_wizard_t;

typedef struct {
    toolkit_rectangle_t body;     /* the page content */
    toolkit_rectangle_t footer;   /* the bar with the note and the buttons */
} setup_layout_t;

const char *setup_step_name(setup_step_t step);
/* Draws the wallpaper, the window and the step list; finished steps can be clicked to go back. */
setup_layout_t setup_frame_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard);
/* Draws the footer note; returns 1 when Next was activated. */
int  setup_footer_draw(toolkit_canvas_t *canvas, const setup_layout_t *layout, const char *note);
void setup_language_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout);
int  setup_language_key(setup_wizard_t *wizard, const toolkit_key_t *key);
