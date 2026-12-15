/* distribution/userspace/installer/ext4_files.c — the reserved and first inodes of an ext4 volume: root, lost+found and the journal. */
#include "ext4_layout.h"
#include "byte_order.h"
#include "checksum.h"

#define MODE_DIRECTORY              0x4000
#define MODE_REGULAR                0x8000
#define INODE_FLAG_EXTENTS          0x80000
#define INODE_MODE                  0x00
#define INODE_SIZE_LOW              0x04
#define INODE_ACCESS_TIME           0x08
#define INODE_CHANGE_TIME           0x0C
#define INODE_MODIFICATION_TIME     0x10
#define INODE_LINKS                 0x1A
#define INODE_BLOCKS_LOW            0x1C
#define INODE_FLAGS                 0x20
#define INODE_BLOCK_AREA            0x28
#define INODE_BLOCK_AREA_BYTES      60
#define INODE_GENERATION            0x64
#define INODE_SIZE_HIGH             0x6C
#define INODE_CHECKSUM_LOW          0x7C
#define INODE_EXTRA_SIZE            0x80
#define INODE_CHECKSUM_HIGH         0x82
#define INODE_CREATION_TIME         0x90
#define INODE_EXTRA_BYTES           32
#define SECTORS_PER_BLOCK           (EXT4_BLOCK_BYTES / 512)
#define EXTENT_MAGIC                0xF30A
#define EXTENT_ROOT_CAPACITY        4
#define EXTENT_HEADER_BYTES         12
#define EXTENT_ENTRY_ENTRIES        2
#define EXTENT_ENTRY_MAXIMUM        4
#define EXTENT_START_HIGH           6
#define EXTENT_START_LOW            8
#define DIRECTORY_ENTRY_BYTES       12   /* header 8 + a name rounded up to 4: "." and ".." */
#define DIRECTORY_TAIL_BYTES        12
#define DIRECTORY_TAIL_TYPE         0xDE
#define DIRECTORY_TYPE_DIRECTORY    2
#define JOURNAL_MAGIC               0xC03B3998u
#define JOURNAL_BLOCKTYPE_SUPERBLOCK_V2 4
#define JOURNAL_UUID_OFFSET         48
#define JOURNAL_USER_COUNT_OFFSET   64

typedef struct {
    uint16_t mode;
    uint16_t links;
    uint64_t size;
    uint64_t first_block;
    uint32_t block_count;
} inode_spec_t;

static uint8_t block_buffer[EXT4_BLOCK_BYTES];

static void inode_checksum_store(const ext4_layout_t *layout, uint32_t number, uint8_t *inode) {
    uint8_t number_bytes[4], generation_bytes[4];
    store_little_endian32(number_bytes, number);
    memcpy(generation_bytes, inode + INODE_GENERATION, sizeof(generation_bytes));
    uint32_t checksum = checksum_crc32c(layout->checksum_seed, number_bytes, sizeof(number_bytes));
    checksum = checksum_crc32c(checksum, generation_bytes, sizeof(generation_bytes));
    checksum = checksum_crc32c(checksum, inode, EXT4_INODE_BYTES);
    store_little_endian16(inode + INODE_CHECKSUM_LOW, (uint16_t)checksum);
    store_little_endian16(inode + INODE_CHECKSUM_HIGH, (uint16_t)(checksum >> 16));
}

static void inode_build(const ext4_layout_t *layout, const inode_spec_t *spec, uint8_t *inode) {
    memset(inode, 0, EXT4_INODE_BYTES);
    store_little_endian16(inode + INODE_MODE, spec->mode);
    store_little_endian32(inode + INODE_SIZE_LOW, (uint32_t)spec->size);
    store_little_endian32(inode + INODE_SIZE_HIGH, (uint32_t)(spec->size >> 32));
    store_little_endian32(inode + INODE_ACCESS_TIME, layout->now);
    store_little_endian32(inode + INODE_CHANGE_TIME, layout->now);
    store_little_endian32(inode + INODE_MODIFICATION_TIME, layout->now);
    store_little_endian32(inode + INODE_CREATION_TIME, layout->now);
    store_little_endian16(inode + INODE_LINKS, spec->links);
    store_little_endian32(inode + INODE_BLOCKS_LOW, spec->block_count * SECTORS_PER_BLOCK);
    store_little_endian32(inode + INODE_FLAGS, INODE_FLAG_EXTENTS);
    store_little_endian16(inode + INODE_EXTRA_SIZE, INODE_EXTRA_BYTES);
    uint8_t *extents = inode + INODE_BLOCK_AREA;
    store_little_endian16(extents, EXTENT_MAGIC);
    store_little_endian16(extents + EXTENT_ENTRY_ENTRIES, 1);
    store_little_endian16(extents + EXTENT_ENTRY_MAXIMUM, EXTENT_ROOT_CAPACITY);
    uint8_t *extent = extents + EXTENT_HEADER_BYTES;
    store_little_endian16(extent + 4, (uint16_t)spec->block_count);
    store_little_endian16(extent + EXTENT_START_HIGH, (uint16_t)(spec->first_block >> 32));
    store_little_endian32(extent + EXTENT_START_LOW, (uint32_t)spec->first_block);
}

static int inode_write(const ext4_layout_t *layout, uint32_t number, const inode_spec_t *spec, uint8_t *backup) {
    uint8_t inode[EXT4_INODE_BYTES];
    inode_build(layout, spec, inode);
    inode_checksum_store(layout, number, inode);
    if (backup) {
        memcpy(backup, inode + INODE_BLOCK_AREA, INODE_BLOCK_AREA_BYTES);
        memcpy(backup + INODE_BLOCK_AREA_BYTES, inode + INODE_SIZE_HIGH, 4);
        memcpy(backup + INODE_BLOCK_AREA_BYTES + 4, inode + INODE_SIZE_LOW, 4);
    }
    uint64_t offset = group_inode_table(layout, 0) * EXT4_BLOCK_BYTES + (uint64_t)(number - 1) * EXT4_INODE_BYTES;
    return block_file_write(layout->partition, offset, inode, EXT4_INODE_BYTES);
}

static void directory_entry_store(uint8_t *entry, uint32_t inode, uint16_t record_length, const char *name) {
    store_little_endian32(entry, inode);
    store_little_endian16(entry + 4, record_length);
    uint8_t name_length = (uint8_t)text_length(name);
    entry[6] = name_length;
    entry[7] = inode ? DIRECTORY_TYPE_DIRECTORY : 0;
    memcpy(entry + 8, name, name_length);
}

static void directory_tail_store(const ext4_layout_t *layout, uint32_t directory_inode, uint8_t *block) {
    uint8_t *tail = block + EXT4_BLOCK_BYTES - DIRECTORY_TAIL_BYTES;
    store_little_endian16(tail + 4, DIRECTORY_TAIL_BYTES);
    tail[7] = DIRECTORY_TAIL_TYPE;
    uint8_t number_bytes[4] = { 0 }, generation_bytes[4] = { 0 };
    store_little_endian32(number_bytes, directory_inode);
    uint32_t checksum = checksum_crc32c(layout->checksum_seed, number_bytes, sizeof(number_bytes));
    checksum = checksum_crc32c(checksum, generation_bytes, sizeof(generation_bytes));
    checksum = checksum_crc32c(checksum, block, EXT4_BLOCK_BYTES - DIRECTORY_TAIL_BYTES);
    store_little_endian32(tail + 8, checksum);
}

static int root_directory_write(const ext4_layout_t *layout) {
    memset(block_buffer, 0, sizeof(block_buffer));
    directory_entry_store(block_buffer, EXT4_ROOT_INODE, DIRECTORY_ENTRY_BYTES, ".");
    directory_entry_store(block_buffer + DIRECTORY_ENTRY_BYTES, EXT4_ROOT_INODE, DIRECTORY_ENTRY_BYTES, "..");
    uint16_t rest = EXT4_BLOCK_BYTES - 2 * DIRECTORY_ENTRY_BYTES - DIRECTORY_TAIL_BYTES;
    directory_entry_store(block_buffer + 2 * DIRECTORY_ENTRY_BYTES, EXT4_LOST_FOUND_INODE, rest, "lost+found");
    directory_tail_store(layout, EXT4_ROOT_INODE, block_buffer);
    return ext4_block_write(layout, layout->root_block, block_buffer);
}

static int lost_found_write(const ext4_layout_t *layout) {
    for (uint32_t index = 0; index < EXT4_LOST_FOUND_BLOCKS; index++) {
        memset(block_buffer, 0, sizeof(block_buffer));
        uint16_t empty = EXT4_BLOCK_BYTES - DIRECTORY_TAIL_BYTES;
        if (index == 0) {
            directory_entry_store(block_buffer, EXT4_LOST_FOUND_INODE, DIRECTORY_ENTRY_BYTES, ".");
            directory_entry_store(block_buffer + DIRECTORY_ENTRY_BYTES, EXT4_ROOT_INODE, (uint16_t)(empty - DIRECTORY_ENTRY_BYTES), "..");
        } else {
            store_little_endian16(block_buffer + 4, empty);
        }
        directory_tail_store(layout, EXT4_LOST_FOUND_INODE, block_buffer);
        if (ext4_block_write(layout, layout->lost_found_block + index, block_buffer) < 0) return -1;
    }
    return 0;
}

static int journal_superblock_write(const ext4_layout_t *layout) {
    memset(block_buffer, 0, sizeof(block_buffer));
    store_big_endian32(block_buffer, JOURNAL_MAGIC);
    store_big_endian32(block_buffer + 4, JOURNAL_BLOCKTYPE_SUPERBLOCK_V2);
    store_big_endian32(block_buffer + 12, EXT4_BLOCK_BYTES);
    store_big_endian32(block_buffer + 16, layout->journal_blocks);
    store_big_endian32(block_buffer + 20, 1);   /* first log block */
    store_big_endian32(block_buffer + 24, 1);   /* first expected transaction */
    memcpy(block_buffer + JOURNAL_UUID_OFFSET, layout->uuid, GUID_SIZE);
    store_big_endian32(block_buffer + JOURNAL_USER_COUNT_OFFSET, 1);
    return ext4_block_write(layout, layout->journal_block, block_buffer);
}

int ext4_files_write(const ext4_layout_t *layout, uint8_t journal_backup[EXT4_JOURNAL_BACKUP_BYTES]) {
    uint64_t table_offset = group_inode_table(layout, 0) * EXT4_BLOCK_BYTES;
    if (block_file_zero(layout->partition, table_offset, (uint64_t)layout->inode_table_blocks * EXT4_BLOCK_BYTES) < 0) return -1;
    inode_spec_t root = { MODE_DIRECTORY | 0755, 3, EXT4_BLOCK_BYTES, layout->root_block, 1 };
    inode_spec_t lost_found = { MODE_DIRECTORY | 0700, 2, (uint64_t)EXT4_LOST_FOUND_BLOCKS * EXT4_BLOCK_BYTES, layout->lost_found_block, EXT4_LOST_FOUND_BLOCKS };
    inode_spec_t journal = { MODE_REGULAR | 0600, 1, (uint64_t)layout->journal_blocks * EXT4_BLOCK_BYTES, layout->journal_block, layout->journal_blocks };
    if (inode_write(layout, EXT4_ROOT_INODE, &root, NULL) < 0 || inode_write(layout, EXT4_LOST_FOUND_INODE, &lost_found, NULL) < 0) return -1;
    if (inode_write(layout, EXT4_JOURNAL_INODE, &journal, journal_backup) < 0) return -1;
    if (root_directory_write(layout) < 0 || lost_found_write(layout) < 0) return -1;
    return journal_superblock_write(layout);
}
