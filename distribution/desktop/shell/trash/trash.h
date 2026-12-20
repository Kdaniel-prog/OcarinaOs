/* distribution/desktop/shell/trash/trash.h — the Recycle Bin, as the freedesktop.org Trash specification 1.0 lays it out (docs/desktop/shell.md#recycle-bin). */
#pragma once
#include <time.h>

#define TRASH_NAME_CAPACITY 256
#define TRASH_PATH_CAPACITY 4096

typedef struct {
    char   name[TRASH_NAME_CAPACITY];           /* the name inside Trash/files */
    char   original[TRASH_PATH_CAPACITY];       /* where it was, to put it back */
    time_t deleted;
} trash_item_t;

/* Moves the file or folder into the home folder's Trash (copied there from another disk); 0, or -1 with errno. */
int  trash_move(const char *home, const char *path);
/* Makes the Trash folders when missing and writes the path of the one that holds the items, for watching it. */
int  trash_files_folder(const char *home, char *path, int capacity);
/* Whether the home folder's Trash holds anything (the full or empty bin icon). */
int  trash_has_items(const char *home);
/* Calls visit for every item in the home folder's Trash. */
void trash_list(const char *home, void (*visit)(const trash_item_t *item, void *context), void *context);
/* Puts an item back where it was; -1 with errno EEXIST when something else is there now. */
int  trash_restore(const char *home, const trash_item_t *item);
/* Deletes one item for good, or every item when item is NULL. */
int  trash_delete(const char *home, const trash_item_t *item);
