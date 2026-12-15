/* distribution/userspace/installer/ext4.c — ext4 geometry (4 KiB blocks, 128 MiB groups, no flex_bg) and the formatting sequence. */
#include "ext4.h"
#include "ext4_layout.h"
#include "checksum.h"
#include "system.h"

#define JOURNAL_BLOCKS_LARGE          4096
#define JOURNAL_BLOCKS_SMALL          1024
#define JOURNAL_LARGE_VOLUME_BLOCKS   262144
#define LAST_GROUP_SPARE_BLOCKS       50   /* a last group with less data room than this is left out, as mke2fs does */
#define BITMAP_BLOCKS                 2    /* one block bitmap and one inode bitmap per group */
#define BACKUP_BASES                  3
#define CLOCK_REALTIME                0

static ext4_layout_t layout;

static int is_power_of(uint32_t value, uint32_t base) {
    while (value % base == 0) value /= base;
    return value == 1;
}

uint64_t group_first_block(uint32_t group) { return (uint64_t)group * EXT4_BLOCKS_PER_GROUP; }

int group_has_backup(uint32_t group) {
    static const uint32_t bases[BACKUP_BASES] = { 3, 5, 7 };
    if (group <= 1) return 1;
    for (int index = 0; index < BACKUP_BASES; index++) if (is_power_of(group, bases[index])) return 1;
    return 0;
}

static uint32_t group_leading_blocks(const ext4_layout_t *geometry, uint32_t group) {
    return group_has_backup(group) ? 1 + geometry->descriptor_blocks : 0;
}

uint32_t group_overhead_blocks(const ext4_layout_t *geometry, uint32_t group) {
    return group_leading_blocks(geometry, group) + BITMAP_BLOCKS + geometry->inode_table_blocks;
}

uint64_t group_block_bitmap(const ext4_layout_t *geometry, uint32_t group) { return group_first_block(group) + group_leading_blocks(geometry, group); }
uint64_t group_inode_bitmap(const ext4_layout_t *geometry, uint32_t group) { return group_block_bitmap(geometry, group) + 1; }
uint64_t group_inode_table(const ext4_layout_t *geometry, uint32_t group) { return group_inode_bitmap(geometry, group) + 1; }

uint32_t group_block_count(const ext4_layout_t *geometry, uint32_t group) {
    if (group + 1 < geometry->group_count) return EXT4_BLOCKS_PER_GROUP;
    return (uint32_t)(geometry->block_count - group_first_block(group));
}

uint32_t group_file_blocks(const ext4_layout_t *geometry, uint32_t group) {
    return group ? 0 : 1 + EXT4_LOST_FOUND_BLOCKS + geometry->journal_blocks;
}

static uint32_t descriptor_blocks_for(uint32_t group_count) {
    uint32_t bytes = group_count * EXT4_DESCRIPTOR_BYTES;
    return (bytes + EXT4_BLOCK_BYTES - 1) / EXT4_BLOCK_BYTES;
}

static void geometry_trim_last_group(ext4_layout_t *geometry) {
    geometry->descriptor_blocks = descriptor_blocks_for(geometry->group_count);
    uint32_t last = geometry->group_count - 1;
    if (group_block_count(geometry, last) >= group_overhead_blocks(geometry, last) + LAST_GROUP_SPARE_BLOCKS) return;
    geometry->block_count = group_first_block(last);
    geometry->group_count = last;
    geometry->descriptor_blocks = descriptor_blocks_for(last);
}

int ext4_layout_plan(ext4_layout_t *geometry, const block_file_t *partition) {
    geometry->partition = partition;
    geometry->block_count = partition->byte_count / EXT4_BLOCK_BYTES;
    uint64_t groups = (geometry->block_count + EXT4_BLOCKS_PER_GROUP - 1) / EXT4_BLOCKS_PER_GROUP;
    if (groups > EXT4_GROUP_COUNT_MAXIMUM) return -1;
    geometry->group_count = (uint32_t)groups;
    geometry->inode_table_blocks = EXT4_INODES_PER_GROUP * EXT4_INODE_BYTES / EXT4_BLOCK_BYTES;
    geometry_trim_last_group(geometry);
    if (geometry->group_count < 2) return -1;
    geometry->journal_blocks = geometry->block_count >= JOURNAL_LARGE_VOLUME_BLOCKS ? JOURNAL_BLOCKS_LARGE : JOURNAL_BLOCKS_SMALL;
    geometry->root_block = group_inode_table(geometry, 0) + geometry->inode_table_blocks;
    geometry->lost_found_block = geometry->root_block + 1;
    geometry->journal_block = geometry->lost_found_block + EXT4_LOST_FOUND_BLOCKS;
    int64_t timestamp[2] = { 0, 0 };
    if (sc2(SYSTEM_CLOCK_GETTIME, CLOCK_REALTIME, timestamp) < 0 || guid_generate(geometry->uuid) < 0) return -1;
    geometry->now = (uint32_t)timestamp[0];
    geometry->checksum_seed = checksum_crc32c(~0u, geometry->uuid, GUID_SIZE);
    return 0;
}

int ext4_block_write(const ext4_layout_t *geometry, uint64_t block, const void *data) {
    return block_file_write(geometry->partition, block * EXT4_BLOCK_BYTES, data, EXT4_BLOCK_BYTES);
}

int ext4_format(const block_file_t *partition, const char *label) {
    if (ext4_layout_plan(&layout, partition) < 0) return -1;
    uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES];
    if (ext4_files_write(&layout, journal_backup) < 0) return -1;
    if (ext4_metadata_write(&layout, journal_backup, label) < 0) return -1;
    return block_file_flush(partition);
}
