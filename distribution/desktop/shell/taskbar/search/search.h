/* distribution/desktop/shell/taskbar/search/search.h — the search flyout of docs/design/search-flyout-mockup.png (docs/desktop/shell.md#search). */
#pragma once
#include "toolkit.h"
#include <stdint.h>

#define SEARCH_QUERY_CAPACITY 128
#define SEARCH_RESULT_LIMIT   32

typedef struct taskbar taskbar_t;

typedef enum {
    SEARCH_TAB_ALL,
    SEARCH_TAB_APPS,
    SEARCH_TAB_DOCUMENTS,
    SEARCH_TAB_SETTINGS,
    SEARCH_TAB_FOLDERS,
    SEARCH_TAB_COUNT,
} search_tab_t;

typedef enum {
    SEARCH_RESULT_APPLICATION,             /* index into the taskbar's applications */
    SEARCH_RESULT_SETTING,                 /* index into settings_pages */
    SEARCH_RESULT_DOCUMENT,                /* index into the home folder's files */
    SEARCH_RESULT_FOLDER,
} search_result_kind_t;

typedef struct {
    search_result_kind_t kind;
    int                  index;
} search_result_t;

typedef struct {
    uint32_t path;                         /* offset of the path below the home folder in the name pool */
    uint32_t name;                         /* offset of the last part of that path */
    uint64_t size;
    int      folder;
} search_file_t;

typedef struct {
    int             open;
    int             fresh;                 /* opened since the last frame: the field takes the focus */
    search_tab_t    tab;
    char            query[SEARCH_QUERY_CAPACITY];
    char            matched_query[SEARCH_QUERY_CAPACITY];   /* the query and tab the results belong to */
    search_tab_t    matched_tab;
    search_file_t  *files;                 /* the home folder, walked once when the flyout opens */
    int             file_count, file_capacity;
    char           *pool;                  /* the files' paths */
    uint32_t        pool_length, pool_capacity;
    search_result_t results[SEARCH_RESULT_LIMIT];
    int             result_count;
    int             selected;              /* the result in the preview */
} search_t;

/* Grows the taskbar over the screen, takes the keyboard and reads the home folder. */
void search_open(taskbar_t *taskbar);
void search_close(taskbar_t *taskbar);
void search_toggle(taskbar_t *taskbar);
/* Draws the open flyout above the taskbar row (a click beside it closes it). */
void search_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar);
/* Win+S (the Search key from the compositor), Esc, Enter and the arrow keys; returns 1 when used. */
int  search_key(taskbar_t *taskbar, const toolkit_key_t *key);
