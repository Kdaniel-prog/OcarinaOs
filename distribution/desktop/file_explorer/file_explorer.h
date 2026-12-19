/* distribution/desktop/file_explorer/file_explorer.h — ocarina-files, the File Explorer of docs/design/desktop-mockup.png (docs/desktop/file-explorer.md). */
#pragma once
#include "toolkit.h"
#include "clock_format/clock_format.h"
#include "file_explorer/listing/listing.h"
#include "session/session.h"

#define TAB_LIMIT          8
#define HISTORY_LIMIT      32
#define STATUS_CAPACITY    160

/* Heights and widths of the frame, from docs/design/mockups.css (.explorer). */
#define TAB_STRIP_HEIGHT   44.0f
#define ADDRESS_ROW_HEIGHT 48.0f
#define COMMAND_ROW_HEIGHT 52.0f
#define HEADER_HEIGHT      (TAB_STRIP_HEIGHT + ADDRESS_ROW_HEIGHT + COMMAND_ROW_HEIGHT)
#define NAVIGATION_WIDTH   228.0f
#define STATUS_BAR_HEIGHT  30.0f
#define FRAME_FILL         0xFF1F1F1Fu
#define TOOLBAR_FILL       0xFF282828u
#define TAB_STRIP_FILL     0xFF1A1A1Au
#define ROW_HOVER_FILL     0x0DFFFFFFu
#define ROW_SELECTED_FILL  0x1F4CC2FFu
#define CONTROL_RADIUS     4.0f

typedef struct {
    char  *path;                           /* the location shown, a heap string */
    char  *back[HISTORY_LIMIT];
    char  *forward[HISTORY_LIMIT];
    int    back_count, forward_count;
} explorer_tab_t;

typedef enum {
    VIEW_DETAILS,
    VIEW_GRID,
} explorer_view_t;

typedef enum {
    MENU_FOR_ITEM,
    MENU_FOR_BACKGROUND,
    MENU_FOR_NEW,
    MENU_FOR_SORT,
    MENU_FOR_VIEW,
} explorer_menu_t;

typedef enum {
    DIALOG_NONE,
    DIALOG_DELETE_FOR_GOOD,                /* Shift+Delete, or Delete inside the Recycle Bin */
    DIALOG_EMPTY_TRASH,
    DIALOG_PROPERTIES,
} explorer_dialog_t;

typedef struct {
    toolkit_window_t     *window;
    session_user_t        user;
    clock_format_t        clock;
    explorer_tab_t        tabs[TAB_LIMIT];
    int                   tab_count, active_tab;
    listing_t             listing;
    listing_t             drives;          /* This PC's drives for the navigation pane, read again with each location */
    float                 navigation_scroll;
    explorer_view_t       view;
    float                 scroll;
    int                   cursor;          /* the visible entry the arrow keys move from, -1: none */
    int                   anchor;          /* where a Shift selection starts */
    int                   drawn_columns;   /* entries per row in the last frame: tiles, or the cards above the table */
    int                   drawn_cards;     /* how many of the first entries were drawn as cards or tiles */
    int                   renaming;        /* the entry whose name is being edited, -1: none */
    char                  new_name[LISTING_NAME_CAPACITY];
    int                   editing_address; /* the address bar shows a path to type into */
    char                  address[LISTING_PATH_CAPACITY];
    toolkit_menu_state_t  menu;
    explorer_menu_t       menu_kind;
    explorer_dialog_t     dialog;
    int                   dialog_entry;    /* the entry Properties shows */
    char                  status[STATUS_CAPACITY];   /* the last action's result or error, shown in the status bar */
    int                   operation;       /* read end of a running copy or move, -1: none */
    int                   watch;           /* inotify descriptor, -1: none */
    int                   watched;         /* its watch on the shown folder, -1: none */
    int                   focus_content;   /* the first frame after navigating: the list takes the keyboard */
    int                   focus_search;    /* Ctrl+F: the search field takes the keyboard in the next frame */
} explorer_t;

/* tabs/tabs.c */
void tabs_open(explorer_t *explorer, const char *path);
void tabs_close(explorer_t *explorer, int index);
void tabs_select(explorer_t *explorer, int index);
/* Shows another location in the current tab and remembers the old one for Back. */
void explorer_navigate(explorer_t *explorer, const char *path);
void explorer_back(explorer_t *explorer);
void explorer_forward(explorer_t *explorer);
void explorer_up(explorer_t *explorer);
/* Reads the shown location again, keeping the selection by name. */
void explorer_refresh(explorer_t *explorer);
void tabs_draw(toolkit_canvas_t *canvas, explorer_t *explorer);

/* toolbar/toolbar.c */
void toolbar_draw(toolkit_canvas_t *canvas, explorer_t *explorer);
/* The Sort, View and New menus the toolbar opened; drawn after everything else. */
void toolbar_menus_draw(toolkit_canvas_t *canvas, explorer_t *explorer);

/* navigation_pane/navigation_pane.c */
void navigation_pane_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *area);

/* content/content.c */
void content_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *area);
void content_menu_draw(toolkit_canvas_t *canvas, explorer_t *explorer);
/* Arrow keys, Home and End move the cursor; Shift extends the selection. Returns 1 when used. */
int  content_key(explorer_t *explorer, const toolkit_key_t *key);
void content_select_all(explorer_t *explorer);
int  content_selected_count(const explorer_t *explorer);

/* operations/operations.c */
void operations_open(explorer_t *explorer, listing_entry_t *entry);
void operations_open_selected(explorer_t *explorer);
void operations_clipboard_put(explorer_t *explorer, int cut);
void operations_paste(explorer_t *explorer);
int  operations_clipboard_ready(void);
void operations_trash_selected(explorer_t *explorer);
void operations_delete_selected(explorer_t *explorer);
void operations_restore_selected(explorer_t *explorer);
void operations_empty_trash(explorer_t *explorer);
void operations_create(explorer_t *explorer, int folder);
void operations_rename_begin(explorer_t *explorer);
void operations_rename_finish(explorer_t *explorer);
/* The shown location may change: a folder takes Paste and New; the Recycle Bin and This PC do not. */
int  operations_writable(const explorer_t *explorer);

/* dialogs/dialogs.c */
void dialogs_draw(toolkit_canvas_t *canvas, explorer_t *explorer);
int  dialogs_key(explorer_t *explorer, const toolkit_key_t *key);

/* main.c */
void explorer_status(explorer_t *explorer, const char *format, ...) __attribute__((format(printf, 2, 3)));
