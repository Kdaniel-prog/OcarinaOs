/* distribution/desktop/shell/file_types/file_types.h — a file's icon and type name from its extension (docs/desktop/shell.md#file-types). */
#pragma once

typedef struct {
    const char *icon;                      /* a Fluent colour icon, or "folder" */
    const char *name;                      /* "PNG image", "Folder" */
} file_type_t;

/* The type of a file name; a folder when is_directory is set. */
file_type_t file_type_of(const char *file_name, int is_directory);
