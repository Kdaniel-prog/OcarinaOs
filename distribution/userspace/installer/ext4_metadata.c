/* distribution/userspace/installer/ext4_metadata.c — superblock and its backups, group descriptors and the bitmaps of group 0. */
#include "ext4_layout.h"
#include "byte_order.h"
#include "checksum.h"

#define SUPERBLOCK_BYTES              1024
#define SUPERBLOCK_OFFSET             1024
#define SUPERBLOCK_CHECKSUM_OFFSET    0x3FC
#define EXT4_MAGIC                    0xEF53
#define STATE_VALID                   1
#define ERRORS_CONTINUE               1
#define REVISION_DYNAMIC              1
#define BLOCK_SIZE_LOG                2      /* 1024 << 2 */
#define RESERVED_PERCENT_DIVISOR      20     /* 5% of the blocks are reserved for root */
#define COMPATIBLE_FEATURES           (0x0004 | 0x0008 | 0x0020)           /* has_journal ext_attr dir_index */
#define INCOMPATIBLE_FEATURES         (0x0002 | 0x0040)                    /* filetype extents */
#define READ_ONLY_FEATURES            (0x0001 | 0x0002 | 0x0008 | 0x0020 | 0x0040 | 0x0400)   /* sparse_super large_file huge_file dir_nlink extra_isize metadata_csum */
#define HASH_VERSION_HALF_MD4         1
#define JOURNAL_BACKUP_TYPE_BLOCKS    1
#define MOUNT_OPTIONS_DEFAULT         0x000C   /* user_xattr and acl */
#define FLAGS_SIGNED_DIRECTORY_HASH   0x0001
#define EXTRA_INODE_BYTES             32
#define MAXIMUM_MOUNT_COUNT_DISABLED  0xFFFF
#define CHECKSUM_TYPE_CRC32C          1
#define RESERVED_INODES               EXT4_LOST_FOUND_INODE   /* inodes 1 to 11 are in use after mkfs */
#define DESCRIPTOR_FLAGS_ITABLE_ZEROED  0x0004
#define DESCRIPTOR_FLAGS_INODES_LAZY    0x0001   /* inode bitmap and table not initialized */
#define DESCRIPTOR_FLAGS_LAZY           0x0003   /* inode table and block bitmap not initialized too */
#define DESCRIPTOR_CHECKSUM_OFFSET    0x1E
#define DIRECTORIES_AFTER_MKFS        2

static uint8_t block_buffer[EXT4_BLOCK_BYTES];
static uint8_t superblock[SUPERBLOCK_BYTES];

static uint32_t free_blocks_of(const ext4_layout_t *layout, uint32_t group) {
    return group_block_count(layout, group) - group_overhead_blocks(layout, group) - group_file_blocks(layout, group);
}

static uint64_t free_blocks_total(const ext4_layout_t *layout) {
    uint64_t total = 0;
    for (uint32_t group = 0; group < layout->group_count; group++) total += free_blocks_of(layout, group);
    return total;
}

static void superblock_identity_store(const ext4_layout_t *layout, const char *label) {
    store_little_endian16(superblock + 0x38, EXT4_MAGIC);
    store_little_endian16(superblock + 0x3A, STATE_VALID);
    store_little_endian16(superblock + 0x3C, ERRORS_CONTINUE);
    store_little_endian32(superblock + 0x4C, REVISION_DYNAMIC);
    memcpy(superblock + 0x68, layout->uuid, GUID_SIZE);
    for (int index = 0; index < EXT4_LABEL_BYTES && label[index]; index++) superblock[0x78 + index] = (uint8_t)label[index];
    store_little_endian32(superblock + 0xEC, layout->checksum_seed ^ layout->now);   /* directory hash seed: any value that differs per volume */
    superblock[0xFC] = HASH_VERSION_HALF_MD4;
}

static void superblock_geometry_store(const ext4_layout_t *layout) {
    uint64_t free_blocks = free_blocks_total(layout);
    store_little_endian32(superblock + 0x00, layout->group_count * EXT4_INODES_PER_GROUP);
    store_little_endian32(superblock + 0x04, (uint32_t)layout->block_count);
    store_little_endian32(superblock + 0x08, (uint32_t)(layout->block_count / RESERVED_PERCENT_DIVISOR));
    store_little_endian32(superblock + 0x0C, (uint32_t)free_blocks);
    store_little_endian32(superblock + 0x10, layout->group_count * EXT4_INODES_PER_GROUP - RESERVED_INODES);
    store_little_endian32(superblock + 0x18, BLOCK_SIZE_LOG);
    store_little_endian32(superblock + 0x1C, BLOCK_SIZE_LOG);
    store_little_endian32(superblock + 0x20, EXT4_BLOCKS_PER_GROUP);
    store_little_endian32(superblock + 0x24, EXT4_BLOCKS_PER_GROUP);
    store_little_endian32(superblock + 0x28, EXT4_INODES_PER_GROUP);
    store_little_endian32(superblock + 0x54, EXT4_FIRST_INODE);
    store_little_endian16(superblock + 0x58, EXT4_INODE_BYTES);
}

static void superblock_features_store(const ext4_layout_t *layout, const uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES]) {
    store_little_endian32(superblock + 0x30, layout->now);
    store_little_endian16(superblock + 0x36, MAXIMUM_MOUNT_COUNT_DISABLED);
    store_little_endian32(superblock + 0x40, layout->now);
    store_little_endian32(superblock + 0x5C, COMPATIBLE_FEATURES);
    store_little_endian32(superblock + 0x60, INCOMPATIBLE_FEATURES);
    store_little_endian32(superblock + 0x64, READ_ONLY_FEATURES);
    store_little_endian32(superblock + 0xE0, EXT4_JOURNAL_INODE);
    superblock[0xFD] = JOURNAL_BACKUP_TYPE_BLOCKS;
    store_little_endian16(superblock + 0xFE, EXT4_DESCRIPTOR_BYTES);
    store_little_endian32(superblock + 0x100, MOUNT_OPTIONS_DEFAULT);
    store_little_endian32(superblock + 0x108, layout->now);
    memcpy(superblock + 0x10C, journal_backup, EXT4_JOURNAL_BACKUP_BYTES);
    store_little_endian16(superblock + 0x15C, EXTRA_INODE_BYTES);
    store_little_endian16(superblock + 0x15E, EXTRA_INODE_BYTES);
    store_little_endian32(superblock + 0x160, FLAGS_SIGNED_DIRECTORY_HASH);
    superblock[0x175] = CHECKSUM_TYPE_CRC32C;
}

static void superblock_build(const ext4_layout_t *layout, const uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES], const char *label) {
    memset(superblock, 0, sizeof(superblock));
    superblock_geometry_store(layout);
    superblock_identity_store(layout, label);
    superblock_features_store(layout, journal_backup);
}

static void superblock_finish(uint32_t group) {
    store_little_endian16(superblock + 0x5A, (uint16_t)group);
    store_little_endian32(superblock + SUPERBLOCK_CHECKSUM_OFFSET, checksum_crc32c(~0u, superblock, SUPERBLOCK_CHECKSUM_OFFSET));
}

static uint16_t descriptor_checksum(const ext4_layout_t *layout, uint32_t group, const uint8_t *descriptor) {
    uint8_t group_bytes[4], zero[2] = { 0, 0 };
    store_little_endian32(group_bytes, group);
    uint32_t checksum = checksum_crc32c(layout->checksum_seed, group_bytes, sizeof(group_bytes));
    checksum = checksum_crc32c(checksum, descriptor, DESCRIPTOR_CHECKSUM_OFFSET);
    return (uint16_t)checksum_crc32c(checksum, zero, sizeof(zero));
}

typedef struct {
    uint16_t first_block;      /* block bitmap of group 0 */
    uint16_t first_inode;      /* inode bitmap of group 0 */
    uint16_t last_block;       /* block bitmap of the last group, which is never left uninitialized */
} bitmap_checksums_t;

static int group_is_last(const ext4_layout_t *layout, uint32_t group) { return group + 1 == layout->group_count; }

static uint16_t descriptor_flags(const ext4_layout_t *layout, uint32_t group) {
    if (group == 0) return DESCRIPTOR_FLAGS_ITABLE_ZEROED;
    return group_is_last(layout, group) ? DESCRIPTOR_FLAGS_INODES_LAZY : DESCRIPTOR_FLAGS_LAZY;
}

static void descriptor_build(const ext4_layout_t *layout, uint32_t group, const bitmap_checksums_t *checksums, uint8_t *descriptor) {
    int first = group == 0;
    uint16_t block_checksum = first ? checksums->first_block : group_is_last(layout, group) ? checksums->last_block : 0;
    memset(descriptor, 0, EXT4_DESCRIPTOR_BYTES);
    store_little_endian32(descriptor + 0x00, (uint32_t)group_block_bitmap(layout, group));
    store_little_endian32(descriptor + 0x04, (uint32_t)group_inode_bitmap(layout, group));
    store_little_endian32(descriptor + 0x08, (uint32_t)group_inode_table(layout, group));
    store_little_endian16(descriptor + 0x0C, (uint16_t)free_blocks_of(layout, group));
    store_little_endian16(descriptor + 0x0E, (uint16_t)(EXT4_INODES_PER_GROUP - (first ? RESERVED_INODES : 0)));
    store_little_endian16(descriptor + 0x10, first ? DIRECTORIES_AFTER_MKFS : 0);
    store_little_endian16(descriptor + 0x12, descriptor_flags(layout, group));
    store_little_endian16(descriptor + 0x18, block_checksum);
    store_little_endian16(descriptor + 0x1A, first ? checksums->first_inode : 0);
    store_little_endian16(descriptor + 0x1C, (uint16_t)(EXT4_INODES_PER_GROUP - (first ? RESERVED_INODES : 0)));
    store_little_endian16(descriptor + DESCRIPTOR_CHECKSUM_OFFSET, descriptor_checksum(layout, group, descriptor));
}

static void bit_range_set(uint8_t *bitmap, uint32_t first, uint32_t count) {
    for (uint32_t bit = first; bit < first + count; bit++) bitmap[bit / 8] = (uint8_t)(bitmap[bit / 8] | (1u << (bit % 8)));
}

/* Metadata and file blocks used, and the bits past the end of a short last group read as used. */
static int block_bitmap_write(const ext4_layout_t *layout, uint32_t group, uint16_t *checksum) {
    uint32_t blocks = group_block_count(layout, group);
    memset(block_buffer, 0, sizeof(block_buffer));
    bit_range_set(block_buffer, 0, group_overhead_blocks(layout, group) + group_file_blocks(layout, group));
    bit_range_set(block_buffer, blocks, EXT4_BLOCK_BYTES * 8 - blocks);
    *checksum = (uint16_t)checksum_crc32c(layout->checksum_seed, block_buffer, EXT4_BLOCKS_PER_GROUP / 8);
    return ext4_block_write(layout, group_block_bitmap(layout, group), block_buffer);
}

static int inode_bitmap_write(const ext4_layout_t *layout, uint16_t *checksum) {
    memset(block_buffer, 0, sizeof(block_buffer));
    bit_range_set(block_buffer, 0, RESERVED_INODES);
    *checksum = (uint16_t)checksum_crc32c(layout->checksum_seed, block_buffer, EXT4_INODES_PER_GROUP / 8);
    bit_range_set(block_buffer, EXT4_INODES_PER_GROUP, EXT4_BLOCK_BYTES * 8 - EXT4_INODES_PER_GROUP);   /* padding bits read as used */
    return ext4_block_write(layout, group_inode_bitmap(layout, 0), block_buffer);
}

static int bitmaps_write(const ext4_layout_t *layout, bitmap_checksums_t *checksums) {
    if (block_bitmap_write(layout, 0, &checksums->first_block) < 0 || inode_bitmap_write(layout, &checksums->first_inode) < 0) return -1;
    return block_bitmap_write(layout, layout->group_count - 1, &checksums->last_block);
}

static void descriptors_build(ext4_layout_t *layout, const bitmap_checksums_t *checksums) {
    for (uint32_t group = 0; group < layout->group_count; group++)
        descriptor_build(layout, group, checksums, layout->descriptors + (uint64_t)group * EXT4_DESCRIPTOR_BYTES);
}

/* One copy of the superblock and descriptor table: group 0 keeps its superblock 1024 bytes into block 0. */
static int copy_write(const ext4_layout_t *layout, uint32_t group) {
    uint64_t first = group_first_block(group);
    memset(block_buffer, 0, sizeof(block_buffer));
    superblock_finish(group);
    memcpy(block_buffer + (group ? 0 : SUPERBLOCK_OFFSET), superblock, SUPERBLOCK_BYTES);
    if (ext4_block_write(layout, first, block_buffer) < 0) return -1;
    uint64_t used_bytes = (uint64_t)layout->group_count * EXT4_DESCRIPTOR_BYTES;
    for (uint32_t index = 0; index < layout->descriptor_blocks; index++) {
        memset(block_buffer, 0, sizeof(block_buffer));
        uint64_t offset = (uint64_t)index * EXT4_BLOCK_BYTES;
        uint64_t length = used_bytes > offset ? (used_bytes - offset < EXT4_BLOCK_BYTES ? used_bytes - offset : EXT4_BLOCK_BYTES) : 0;
        memcpy(block_buffer, layout->descriptors + offset, length);
        if (ext4_block_write(layout, first + 1 + index, block_buffer) < 0) return -1;
    }
    return 0;
}

int ext4_metadata_write(ext4_layout_t *layout, const uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES], const char *label) {
    bitmap_checksums_t checksums;
    if (bitmaps_write(layout, &checksums) < 0) return -1;
    descriptors_build(layout, &checksums);
    superblock_build(layout, journal_backup, label);
    for (uint32_t group = 0; group < layout->group_count; group++)
        if (group_has_backup(group) && copy_write(layout, group) < 0) return -1;
    return 0;
}
