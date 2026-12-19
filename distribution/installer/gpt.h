/* distribution/installer/gpt.h — a new, empty GUID partition table and the check for an existing one (UEFI 2.10 section 5.3), see docs/desktop/installer.md. */
#pragma once
#include "gpt_table.h"

/* Wipes the first and last MiB, writes the protective MBR and an empty table with a new disk GUID, and returns it in table. */
int gpt_create(const block_file_t *disk, gpt_table_t *table);
/* 1 when the first two sectors hold a partition table or a boot sector signature. */
int gpt_disk_in_use(const block_file_t *disk);
