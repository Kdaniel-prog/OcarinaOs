/* distribution/desktop/file_explorer/listing/listing.h — what one location holds: a folder's entries, the drives of This PC, the Recycle Bin (docs/desktop/file-explorer.md#locations). */
#pragma once
#include "file_types/file_types.h"
#include "size_text/size_text.h"
#include "trash/trash.h"
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define LISTING_NAME_CAPACITY 256
#define LISTING_PATH_CAPACITY 4096
#define LISTING_COMPUTER      "computer:"   /* This PC: the drives */
#define LISTING_TRASH         "trash:"      /* the Recycle Bin */

typedef enum {
    LOCATION_FOLDER,
    LOCATION_COMPUTER,
    LOCATION_TRASH,
} location_kind_t;

typedef enum {
    RUNS_AS_NONE,
    RUNS_AS_WINDOWS,                       /* a PE program ("MZ"), run through the game layer */
    RUNS_AS_LINUX,                         /* an ELF program */
} runs_as_t;

typedef struct {
    char        name[LISTING_NAME_CAPACITY];     /* shown; in the Recycle Bin the original name */
    char        path[LISTING_PATH_CAPACITY];     /* where it is now (a drive's mount point) */
    int         is_directory;
    off_t       size;
    time_t      modified;                         /* in the Recycle Bin: when it was deleted */
    file_type_t type;
    runs_as_t   runs_as;
    int         children;                         /* items inside a folder, -1 until counted */
    uint64_t    capacity, free_bytes;             /* drives only */
    int         selected;
    trash_item_t trash;                           /* Recycle Bin entries only */
} listing_entry_t;

typedef enum {
    SORT_NAME,
    SORT_MODIFIED,
    SORT_TYPE,
    SORT_SIZE,
} sort_key_t;

typedef struct {
    location_kind_t  kind;
    char             path[LISTING_PATH_CAPACITY];     /* a folder's absolute path, or LISTING_COMPUTER, LISTING_TRASH */
    const char      *home;                            /* the user's home folder, whose Recycle Bin is shown */
    listing_entry_t *entries;
    int              count, capacity;
    int             *visible;                         /* entries matching the search, sorted: folders first */
    int              visible_count, folder_count;     /* folder_count: how many of visible are folders */
    sort_key_t       sort;
    int              descending;
    char             search[128];
    int              error;                           /* errno when the folder could not be read */
} listing_t;

/* Reads the location again; 0, or -1 with listing->error set. */
int  listing_load(listing_t *listing, const char *path);
void listing_free(listing_t *listing);
/* Applies the search text and the sort order to visible. */
void listing_arrange(listing_t *listing);
/* Counts a folder's items once, when its card is first shown. */
int  listing_children(listing_entry_t *entry);
/* The location's name for the tab and the title: "Documents", "This PC", "Recycle Bin", "/" for the root. */
void listing_location_name(const char *path, const char *home, char *name, int capacity);
