/* distribution/desktop/shell/applications/applications.h — the installed programs from their freedesktop desktop entries, and starting them (docs/desktop/shell.md#applications). */
#pragma once
#include "toolkit.h"

#define APPLICATIONS_DIRECTORY       "/usr/share/applications"
#define SHELL_SETTINGS_FILE          "/etc/ocarina/shell.conf"
#define APPLICATION_ID_CAPACITY      64
#define APPLICATION_NAME_CAPACITY    64
#define APPLICATION_COMMAND_CAPACITY 256
#define APPLICATION_ICON_CAPACITY    96
#define APPLICATION_KEYWORDS_CAPACITY 160

typedef struct {
    char id[APPLICATION_ID_CAPACITY];              /* the desktop file's name without ".desktop": "ocarina-files" */
    char name[APPLICATION_NAME_CAPACITY];          /* "File Explorer" */
    char command[APPLICATION_COMMAND_CAPACITY];    /* Exec= without its field codes */
    char icon[APPLICATION_ICON_CAPACITY];          /* a Fluent icon name, or a theme icon the shell cannot draw yet */
    char keywords[APPLICATION_KEYWORDS_CAPACITY];  /* Keywords=, for search */
} application_t;

typedef struct {
    application_t        *entries;                 /* sorted by name for the All apps list */
    const application_t **by_id;                   /* the same entries sorted by id, for bsearch */
    int                   count;
} application_list_t;

/* Reads every desktop entry that is meant to be shown; 0, or -1 without memory. */
int  applications_load(application_list_t *list);
void applications_free(application_list_t *list);
const application_t *applications_find(const application_list_t *list, const char *id);
/* Whether the query (any case) is part of the name or the keywords. */
int  application_matches(const application_t *application, const char *query);
/* The installed programs named by a shell.conf line ("taskbar_pinned=ocarina-files ocarina-settings"), or by defaults
   when the line is missing; returns how many ids it wrote. */
int  applications_pinned_read(const application_list_t *list, const char *key, const char *defaults, char (*ids)[APPLICATION_ID_CAPACITY], int limit);
/* Where the id is in a pinned list, or -1. */
int  applications_pinned_index(char (*ids)[APPLICATION_ID_CAPACITY], int count, const char *id);
/* Adds the id at the end of a pinned list, or takes it out; returns 1 when it is pinned now. */
int  applications_pin_toggle(char (*ids)[APPLICATION_ID_CAPACITY], int *count, int limit, const char *id);
/* Saves a pinned list as its shell.conf line, the counterpart of applications_pinned_read; 0, or -1. */
int  applications_pinned_write(const char *key, char (*ids)[APPLICATION_ID_CAPACITY], int count);
/* Starts the program in its own session, with an extra argument (a folder) or NULL; 0, or -1 when fork failed. */
int  application_launch(const application_t *application, const char *argument);
/* Starts a program by its desktop entry id; -1 when it is not installed. */
int  applications_launch_id(const application_list_t *list, const char *id, const char *argument);
/* The application's icon in the square area: its Fluent icon, or a generic program icon. */
void application_icon_draw(toolkit_canvas_t *canvas, const application_t *application, const toolkit_rectangle_t *area);
