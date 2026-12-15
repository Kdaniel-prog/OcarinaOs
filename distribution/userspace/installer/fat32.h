/* distribution/userspace/installer/fat32.h — creates an empty FAT32 volume (Microsoft FAT specification, fatgen103). */
#pragma once
#include "block_file.h"

/* Formats the partition with 4 KiB clusters, two FATs and the backup boot sector; hidden_sectors is the partition's first sector on the disk. */
int fat32_format(const block_file_t *partition, uint32_t hidden_sectors, const char *label);
