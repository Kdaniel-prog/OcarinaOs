/* distribution/desktop/file_explorer/listing/listing.c — reads a folder, the mounted drives or the Recycle Bin, and sorts what it found. */
#include "file_explorer/listing/listing.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define FIRST_CAPACITY   64
#define MOUNTS_FILE      "/proc/self/mounts"
#define DRIVES_FOLDER    "/mnt/"
#define ELF_MAGIC        "\177ELF"

static listing_entry_t *entry_add(listing_t *listing) {
    if (listing->count == listing->capacity) {
        int capacity = listing->capacity ? listing->capacity * 2 : FIRST_CAPACITY;
        listing_entry_t *entries = realloc(listing->entries, sizeof(*entries) * (size_t)capacity);
        int *visible = realloc(listing->visible, sizeof(*visible) * (size_t)capacity);
        if (entries) listing->entries = entries;
        if (visible) listing->visible = visible;
        if (!entries || !visible) return NULL;
        listing->capacity = capacity;
    }
    listing_entry_t *entry = &listing->entries[listing->count++];
    memset(entry, 0, sizeof(*entry));
    entry->children = -1;
    return entry;
}

/* Programs only: the first bytes tell a Windows program from a Linux one. */
static runs_as_t runs_as_read(const char *path, const struct stat *status) {
    const char *dot = strrchr(path, '.');
    int windows_name = dot && (strcasecmp(dot, ".exe") == 0 || strcasecmp(dot, ".msi") == 0);
    if (!windows_name && !(status->st_mode & S_IXUSR)) return RUNS_AS_NONE;
    char magic[4] = { 0 };
    int descriptor = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (descriptor < 0) return RUNS_AS_NONE;
    ssize_t length = read(descriptor, magic, sizeof(magic));
    close(descriptor);
    if (length >= 2 && magic[0] == 'M' && magic[1] == 'Z') return RUNS_AS_WINDOWS;
    if (length == 4 && memcmp(magic, ELF_MAGIC, 4) == 0) return RUNS_AS_LINUX;
    return RUNS_AS_NONE;
}

static void entry_describe(listing_entry_t *entry, const struct stat *status) {
    entry->is_directory = S_ISDIR(status->st_mode);
    entry->size = status->st_size;
    entry->modified = status->st_mtime;
    entry->type = file_type_of(entry->name, entry->is_directory);
    entry->runs_as = S_ISREG(status->st_mode) ? runs_as_read(entry->path, status) : RUNS_AS_NONE;
    if (entry->runs_as != RUNS_AS_NONE && strcmp(entry->type.name, "File") == 0) entry->type.name = "Application";
}

static int folder_load(listing_t *listing) {
    DIR *folder = opendir(listing->path);
    if (!folder) { listing->error = errno; return -1; }
    struct dirent *item;
    int root = strcmp(listing->path, "/") == 0;
    while ((item = readdir(folder))) {
        if (item->d_name[0] == '.') continue;
        listing_entry_t *entry = entry_add(listing);
        if (!entry) break;
        snprintf(entry->name, sizeof(entry->name), "%s", item->d_name);
        if (snprintf(entry->path, sizeof(entry->path), "%s/%s", root ? "" : listing->path, item->d_name) >= (int)sizeof(entry->path)) { listing->count--; continue; }
        struct stat status;
        if (stat(entry->path, &status) < 0 && lstat(entry->path, &status) < 0) { listing->count--; continue; }
        entry_describe(entry, &status);
    }
    closedir(folder);
    return 0;
}

/* The root and every disk the kernel mounted under /mnt (docs/kernel/filesystems.md#auto-mount). */
static void computer_load(listing_t *listing) {
    FILE *mounts = fopen(MOUNTS_FILE, "re");
    char device[LISTING_PATH_CAPACITY], point[LISTING_PATH_CAPACITY], line[2 * LISTING_PATH_CAPACITY];
    int letter = 'C';
    while (mounts && fgets(line, sizeof(line), mounts)) {
        if (sscanf(line, "%4095s %4095s", device, point) != 2) continue;
        int is_root = strcmp(point, "/") == 0;
        if (!is_root && strncmp(point, DRIVES_FOLDER, strlen(DRIVES_FOLDER)) != 0) continue;
        struct statvfs usage;
        if (statvfs(point, &usage) < 0) continue;
        listing_entry_t *entry = entry_add(listing);
        if (!entry) break;
        if (is_root) snprintf(entry->name, sizeof(entry->name), "OcarinaOs (%c:)", letter);
        else snprintf(entry->name, sizeof(entry->name), "Local disk %.200s (%c:)", point + strlen(DRIVES_FOLDER), letter);
        letter = letter < 'Z' ? letter + 1 : letter;
        snprintf(entry->path, sizeof(entry->path), "%s", point);
        entry->is_directory = 1;
        entry->type = (file_type_t){ "ic_fluent_hard_drive_20_regular", "Local disk" };
        entry->capacity = (uint64_t)usage.f_blocks * usage.f_frsize;
        entry->free_bytes = (uint64_t)usage.f_bavail * usage.f_frsize;
        entry->size = (off_t)entry->capacity;
    }
    if (mounts) fclose(mounts);
}

static void trash_visit(const trash_item_t *item, void *context) {
    listing_t *listing = context;
    listing_entry_t *entry = entry_add(listing);
    if (!entry) return;
    const char *slash = strrchr(item->original, '/');
    snprintf(entry->name, sizeof(entry->name), "%.255s", slash ? slash + 1 : item->original);
    entry->trash = *item;
    entry->modified = item->deleted;
    struct stat status;
    char path[LISTING_PATH_CAPACITY];
    if (trash_files_folder(listing->home, path, sizeof(path)) == 0 &&
        snprintf(entry->path, sizeof(entry->path), "%s/%s", path, item->name) < (int)sizeof(entry->path) && lstat(entry->path, &status) == 0) {
        entry->is_directory = S_ISDIR(status.st_mode);
        entry->size = status.st_size;
    }
    entry->type = file_type_of(entry->name, entry->is_directory);
}

int listing_load(listing_t *listing, const char *path) {
    listing->count = listing->error = 0;
    if (listing->path != path) snprintf(listing->path, sizeof(listing->path), "%s", path);
    if (strcmp(path, LISTING_COMPUTER) == 0) { listing->kind = LOCATION_COMPUTER; computer_load(listing); }
    else if (strcmp(path, LISTING_TRASH) == 0) { listing->kind = LOCATION_TRASH; trash_list(listing->home, trash_visit, listing); }
    else {
        listing->kind = LOCATION_FOLDER;
        if (folder_load(listing) < 0) { listing_arrange(listing); return -1; }
    }
    listing_arrange(listing);
    return 0;
}

void listing_free(listing_t *listing) {
    free(listing->entries);
    free(listing->visible);
    listing->entries = NULL;
    listing->visible = NULL;
    listing->count = listing->capacity = listing->visible_count = 0;
}

static const listing_t *sorting;   /* qsort has no context argument */

static int entry_compare(const void *left, const void *right) {
    const listing_entry_t *a = &sorting->entries[*(const int *)left], *b = &sorting->entries[*(const int *)right];
    if (a->is_directory != b->is_directory) return b->is_directory - a->is_directory;
    int order = 0;
    if (sorting->sort == SORT_MODIFIED) order = (a->modified > b->modified) - (a->modified < b->modified);
    else if (sorting->sort == SORT_SIZE) order = (a->size > b->size) - (a->size < b->size);
    else if (sorting->sort == SORT_TYPE) order = strcasecmp(a->type.name, b->type.name);
    if (order == 0) order = strcasecmp(a->name, b->name);
    return sorting->descending ? -order : order;
}

void listing_arrange(listing_t *listing) {
    listing->visible_count = listing->folder_count = 0;
    for (int index = 0; index < listing->count; index++) {
        if (listing->search[0] && !strcasestr(listing->entries[index].name, listing->search)) continue;
        listing->visible[listing->visible_count++] = index;
        listing->folder_count += listing->entries[index].is_directory;
    }
    sorting = listing;
    qsort(listing->visible, (size_t)listing->visible_count, sizeof(int), entry_compare);
}

int listing_children(listing_entry_t *entry) {
    if (entry->children >= 0) return entry->children;
    entry->children = 0;
    DIR *folder = opendir(entry->path);
    if (!folder) return 0;
    struct dirent *item;
    while ((item = readdir(folder))) entry->children += item->d_name[0] != '.';
    closedir(folder);
    return entry->children;
}

void listing_location_name(const char *path, const char *home, char *name, int capacity) {
    if (strcmp(path, LISTING_COMPUTER) == 0) snprintf(name, (size_t)capacity, "This PC");
    else if (strcmp(path, LISTING_TRASH) == 0) snprintf(name, (size_t)capacity, "Recycle Bin");
    else if (strcmp(path, home) == 0 && strcmp(home, "/") != 0) snprintf(name, (size_t)capacity, "Home");
    else if (strcmp(path, "/") == 0) snprintf(name, (size_t)capacity, "OcarinaOs (C:)");
    else {
        const char *slash = strrchr(path, '/');
        snprintf(name, (size_t)capacity, "%s", slash && slash[1] ? slash + 1 : path);
    }
}
