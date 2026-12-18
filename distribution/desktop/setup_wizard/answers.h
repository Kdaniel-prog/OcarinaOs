/* distribution/desktop/setup_wizard/answers.h — every answer of the setup wizard and the files they are saved to (docs/desktop/setup-wizard.md#answers). */
#pragma once

#define SETUP_KEYBOARD_LAYOUT_CAPACITY 32
#define SETUP_TIME_ZONE_CAPACITY       64

typedef enum {
    SETUP_TEXT_SIZE_STANDARD,         /* 100% */
    SETUP_TEXT_SIZE_LARGE,            /* 125%, the default */
    SETUP_TEXT_SIZE_EXTRA_LARGE,      /* 150% */
} setup_text_size_t;

typedef enum {
    SETUP_EDITION_PERSONAL,
    SETUP_EDITION_WORK,               /* the Business edition (roadmap U9) */
} setup_edition_t;

typedef struct {
    int               language;                                        /* index into setup_languages */
    char              keyboard_layout[SETUP_KEYBOARD_LAYOUT_CAPACITY]; /* XKB layout name; follows the language until chosen */
    char              time_zone[SETUP_TIME_ZONE_CAPACITY];             /* IANA name; follows the language until chosen */
    setup_text_size_t text_size;
    setup_edition_t   edition;
} setup_answers_t;

/* The answers before the user changed anything: the first language and what it brings, Large text, personal use. */
void  setup_answers_initialize(setup_answers_t *answers);
/* Sets the keyboard layout and time zone the chosen language brings. */
void  setup_answers_follow_language(setup_answers_t *answers);
/* The window scale of the chosen text size. */
float setup_answers_scale(const setup_answers_t *answers);
/* Writes every answer file; returns 0, or -1 when one could not be written (the log names it). */
int   setup_answers_save(const setup_answers_t *answers);
