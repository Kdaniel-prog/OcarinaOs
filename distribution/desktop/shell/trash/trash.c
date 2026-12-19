/* distribution/desktop/shell/trash/trash.c — <home>/.local/share/Trash/{files,info}, with one .trashinfo file per item. */
#include "trash/trash.h"
#include "file_operations/file_operations.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TRASH_FOLDER        ".local/share/Trash"
#define INFO_EXTENSION      ".trashinfo"
#define INFO_HEADER         "[Trash Info]"
#define NAME_ATTEMPTS       1000
#define TM_YEAR_BASE        1900

static int trash_folder(const char *home, const char *part, char *path, size_t capacity) {
    return snprintf(path, capacity, "%s/" TRASH_FOLDER "/%s", strcmp(home, "/") == 0 ? "" : home, part) < (int)capacity ? 0 : -1;
}

static int folders_create(const char *home) {
    static const char *const parts[] = { ".local", ".local/share", TRASH_FOLDER, TRASH_FOLDER "/files", TRASH_FOLDER "/info" };
    for (size_t index = 0; index < sizeof(parts) / sizeof(parts[0]); index++) {
        char path[TRASH_PATH_CAPACITY];
        snprintf(path, sizeof(path), "%s/%s", strcmp(home, "/") == 0 ? "" : home, parts[index]);
        if (mkdir(path, 0700) < 0 && errno != EEXIST) return -1;
    }
    return 0;
}

/* RFC 2396 escaping for the Path= line: everything but unreserved characters and '/'. */
static void path_encode(const char *path, char *encoded, size_t capacity) {
    static const char hex[] = "0123456789ABCDEF";
    size_t length = 0;
    for (const unsigned char *cursor = (const unsigned char *)path; *cursor && length + 4 < capacity; cursor++) {
        if ((*cursor >= 'a' && *cursor <= 'z') || (*cursor >= 'A' && *cursor <= 'Z') || (*cursor >= '0' && *cursor <= '9') || strchr("-_.!~*'()/", *cursor))
            encoded[length++] = (char)*cursor;
        else { encoded[length++] = '%'; encoded[length++] = hex[*cursor >> 4]; encoded[length++] = hex[*cursor & 15]; }
    }
    encoded[length] = 0;
}

static void path_decode(const char *encoded, char *path, size_t capacity) {
    size_t length = 0;
    for (const char *cursor = encoded; *cursor && length + 1 < capacity; cursor++) {
        unsigned value;
        if (*cursor == '%' && sscanf(cursor + 1, "%2x", &value) == 1) { path[length++] = (char)value; cursor += 2; }
        else path[length++] = *cursor;
    }
    path[length] = 0;
}

/* Claims a free name by creating its .trashinfo with O_EXCL, as the specification asks; returns the open descriptor. */
static int info_claim(const char *info_folder, const char *base, char *name, size_t capacity) {
    const char *dot = strrchr(base, '.');
    int stem = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
    for (int number = 1; number < NAME_ATTEMPTS; number++) {
        if (number == 1) snprintf(name, capacity, "%s", base);
        else snprintf(name, capacity, "%.*s.%d%s", stem, base, number, base + stem);
        char path[TRASH_PATH_CAPACITY];
        if (snprintf(path, sizeof(path), "%s/%s" INFO_EXTENSION, info_folder, name) >= (int)sizeof(path)) return -1;
        int descriptor = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (descriptor >= 0 || errno != EEXIST) return descriptor;
    }
    errno = EEXIST;
    return -1;
}

int trash_move(const char *home, const char *path) {
    char absolute[TRASH_PATH_CAPACITY], info_folder[TRASH_PATH_CAPACITY], files_folder[TRASH_PATH_CAPACITY], name[TRASH_NAME_CAPACITY];
    if (!realpath(path, absolute) || folders_create(home) < 0) return -1;
    if (trash_folder(home, "info", info_folder, sizeof(info_folder)) < 0 || trash_folder(home, "files", files_folder, sizeof(files_folder)) < 0) return -1;
    const char *slash = strrchr(absolute, '/');
    int descriptor = info_claim(info_folder, slash ? slash + 1 : absolute, name, sizeof(name));
    if (descriptor < 0) return -1;
    char encoded[TRASH_PATH_CAPACITY * 3], info[TRASH_PATH_CAPACITY * 3 + 96], target[TRASH_PATH_CAPACITY];
    path_encode(absolute, encoded, sizeof(encoded));
    time_t now = time(NULL);
    struct tm when;
    localtime_r(&now, &when);
    int length = snprintf(info, sizeof(info), INFO_HEADER "\nPath=%s\nDeletionDate=%04d-%02d-%02dT%02d:%02d:%02d\n", encoded, when.tm_year + TM_YEAR_BASE,
                          when.tm_mon + 1, when.tm_mday, when.tm_hour, when.tm_min, when.tm_sec);
    int written = write(descriptor, info, (size_t)length) == length;
    close(descriptor);
    int fits = snprintf(target, sizeof(target), "%s/%s", files_folder, name) < (int)sizeof(target);
    if (written && fits && file_move(absolute, target) == 0) return 0;
    int saved = fits ? errno : ENAMETOOLONG;
    char info_path[TRASH_PATH_CAPACITY];
    if (snprintf(info_path, sizeof(info_path), "%s/%s" INFO_EXTENSION, info_folder, name) < (int)sizeof(info_path)) unlink(info_path);
    errno = saved;
    return -1;
}

int trash_files_folder(const char *home, char *path, int capacity) {
    if (folders_create(home) < 0) return -1;
    return trash_folder(home, "files", path, (size_t)capacity);
}

int trash_has_items(const char *home) {
    char folder_path[TRASH_PATH_CAPACITY];
    if (trash_folder(home, "files", folder_path, sizeof(folder_path)) < 0) return 0;
    DIR *folder = opendir(folder_path);
    if (!folder) return 0;
    struct dirent *entry;
    int found = 0;
    while (!found && (entry = readdir(folder))) found = strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0;
    closedir(folder);
    return found;
}

static int info_read(const char *info_folder, const char *file_name, trash_item_t *item) {
    char path[TRASH_PATH_CAPACITY], line[TRASH_PATH_CAPACITY * 3];
    if (snprintf(path, sizeof(path), "%s/%s", info_folder, file_name) >= (int)sizeof(path)) return -1;
    FILE *file = fopen(path, "re");
    if (!file) return -1;
    item->original[0] = 0;
    item->deleted = 0;
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = 0;
        struct tm when = { 0 };
        if (strncmp(line, "Path=", 5) == 0) path_decode(line + 5, item->original, sizeof(item->original));
        else if (sscanf(line, "DeletionDate=%d-%d-%dT%d:%d:%d", &when.tm_year, &when.tm_mon, &when.tm_mday, &when.tm_hour, &when.tm_min, &when.tm_sec) == 6) {
            when.tm_year -= TM_YEAR_BASE;
            when.tm_mon -= 1;
            when.tm_isdst = -1;
            item->deleted = mktime(&when);
        }
    }
    fclose(file);
    return item->original[0] ? 0 : -1;
}

void trash_list(const char *home, void (*visit)(const trash_item_t *item, void *context), void *context) {
    char info_folder[TRASH_PATH_CAPACITY];
    if (trash_folder(home, "info", info_folder, sizeof(info_folder)) < 0) return;
    DIR *folder = opendir(info_folder);
    if (!folder) return;
    struct dirent *entry;
    size_t extension = strlen(INFO_EXTENSION);
    while ((entry = readdir(folder))) {
        size_t length = strlen(entry->d_name);
        if (length <= extension || length - extension >= TRASH_NAME_CAPACITY || strcmp(entry->d_name + length - extension, INFO_EXTENSION) != 0) continue;
        trash_item_t item;
        snprintf(item.name, sizeof(item.name), "%.*s", (int)(length - extension), entry->d_name);
        if (info_read(info_folder, entry->d_name, &item) == 0) visit(&item, context);
    }
    closedir(folder);
}

static int item_paths(const char *home, const char *name, char *file_path, char *info_path) {
    char files_folder[TRASH_PATH_CAPACITY], info_folder[TRASH_PATH_CAPACITY];
    if (trash_folder(home, "files", files_folder, sizeof(files_folder)) < 0 || trash_folder(home, "info", info_folder, sizeof(info_folder)) < 0) return -1;
    if (snprintf(file_path, TRASH_PATH_CAPACITY, "%s/%s", files_folder, name) >= TRASH_PATH_CAPACITY) return -1;
    return snprintf(info_path, TRASH_PATH_CAPACITY, "%s/%s" INFO_EXTENSION, info_folder, name) < TRASH_PATH_CAPACITY ? 0 : -1;
}

int trash_restore(const char *home, const trash_item_t *item) {
    char file_path[TRASH_PATH_CAPACITY], info_path[TRASH_PATH_CAPACITY];
    struct stat status;
    if (item_paths(home, item->name, file_path, info_path) < 0) return -1;
    if (lstat(item->original, &status) == 0) { errno = EEXIST; return -1; }
    if (file_move(file_path, item->original) < 0) return -1;
    unlink(info_path);
    return 0;
}

static void item_delete(const trash_item_t *item, void *context) {
    trash_delete(context, item);
}

int trash_delete(const char *home, const trash_item_t *item) {
    if (!item) { trash_list(home, item_delete, (void *)home); return 0; }
    char file_path[TRASH_PATH_CAPACITY], info_path[TRASH_PATH_CAPACITY];
    if (item_paths(home, item->name, file_path, info_path) < 0) return -1;
    struct stat status;
    if (lstat(file_path, &status) == 0 && file_delete(file_path) < 0) return -1;
    return unlink(info_path);
}
