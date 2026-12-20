/* distribution/desktop/file_explorer/operations/operations.c — open, cut, copy, paste, rename, new, Recycle Bin; a paste runs in a child process. */
#include "file_explorer/file_explorer.h"
#include "file_operations/file_operations.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CLIPBOARD_NAME     "ocarina-clipboard"
#define GAME_LAYER_PATH    "/usr/bin/wine"
#define CUT_LINE           "cut"
#define COPY_LINE          "copy"

static int selected_entry(const explorer_t *explorer, int index) {
    return explorer->listing.entries[index].selected;
}

int operations_writable(const explorer_t *explorer) {
    return explorer->listing.kind == LOCATION_FOLDER && access(explorer->listing.path, W_OK) == 0;
}

/* ── Opening ───────────────────────────────────────────────────────────── */

static void program_start(explorer_t *explorer, const char *program, const char *argument) {
    pid_t child = fork();
    if (child < 0) { explorer_status(explorer, "Cannot start %s: %s", program, strerror(errno)); return; }
    if (child > 0) { explorer_status(explorer, "Started %s", argument ? argument : program); return; }
    signal(SIGCHLD, SIG_DFL);
    setsid();
    if (argument) execl(program, program, argument, (char *)NULL);
    else execl(program, program, (char *)NULL);
    _exit(127);
}

void operations_open(explorer_t *explorer, listing_entry_t *entry) {
    if (explorer->listing.kind == LOCATION_TRASH) {
        explorer->dialog = DIALOG_PROPERTIES;
        explorer->dialog_entry = (int)(entry - explorer->listing.entries);
        return;
    }
    if (entry->is_directory) {
        char path[LISTING_PATH_CAPACITY];
        snprintf(path, sizeof(path), "%s", entry->path);   /* the entry goes away with the old listing */
        explorer_navigate(explorer, path);
        return;
    }
    if (entry->runs_as == RUNS_AS_LINUX) program_start(explorer, entry->path, NULL);
    else if (entry->runs_as == RUNS_AS_WINDOWS && access(GAME_LAYER_PATH, X_OK) == 0) program_start(explorer, GAME_LAYER_PATH, entry->path);
    else if (entry->runs_as == RUNS_AS_WINDOWS) explorer_status(explorer, "%s is a Windows program: the Ocarina Game Layer that runs it is not installed", entry->name);
    else explorer_status(explorer, "No app on this PC opens %s files yet", entry->type.name);
}

/* One folder opens in place; programs and files open one by one. */
void operations_open_selected(explorer_t *explorer) {
    listing_t *listing = &explorer->listing;
    if (content_selected_count(explorer) == 0 && explorer->cursor >= 0) listing->entries[listing->visible[explorer->cursor]].selected = 1;
    for (int index = 0; index < listing->count; index++) {
        if (!selected_entry(explorer, index)) continue;
        int folder = listing->entries[index].is_directory;
        operations_open(explorer, &listing->entries[index]);
        if (folder || explorer->dialog != DIALOG_NONE) return;
    }
}

/* ── Clipboard ─────────────────────────────────────────────────────────── */

static void clipboard_path(char *path, size_t capacity) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0]) snprintf(path, capacity, "%s/" CLIPBOARD_NAME, runtime);
    else snprintf(path, capacity, "/tmp/" CLIPBOARD_NAME "-%u", (unsigned)getuid());
}

int operations_clipboard_ready(void) {
    char path[LISTING_PATH_CAPACITY];
    struct stat status;
    clipboard_path(path, sizeof(path));
    return stat(path, &status) == 0 && status.st_size > 0;
}

/* "cut" or "copy", then one path per line: every File Explorer window and the desktop share it. */
void operations_clipboard_put(explorer_t *explorer, int cut) {
    char path[LISTING_PATH_CAPACITY], temporary[LISTING_PATH_CAPACITY + 8];
    clipboard_path(path, sizeof(path));
    snprintf(temporary, sizeof(temporary), "%s.new", path);
    FILE *file = fopen(temporary, "we");
    if (!file) { explorer_status(explorer, "Cannot use the clipboard: %s", strerror(errno)); return; }
    fprintf(file, "%s\n", cut ? CUT_LINE : COPY_LINE);
    int count = 0;
    for (int index = 0; index < explorer->listing.count; index++)
        if (selected_entry(explorer, index)) { fprintf(file, "%s\n", explorer->listing.entries[index].path); count++; }
    if (fclose(file) != 0 || rename(temporary, path) < 0) { explorer_status(explorer, "Cannot use the clipboard: %s", strerror(errno)); return; }
    explorer_status(explorer, "%d %s %s: paste %s with Ctrl+V", count, count == 1 ? "item" : "items", cut ? "cut" : "copied", count == 1 ? "it" : "them");
}

static void clipboard_clear(void) {
    char path[LISTING_PATH_CAPACITY];
    clipboard_path(path, sizeof(path));
    unlink(path);
}

/* ── Paste in a child process: a big copy never freezes the window ───── */

static int paste_one(const char *source, const char *folder, int cut) {
    const char *slash = strrchr(source, '/');
    const char *name = slash ? slash + 1 : source;
    size_t folder_length = strlen(folder);
    if (cut && slash && (size_t)(slash - source) == folder_length && strncmp(source, folder, folder_length) == 0) return 0;   /* already here */
    char target[FILE_PATH_CAPACITY];
    if (file_free_name(strcmp(folder, "/") == 0 ? "" : folder, name, target, sizeof(target)) < 0) return -1;
    return cut ? file_move(source, target) : file_copy(source, target);
}

static void paste_child(FILE *clipboard, const char *folder, int cut, int report) {
    char line[FILE_PATH_CAPACITY];
    unsigned char failures = 0;
    while (fgets(line, sizeof(line), clipboard)) {
        line[strcspn(line, "\n")] = 0;
        if (line[0] && paste_one(line, folder, cut) < 0 && failures < 255) failures++;
    }
    if (write(report, &failures, 1) < 0) _exit(2);
    _exit(0);
}

static int paste_finished(int descriptor, void *context) {
    explorer_t *explorer = context;
    unsigned char failures = 255;
    ssize_t length = read(descriptor, &failures, 1);
    toolkit_window_remove_source(explorer->window, descriptor);
    close(descriptor);
    explorer->operation = -1;
    if (length == 1 && failures == 0) explorer_status(explorer, "Pasted");
    else if (length == 1) explorer_status(explorer, "%u %s could not be pasted", failures, failures == 1 ? "item" : "items");
    else explorer_status(explorer, "Pasting stopped before the end");
    explorer_refresh(explorer);
    return 1;
}

void operations_paste(explorer_t *explorer) {
    if (explorer->operation >= 0) { explorer_status(explorer, "Wait until the last paste ends"); return; }
    char path[LISTING_PATH_CAPACITY], kind[16] = "";
    clipboard_path(path, sizeof(path));
    FILE *clipboard = fopen(path, "re");
    if (!clipboard || !fgets(kind, sizeof(kind), clipboard)) { if (clipboard) fclose(clipboard); return; }
    int cut = strncmp(kind, CUT_LINE, strlen(CUT_LINE)) == 0, report[2];
    if (pipe2(report, O_CLOEXEC) < 0) { fclose(clipboard); return; }
    pid_t child = fork();
    if (child == 0) { close(report[0]); paste_child(clipboard, explorer->listing.path, cut, report[1]); }
    fclose(clipboard);
    close(report[1]);
    if (child < 0 || toolkit_window_add_source(explorer->window, &(toolkit_source_t){ report[0], paste_finished, explorer }) < 0) {
        close(report[0]);
        explorer_status(explorer, "Cannot paste now");
        return;
    }
    explorer->operation = report[0];
    if (cut) clipboard_clear();   /* cut items move once */
    explorer_status(explorer, "%s…", cut ? "Moving" : "Copying");
}

/* ── Recycle Bin and deleting ──────────────────────────────────────────── */

typedef int (*entry_action_t)(explorer_t *explorer, listing_entry_t *entry);

/* Runs the action on every selected entry; returns how many failed, after naming the first in the status bar. */
static int selected_each(explorer_t *explorer, entry_action_t action, const char *verb) {
    int failures = 0, done = 0;
    for (int index = 0; index < explorer->listing.count; index++) {
        listing_entry_t *entry = &explorer->listing.entries[index];
        if (!entry->selected) continue;
        if (action(explorer, entry) == 0) { done++; continue; }
        if (failures++ == 0) explorer_status(explorer, "Cannot %s %s: %s", verb, entry->name, strerror(errno));
    }
    if (!failures) explorer_status(explorer, "%d %s done", done, done == 1 ? "item" : "items");
    explorer_refresh(explorer);
    return failures;
}

static int entry_trash(explorer_t *explorer, listing_entry_t *entry) {
    return trash_move(explorer->user.home, entry->path);
}

static int entry_delete(explorer_t *explorer, listing_entry_t *entry) {
    if (explorer->listing.kind == LOCATION_TRASH) return trash_delete(explorer->user.home, &entry->trash);
    return file_delete(entry->path);
}

static int entry_restore(explorer_t *explorer, listing_entry_t *entry) {
    return trash_restore(explorer->user.home, &entry->trash);
}

void operations_trash_selected(explorer_t *explorer) {
    selected_each(explorer, entry_trash, "move to the Recycle Bin");
}

void operations_delete_selected(explorer_t *explorer) {
    selected_each(explorer, entry_delete, "delete");
}

void operations_restore_selected(explorer_t *explorer) {
    selected_each(explorer, entry_restore, "restore");
}

void operations_empty_trash(explorer_t *explorer) {
    trash_delete(explorer->user.home, NULL);
    explorer_status(explorer, "The Recycle Bin is empty");
    explorer_refresh(explorer);
}

/* ── New and rename ────────────────────────────────────────────────────── */

static int visible_named(const explorer_t *explorer, const char *name) {
    for (int index = 0; index < explorer->listing.visible_count; index++)
        if (strcmp(explorer->listing.entries[explorer->listing.visible[index]].name, name) == 0) return index;
    return -1;
}

static void select_only(explorer_t *explorer, int visible) {
    for (int index = 0; index < explorer->listing.count; index++) explorer->listing.entries[index].selected = 0;
    if (visible < 0) return;
    explorer->listing.entries[explorer->listing.visible[visible]].selected = 1;
    explorer->cursor = explorer->anchor = visible;
}

void operations_create(explorer_t *explorer, int folder) {
    if (!operations_writable(explorer)) return;
    char path[FILE_PATH_CAPACITY];
    const char *base = strcmp(explorer->listing.path, "/") == 0 ? "" : explorer->listing.path;
    if (file_free_name(base, folder ? "New folder" : "New text document.txt", path, sizeof(path)) < 0) return;
    int result = folder ? mkdir(path, 0755) : open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (result < 0) { explorer_status(explorer, "Cannot create %s: %s", path, strerror(errno)); return; }
    if (!folder) close(result);
    explorer->listing.search[0] = 0;
    explorer_refresh(explorer);
    select_only(explorer, visible_named(explorer, strrchr(path, '/') + 1));
    operations_rename_begin(explorer);
}

void operations_rename_begin(explorer_t *explorer) {
    if (explorer->listing.kind != LOCATION_FOLDER || content_selected_count(explorer) != 1) return;
    for (int index = 0; index < explorer->listing.count; index++)
        if (selected_entry(explorer, index)) {
            explorer->renaming = index;
            snprintf(explorer->new_name, sizeof(explorer->new_name), "%s", explorer->listing.entries[index].name);
        }
}

void operations_rename_finish(explorer_t *explorer) {
    const listing_entry_t *entry = &explorer->listing.entries[explorer->renaming];
    const char *name = explorer->new_name;
    explorer->renaming = -1;
    if (strcmp(name, entry->name) == 0) return;
    if (!name[0] || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        explorer_status(explorer, "A name cannot be empty or hold \"/\"");
        return;
    }
    char target[FILE_PATH_CAPACITY];
    if (snprintf(target, sizeof(target), "%s/%s", strcmp(explorer->listing.path, "/") == 0 ? "" : explorer->listing.path, name) >= (int)sizeof(target)) {
        explorer_status(explorer, "That name makes the path too long");
        return;
    }
    struct stat status;
    if (lstat(target, &status) == 0) { explorer_status(explorer, "There is already an item named %s here", name); return; }
    if (rename(entry->path, target) < 0) { explorer_status(explorer, "Cannot rename %s: %s", entry->name, strerror(errno)); return; }
    char renamed[LISTING_NAME_CAPACITY];
    snprintf(renamed, sizeof(renamed), "%s", name);
    explorer_refresh(explorer);
    select_only(explorer, visible_named(explorer, renamed));
}
