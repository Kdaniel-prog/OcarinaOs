/* distribution/desktop/shell/settings_file/settings_file.h — the "key=value" files under /etc/ocarina (docs/desktop/settings.md#files). */
#pragma once
#include <stddef.h>

/* The value of "key=" into value; 0, or -1 when the file or the line is missing. */
int settings_file_get(const char *path, const char *key, char *value, size_t capacity);
/* Sets one key and keeps every other line; writes beside the file and renames it over, so a watcher sees one change. 0, or -1. */
int settings_file_set(const char *path, const char *key, const char *value);
