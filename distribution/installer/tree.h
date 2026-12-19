/* distribution/installer/tree.h — copies directory trees between filesystems with their modes and symbolic links. */
#pragma once
#include <stdint.h>

typedef struct tree_copy tree_copy_t;

struct tree_copy {
    const char *const *skipped;   /* absolute source paths that are not copied */
    uint32_t           skipped_count;
    uint32_t           files_copied;
    uint64_t           bytes_copied;                     /* file data written so far, counted over every tree_copy call */
    void             (*progress)(const tree_copy_t *copy);   /* NULL, or called after each written chunk */
};

/* Copies the data of one regular file, created with its mode (a filesystem without modes, like FAT, ignores it); 0 or -1. */
int tree_file_copy(const char *source, const char *destination);
/* Adds the size of every regular file below source that tree_copy would copy to *bytes; 0 or -1. */
int tree_measure(const char *source, const tree_copy_t *options, uint64_t *bytes);
/* Copies everything below source into the existing directory destination, skipping options->skipped; 0 or -1. */
int tree_copy(const char *source, const char *destination, tree_copy_t *options);
