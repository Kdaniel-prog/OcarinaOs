/* distribution/userspace/installer/ext4_layout.h — geometry and shared helpers of the ext4 formatter (one 4 KiB block size, no flex_bg). */
#pragma once
#include "block_file.h"
#include "runtime.h"

#define EXT4_BLOCK_BYTES            4096
#define EXT4_BLOCKS_PER_GROUP       32768
#define EXT4_INODES_PER_GROUP       8192
#define EXT4_INODE_BYTES            256
#define EXT4_DESCRIPTOR_BYTES       32
#define EXT4_GROUP_COUNT_MAXIMUM    65536
#define EXT4_FIRST_INODE            11
#define EXT4_ROOT_INODE             2
#define EXT4_JOURNAL_INODE          8
#define EXT4_LOST_FOUND_INODE       11
#define EXT4_LOST_FOUND_BLOCKS      4
#define EXT4_LABEL_BYTES            16
#define EXT4_JOURNAL_BACKUP_BYTES   68   /* the journal inode's 15 block words, size high and size low */

typedef struct {
    const block_file_t *partition;
    uint64_t block_count;
    uint32_t group_count;
    uint32_t descriptor_blocks;
    uint32_t inode_table_blocks;
    uint32_t journal_blocks;
    uint32_t checksum_seed;
    uint32_t now;
    uint8_t  uuid[GUID_SIZE];
    uint64_t root_block;
    uint64_t lost_found_block;
    uint64_t journal_block;
    uint8_t  descriptors[EXT4_GROUP_COUNT_MAXIMUM * EXT4_DESCRIPTOR_BYTES];
} ext4_layout_t;

/* Block numbers of group g's bitmaps and inode table. */
uint64_t group_first_block(uint32_t group);
int      group_has_backup(uint32_t group);
uint32_t group_overhead_blocks(const ext4_layout_t *layout, uint32_t group);
uint64_t group_block_bitmap(const ext4_layout_t *layout, uint32_t group);
uint64_t group_inode_bitmap(const ext4_layout_t *layout, uint32_t group);
uint64_t group_inode_table(const ext4_layout_t *layout, uint32_t group);
uint32_t group_block_count(const ext4_layout_t *layout, uint32_t group);
/* Blocks in use in group 0 beyond the metadata: root directory, lost+found and journal; 0 for other groups. */
uint32_t group_file_blocks(const ext4_layout_t *layout, uint32_t group);

/* Fills the geometry from the partition size and picks the UUID; -1 when the partition is too small or too large. */
int ext4_layout_plan(ext4_layout_t *layout, const block_file_t *partition);

/* ext4_metadata.c: the group descriptor table, bitmaps and superblocks. */
int ext4_metadata_write(ext4_layout_t *layout, const uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES], const char *label);

/* ext4_files.c: root directory, lost+found, journal inode and journal superblock plus the inode table of group 0. */
int ext4_files_write(const ext4_layout_t *layout, uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES]);
/* Sector-sized helpers shared by both: writes one block. */
int ext4_block_write(const ext4_layout_t *layout, uint64_t block, const void *data);
