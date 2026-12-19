/* distribution/desktop/setup_wizard/disk/disk_page.h — the Disk page's own state, shared by its overview, partition editor and dialogs. */
#pragma once
#include "disk.h"

#define DISK_NUMBER_CAPACITY 24           /* a size in GB as text */

typedef enum {
    DISK_VIEW_METHODS,                    /* disk cards, method cards and the method's detail (setup-disk-mockup.png) */
    DISK_VIEW_MANUAL,                     /* the partition editor (setup-disk-manual-mockup.png) */
} disk_view_t;

typedef enum {
    DISK_DIALOG_NONE,
    DISK_DIALOG_NEW,
    DISK_DIALOG_FORMAT,
    DISK_DIALOG_RESIZE,
    DISK_DIALOG_TABLE,                    /* a new, empty partition table */
} disk_dialog_kind_t;

/* The dialog over the partition editor; its fields are copied into the plan only when it is confirmed. */
typedef struct {
    disk_dialog_kind_t kind;
    int                partition;         /* the plan index it changes (Format, Resize) */
    setup_region_t     region;            /* the free space it fills (New) */
    int                filesystem, mount; /* dropdown choices: indexes into the dialog's option lists */
    char               label[SETUP_PARTITION_TEXT_CAPACITY];
    char               size[DISK_NUMBER_CAPACITY];
    int                fresh;             /* just opened: its first field takes the keyboard focus */
} disk_dialog_t;

typedef struct {
    setup_disk_t   disks[SETUP_DISK_LIMIT];
    int            disk_count;
    disk_view_t    view;
    int            view_changed;          /* the next frame starts the view with fresh keyboard focus */
    setup_scroll_t scroll;
    char           ocarina_size[DISK_NUMBER_CAPACITY], free_size[DISK_NUMBER_CAPACITY];   /* the split fields, in GB */
    int            selected;              /* editor: the plan index of the chosen row, or -1 */
    int            selected_free;         /* editor: the chosen free region, or -1 */
    int            mounts[SETUP_PARTITION_LIMIT];   /* editor: the mount dropdowns, which write after the frame */
    disk_dialog_t  dialog;
} disk_page_t;

/* page_disk.c: the chosen disk of the last scan, NULL while none is chosen. */
const setup_disk_t *disk_page_chosen(const setup_answers_t *answers);

#define DISK_MOUNT_OPTION_COUNT 4

/* disk_manual.c: the mount point choices, indexed by setup_mount_t. */
extern const toolkit_option_t disk_mount_options[DISK_MOUNT_OPTION_COUNT];
/* The partition editor below the heading. */
void disk_manual_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const setup_layout_t *layout);
/* The editor's keys: Delete removes the chosen partition, Escape leaves the editor; 1 when used. */
int  disk_manual_key(setup_wizard_t *wizard, disk_page_t *page, const toolkit_key_t *key);

/* disk_dialogs.c: opens one of the editor's dialogs for the chosen row. */
void disk_dialog_open(disk_page_t *page, const setup_answers_t *answers, disk_dialog_kind_t kind);
/* Draws the open dialog over the page (call last); applies it to the plan when it is confirmed. */
void disk_dialog_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page);
/* Enter confirms and Escape cancels the open dialog; 1 when used. */
int  disk_dialog_key(setup_wizard_t *wizard, disk_page_t *page, const toolkit_key_t *key);
