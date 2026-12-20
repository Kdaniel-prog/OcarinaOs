/* distribution/desktop/shell/file_operations/file_operations.h — copying, moving and deleting files and folders (docs/desktop/shell.md#file-operations). */
#pragma once

#define FILE_PATH_CAPACITY 4096

/* Copies a file or a whole folder to target (which must not exist yet); 0, or -1 with errno. */
int file_copy(const char *source, const char *target);
/* Renames, or copies and deletes when target is on another disk; 0, or -1 with errno. */
int file_move(const char *source, const char *target);
/* Deletes a file or a whole folder for good; 0, or -1 with errno. */
int file_delete(const char *path);
/* "<folder>/<name>", or "<folder>/<name> (2)" and up when that exists; 0, or -1 when the path is too long. */
int file_free_name(const char *folder, const char *name, char *path, int capacity);
