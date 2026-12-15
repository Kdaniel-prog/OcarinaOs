/* distribution/userspace/installer/tree.h — copies directory trees between filesystems with their modes and symbolic links. */
#pragma once
#include <stdint.h>

typedef struct {
    const char *const *skipped;   /* absolute source paths that are not copied */
    uint32_t           skipped_count;
    uint32_t           files_copied;
} tree_copy_t;

/* Copies the data of one regular file, created with its mode (a filesystem without modes, like FAT, ignores it); 0 or -1. */
int tree_file_copy(const char *source, const char *destination);
/* Copies everything below source into the existing directory destination, skipping options->skipped; 0 or -1. */
int tree_copy(const char *source, const char *destination, tree_copy_t *options);
