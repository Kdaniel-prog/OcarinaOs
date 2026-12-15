/* distribution/userspace/installer/ext4.h — creates an ext4 volume with a journal, extents and metadata_csum (docs/installer.md). */
#pragma once
#include "block_file.h"

/* Formats the partition; the volume holds the root directory, lost+found and an internal journal and is marked clean. */
int ext4_format(const block_file_t *partition, const char *label);
