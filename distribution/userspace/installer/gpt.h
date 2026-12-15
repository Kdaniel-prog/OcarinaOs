/* distribution/userspace/installer/gpt.h — the installer's two-partition GPT layout (UEFI 2.10 section 5.3), see docs/installer.md. */
#pragma once
#include "block_file.h"
#include "runtime.h"

#define GPT_PARTITION_ESP    0
#define GPT_PARTITION_ROOT   1
#define GPT_PARTITION_COUNT  2

typedef struct {
    const char *name;
    uint8_t     type_guid[GUID_SIZE];
    uint8_t     unique_guid[GUID_SIZE];
    uint64_t    first_sector;
    uint64_t    last_sector;
} gpt_partition_t;

typedef struct {
    uint8_t         disk_guid[GUID_SIZE];
    gpt_partition_t partitions[GPT_PARTITION_COUNT];
} gpt_layout_t;

/* Chooses the 512 MiB ESP and the root partition over the rest of the disk, 1 MiB aligned, with new random GUIDs; -1 when the disk is too small or too large. */
int gpt_layout_plan(const block_file_t *disk, gpt_layout_t *layout);
/* Wipes the first and last MiB, then writes the protective MBR, both headers and both entry arrays. */
int gpt_write(const block_file_t *disk, const gpt_layout_t *layout);
/* 1 when the first two sectors hold a partition table or a boot sector signature. */
int gpt_disk_in_use(const block_file_t *disk);
