/* distribution/desktop/shell/settings_file/settings_file.c — reads and rewrites small "key=value" files. */
#include "settings_file/settings_file.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define LINE_CAPACITY  512
#define FILE_CAPACITY  8192
#define NEW_SUFFIX     ".new"

static int line_has_key(const char *line, const char *key) {
    size_t length = strlen(key);
    return strncmp(line, key, length) == 0 && line[length] == '=';
}

int settings_file_get(const char *path, const char *key, char *value, size_t capacity) {
    FILE *file = fopen(path, "re");
    if (!file) return -1;
    char line[LINE_CAPACITY];
    int found = -1;
    while (found < 0 && fgets(line, sizeof(line), file)) {
        if (!line_has_key(line, key)) continue;
        line[strcspn(line, "\r\n")] = 0;
        snprintf(value, capacity, "%s", line + strlen(key) + 1);
        found = 0;
    }
    fclose(file);
    return found;
}

int settings_file_set(const char *path, const char *key, const char *value) {
    char text[FILE_CAPACITY], line[LINE_CAPACITY], new_path[LINE_CAPACITY];
    size_t length = 0;
    int replaced = 0;
    FILE *file = fopen(path, "re");
    while (file && fgets(line, sizeof(line), file)) {
        int written = line_has_key(line, key) ? (replaced = 1, snprintf(text + length, sizeof(text) - length, "%s=%s\n", key, value))
                                              : snprintf(text + length, sizeof(text) - length, "%s", line);
        if (written < 0 || (size_t)written >= sizeof(text) - length) { fclose(file); return -1; }
        length += (size_t)written;
    }
    if (file) fclose(file);
    if (!replaced) {
        int written = snprintf(text + length, sizeof(text) - length, "%s=%s\n", key, value);
        if (written < 0 || (size_t)written >= sizeof(text) - length) return -1;
        length += (size_t)written;
    }
    if (snprintf(new_path, sizeof(new_path), "%s" NEW_SUFFIX, path) >= (int)sizeof(new_path)) return -1;
    FILE *output = fopen(new_path, "we");
    if (!output) return -1;
    int failed = fwrite(text, 1, length, output) != length;
    if (fclose(output) != 0) failed = 1;
    if (failed || rename(new_path, path) < 0) { unlink(new_path); return -1; }
    return 0;
}
