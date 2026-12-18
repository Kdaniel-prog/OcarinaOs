/* kernel/vfs/disk_filesystems/ext4/ext2.c — ext2/ext3 read-only and ext4 read/write with an ordered-mode jbd2 journal; see docs/kernel/filesystems.md. */
#include "ext2.h"
#include "lib/text/text.h"
#include "lib/checksum/crc32.h"
#include "lib/byte_order.h"
#include "lib/memory.h"
#include "lib/locks/sleep_lock.h"
#include "core/kernel_services.h"
#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "vfs/cache/node_hash.h"
#include "vfs/cache/page_cache.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "vfs/pseudo_filesystems/procfs/procfs.h"
#include "sched/sched.h"
#include <stddef.h>

#define SUPERBLOCK_OFFSET            1024
#define SUPERBLOCK_SIZE              1024
#define EXT2_MAGIC                   0xEF53
#define ROOT_INODE                   2
#define GOOD_OLD_INODE_SIZE          128
#define GOOD_OLD_REVISION            0
#define GOOD_OLD_FIRST_INODE         11
#define DESCRIPTOR_SIZE_32BIT        32
#define DESCRIPTOR_SIZE_64BIT        64
#define MAXIMUM_LOG_BLOCK_SIZE       6
#define BACKUP_LOG_BLOCK_SIZES       3
#define BITS_PER_BYTE                8
#define UUID_SIZE                    16
#define INODE_BLOCK_UNIT             512
#define DEFAULT_EXTRA_INODE_SIZE     32
#define LINK_COUNT_MAXIMUM           65000
#define DIRECTORY_DEPTH_LIMIT        4096
#define TRANSACTION_TARGET_BYTES     (4 * 1024 * 1024)  /* a transaction this large commits when its operation ends */
#define TRANSACTION_HARD_FACTOR      2          /* one operation may grow it to this many times the target */
#define METADATA_CACHE_BYTES         (8 * 1024 * 1024)  /* committed metadata blocks kept for reads, at most */
#define METADATA_CACHE_RAM_DIVISOR   64         /* and at most this share of RAM */
#define WRITE_BATCH_BLOCKS           16         /* contiguous blocks written in one request at commit */
#define COMMIT_INTERVAL_TICKS        500        /* 5 s of 10 ms ticks, the jbd2 default commit interval */
#define DATA_RUN_MAXIMUM_BLOCKS      64
#define WRITE_PIECE_BYTES            (128 * 1024)
#define CHECKSUM_TYPE_CRC32C         1
#define TRUNCATE_RESERVED_SLOTS      8          /* transaction blocks a truncate batch leaves for the inode and orphan list */
#define TRUNCATE_BATCH_FULL          1

#define DIRECT_BLOCKS                12
#define INDIRECT_SLOT                12
#define INDIRECT_LEVELS              3
#define FAST_SYMLINK_MAXIMUM         60

#define EXTENT_MAGIC                 0xF30A
#define EXTENT_HEADER_SIZE           12
#define EXTENT_ENTRY_SIZE            12
#define EXTENT_ROOT_ENTRIES          4
#define EXTENT_MAXIMUM_DEPTH         5
#define EXTENT_INITIALIZED_MAXIMUM   32768
#define EXTENT_HEADER_ENTRIES        2
#define EXTENT_HEADER_MAXIMUM        4
#define EXTENT_HEADER_DEPTH          6
#define EXTENT_LENGTH                4
#define EXTENT_START_HIGH            6
#define EXTENT_START_LOW             8
#define INDEX_CHILD_LOW              4
#define INDEX_CHILD_HIGH             8

#define DIRECTORY_ENTRY_HEADER       8
#define DIRECTORY_ENTRY_MINIMUM      12
#define DIRECTORY_ENTRY_ALIGNMENT    4
#define DIRECTORY_ENTRY_LENGTH       4
#define DIRECTORY_ENTRY_NAME_LENGTH  6
#define DIRECTORY_ENTRY_FILE_TYPE    7
#define DIRECTORY_TAIL_SIZE          12
#define DIRECTORY_TAIL_FILE_TYPE     0xDE
#define DIRECTORY_TAIL_CHECKSUM      8
#define MAXIMUM_RECORD_LENGTH        65536
#define ENCODED_MAXIMUM_RECORD       65535

#define COMPATIBLE_HAS_JOURNAL       0x0004
#define COMPATIBLE_DIR_INDEX         0x0020
#define COMPATIBLE_SPARSE_SUPER2     0x0200
#define INCOMPATIBLE_FILETYPE        0x0002
#define INCOMPATIBLE_RECOVER         0x0004
#define INCOMPATIBLE_EXTENTS         0x0040
#define INCOMPATIBLE_64BIT           0x0080
#define INCOMPATIBLE_FLEX_BG         0x0200
#define INCOMPATIBLE_CSUM_SEED       0x2000
#define INCOMPATIBLE_LARGEDIR        0x4000
#define INCOMPATIBLE_SUPPORTED       (INCOMPATIBLE_FILETYPE | INCOMPATIBLE_RECOVER | INCOMPATIBLE_EXTENTS | \
                                      INCOMPATIBLE_64BIT | INCOMPATIBLE_FLEX_BG | INCOMPATIBLE_CSUM_SEED | INCOMPATIBLE_LARGEDIR)
#define READ_ONLY_SPARSE_SUPER       0x0001
#define READ_ONLY_LARGE_FILE         0x0002
#define READ_ONLY_HUGE_FILE          0x0008
#define READ_ONLY_DIR_NLINK          0x0020
#define READ_ONLY_EXTRA_ISIZE        0x0040
#define READ_ONLY_METADATA_CSUM      0x0400
#define READ_ONLY_WRITABLE           (READ_ONLY_SPARSE_SUPER | READ_ONLY_LARGE_FILE | READ_ONLY_HUGE_FILE | \
                                      READ_ONLY_DIR_NLINK | READ_ONLY_EXTRA_ISIZE | READ_ONLY_METADATA_CSUM)
#define STATE_ERRORS                 0x0002

/* Superblock field offsets */
#define SUPERBLOCK_INODE_COUNT       0x00
#define SUPERBLOCK_BLOCK_COUNT_LOW   0x04
#define SUPERBLOCK_RESERVED_BLOCKS_LOW 0x08
#define SUPERBLOCK_FREE_BLOCKS_LOW   0x0C
#define SUPERBLOCK_FREE_INODES       0x10
#define SUPERBLOCK_FIRST_DATA_BLOCK  0x14
#define SUPERBLOCK_LOG_BLOCK_SIZE    0x18
#define SUPERBLOCK_BLOCKS_PER_GROUP  0x20
#define SUPERBLOCK_INODES_PER_GROUP  0x28
#define SUPERBLOCK_MAGIC             0x38
#define SUPERBLOCK_STATE             0x3A
#define SUPERBLOCK_REVISION          0x4C
#define SUPERBLOCK_FIRST_INODE       0x54
#define SUPERBLOCK_INODE_SIZE        0x58
#define SUPERBLOCK_COMPATIBLE        0x5C
#define SUPERBLOCK_INCOMPATIBLE      0x60
#define SUPERBLOCK_READ_ONLY_COMPATIBLE 0x64
#define SUPERBLOCK_UUID              0x68
#define SUPERBLOCK_RESERVED_DESCRIPTOR_BLOCKS 0xCE
#define SUPERBLOCK_JOURNAL_INODE     0xE0
#define SUPERBLOCK_LAST_ORPHAN       0xE8
#define SUPERBLOCK_HASH_SEED         0xEC
#define SUPERBLOCK_DEFAULT_HASH_VERSION 0xFC
#define SUPERBLOCK_DESCRIPTOR_SIZE   0xFE
#define SUPERBLOCK_BLOCK_COUNT_HIGH  0x150
#define SUPERBLOCK_RESERVED_BLOCKS_HIGH 0x154
#define SUPERBLOCK_FREE_BLOCKS_HIGH  0x158
#define EXT4_MAGIC                   0xEF53   /* Linux f_type of ext2, ext3 and ext4 */
#define SUPERBLOCK_WANT_EXTRA_ISIZE  0x15E
#define SUPERBLOCK_FLAGS             0x160
#define SUPERBLOCK_FLAG_UNSIGNED_HASH 0x2
#define SUPERBLOCK_CHECKSUM_TYPE     0x175
#define SUPERBLOCK_BACKUP_GROUPS     0x24C
#define SUPERBLOCK_CHECKSUM_SEED     0x270
#define SUPERBLOCK_CHECKSUM          0x3FC

/* Group descriptor field offsets */
#define DESCRIPTOR_BLOCK_BITMAP_LOW  0x00
#define DESCRIPTOR_INODE_BITMAP_LOW  0x04
#define DESCRIPTOR_INODE_TABLE_LOW   0x08
#define DESCRIPTOR_FREE_BLOCKS_LOW   0x0C
#define DESCRIPTOR_FREE_INODES_LOW   0x0E
#define DESCRIPTOR_USED_DIRECTORIES_LOW 0x10
#define DESCRIPTOR_FLAGS             0x12
#define DESCRIPTOR_BLOCK_BITMAP_CHECKSUM_LOW 0x18
#define DESCRIPTOR_INODE_BITMAP_CHECKSUM_LOW 0x1A
#define DESCRIPTOR_UNUSED_INODES_LOW 0x1C
#define DESCRIPTOR_CHECKSUM          0x1E
#define DESCRIPTOR_BLOCK_BITMAP_HIGH 0x20
#define DESCRIPTOR_INODE_BITMAP_HIGH 0x24
#define DESCRIPTOR_INODE_TABLE_HIGH  0x28
#define DESCRIPTOR_FREE_BLOCKS_HIGH  0x2C
#define DESCRIPTOR_FREE_INODES_HIGH  0x2E
#define DESCRIPTOR_USED_DIRECTORIES_HIGH 0x30
#define DESCRIPTOR_UNUSED_INODES_HIGH 0x32
#define DESCRIPTOR_BLOCK_BITMAP_CHECKSUM_HIGH 0x38
#define DESCRIPTOR_INODE_BITMAP_CHECKSUM_HIGH 0x3A
#define GROUP_INODES_UNINITIALIZED   0x0001
#define GROUP_BLOCKS_UNINITIALIZED   0x0002

/* Inode field offsets */
#define INODE_MODE                   0x00
#define INODE_UID                    0x02
#define INODE_SIZE_LOW               0x04
#define INODE_ACCESS_TIME            0x08
#define INODE_CHANGE_TIME            0x0C
#define INODE_MODIFICATION_TIME      0x10
#define INODE_DELETION_TIME          0x14
#define INODE_GID                    0x18
#define INODE_LINKS                  0x1A
#define INODE_BLOCKS_LOW             0x1C
#define INODE_FLAGS                  0x20
#define INODE_BLOCK                  0x28
#define INODE_GENERATION             0x64
#define INODE_XATTR_BLOCK_LOW        0x68
#define INODE_SIZE_HIGH              0x6C
#define INODE_BLOCKS_HIGH            0x74
#define INODE_XATTR_BLOCK_HIGH       0x76
#define INODE_UID_HIGH               0x78
#define INODE_GID_HIGH               0x7A
#define INODE_CHECKSUM_LOW           0x7C
#define INODE_EXTRA_SIZE             0x80
#define INODE_CHECKSUM_HIGH          0x82
#define INODE_CHECKSUM_HIGH_END      0x84
#define INODE_CREATION_TIME          0x90
#define INODE_CREATION_TIME_END      0x94
#define INODE_BLOCK_BYTES            60
#define INODE_FLAG_INDEX             0x00001000
#define INODE_FLAG_HUGE_FILE         0x00040000
#define INODE_FLAG_EXTENTS           0x00080000

/* Extended attribute block */
#define XATTR_MAGIC                  0xEA020000
#define XATTR_REFERENCE_COUNT        0x04
#define XATTR_CHECKSUM               0x10

/* jbd2 journal (all fields big-endian) */
#define JOURNAL_MAGIC                0xC03B3998
#define JOURNAL_DESCRIPTOR_BLOCK     1
#define JOURNAL_COMMIT_BLOCK         2
#define JOURNAL_SUPERBLOCK_V1        3
#define JOURNAL_SUPERBLOCK_V2        4
#define JOURNAL_REVOKE_BLOCK         5
#define JOURNAL_HEADER_TYPE          4
#define JOURNAL_HEADER_SEQUENCE      8
#define JOURNAL_HEADER_SIZE          12
#define JOURNAL_BLOCK_SIZE           0x0C
#define JOURNAL_LENGTH               0x10
#define JOURNAL_FIRST                0x14
#define JOURNAL_SEQUENCE             0x18
#define JOURNAL_START                0x1C
#define JOURNAL_INCOMPATIBLE         0x28
#define JOURNAL_UUID                 0x30
#define JOURNAL_SUPERBLOCK_CHECKSUM  0xFC
#define JOURNAL_SUPERBLOCK_BYTES     1024
#define JOURNAL_FEATURE_REVOKE       0x01
#define JOURNAL_FEATURE_64BIT        0x02
#define JOURNAL_FEATURE_ASYNC_COMMIT 0x04
#define JOURNAL_FEATURE_CSUM_V2      0x08
#define JOURNAL_FEATURE_CSUM_V3      0x10
#define JOURNAL_FEATURES_SUPPORTED   (JOURNAL_FEATURE_REVOKE | JOURNAL_FEATURE_64BIT | JOURNAL_FEATURE_ASYNC_COMMIT | \
                                      JOURNAL_FEATURE_CSUM_V2 | JOURNAL_FEATURE_CSUM_V3)
#define JOURNAL_TAG_ESCAPE           0x01
#define JOURNAL_TAG_SAME_UUID        0x02
#define JOURNAL_TAG_LAST             0x08
#define JOURNAL_TAG3_SIZE            16
#define JOURNAL_TAG_BASE_SIZE        8
#define JOURNAL_TAG_HIGH_SIZE        4
#define JOURNAL_TAG_CSUM_V2_EXTRA    2
#define JOURNAL_TAIL_SIZE            4
#define JOURNAL_COMMIT_CHECKSUM      0x10
#define JOURNAL_COMMIT_SECONDS       0x30
#define JOURNAL_REVOKE_COUNT         12
#define JOURNAL_REVOKE_HEADER_SIZE   16
#define JOURNAL_COMMIT_OVERHEAD      2
#define REVOKE_TABLE_INITIAL_CAPACITY 16

/* Directory entry file types (EXT4_FT_*) */
#define FILE_TYPE_REGULAR            1
#define FILE_TYPE_DIRECTORY          2
#define FILE_TYPE_CHARACTER          3
#define FILE_TYPE_BLOCK              4
#define FILE_TYPE_FIFO               5
#define FILE_TYPE_SOCKET             6
#define FILE_TYPE_SYMLINK            7

#define NO_PREVIOUS_ENTRY            0xFFFFFFFFu

/* A committed metadata block kept for reads, on an LRU list. */
typedef struct cached_block {
    node_hash_link_t     hash_link;      /* key: block number */
    struct cached_block *older, *newer;
    uint8_t              data[];
} cached_block_t;

/* A metadata block of the running transaction; see docs/kernel/filesystems.md, "ext4 transactions". */
typedef struct transaction_block {
    node_hash_link_t          hash_link;          /* key: block number */
    struct transaction_block *next;               /* every block of the transaction */
    struct transaction_block *operation_next;     /* blocks the running operation changed */
    uint8_t                  *data;
    uint8_t                  *undo;               /* contents before the running operation; NULL if it added the block */
    uint32_t                  operation;          /* operation_sequence that last took an undo copy */
    uint8_t                   absent;             /* freed: written nowhere */
    uint8_t                   undo_absent;
} transaction_block_t;

typedef struct block_run {
    uint64_t first;
    uint64_t count;
} block_run_t;

typedef struct block_mapping {
    uint64_t physical;        /* 0 = hole */
    uint64_t count;           /* blocks mapped contiguously from the requested one */
    int      uninitialized;
} block_mapping_t;

typedef struct ext2_filesystem {
    block_device_t     *device;
    sleep_lock_t        lock;
    uint32_t            block_size;
    uint32_t            sectors_per_block;
    uint32_t            block_units;            /* i_blocks units (512 bytes) per filesystem block */
    uint64_t            block_count;
    uint32_t            first_data_block;
    uint32_t            blocks_per_group;
    uint32_t            inodes_per_group;
    uint32_t            inode_count;
    uint32_t            first_inode;
    uint32_t            group_count;
    uint32_t            inode_size;
    uint32_t            extra_inode_size;
    uint32_t            descriptor_size;
    uint64_t            superblock_block;
    uint32_t            superblock_offset;
    uint64_t            descriptor_table_block;
    uint32_t            compatible_features;
    uint32_t            incompatible_features;
    uint32_t            hash_seed[4];           /* s_hash_seed for the htree name hash */
    uint32_t            default_hash_version;
    uint32_t            hash_unsigned;          /* HASH_UNSIGNED_OFFSET when names hash as unsigned characters */
    uint32_t            read_only_features;
    uint32_t            descriptor_blocks;      /* s_gdb_count */
    uint32_t            reserved_descriptor_blocks;
    uint32_t            inode_table_blocks;     /* per group */
    uint32_t            backup_groups[2];       /* sparse_super2 */
    uint64_t            maximum_file_size;      /* Linux ext4_max_size */
    uint32_t            operation_sequence;     /* bumped by every operation; marks the nodes it touched */
    uint32_t            checksum_seed;
    uint32_t            next_generation;
    int                 metadata_checksums;
    int                 read_only;
    int                 corrupt;
    int                 recover_flag_set;
    int                 transaction_freed;      /* the running transaction freed blocks */
    uint8_t            *scratch;                /* one block for short reads that copy out at once */
    uint8_t            *descriptors;            /* the committed group descriptor table */
    node_hash_t         cache;                  /* cached_block_t by block number */
    cached_block_t     *cache_newest, *cache_oldest;
    uint32_t            cache_count;
    uint32_t            cache_capacity;         /* blocks */
    node_hash_t         transaction;            /* transaction_block_t by block number */
    transaction_block_t *transaction_blocks;
    transaction_block_t *operation_blocks;
    uint32_t            transaction_count;
    uint32_t            transaction_target;     /* blocks; reaching it commits at the end of the operation */
    uint32_t            transaction_limit;      /* blocks; no operation pins more */
    uint64_t            commit_deadline;        /* tick_count when the commit thread commits; 0 = nothing pending */
    uint32_t            commits;
    uint32_t            commits_requested;      /* by sync and fsync */
    struct ext2_filesystem *commit_next;        /* writable volumes the commit thread serves */
    struct ext2_node   *journal;
    vnode_t            *journal_info;           /* /proc/fs/jbd2/<device>-<inode>/info */
    uint8_t            *journal_superblock;     /* journal block 0 */
    uint32_t            journal_features;
    uint32_t            journal_first;
    uint32_t            journal_length;
    uint32_t            journal_sequence;
    uint32_t            journal_head;           /* next free journal block; journal_first when empty */
    int                 journal_in_use;         /* the on-disk journal superblock points at logged transactions */
    uint32_t            journal_checksum_seed;
    uint32_t            journal_tag_size;
    uint32_t            journal_tags_per_descriptor;
    node_hash_t         nodes;      /* ext2_node_t by inode number, only referenced or in-operation nodes */
} ext2_filesystem_t;

typedef struct ext2_node {
    vnode_t            vnode;
    ext2_filesystem_t *filesystem;
    uint32_t           flags;
    uint32_t           checksum_seed;
    uint32_t           deletion_time;           /* i_dtime: next orphan while on the orphan list */
    uint32_t           touched_operation;      /* operation_sequence of the last operation that used the node */
    int                orphan;
    uint64_t           block_total;             /* i_blocks */
    uint64_t           extended_attribute_block;
    uint8_t            block_map[INODE_BLOCK_BYTES];   /* i_block: block pointers, extent tree root or symlink text */
    node_hash_link_t   hash_link;
} ext2_node_t;

typedef struct directory_position {
    uint64_t physical;
    uint32_t offset;
    uint32_t previous_offset;
    uint32_t inode_number;
} directory_position_t;

typedef struct extent_leaf {
    uint8_t *header;          /* inode root or a pinned leaf block */
    uint64_t block;           /* 0 when the leaf is the inode root */
    uint8_t *index;           /* root index entry of the leaf, NULL at depth 0 */
} extent_leaf_t;

typedef struct revoke_entry {
    uint64_t block;
    uint32_t sequence;
} revoke_entry_t;

typedef struct revoke_table {
    revoke_entry_t *entries;
    uint32_t        count;
    uint32_t        capacity;
} revoke_table_t;

enum { JOURNAL_PASS_SCAN, JOURNAL_PASS_REVOKE, JOURNAL_PASS_REPLAY };

static vnode_ops_t ext2_ops;
static int ext2_unmount(vnode_t *root);
static const uint8_t zero_padding[JOURNAL_TAIL_SIZE];

static int is_dot_name(const char *name) {
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

static uint32_t current_time(void) { return (uint32_t)linux_realtime_seconds(); }

/* ── Device access and error handling ────────────────────────────────── */

static int device_read_blocks(ext2_filesystem_t *filesystem, uint64_t block, uint64_t count, void *buffer) {
    return block_read(filesystem->device, block * filesystem->sectors_per_block,
                      (uint32_t)(count * filesystem->sectors_per_block), buffer) < 0 ? VFS_ERROR_IO : 0;
}

static int device_write_blocks(ext2_filesystem_t *filesystem, uint64_t block, uint64_t count, const void *buffer) {
    return block_write(filesystem->device, block * filesystem->sectors_per_block,
                       (uint32_t)(count * filesystem->sectors_per_block), buffer) < 0 ? VFS_ERROR_IO : 0;
}

static void log_device(const block_device_t *device, const char *message) {
    serial_puts("[ext2] ");
    serial_puts(device->name);
    serial_puts(": ");
    serial_puts(message);
    serial_puts("\n");
}

/* errors=remount-ro: the first problem found logs one line and stops every later write. */
static int filesystem_corrupt(ext2_filesystem_t *filesystem, const char *problem) {
    if (!filesystem->corrupt) {
        serial_puts("[ext2] ");
        serial_puts(filesystem->device->name);
        serial_puts(": ");
        serial_puts(problem);
        serial_puts(", read-only\n");
    }
    filesystem->corrupt = 1;
    filesystem->read_only = 1;
    return VFS_ERROR_IO;
}

static int block_valid(const ext2_filesystem_t *filesystem, uint64_t block) {
    return block && block >= filesystem->first_data_block && block < filesystem->block_count;
}

static int range_valid(const ext2_filesystem_t *filesystem, uint64_t block, uint64_t count) {
    return block_valid(filesystem, block) && count <= filesystem->block_count - block;
}

/* ── Metadata cache: committed blocks, least recently used dropped first ── */

static void cache_unlink(ext2_filesystem_t *filesystem, cached_block_t *entry) {
    if (entry->older) entry->older->newer = entry->newer; else filesystem->cache_oldest = entry->newer;
    if (entry->newer) entry->newer->older = entry->older; else filesystem->cache_newest = entry->older;
}

static void cache_push_newest(ext2_filesystem_t *filesystem, cached_block_t *entry) {
    entry->older = filesystem->cache_newest;
    entry->newer = NULL;
    if (filesystem->cache_newest) filesystem->cache_newest->newer = entry; else filesystem->cache_oldest = entry;
    filesystem->cache_newest = entry;
}

static cached_block_t *cache_find(ext2_filesystem_t *filesystem, uint64_t block) {
    node_hash_link_t *link = node_hash_find(&filesystem->cache, block);
    if (!link) return NULL;
    cached_block_t *entry = (cached_block_t *)((uint8_t *)link - offsetof(cached_block_t, hash_link));
    cache_unlink(filesystem, entry);
    cache_push_newest(filesystem, entry);
    return entry;
}

/* Remembers the on-disk contents of a block; when the cache is full the oldest entry is reused. */
static void cache_store(ext2_filesystem_t *filesystem, uint64_t block, const uint8_t *data) {
    cached_block_t *entry = cache_find(filesystem, block);
    if (!entry && filesystem->cache_count >= filesystem->cache_capacity) {
        entry = filesystem->cache_oldest;
        cache_unlink(filesystem, entry);
        node_hash_remove(&filesystem->cache, &entry->hash_link);
        node_hash_insert(&filesystem->cache, &entry->hash_link, block);
        cache_push_newest(filesystem, entry);
    } else if (!entry) {
        if (!(entry = kmalloc(sizeof(cached_block_t) + filesystem->block_size))) return;
        node_hash_insert(&filesystem->cache, &entry->hash_link, block);
        cache_push_newest(filesystem, entry);
        filesystem->cache_count++;
    }
    memory_copy(entry->data, data, filesystem->block_size);
}

static void cache_drop(ext2_filesystem_t *filesystem, cached_block_t *entry) {
    cache_unlink(filesystem, entry);
    node_hash_remove(&filesystem->cache, &entry->hash_link);
    filesystem->cache_count--;
    kfree(entry);
}

/* Freed blocks may come back as file data written past the cache, so they leave it. */
static void cache_drop_range(ext2_filesystem_t *filesystem, uint64_t first, uint64_t count) {
    if (count > filesystem->cache_count) {
        for (cached_block_t *entry = filesystem->cache_oldest, *newer; entry; entry = newer) {
            newer = entry->newer;
            if (entry->hash_link.key >= first && entry->hash_link.key - first < count) cache_drop(filesystem, entry);
        }
        return;
    }
    for (uint64_t block = first; block - first < count; block++) {
        node_hash_link_t *link = node_hash_find(&filesystem->cache, block);
        if (link) cache_drop(filesystem, (cached_block_t *)((uint8_t *)link - offsetof(cached_block_t, hash_link)));
    }
}

static void cache_clear(ext2_filesystem_t *filesystem) {
    while (filesystem->cache_oldest) cache_drop(filesystem, filesystem->cache_oldest);
}

/* Reads a block as committed: from the cache, else from the device into the cache. */
static int committed_read(ext2_filesystem_t *filesystem, uint64_t block, uint8_t *buffer) {
    cached_block_t *entry = cache_find(filesystem, block);
    if (entry) { memory_copy(buffer, entry->data, filesystem->block_size); return 0; }
    if (device_read_blocks(filesystem, block, 1, buffer) < 0) return VFS_ERROR_IO;
    cache_store(filesystem, block, buffer);
    return 0;
}

/* ── Metadata transaction ────────────────────────────────────────────── */

static transaction_block_t *transaction_find(const ext2_filesystem_t *filesystem, uint64_t block) {
    node_hash_link_t *link = node_hash_find(&filesystem->transaction, block);
    return link ? (transaction_block_t *)((uint8_t *)link - offsetof(transaction_block_t, hash_link)) : NULL;
}

/* The block's current contents for readers: the transaction copy, unless the block was freed in it. */
static const uint8_t *transaction_data(const ext2_filesystem_t *filesystem, uint64_t block) {
    transaction_block_t *entry = transaction_find(filesystem, block);
    return entry && !entry->absent ? entry->data : NULL;
}

/* Copies a metadata block, seeing the changes of the running transaction. */
static int metadata_read(ext2_filesystem_t *filesystem, uint64_t block, uint8_t *buffer) {
    const uint8_t *data = transaction_data(filesystem, block);
    if (data) { memory_copy(buffer, data, filesystem->block_size); return 0; }
    return committed_read(filesystem, block, buffer);
}

/* The first change by an operation saves the old contents, so a failure undoes only that operation. */
static int transaction_touch(ext2_filesystem_t *filesystem, transaction_block_t *entry) {
    if (entry->operation == filesystem->operation_sequence) return 0;
    uint8_t *undo = kmalloc(filesystem->block_size);
    if (!undo) return VFS_ERROR_NO_MEMORY;
    memory_copy(undo, entry->data, filesystem->block_size);
    entry->undo = undo;
    entry->undo_absent = entry->absent;
    entry->operation = filesystem->operation_sequence;
    entry->operation_next = filesystem->operation_blocks;
    filesystem->operation_blocks = entry;
    return 0;
}

static transaction_block_t *transaction_add(ext2_filesystem_t *filesystem, uint64_t block) {
    if (filesystem->transaction_count >= filesystem->transaction_limit) return NULL;
    transaction_block_t *entry = kmalloc(sizeof(transaction_block_t));
    uint8_t *data = entry ? kmalloc(filesystem->block_size) : NULL;
    if (!data) { kfree(entry); return NULL; }
    *entry = (transaction_block_t){ .next = filesystem->transaction_blocks, .operation_next = filesystem->operation_blocks,
                                    .data = data, .operation = filesystem->operation_sequence, .absent = 1 };
    node_hash_insert(&filesystem->transaction, &entry->hash_link, block);
    filesystem->transaction_blocks = entry;
    filesystem->operation_blocks = entry;
    filesystem->transaction_count++;
    return entry;
}

/* Pins a block in the running transaction (read from disk unless fresh) and returns its writable copy. */
static int metadata_pin(ext2_filesystem_t *filesystem, uint64_t block, int fresh, uint8_t **data) {
    transaction_block_t *entry = transaction_find(filesystem, block);
    int result = entry ? transaction_touch(filesystem, entry) : 0;
    if (result < 0) return result;
    if (!entry && !(entry = transaction_add(filesystem, block)))
        return filesystem->transaction_count >= filesystem->transaction_limit ? VFS_ERROR_NO_SPACE : VFS_ERROR_NO_MEMORY;
    if (entry->absent) {
        if (fresh) memory_zero(entry->data, filesystem->block_size);
        else if (committed_read(filesystem, block, entry->data) < 0) return VFS_ERROR_IO;
        entry->absent = 0;
    } else if (fresh) {
        memory_zero(entry->data, filesystem->block_size);
    }
    *data = entry->data;
    return 0;
}

static int metadata_modify(ext2_filesystem_t *filesystem, uint64_t block, uint8_t **data) {
    return metadata_pin(filesystem, block, 0, data);
}

static int metadata_create(ext2_filesystem_t *filesystem, uint64_t block, uint8_t **data) {
    return metadata_pin(filesystem, block, 1, data);
}

/* Freed blocks are left out of the commit, so a stale metadata copy never overwrites their next owner. */
static int transaction_forget_range(ext2_filesystem_t *filesystem, uint64_t first, uint64_t count) {
    if (count > filesystem->transaction_count) {
        for (transaction_block_t *entry = filesystem->transaction_blocks; entry; entry = entry->next) {
            uint64_t block = entry->hash_link.key;
            if (block < first || block - first >= count || entry->absent) continue;
            if (transaction_touch(filesystem, entry) < 0) return VFS_ERROR_NO_MEMORY;
            entry->absent = 1;
        }
        return 0;
    }
    for (uint64_t block = first; block - first < count; block++) {
        transaction_block_t *entry = transaction_find(filesystem, block);
        if (!entry || entry->absent) continue;
        if (transaction_touch(filesystem, entry) < 0) return VFS_ERROR_NO_MEMORY;
        entry->absent = 1;
    }
    return 0;
}

/* The running operation succeeded: its undo copies are no longer needed. */
static void operation_keep(ext2_filesystem_t *filesystem) {
    for (transaction_block_t *entry = filesystem->operation_blocks; entry; entry = entry->operation_next) {
        kfree(entry->undo);
        entry->undo = NULL;
    }
    filesystem->operation_blocks = NULL;
}

/* The running operation failed: blocks it changed get their old contents back, blocks it added are dropped. */
static void operation_undo(ext2_filesystem_t *filesystem) {
    for (transaction_block_t *entry = filesystem->operation_blocks; entry; entry = entry->operation_next) {
        if (!entry->undo) { entry->absent = 1; continue; }
        memory_copy(entry->data, entry->undo, filesystem->block_size);
        entry->absent = entry->undo_absent;
        kfree(entry->undo);
        entry->undo = NULL;
    }
    filesystem->operation_blocks = NULL;
}

static void transaction_discard(ext2_filesystem_t *filesystem) {
    for (transaction_block_t *entry = filesystem->transaction_blocks, *following; entry; entry = following) {
        following = entry->next;
        node_hash_remove(&filesystem->transaction, &entry->hash_link);
        kfree(entry->undo);
        kfree(entry->data);
        kfree(entry);
    }
    filesystem->transaction_blocks = NULL;
    filesystem->operation_blocks = NULL;
    filesystem->transaction_count = 0;
    filesystem->transaction_freed = 0;
    filesystem->commit_deadline = 0;
}

static int transaction_commit(ext2_filesystem_t *filesystem);

/* ── Superblock ──────────────────────────────────────────────────────── */

static void superblock_checksum_update(const ext2_filesystem_t *filesystem, uint8_t *superblock) {
    if (filesystem->metadata_checksums)
        little_endian_write32(superblock, SUPERBLOCK_CHECKSUM, crc32c_update(~0u, superblock, SUPERBLOCK_CHECKSUM));
}

static int superblock_modify(ext2_filesystem_t *filesystem, uint8_t **superblock) {
    uint8_t *block = NULL;
    int result = metadata_modify(filesystem, filesystem->superblock_block, &block);
    if (result == 0) *superblock = block + filesystem->superblock_offset;
    return result;
}

static int superblock_adjust_free(ext2_filesystem_t *filesystem, int64_t blocks, int32_t inodes) {
    uint8_t *superblock = NULL;
    int result = superblock_modify(filesystem, &superblock);
    if (result < 0) return result;
    uint64_t free_blocks = little_endian_read32(superblock, SUPERBLOCK_FREE_BLOCKS_LOW);
    if (filesystem->incompatible_features & INCOMPATIBLE_64BIT)
        free_blocks |= (uint64_t)little_endian_read32(superblock, SUPERBLOCK_FREE_BLOCKS_HIGH) << 32;
    free_blocks += (uint64_t)blocks;
    little_endian_write32(superblock, SUPERBLOCK_FREE_BLOCKS_LOW, (uint32_t)free_blocks);
    if (filesystem->incompatible_features & INCOMPATIBLE_64BIT)
        little_endian_write32(superblock, SUPERBLOCK_FREE_BLOCKS_HIGH, (uint32_t)(free_blocks >> 32));
    little_endian_write32(superblock, SUPERBLOCK_FREE_INODES, little_endian_read32(superblock, SUPERBLOCK_FREE_INODES) + (uint32_t)inodes);
    superblock_checksum_update(filesystem, superblock);
    return 0;
}

static void superblock_apply_recover(const ext2_filesystem_t *filesystem, uint8_t *superblock, int recovering) {
    uint32_t features = little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE);
    features = recovering ? features | INCOMPATIBLE_RECOVER : features & ~(uint32_t)INCOMPATIBLE_RECOVER;
    little_endian_write32(superblock, SUPERBLOCK_INCOMPATIBLE, features);
    superblock_checksum_update(filesystem, superblock);
}

/* The flag tells Linux and e2fsck to look at the journal; it is written directly, outside the journal. */
static int superblock_write_recover_flag(ext2_filesystem_t *filesystem, int recovering) {
    uint8_t *block = kmalloc(filesystem->block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    int result = device_read_blocks(filesystem, filesystem->superblock_block, 1, block);
    if (result == 0) {
        superblock_apply_recover(filesystem, block + filesystem->superblock_offset, recovering);
        result = device_write_blocks(filesystem, filesystem->superblock_block, 1, block);
        if (result == 0) cache_store(filesystem, filesystem->superblock_block, block);
    }
    kfree(block);
    transaction_block_t *entry = transaction_find(filesystem, filesystem->superblock_block);
    if (entry) superblock_apply_recover(filesystem, entry->data + filesystem->superblock_offset, recovering);
    if (result == 0) filesystem->recover_flag_set = recovering;
    return result;
}

/* ── Group descriptors ───────────────────────────────────────────────── */

static uint64_t descriptor_location(const ext2_filesystem_t *filesystem, uint32_t group, uint32_t *offset) {
    uint64_t byte_offset = (uint64_t)group * filesystem->descriptor_size;
    *offset = (uint32_t)(byte_offset % filesystem->block_size);
    return filesystem->descriptor_table_block + byte_offset / filesystem->block_size;
}

/* Copies a group descriptor from the running transaction or the in-memory committed table. */
static void descriptor_read(const ext2_filesystem_t *filesystem, uint32_t group, uint8_t descriptor[DESCRIPTOR_SIZE_64BIT]) {
    uint32_t offset;
    uint64_t block = descriptor_location(filesystem, group, &offset);
    const uint8_t *data = transaction_data(filesystem, block);
    if (!data) data = filesystem->descriptors + (block - filesystem->descriptor_table_block) * filesystem->block_size;
    memory_zero(descriptor, DESCRIPTOR_SIZE_64BIT);
    memory_copy(descriptor, data + offset,
               filesystem->descriptor_size < DESCRIPTOR_SIZE_64BIT ? filesystem->descriptor_size : DESCRIPTOR_SIZE_64BIT);
}

static int descriptors_load(ext2_filesystem_t *filesystem) {
    uint32_t blocks = filesystem->descriptor_blocks;
    if (!range_valid(filesystem, filesystem->descriptor_table_block, blocks))
        return filesystem_corrupt(filesystem, "group descriptors outside the volume");
    if (!filesystem->descriptors && !(filesystem->descriptors = kmalloc((uint64_t)blocks * filesystem->block_size)))
        return VFS_ERROR_NO_MEMORY;
    return device_read_blocks(filesystem, filesystem->descriptor_table_block, blocks, filesystem->descriptors);
}

/* After a commit the written descriptor blocks become the committed table. */
static void descriptors_committed(ext2_filesystem_t *filesystem, const transaction_block_t *entry) {
    uint64_t index = entry->hash_link.key - filesystem->descriptor_table_block;
    if (entry->hash_link.key >= filesystem->descriptor_table_block && index < filesystem->descriptor_blocks)
        memory_copy(filesystem->descriptors + index * filesystem->block_size, entry->data, filesystem->block_size);
}

static int descriptor_modify(ext2_filesystem_t *filesystem, uint32_t group, uint8_t **descriptor) {
    uint32_t offset;
    uint8_t *block = NULL;
    int result = metadata_modify(filesystem, descriptor_location(filesystem, group, &offset), &block);
    if (result == 0) *descriptor = block + offset;
    return result;
}

static int descriptor_wide(const ext2_filesystem_t *filesystem) { return filesystem->descriptor_size >= DESCRIPTOR_SIZE_64BIT; }

static uint64_t descriptor_block(const ext2_filesystem_t *filesystem, const uint8_t *descriptor,
                                 uint32_t low_offset, uint32_t high_offset) {
    uint64_t block = little_endian_read32(descriptor, low_offset);
    if (descriptor_wide(filesystem)) block |= (uint64_t)little_endian_read32(descriptor, high_offset) << 32;
    return block;
}

static uint32_t descriptor_count(const ext2_filesystem_t *filesystem, const uint8_t *descriptor,
                                 uint32_t low_offset, uint32_t high_offset) {
    uint32_t count = little_endian_read16(descriptor, low_offset);
    if (descriptor_wide(filesystem)) count |= (uint32_t)little_endian_read16(descriptor, high_offset) << 16;
    return count;
}

static void descriptor_count_set(const ext2_filesystem_t *filesystem, uint8_t *descriptor,
                                 uint32_t low_offset, uint32_t high_offset, uint32_t count) {
    little_endian_write16(descriptor, low_offset, count);
    if (descriptor_wide(filesystem)) little_endian_write16(descriptor, high_offset, count >> 16);
}

static void descriptor_checksum_update(const ext2_filesystem_t *filesystem, uint32_t group, uint8_t *descriptor) {
    if (!filesystem->metadata_checksums) return;
    uint8_t group_bytes[4];
    little_endian_write32(group_bytes, 0, group);
    uint32_t checksum = crc32c_update(filesystem->checksum_seed, group_bytes, sizeof(group_bytes));
    checksum = crc32c_update(checksum, descriptor, DESCRIPTOR_CHECKSUM);
    checksum = crc32c_update(checksum, zero_padding, 2);
    checksum = crc32c_update(checksum, descriptor + DESCRIPTOR_CHECKSUM + 2, filesystem->descriptor_size - DESCRIPTOR_CHECKSUM - 2);
    little_endian_write16(descriptor, DESCRIPTOR_CHECKSUM, checksum);
}

static void bitmap_checksum_update(const ext2_filesystem_t *filesystem, uint8_t *descriptor, const uint8_t *bitmap,
                                   uint32_t bytes, uint32_t low_offset, uint32_t high_offset) {
    if (!filesystem->metadata_checksums) return;
    uint32_t checksum = crc32c_update(filesystem->checksum_seed, bitmap, bytes);
    little_endian_write16(descriptor, low_offset, checksum);
    if (descriptor_wide(filesystem)) little_endian_write16(descriptor, high_offset, checksum >> 16);
}

/* ── Inodes ──────────────────────────────────────────────────────────── */

static int inode_location(ext2_filesystem_t *filesystem, uint32_t inode_number, uint64_t *block, uint32_t *offset) {
    if (!inode_number || inode_number > filesystem->inode_count) return filesystem_corrupt(filesystem, "inode number out of range");
    uint32_t group = (inode_number - 1) / filesystem->inodes_per_group;
    uint32_t index = (inode_number - 1) % filesystem->inodes_per_group;
    uint8_t descriptor[DESCRIPTOR_SIZE_64BIT];
    descriptor_read(filesystem, group, descriptor);
    uint64_t table = descriptor_block(filesystem, descriptor, DESCRIPTOR_INODE_TABLE_LOW, DESCRIPTOR_INODE_TABLE_HIGH);
    uint64_t byte_offset = (uint64_t)index * filesystem->inode_size;
    *block = table + byte_offset / filesystem->block_size;
    *offset = (uint32_t)(byte_offset % filesystem->block_size);
    if (!block_valid(filesystem, *block)) return filesystem_corrupt(filesystem, "inode table outside the volume");
    return 0;
}

static int inode_read(ext2_filesystem_t *filesystem, uint32_t inode_number, uint8_t *inode) {
    uint64_t block;
    uint32_t offset;
    int result = inode_location(filesystem, inode_number, &block, &offset);
    if (result == 0) result = metadata_read(filesystem, block, filesystem->scratch);
    if (result == 0) memory_copy(inode, filesystem->scratch + offset, filesystem->inode_size);
    return result;
}

static uint32_t inode_checksum_seed(const ext2_filesystem_t *filesystem, uint32_t inode_number, uint32_t generation) {
    uint8_t bytes[8];
    little_endian_write32(bytes, 0, inode_number);
    little_endian_write32(bytes, 4, generation);
    return crc32c_update(filesystem->checksum_seed, bytes, sizeof(bytes));
}

static void inode_checksum_update(const ext2_filesystem_t *filesystem, uint32_t seed, uint8_t *inode) {
    if (!filesystem->metadata_checksums) return;
    uint32_t checksum = crc32c_update(seed, inode, INODE_CHECKSUM_LOW);
    checksum = crc32c_update(checksum, zero_padding, 2);
    checksum = crc32c_update(checksum, inode + INODE_CHECKSUM_LOW + 2, GOOD_OLD_INODE_SIZE - INODE_CHECKSUM_LOW - 2);
    int high_fits = 0;
    if (filesystem->inode_size > GOOD_OLD_INODE_SIZE) {
        checksum = crc32c_update(checksum, inode + GOOD_OLD_INODE_SIZE, INODE_CHECKSUM_HIGH - GOOD_OLD_INODE_SIZE);
        uint32_t rest = INODE_CHECKSUM_HIGH;
        high_fits = GOOD_OLD_INODE_SIZE + little_endian_read16(inode, INODE_EXTRA_SIZE) >= INODE_CHECKSUM_HIGH_END;
        if (high_fits) { checksum = crc32c_update(checksum, zero_padding, 2); rest += 2; }
        checksum = crc32c_update(checksum, inode + rest, filesystem->inode_size - rest);
    }
    little_endian_write16(inode, INODE_CHECKSUM_LOW, checksum);
    if (high_fits) little_endian_write16(inode, INODE_CHECKSUM_HIGH, checksum >> 16);
}

/* Writes the node's state into its on-disk inode inside the running transaction. */
static int inode_store(ext2_node_t *node) {
    ext2_filesystem_t *filesystem = node->filesystem;
    vnode_t *vnode = &node->vnode;
    uint64_t block;
    uint32_t offset;
    uint8_t *data = NULL;
    int result = inode_location(filesystem, (uint32_t)vnode->inode_number, &block, &offset);
    if (result == 0) result = metadata_modify(filesystem, block, &data);
    if (result < 0) return result;
    uint8_t *inode = data + offset;
    node->touched_operation = filesystem->operation_sequence;
    little_endian_write16(inode, INODE_MODE, vnode->type | (vnode->permissions & 07777));
    little_endian_write16(inode, INODE_UID, vnode->uid);
    little_endian_write16(inode, INODE_UID_HIGH, vnode->uid >> 16);
    little_endian_write16(inode, INODE_GID, vnode->gid);
    little_endian_write16(inode, INODE_GID_HIGH, vnode->gid >> 16);
    little_endian_write32(inode, INODE_SIZE_LOW, (uint32_t)vnode->size);
    little_endian_write32(inode, INODE_SIZE_HIGH, (uint32_t)(vnode->size >> 32));
    little_endian_write32(inode, INODE_MODIFICATION_TIME, (uint32_t)vnode->modification_time);
    little_endian_write32(inode, INODE_CHANGE_TIME, current_time());
    little_endian_write32(inode, INODE_DELETION_TIME, node->deletion_time);
    little_endian_write16(inode, INODE_LINKS, vnode->link_count);
    little_endian_write32(inode, INODE_BLOCKS_LOW, (uint32_t)node->block_total);
    little_endian_write16(inode, INODE_BLOCKS_HIGH, (uint32_t)(node->block_total >> 32));
    little_endian_write32(inode, INODE_FLAGS, node->flags);
    little_endian_write32(inode, INODE_XATTR_BLOCK_LOW, (uint32_t)node->extended_attribute_block);
    little_endian_write16(inode, INODE_XATTR_BLOCK_HIGH, (uint32_t)(node->extended_attribute_block >> 32));
    memory_copy(inode + INODE_BLOCK, node->block_map, INODE_BLOCK_BYTES);
    inode_checksum_update(filesystem, node->checksum_seed, inode);
    return 0;
}

/* ── Vnode cache ─────────────────────────────────────────────────────── */

/* Copies the on-disk inode into the node; the cache link, mount, references and orphan flag stay as they are. */
static void node_load_inode(ext2_node_t *node, const uint8_t *inode) {
    ext2_filesystem_t *filesystem = node->filesystem;
    vnode_t *vnode = &node->vnode;
    uint16_t mode = little_endian_read16(inode, INODE_MODE);
    vnode->type              = mode & VFS_TYPE_MASK;
    vnode->permissions       = mode & 07777;
    vnode->flags |= VNODE_FLAG_MODE_SET;
    vnode->link_count        = little_endian_read16(inode, INODE_LINKS);
    vnode->size              = little_endian_read32(inode, INODE_SIZE_LOW) | (uint64_t)little_endian_read32(inode, INODE_SIZE_HIGH) << 32;
    vnode->uid               = little_endian_read16(inode, INODE_UID) | (uint32_t)little_endian_read16(inode, INODE_UID_HIGH) << 16;
    vnode->gid               = little_endian_read16(inode, INODE_GID) | (uint32_t)little_endian_read16(inode, INODE_GID_HIGH) << 16;
    vnode->modification_time = little_endian_read32(inode, INODE_MODIFICATION_TIME);
    node->flags         = little_endian_read32(inode, INODE_FLAGS);
    node->checksum_seed = inode_checksum_seed(filesystem, (uint32_t)vnode->inode_number, little_endian_read32(inode, INODE_GENERATION));
    node->deletion_time = little_endian_read32(inode, INODE_DELETION_TIME);
    node->block_total   = little_endian_read32(inode, INODE_BLOCKS_LOW) | (uint64_t)little_endian_read16(inode, INODE_BLOCKS_HIGH) << 32;
    node->extended_attribute_block = little_endian_read32(inode, INODE_XATTR_BLOCK_LOW) |
                                     (uint64_t)little_endian_read16(inode, INODE_XATTR_BLOCK_HIGH) << 32;
    memory_copy(node->block_map, inode + INODE_BLOCK, INODE_BLOCK_BYTES);
}

static ext2_node_t *node_from_inode(ext2_filesystem_t *filesystem, uint32_t inode_number, const uint8_t *inode) {
    ext2_node_t *node = kmalloc(sizeof(ext2_node_t));
    if (!node) return NULL;
    *node = (ext2_node_t){0};
    node->vnode = (vnode_t){ .inode_number = inode_number, .ops = &ext2_ops, .private = node };
    node->filesystem = filesystem;
    node->touched_operation = filesystem->operation_sequence;
    node_load_inode(node, inode);
    return node;
}

static ext2_node_t *node_from_link(node_hash_link_t *link) {
    return link ? (ext2_node_t *)((uint8_t *)link - offsetof(ext2_node_t, hash_link)) : NULL;
}

static void node_cache_insert(ext2_node_t *node) {
    node_hash_insert(&node->filesystem->nodes, &node->hash_link, node->vnode.inode_number);
}

static ext2_node_t *node_cached(const ext2_filesystem_t *filesystem, uint32_t inode_number) {
    return node_from_link(node_hash_find(&filesystem->nodes, inode_number));
}

static int node_get(ext2_filesystem_t *filesystem, uint32_t inode_number, struct mount *mount, ext2_node_t **out) {
    ext2_node_t *cached = node_cached(filesystem, inode_number);
    if (cached) {
        if (!cached->vnode.mount) cached->vnode.mount = mount;
        cached->touched_operation = filesystem->operation_sequence;
        *out = cached;
        return 0;
    }
    uint8_t *inode = kmalloc(filesystem->inode_size);
    if (!inode) return VFS_ERROR_NO_MEMORY;
    int result = inode_read(filesystem, inode_number, inode);
    ext2_node_t *node = result == 0 ? node_from_inode(filesystem, inode_number, inode) : NULL;
    kfree(inode);
    if (result < 0) return result;
    if (!node) return VFS_ERROR_NO_MEMORY;
    node->vnode.mount = mount;
    node_cache_insert(node);
    *out = node;
    return 0;
}

/* A node that a failed operation left cached for a now free inode is reused, so no inode ever has two nodes. */
static ext2_node_t *node_cache_fresh(ext2_filesystem_t *filesystem, uint32_t inode_number, const uint8_t *inode) {
    ext2_node_t *node = node_cached(filesystem, inode_number);
    if (node) {
        node_load_inode(node, inode);
        node->orphan = 0;
        node->touched_operation = filesystem->operation_sequence;
        return node;
    }
    node = node_from_inode(filesystem, inode_number, inode);
    if (node) node_cache_insert(node);
    return node;
}

static void node_forget(ext2_node_t *node) {
    node_hash_remove(&node->filesystem->nodes, &node->hash_link);
    kfree(node);
}

static uint32_t node_block_units(const ext2_node_t *node) {
    return (node->flags & INODE_FLAG_HUGE_FILE) ? 1 : node->filesystem->block_units;
}

/* ── Logical → physical block mapping ────────────────────────────────── */

static uint8_t *extent_entry(uint8_t *header, uint32_t index) { return header + EXTENT_HEADER_SIZE + index * EXTENT_ENTRY_SIZE; }
static uint64_t extent_start(const uint8_t *extent) {
    return (uint64_t)little_endian_read16(extent, EXTENT_START_HIGH) << 32 | little_endian_read32(extent, EXTENT_START_LOW);
}
static void extent_set_start(uint8_t *extent, uint64_t physical) {
    little_endian_write16(extent, EXTENT_START_HIGH, (uint32_t)(physical >> 32));
    little_endian_write32(extent, EXTENT_START_LOW, (uint32_t)physical);
}
static int extent_uninitialized(const uint8_t *extent) { return little_endian_read16(extent, EXTENT_LENGTH) > EXTENT_INITIALIZED_MAXIMUM; }
static uint32_t extent_length(const uint8_t *extent) {
    uint32_t length = little_endian_read16(extent, EXTENT_LENGTH);
    return length > EXTENT_INITIALIZED_MAXIMUM ? length - EXTENT_INITIALIZED_MAXIMUM : length;
}
static void extent_set_length(uint8_t *extent, uint32_t length, int uninitialized) {
    little_endian_write16(extent, EXTENT_LENGTH, uninitialized ? length + EXTENT_INITIALIZED_MAXIMUM : length);
}
static uint64_t index_child(const uint8_t *index) {
    return (uint64_t)little_endian_read16(index, INDEX_CHILD_HIGH) << 32 | little_endian_read32(index, INDEX_CHILD_LOW);
}
static void index_set_child(uint8_t *index, uint64_t block) {
    little_endian_write32(index, INDEX_CHILD_LOW, (uint32_t)block);
    little_endian_write16(index, INDEX_CHILD_HIGH, (uint32_t)(block >> 32));
    little_endian_write16(index, INDEX_CHILD_HIGH + 2, 0);
}
static uint32_t extent_block_capacity(const ext2_filesystem_t *filesystem) {
    return (filesystem->block_size - EXTENT_HEADER_SIZE) / EXTENT_ENTRY_SIZE;
}
static void extent_header_initialize(uint8_t *header, uint32_t maximum, uint32_t depth) {
    little_endian_write16(header, 0, EXTENT_MAGIC);
    little_endian_write16(header, EXTENT_HEADER_ENTRIES, 0);
    little_endian_write16(header, EXTENT_HEADER_MAXIMUM, maximum);
    little_endian_write16(header, EXTENT_HEADER_DEPTH, depth);
    little_endian_write32(header, EXTENT_HEADER_SIZE - 4, 0);
}

/* Entries must be sorted without overlap; extents and child blocks must lie inside the volume (Linux ext4_valid_extent_entries). */
static int extent_entries_valid(const ext2_filesystem_t *filesystem, const uint8_t *header, uint32_t entries, uint32_t depth) {
    uint64_t next_free = 0;
    for (uint32_t index = 0; index < entries; index++) {
        const uint8_t *entry = header + EXTENT_HEADER_SIZE + index * EXTENT_ENTRY_SIZE;
        uint64_t first = little_endian_read32(entry, 0);
        if (first < next_free) return 0;
        if (depth) {
            if (!block_valid(filesystem, index_child(entry))) return 0;
            next_free = first + 1;
            continue;
        }
        uint32_t length = extent_length(entry);
        if (!length || first + length > (uint64_t)UINT32_MAX + 1 || !range_valid(filesystem, extent_start(entry), length)) return 0;
        next_free = first + length;
    }
    return 1;
}

/* Linux ext4_ext_check: magic, entry counts against the space, depth (expected below the root), then every entry. */
static int extent_node_valid(const ext2_filesystem_t *filesystem, const uint8_t *header, uint32_t capacity, int expected_depth) {
    uint32_t entries = little_endian_read16(header, EXTENT_HEADER_ENTRIES), maximum = little_endian_read16(header, EXTENT_HEADER_MAXIMUM);
    uint32_t depth = little_endian_read16(header, EXTENT_HEADER_DEPTH);
    if (little_endian_read16(header, 0) != EXTENT_MAGIC || !maximum || maximum > capacity || entries > maximum || depth > EXTENT_MAXIMUM_DEPTH)
        return 0;
    if ((expected_depth >= 0 && (int)depth != expected_depth) || (depth && !entries)) return 0;
    return extent_entries_valid(filesystem, header, entries, depth);
}

/* Every extent path starts here, so a crafted root never reaches the code that walks or rewrites it. */
static int extent_root_check(ext2_node_t *node) {
    if (extent_node_valid(node->filesystem, node->block_map, EXTENT_ROOT_ENTRIES, -1)) return 0;
    return filesystem_corrupt(node->filesystem, "bad extent tree root");
}

static void extent_block_checksum_update(const ext2_node_t *node, uint8_t *block) {
    if (!node->filesystem->metadata_checksums) return;
    uint32_t tail = EXTENT_HEADER_SIZE + EXTENT_ENTRY_SIZE * little_endian_read16(block, EXTENT_HEADER_MAXIMUM);
    little_endian_write32(block, tail, crc32c_update(node->checksum_seed, block, tail));
}

/* Index of the last entry whose first logical block is at most logical, or -1: entries are sorted. */
static int32_t extent_search(uint8_t *header, uint64_t logical) {
    int32_t low = 0, high = (int32_t)little_endian_read16(header, EXTENT_HEADER_ENTRIES) - 1, found = -1;
    while (low <= high) {
        int32_t middle = low + (high - low) / 2;
        if (little_endian_read32(extent_entry(header, (uint32_t)middle), 0) <= logical) { found = middle; low = middle + 1; }
        else high = middle - 1;
    }
    return found;
}

/* A hole reports its length up to the next mapped block, so writers can allocate it as one run. */
static int extent_lookup(ext2_node_t *node, uint64_t logical, block_mapping_t *mapping) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint8_t *header = node->block_map, *block = NULL;
    int result = extent_root_check(node);
    if (result < 0) return result;
    int depth = little_endian_read16(header, EXTENT_HEADER_DEPTH);
    uint64_t hole_end = (uint64_t)UINT32_MAX + 1;
    for (;;) {
        uint32_t entries = little_endian_read16(header, EXTENT_HEADER_ENTRIES);
        int32_t index = extent_search(header, logical);
        if ((uint32_t)(index + 1) < entries && little_endian_read32(extent_entry(header, (uint32_t)(index + 1)), 0) < hole_end)
            hole_end = little_endian_read32(extent_entry(header, (uint32_t)(index + 1)), 0);
        if (depth == 0) {
            uint8_t *extent = index >= 0 ? extent_entry(header, (uint32_t)index) : NULL;
            uint64_t first = extent ? little_endian_read32(extent, 0) : 0, length = extent ? extent_length(extent) : 0;
            if (extent && logical < first + length) {
                mapping->physical = extent_start(extent) + (logical - first);
                mapping->count = first + length - logical;
                mapping->uninitialized = extent_uninitialized(extent);
            } else if (logical < hole_end) {
                mapping->count = hole_end - logical;
            }
            break;
        }
        if (index < 0) { mapping->count = hole_end - logical; break; }
        if (!block && !(block = kmalloc(filesystem->block_size))) { result = VFS_ERROR_NO_MEMORY; break; }
        if ((result = metadata_read(filesystem, index_child(extent_entry(header, (uint32_t)index)), block)) < 0) break;
        if (!extent_node_valid(filesystem, block, extent_block_capacity(filesystem), --depth)) {
            result = filesystem_corrupt(filesystem, "bad extent tree block");
            break;
        }
        header = block;
    }
    kfree(block);
    return result;
}

static int indirect_lookup(ext2_node_t *node, uint64_t logical, block_mapping_t *mapping) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint64_t pointers = filesystem->block_size / sizeof(uint32_t);
    uint64_t block;
    int levels = 0;
    if (logical < DIRECT_BLOCKS) {
        block = little_endian_read32(node->block_map, (uint32_t)logical * 4);
    } else {
        logical -= DIRECT_BLOCKS;
        uint64_t span = pointers;
        while (levels < INDIRECT_LEVELS && logical >= span) { logical -= span; span *= pointers; levels++; }
        if (levels == INDIRECT_LEVELS) return 0;
        block = little_endian_read32(node->block_map, (uint32_t)(INDIRECT_SLOT + levels) * 4);
        for (int level = levels; level >= 0 && block; level--) {
            if (!block_valid(filesystem, block)) return filesystem_corrupt(filesystem, "indirect block outside the volume");
            span /= pointers;
            int result = metadata_read(filesystem, block, filesystem->scratch);
            if (result < 0) return result;
            block = little_endian_read32(filesystem->scratch, (uint32_t)((logical / span) % pointers) * 4);
        }
    }
    if (block && !block_valid(filesystem, block)) return filesystem_corrupt(filesystem, "data block outside the volume");
    mapping->physical = block;
    return 0;
}

static int map_block(ext2_node_t *node, uint64_t logical, block_mapping_t *mapping) {
    *mapping = (block_mapping_t){ 0, 1, 0 };
    return (node->flags & INODE_FLAG_EXTENTS) ? extent_lookup(node, logical, mapping) : indirect_lookup(node, logical, mapping);
}

/* ── Block and inode allocation ──────────────────────────────────────── */

static uint32_t blocks_in_group(const ext2_filesystem_t *filesystem, uint32_t group) {
    uint64_t remaining = filesystem->block_count - filesystem->first_data_block - (uint64_t)group * filesystem->blocks_per_group;
    return remaining < filesystem->blocks_per_group ? (uint32_t)remaining : filesystem->blocks_per_group;
}

#define BITS_PER_WORD                64

/* First bit at or after start and before limit that is set (or clear); limit when none. Reads whole words. */
static uint32_t bitmap_next(const uint8_t *bitmap, uint32_t start, uint32_t limit, int set) {
    for (uint32_t bit = start; bit < limit; bit = (bit & ~(uint32_t)(BITS_PER_WORD - 1)) + BITS_PER_WORD) {
        uint64_t word = little_endian_read64(bitmap, bit / BITS_PER_WORD * sizeof(uint64_t));
        if (!set) word = ~word;
        word &= UINT64_MAX << (bit % BITS_PER_WORD);
        if (!word) continue;
        uint32_t found = (bit & ~(uint32_t)(BITS_PER_WORD - 1)) + (uint32_t)__builtin_ctzll(word);
        return found < limit ? found : limit;
    }
    return limit;
}

static void bitmap_assign(uint8_t *bitmap, uint32_t first, uint32_t count, int set) {
    for (uint32_t bit = first; bit < first + count;) {
        if (bit % BITS_PER_BYTE == 0 && first + count - bit >= BITS_PER_BYTE) {
            bitmap[bit / BITS_PER_BYTE] = set ? 0xFF : 0;
            bit += BITS_PER_BYTE;
            continue;
        }
        uint8_t mask = (uint8_t)(1u << (bit % BITS_PER_BYTE));
        bitmap[bit / BITS_PER_BYTE] = set ? bitmap[bit / BITS_PER_BYTE] | mask : bitmap[bit / BITS_PER_BYTE] & (uint8_t)~mask;
        bit++;
    }
}

static uint64_t group_first_block(const ext2_filesystem_t *filesystem, uint32_t group) {
    return filesystem->first_data_block + (uint64_t)group * filesystem->blocks_per_group;
}

static void bitmap_set(uint8_t *bitmap, uint64_t bit) { bitmap[bit / BITS_PER_BYTE] |= (uint8_t)(1u << (bit % BITS_PER_BYTE)); }

static uint32_t bitmap_clear_count(const uint8_t *bitmap, uint32_t bits) {
    uint32_t clear = 0;
    for (uint32_t bit = 0; bit < bits; bit++) clear += !(bitmap[bit / BITS_PER_BYTE] & (1u << (bit % BITS_PER_BYTE)));
    return clear;
}

static void block_bitmap_checksum_update(const ext2_filesystem_t *filesystem, uint8_t *descriptor, const uint8_t *bitmap) {
    bitmap_checksum_update(filesystem, descriptor, bitmap, filesystem->blocks_per_group / BITS_PER_BYTE,
                           DESCRIPTOR_BLOCK_BITMAP_CHECKSUM_LOW, DESCRIPTOR_BLOCK_BITMAP_CHECKSUM_HIGH);
}

static void inode_bitmap_checksum_update(const ext2_filesystem_t *filesystem, uint8_t *descriptor, const uint8_t *bitmap) {
    bitmap_checksum_update(filesystem, descriptor, bitmap, filesystem->inodes_per_group / BITS_PER_BYTE,
                           DESCRIPTOR_INODE_BITMAP_CHECKSUM_LOW, DESCRIPTOR_INODE_BITMAP_CHECKSUM_HIGH);
}

/* The lazy-init flags mean something only with group descriptor checksums (writable volumes: metadata_csum). */
static int group_uninitialized(const ext2_filesystem_t *filesystem, const uint8_t *descriptor, uint16_t flag) {
    return filesystem->metadata_checksums && (little_endian_read16(descriptor, DESCRIPTOR_FLAGS) & flag);
}

static int power_of(uint32_t value, uint32_t base) {
    while (value > 1 && value % base == 0) value /= base;
    return value == 1;
}

/* Linux ext4_bg_has_super. */
static int group_has_superblock(const ext2_filesystem_t *filesystem, uint32_t group) {
    if (group == 0) return 1;
    if (filesystem->compatible_features & COMPATIBLE_SPARSE_SUPER2)
        return group == filesystem->backup_groups[0] || group == filesystem->backup_groups[1];
    if (group == 1 || !(filesystem->read_only_features & READ_ONLY_SPARSE_SUPER)) return 1;
    return (group & 1) && (power_of(group, 3) || power_of(group, 5) || power_of(group, 7));
}

/* Sets the bits of the blocks of [first, first + count) that lie inside the group. */
typedef struct {
    uint64_t start;
    uint64_t size;
    uint8_t *bitmap;
} group_bitmap_t;

static void bitmap_mark_blocks(const group_bitmap_t *group, uint64_t first, uint64_t count) {
    for (uint64_t block = first; block - first < count; block++)
        if (block >= group->start && block - group->start < group->size) bitmap_set(group->bitmap, block - group->start);
}

/* Linux ext4_init_block_bitmap: superblock and descriptor backups, the group's own bitmaps and inode table, padding. */
static int block_bitmap_build(ext2_filesystem_t *filesystem, uint32_t group, const uint8_t *descriptor, uint8_t *bitmap) {
    uint32_t size = blocks_in_group(filesystem, group), base = 0;
    if (group_has_superblock(filesystem, group)) base = 1 + filesystem->descriptor_blocks + filesystem->reserved_descriptor_blocks;
    if (base >= size) return filesystem_corrupt(filesystem, "group too small for its metadata");
    for (uint32_t bit = 0; bit < base; bit++) bitmap_set(bitmap, bit);
    const group_bitmap_t range = { group_first_block(filesystem, group), size, bitmap };
    bitmap_mark_blocks(&range, descriptor_block(filesystem, descriptor, DESCRIPTOR_BLOCK_BITMAP_LOW, DESCRIPTOR_BLOCK_BITMAP_HIGH), 1);
    bitmap_mark_blocks(&range, descriptor_block(filesystem, descriptor, DESCRIPTOR_INODE_BITMAP_LOW, DESCRIPTOR_INODE_BITMAP_HIGH), 1);
    bitmap_mark_blocks(&range, descriptor_block(filesystem, descriptor, DESCRIPTOR_INODE_TABLE_LOW, DESCRIPTOR_INODE_TABLE_HIGH),
                       filesystem->inode_table_blocks);
    for (uint32_t bit = size; bit < filesystem->block_size * BITS_PER_BYTE; bit++) bitmap_set(bitmap, bit);
    return 0;
}

/* Pins the group's block bitmap; a BLOCK_UNINIT group gets it built, its free count reset and the flag cleared, as on Linux. */
static int block_bitmap_load(ext2_filesystem_t *filesystem, uint32_t group, uint8_t **bitmap) {
    uint8_t descriptor[DESCRIPTOR_SIZE_64BIT], *modified = NULL;
    descriptor_read(filesystem, group, descriptor);
    uint64_t bitmap_block = descriptor_block(filesystem, descriptor, DESCRIPTOR_BLOCK_BITMAP_LOW, DESCRIPTOR_BLOCK_BITMAP_HIGH);
    if (!block_valid(filesystem, bitmap_block)) return filesystem_corrupt(filesystem, "block bitmap outside the volume");
    if (!group_uninitialized(filesystem, descriptor, GROUP_BLOCKS_UNINITIALIZED)) return metadata_modify(filesystem, bitmap_block, bitmap);
    if (!group) return filesystem_corrupt(filesystem, "block bitmap of group 0 marked uninitialized");
    int result;
    if ((result = metadata_create(filesystem, bitmap_block, bitmap)) < 0 ||
        (result = block_bitmap_build(filesystem, group, descriptor, *bitmap)) < 0 ||
        (result = descriptor_modify(filesystem, group, &modified)) < 0) return result;
    little_endian_write16(modified, DESCRIPTOR_FLAGS, little_endian_read16(modified, DESCRIPTOR_FLAGS) & ~(uint32_t)GROUP_BLOCKS_UNINITIALIZED);
    descriptor_count_set(filesystem, modified, DESCRIPTOR_FREE_BLOCKS_LOW, DESCRIPTOR_FREE_BLOCKS_HIGH,
                         bitmap_clear_count(*bitmap, blocks_in_group(filesystem, group)));
    block_bitmap_checksum_update(filesystem, modified, *bitmap);
    descriptor_checksum_update(filesystem, group, modified);
    return 0;
}

/* Takes up to wanted free blocks in a row at the first free block from goal on, through every group and back. */
static int blocks_allocate(ext2_filesystem_t *filesystem, uint64_t goal, uint64_t wanted, block_run_t *run) {
    if (goal < filesystem->first_data_block || goal >= filesystem->block_count) goal = filesystem->first_data_block;
    uint32_t first_group = (uint32_t)((goal - filesystem->first_data_block) / filesystem->blocks_per_group);
    uint32_t start = (uint32_t)((goal - filesystem->first_data_block) % filesystem->blocks_per_group);
    for (uint32_t step = 0; step <= filesystem->group_count; step++, start = 0) {
        uint32_t group = (first_group + step) % filesystem->group_count;
        uint8_t descriptor[DESCRIPTOR_SIZE_64BIT], *bitmap = NULL, *modified = NULL;
        descriptor_read(filesystem, group, descriptor);
        uint32_t free_blocks = descriptor_count(filesystem, descriptor, DESCRIPTOR_FREE_BLOCKS_LOW, DESCRIPTOR_FREE_BLOCKS_HIGH);
        if (!free_blocks) continue;
        int result = block_bitmap_load(filesystem, group, &bitmap);
        if (result < 0) return result;
        uint32_t limit = blocks_in_group(filesystem, group), bit = bitmap_next(bitmap, start, limit, 0);
        if (bit == limit) continue;
        uint32_t end = bitmap_next(bitmap, bit, wanted < limit - bit ? bit + (uint32_t)wanted : limit, 1);
        if ((result = descriptor_modify(filesystem, group, &modified)) < 0) return result;
        bitmap_assign(bitmap, bit, end - bit, 1);
        free_blocks = descriptor_count(filesystem, modified, DESCRIPTOR_FREE_BLOCKS_LOW, DESCRIPTOR_FREE_BLOCKS_HIGH);
        if (free_blocks < end - bit) return filesystem_corrupt(filesystem, "group free block count too small");
        descriptor_count_set(filesystem, modified, DESCRIPTOR_FREE_BLOCKS_LOW, DESCRIPTOR_FREE_BLOCKS_HIGH, free_blocks - (end - bit));
        block_bitmap_checksum_update(filesystem, modified, bitmap);
        descriptor_checksum_update(filesystem, group, modified);
        *run = (block_run_t){ group_first_block(filesystem, group) + bit, end - bit };
        return superblock_adjust_free(filesystem, -(int64_t)(end - bit), 0);
    }
    return VFS_ERROR_NO_SPACE;
}

static int blocks_free(ext2_filesystem_t *filesystem, uint64_t first, uint64_t count) {
    if (count && !range_valid(filesystem, first, count)) return filesystem_corrupt(filesystem, "freeing blocks outside the volume");
    if (transaction_forget_range(filesystem, first, count) < 0) return VFS_ERROR_NO_MEMORY;
    cache_drop_range(filesystem, first, count);
    filesystem->transaction_freed = 1;
    while (count) {
        uint32_t group = (uint32_t)((first - filesystem->first_data_block) / filesystem->blocks_per_group);
        uint32_t bit = (uint32_t)((first - filesystem->first_data_block) % filesystem->blocks_per_group);
        uint32_t run = filesystem->blocks_per_group - bit;
        if (run > count) run = (uint32_t)count;
        uint8_t *bitmap = NULL, *modified = NULL;
        int result = block_bitmap_load(filesystem, group, &bitmap);
        if (result < 0) return result;
        if (bitmap_next(bitmap, bit, bit + run, 0) != bit + run) return filesystem_corrupt(filesystem, "freeing a block that is already free");
        bitmap_assign(bitmap, bit, run, 0);
        uint32_t freed = run;
        if ((result = descriptor_modify(filesystem, group, &modified)) < 0) return result;
        descriptor_count_set(filesystem, modified, DESCRIPTOR_FREE_BLOCKS_LOW, DESCRIPTOR_FREE_BLOCKS_HIGH,
                             descriptor_count(filesystem, modified, DESCRIPTOR_FREE_BLOCKS_LOW, DESCRIPTOR_FREE_BLOCKS_HIGH) + freed);
        block_bitmap_checksum_update(filesystem, modified, bitmap);
        descriptor_checksum_update(filesystem, group, modified);
        if ((result = superblock_adjust_free(filesystem, freed, 0)) < 0) return result;
        first += run;
        count -= run;
    }
    return 0;
}

/* Pins the group's inode bitmap; an INODE_UNINIT group starts from an empty one (Linux ext4_read_inode_bitmap). */
static int inode_bitmap_load(ext2_filesystem_t *filesystem, uint32_t group, const uint8_t *descriptor, uint8_t **bitmap) {
    uint64_t bitmap_block = descriptor_block(filesystem, descriptor, DESCRIPTOR_INODE_BITMAP_LOW, DESCRIPTOR_INODE_BITMAP_HIGH);
    if (!block_valid(filesystem, bitmap_block)) return filesystem_corrupt(filesystem, "inode bitmap outside the volume");
    if (!group_uninitialized(filesystem, descriptor, GROUP_INODES_UNINITIALIZED)) return metadata_modify(filesystem, bitmap_block, bitmap);
    if (!group) return filesystem_corrupt(filesystem, "inode bitmap of group 0 marked uninitialized");
    int result = metadata_create(filesystem, bitmap_block, bitmap);
    for (uint32_t bit = filesystem->inodes_per_group; result == 0 && bit < filesystem->block_size * BITS_PER_BYTE; bit++)
        bitmap_set(*bitmap, bit);
    return result;
}

static int64_t inode_bitmap_find_clear(const ext2_filesystem_t *filesystem, uint32_t group, const uint8_t *bitmap) {
    uint64_t group_first = (uint64_t)group * filesystem->inodes_per_group + 1;
    uint32_t start = group_first < filesystem->first_inode ? (uint32_t)(filesystem->first_inode - group_first) : 0;
    uint32_t limit = filesystem->inodes_per_group;
    if (group_first + limit - 1 > filesystem->inode_count) limit = (uint32_t)(filesystem->inode_count - group_first + 1);
    uint32_t index = start < limit ? bitmap_next(bitmap, start, limit, 0) : limit;
    return index < limit ? (int64_t)index : -1;
}

static int descriptor_directories_adjust(ext2_filesystem_t *filesystem, uint32_t group, int32_t change) {
    uint8_t *modified = NULL;
    int result = descriptor_modify(filesystem, group, &modified);
    if (result < 0) return result;
    descriptor_count_set(filesystem, modified, DESCRIPTOR_USED_DIRECTORIES_LOW, DESCRIPTOR_USED_DIRECTORIES_HIGH,
        descriptor_count(filesystem, modified, DESCRIPTOR_USED_DIRECTORIES_LOW, DESCRIPTOR_USED_DIRECTORIES_HIGH) + (uint32_t)change);
    descriptor_checksum_update(filesystem, group, modified);
    return 0;
}

/* Linux __ext4_new_inode: a lazy group gets its block bitmap built, INODE_UNINIT cleared and itable_unused moved past the inode. */
static int inode_group_claim(ext2_filesystem_t *filesystem, uint32_t group, uint32_t index, const uint8_t *bitmap) {
    uint8_t *modified = NULL, *block_bitmap = NULL;
    int result = block_bitmap_load(filesystem, group, &block_bitmap);
    if (result == 0) result = descriptor_modify(filesystem, group, &modified);
    if (result < 0) return result;
    uint32_t inodes = filesystem->inodes_per_group;
    uint32_t used = inodes - descriptor_count(filesystem, modified, DESCRIPTOR_UNUSED_INODES_LOW, DESCRIPTOR_UNUSED_INODES_HIGH);
    if (group_uninitialized(filesystem, modified, GROUP_INODES_UNINITIALIZED)) {
        little_endian_write16(modified, DESCRIPTOR_FLAGS, little_endian_read16(modified, DESCRIPTOR_FLAGS) & ~(uint32_t)GROUP_INODES_UNINITIALIZED);
        used = 0;
    }
    if (filesystem->metadata_checksums && index + 1 > used)
        descriptor_count_set(filesystem, modified, DESCRIPTOR_UNUSED_INODES_LOW, DESCRIPTOR_UNUSED_INODES_HIGH, inodes - index - 1);
    descriptor_count_set(filesystem, modified, DESCRIPTOR_FREE_INODES_LOW, DESCRIPTOR_FREE_INODES_HIGH,
        descriptor_count(filesystem, modified, DESCRIPTOR_FREE_INODES_LOW, DESCRIPTOR_FREE_INODES_HIGH) - 1);
    inode_bitmap_checksum_update(filesystem, modified, bitmap);
    descriptor_checksum_update(filesystem, group, modified);
    return 0;
}

static int inode_allocate(ext2_filesystem_t *filesystem, uint32_t preferred_group, int directory, uint32_t *inode_number) {
    for (uint32_t step = 0; step < filesystem->group_count; step++) {
        uint32_t group = (preferred_group + step) % filesystem->group_count;
        uint8_t descriptor[DESCRIPTOR_SIZE_64BIT], *bitmap = NULL;
        descriptor_read(filesystem, group, descriptor);
        if (!descriptor_count(filesystem, descriptor, DESCRIPTOR_FREE_INODES_LOW, DESCRIPTOR_FREE_INODES_HIGH)) continue;
        int result;
        if ((result = inode_bitmap_load(filesystem, group, descriptor, &bitmap)) < 0) return result;
        int64_t index = inode_bitmap_find_clear(filesystem, group, bitmap);
        if (index < 0) continue;
        bitmap_set(bitmap, (uint64_t)index);
        if ((result = inode_group_claim(filesystem, group, (uint32_t)index, bitmap)) < 0) return result;
        if (directory && (result = descriptor_directories_adjust(filesystem, group, 1)) < 0) return result;
        *inode_number = group * filesystem->inodes_per_group + (uint32_t)index + 1;
        return superblock_adjust_free(filesystem, 0, -1);
    }
    return VFS_ERROR_NO_SPACE;
}

static int inode_free(ext2_filesystem_t *filesystem, uint32_t inode_number, int directory) {
    uint32_t group = (inode_number - 1) / filesystem->inodes_per_group;
    uint32_t index = (inode_number - 1) % filesystem->inodes_per_group;
    uint8_t descriptor[DESCRIPTOR_SIZE_64BIT], *bitmap = NULL, *modified = NULL;
    descriptor_read(filesystem, group, descriptor);
    int result = inode_bitmap_load(filesystem, group, descriptor, &bitmap);
    if (result < 0) return result;
    uint8_t mask = (uint8_t)(1u << (index % BITS_PER_BYTE));
    if (!(bitmap[index / BITS_PER_BYTE] & mask)) return filesystem_corrupt(filesystem, "freeing an inode that is already free");
    bitmap[index / BITS_PER_BYTE] &= (uint8_t)~mask;
    if (directory && (result = descriptor_directories_adjust(filesystem, group, -1)) < 0) return result;
    if ((result = descriptor_modify(filesystem, group, &modified)) < 0) return result;
    descriptor_count_set(filesystem, modified, DESCRIPTOR_FREE_INODES_LOW, DESCRIPTOR_FREE_INODES_HIGH,
        descriptor_count(filesystem, modified, DESCRIPTOR_FREE_INODES_LOW, DESCRIPTOR_FREE_INODES_HIGH) + 1);
    inode_bitmap_checksum_update(filesystem, modified, bitmap);
    descriptor_checksum_update(filesystem, group, modified);
    return superblock_adjust_free(filesystem, 0, 1);
}

static uint64_t node_group_start(const ext2_node_t *node) {
    const ext2_filesystem_t *filesystem = node->filesystem;
    return group_first_block(filesystem, (uint32_t)((node->vnode.inode_number - 1) / filesystem->inodes_per_group));
}

static int node_blocks_allocate(ext2_node_t *node, uint64_t goal, uint64_t wanted, block_run_t *run) {
    int result = blocks_allocate(node->filesystem, goal ? goal : node_group_start(node), wanted, run);
    if (result == 0) node->block_total += run->count * node_block_units(node);
    return result;
}

static int node_block_allocate(ext2_node_t *node, uint64_t goal, uint64_t *allocated) {
    block_run_t run;
    int result = node_blocks_allocate(node, goal, 1, &run);
    if (result == 0) *allocated = run.first;
    return result;
}

static int node_blocks_free(ext2_node_t *node, uint64_t first, uint64_t count) {
    int result = blocks_free(node->filesystem, first, count);
    if (result == 0) node->block_total -= count * node_block_units(node);
    return result;
}

/* ── Extent tree changes (depth 0 and 1 grow; deeper trees stay readable and can shrink) ── */

static int extent_leaf_find(ext2_node_t *node, uint64_t logical, extent_leaf_t *leaf) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint8_t *root = node->block_map;
    int result = extent_root_check(node);
    if (result < 0) return result;
    uint32_t depth = little_endian_read16(root, EXTENT_HEADER_DEPTH), entries = little_endian_read16(root, EXTENT_HEADER_ENTRIES);
    *leaf = (extent_leaf_t){ root, 0, NULL };
    if (depth == 0) return 0;
    if (depth > 1) return VFS_ERROR_NO_SPACE;
    if (!entries) return filesystem_corrupt(filesystem, "empty extent index");
    uint8_t *chosen = extent_entry(root, 0);
    for (uint32_t index = 1; index < entries; index++)
        if (little_endian_read32(extent_entry(root, index), 0) <= logical) chosen = extent_entry(root, index);
    uint64_t child = index_child(chosen);
    if ((result = metadata_modify(filesystem, child, &leaf->header)) < 0) return result;
    if (!extent_node_valid(filesystem, leaf->header, extent_block_capacity(filesystem), 0))
        return filesystem_corrupt(filesystem, "bad extent tree block");
    leaf->block = child;
    leaf->index = chosen;
    return 0;
}

static void extent_leaf_store(ext2_node_t *node, extent_leaf_t *leaf) {
    if (leaf->block) extent_block_checksum_update(node, leaf->header);
}

/* Makes room in a full leaf: the root moves into a new leaf block, or a leaf splits (appends start an empty leaf). */
static int extent_make_room(ext2_node_t *node, extent_leaf_t *leaf, uint64_t logical) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint8_t *root = node->block_map, *created;
    uint32_t capacity = extent_block_capacity(filesystem);
    if (leaf->block && little_endian_read16(root, EXTENT_HEADER_ENTRIES) >= EXTENT_ROOT_ENTRIES) return VFS_ERROR_NO_SPACE;
    uint64_t block;
    int result = node_block_allocate(node, 0, &block);
    if (result < 0) return result;
    if ((result = metadata_create(filesystem, block, &created)) < 0) {
        node_blocks_free(node, block, 1);
        return result;
    }
    extent_header_initialize(created, capacity, 0);
    uint32_t entries = little_endian_read16(leaf->header, EXTENT_HEADER_ENTRIES);
    if (!leaf->block) {
        memory_copy(extent_entry(created, 0), extent_entry(root, 0), (uint64_t)entries * EXTENT_ENTRY_SIZE);
        little_endian_write16(created, EXTENT_HEADER_ENTRIES, entries);
        extent_header_initialize(root, EXTENT_ROOT_ENTRIES, 1);
        little_endian_write16(root, EXTENT_HEADER_ENTRIES, 1);
        little_endian_write32(extent_entry(root, 0), 0, entries ? little_endian_read32(extent_entry(created, 0), 0) : 0);
        index_set_child(extent_entry(root, 0), block);
        extent_block_checksum_update(node, created);
        return 0;
    }
    uint32_t half = logical > little_endian_read32(extent_entry(leaf->header, entries - 1), 0) ? entries : entries / 2;
    memory_copy(extent_entry(created, 0), extent_entry(leaf->header, half), (uint64_t)(entries - half) * EXTENT_ENTRY_SIZE);
    little_endian_write16(created, EXTENT_HEADER_ENTRIES, entries - half);
    little_endian_write16(leaf->header, EXTENT_HEADER_ENTRIES, half);
    uint32_t root_entries = little_endian_read16(root, EXTENT_HEADER_ENTRIES);
    uint32_t position = (uint32_t)((leaf->index - extent_entry(root, 0)) / EXTENT_ENTRY_SIZE) + 1;
    memory_move(extent_entry(root, position + 1), extent_entry(root, position), (uint64_t)(root_entries - position) * EXTENT_ENTRY_SIZE);
    little_endian_write32(extent_entry(root, position), 0, half == entries ? (uint32_t)logical : little_endian_read32(extent_entry(created, 0), 0));
    index_set_child(extent_entry(root, position), block);
    little_endian_write16(root, EXTENT_HEADER_ENTRIES, root_entries + 1);
    extent_block_checksum_update(node, created);
    extent_leaf_store(node, leaf);
    return 0;
}

/* Maps count blocks from logical (a hole) to physical, merging with a neighbouring extent when they touch. */
static int extent_map_range(ext2_node_t *node, uint64_t logical, uint64_t physical, uint32_t count) {
    for (int attempt = 0; attempt < 2; attempt++) {
        extent_leaf_t leaf;
        int result = extent_leaf_find(node, logical, &leaf);
        if (result < 0) return result;
        uint8_t *header = leaf.header;
        uint32_t entries = little_endian_read16(header, EXTENT_HEADER_ENTRIES), position = (uint32_t)(extent_search(header, logical) + 1);
        if (position > 0) {
            uint8_t *previous = extent_entry(header, position - 1);
            uint32_t length = extent_length(previous);
            if (!extent_uninitialized(previous) && little_endian_read32(previous, 0) + length == logical &&
                extent_start(previous) + length == physical && length + count <= EXTENT_INITIALIZED_MAXIMUM) {
                extent_set_length(previous, length + count, 0);
                extent_leaf_store(node, &leaf);
                return 0;
            }
        }
        if (position < entries) {
            uint8_t *next = extent_entry(header, position);
            uint32_t length = extent_length(next);
            if (!extent_uninitialized(next) && little_endian_read32(next, 0) == logical + count && extent_start(next) == physical + count &&
                length + count <= EXTENT_INITIALIZED_MAXIMUM) {
                little_endian_write32(next, 0, (uint32_t)logical);
                extent_set_start(next, physical);
                extent_set_length(next, length + count, 0);
                if (leaf.index && position == 0 && logical < little_endian_read32(leaf.index, 0)) little_endian_write32(leaf.index, 0, (uint32_t)logical);
                extent_leaf_store(node, &leaf);
                return 0;
            }
        }
        if (entries == little_endian_read16(header, EXTENT_HEADER_MAXIMUM)) {
            if ((result = extent_make_room(node, &leaf, logical)) < 0) return result;
            continue;
        }
        memory_move(extent_entry(header, position + 1), extent_entry(header, position), (uint64_t)(entries - position) * EXTENT_ENTRY_SIZE);
        uint8_t *extent = extent_entry(header, position);
        little_endian_write32(extent, 0, (uint32_t)logical);
        extent_set_length(extent, count, 0);
        extent_set_start(extent, physical);
        little_endian_write16(header, EXTENT_HEADER_ENTRIES, entries + 1);
        if (leaf.index && position == 0 && logical < little_endian_read32(leaf.index, 0)) little_endian_write32(leaf.index, 0, (uint32_t)logical);
        extent_leaf_store(node, &leaf);
        return 0;
    }
    return VFS_ERROR_NO_SPACE;
}

/* Writing into a preallocated (unwritten) extent: zero it on disk, then mark it initialized. */
static int extent_initialize(ext2_node_t *node, uint64_t logical) {
    ext2_filesystem_t *filesystem = node->filesystem;
    extent_leaf_t leaf;
    int result = extent_leaf_find(node, logical, &leaf);
    if (result < 0) return result;
    uint32_t entries = little_endian_read16(leaf.header, EXTENT_HEADER_ENTRIES);
    for (uint32_t index = 0; index < entries; index++) {
        uint8_t *extent = extent_entry(leaf.header, index);
        uint32_t length = extent_length(extent);
        if (logical < little_endian_read32(extent, 0) || logical >= (uint64_t)little_endian_read32(extent, 0) + length) continue;
        uint8_t *zero = kmalloc(filesystem->block_size);
        if (!zero) return VFS_ERROR_NO_MEMORY;
        memory_zero(zero, filesystem->block_size);
        for (uint32_t block = 0; block < length && result == 0; block++)
            result = device_write_blocks(filesystem, extent_start(extent) + block, 1, zero);
        kfree(zero);
        if (result < 0) return result;
        extent_set_length(extent, length, 0);
        extent_leaf_store(node, &leaf);
        return 0;
    }
    return filesystem_corrupt(filesystem, "unwritten extent vanished");
}

static int truncate_batch_full(const ext2_filesystem_t *filesystem) {
    return filesystem->transaction_limit - filesystem->transaction_count < TRUNCATE_RESERVED_SLOTS;
}

/* Frees the extent's blocks beyond the first keep, from the end and one block group per step, so a batch can stop anywhere. */
static int extent_tail_free(ext2_node_t *node, uint8_t *extent, uint32_t keep) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint64_t start = extent_start(extent);
    uint32_t length = extent_length(extent);
    while (length > keep) {
        if (truncate_batch_full(filesystem)) return TRUNCATE_BATCH_FULL;
        uint64_t last = start + length - 1;
        uint64_t in_group = (last - filesystem->first_data_block) % filesystem->blocks_per_group + 1;
        uint32_t piece = length - keep < in_group ? length - keep : (uint32_t)in_group;
        int result = node_blocks_free(node, last + 1 - piece, piece);
        if (result < 0) return result;
        length -= piece;
        if (length) extent_set_length(extent, length, extent_uninitialized(extent));
    }
    return 0;
}

static int extent_node_truncate(ext2_node_t *node, uint8_t *header, uint64_t first);

/* Truncates the child behind the header's last index entry; an emptied child is freed and its entry dropped. */
static int extent_child_truncate(ext2_node_t *node, uint8_t *header, uint64_t first) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint32_t entries = little_endian_read16(header, EXTENT_HEADER_ENTRIES);
    uint64_t child = index_child(extent_entry(header, entries - 1));
    uint8_t *data = NULL;
    if (truncate_batch_full(filesystem)) return TRUNCATE_BATCH_FULL;
    int result = metadata_modify(filesystem, child, &data);
    if (result < 0) return result;
    if (!extent_node_valid(filesystem, data, extent_block_capacity(filesystem), little_endian_read16(header, EXTENT_HEADER_DEPTH) - 1))
        return filesystem_corrupt(filesystem, "bad extent tree block");
    result = extent_node_truncate(node, data, first);
    if (result < 0) return result;
    if (little_endian_read16(data, EXTENT_HEADER_ENTRIES)) {
        extent_block_checksum_update(node, data);
        return result;
    }
    if ((result = node_blocks_free(node, child, 1)) == 0) little_endian_write16(header, EXTENT_HEADER_ENTRIES, entries - 1);
    return result;
}

/* Removes every mapping at or beyond logical block first, last entry first, so stopping on a full batch leaves a valid tree. */
static int extent_node_truncate(ext2_node_t *node, uint8_t *header, uint64_t first) {
    uint32_t depth = little_endian_read16(header, EXTENT_HEADER_DEPTH);
    int result = 0;
    for (uint32_t entries = little_endian_read16(header, EXTENT_HEADER_ENTRIES); entries && result == 0;
         entries = little_endian_read16(header, EXTENT_HEADER_ENTRIES)) {
        uint8_t *entry = extent_entry(header, entries - 1);
        uint64_t key = little_endian_read32(entry, 0);
        if (depth) {
            result = extent_child_truncate(node, header, first);
            if (result == 0 && little_endian_read16(header, EXTENT_HEADER_ENTRIES) == entries) break;
            continue;
        }
        if (key + extent_length(entry) <= first) break;
        uint32_t keep = key >= first ? 0 : (uint32_t)(first - key);
        result = extent_tail_free(node, entry, keep);
        if (result != 0 || keep) break;
        little_endian_write16(header, EXTENT_HEADER_ENTRIES, entries - 1);
    }
    if (!little_endian_read16(header, EXTENT_HEADER_ENTRIES) && header == node->block_map) extent_header_initialize(header, EXTENT_ROOT_ENTRIES, 0);
    return result;
}

/* After a truncate, a single leaf small enough for the inode moves back into it, as e2fsck would suggest. */
static int extent_tree_collapse(ext2_node_t *node) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint8_t *root = node->block_map;
    if (little_endian_read16(root, EXTENT_HEADER_DEPTH) != 1 || little_endian_read16(root, EXTENT_HEADER_ENTRIES) != 1) return 0;
    uint64_t child = index_child(extent_entry(root, 0));
    uint8_t *data = kmalloc(filesystem->block_size);
    if (!data) return VFS_ERROR_NO_MEMORY;
    int result = metadata_read(filesystem, child, data);
    uint32_t entries = little_endian_read16(data, EXTENT_HEADER_ENTRIES);
    if (result == 0 && extent_node_valid(filesystem, data, extent_block_capacity(filesystem), 0) && entries <= EXTENT_ROOT_ENTRIES) {
        extent_header_initialize(root, EXTENT_ROOT_ENTRIES, 0);
        memory_copy(extent_entry(root, 0), extent_entry(data, 0), (uint64_t)entries * EXTENT_ENTRY_SIZE);
        little_endian_write16(root, EXTENT_HEADER_ENTRIES, entries);
        result = node_blocks_free(node, child, 1);
    }
    kfree(data);
    return result;
}

static int indirect_free(ext2_node_t *node, uint64_t block, int level) {
    ext2_filesystem_t *filesystem = node->filesystem;
    if (!block_valid(filesystem, block)) return filesystem_corrupt(filesystem, "indirect block outside the volume");
    if (level > 0) {
        uint8_t *data = kmalloc(filesystem->block_size);
        if (!data) return VFS_ERROR_NO_MEMORY;
        int result = metadata_read(filesystem, block, data);
        for (uint32_t index = 0; index < filesystem->block_size / sizeof(uint32_t) && result == 0; index++)
            if (little_endian_read32(data, index * 4)) result = indirect_free(node, little_endian_read32(data, index * 4), level - 1);
        kfree(data);
        if (result < 0) return result;
    }
    return node_blocks_free(node, block, 1);
}

static int extended_attribute_block_release(ext2_node_t *node) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint64_t block = node->extended_attribute_block;
    if (!block) return 0;
    if (!block_valid(filesystem, block)) return filesystem_corrupt(filesystem, "attribute block outside the volume");
    uint8_t *data = NULL;
    int result = metadata_modify(filesystem, block, &data);
    if (result < 0) return result;
    if (little_endian_read32(data, 0) != XATTR_MAGIC) return filesystem_corrupt(filesystem, "bad attribute block");
    node->extended_attribute_block = 0;
    uint32_t references = little_endian_read32(data, XATTR_REFERENCE_COUNT);
    if (references <= 1) return node_blocks_free(node, block, 1);
    little_endian_write32(data, XATTR_REFERENCE_COUNT, references - 1);
    if (filesystem->metadata_checksums) {
        uint8_t number[8];
        little_endian_write32(number, 0, (uint32_t)block);
        little_endian_write32(number, 4, (uint32_t)(block >> 32));
        uint32_t checksum = crc32c_update(filesystem->checksum_seed, number, sizeof(number));
        checksum = crc32c_update(checksum, data, XATTR_CHECKSUM);
        checksum = crc32c_update(checksum, zero_padding, 4);
        checksum = crc32c_update(checksum, data + XATTR_CHECKSUM + 4, filesystem->block_size - XATTR_CHECKSUM - 4);
        little_endian_write32(data, XATTR_CHECKSUM, checksum);
    }
    node->block_total -= node_block_units(node);
    return 0;
}

static int node_has_blocks(const ext2_node_t *node) {
    uint16_t type = node->vnode.type;
    if (type == VFS_TYPE_LNK) return (node->flags & INODE_FLAG_EXTENTS) || node->vnode.size >= FAST_SYMLINK_MAXIMUM;
    return type == VFS_TYPE_REG || type == VFS_TYPE_DIR;
}

static int node_truncate_blocks(ext2_node_t *node, uint64_t first);

static int node_blocks_release(ext2_node_t *node) {
    int result = 0;
    if (node_has_blocks(node) && (node->flags & INODE_FLAG_EXTENTS)) {
        result = node_truncate_blocks(node, 0);
    } else if (node_has_blocks(node)) {
        for (int slot = 0; slot < DIRECT_BLOCKS + INDIRECT_LEVELS && result == 0; slot++) {
            uint32_t block = little_endian_read32(node->block_map, (uint32_t)slot * 4);
            if (block) result = indirect_free(node, block, slot < DIRECT_BLOCKS ? 0 : slot - DIRECT_BLOCKS + 1);
        }
        if (result == 0) memory_zero(node->block_map, INODE_BLOCK_BYTES);
    }
    return result == 0 ? extended_attribute_block_release(node) : result;
}

/* ── File data ───────────────────────────────────────────────────────── */

static int64_t file_read(ext2_node_t *node, uint8_t *buffer, uint64_t offset, uint64_t length) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint32_t block_size = filesystem->block_size;
    if (offset >= node->vnode.size) return 0;
    if (length > node->vnode.size - offset) length = node->vnode.size - offset;
    uint8_t *partial = NULL;
    uint64_t done = 0;
    int result = 0;
    while (done < length) {
        uint64_t position = offset + done, in_block = position % block_size, chunk = block_size - in_block;
        if (chunk > length - done) chunk = length - done;
        block_mapping_t mapping;
        if ((result = map_block(node, position / block_size, &mapping)) < 0) break;
        if (!mapping.physical || mapping.uninitialized) {
            memory_zero(buffer + done, chunk);
        } else if (in_block == 0 && chunk == block_size) {
            uint64_t blocks = (length - done) / block_size;
            if (blocks > mapping.count) blocks = mapping.count;
            if (blocks > DATA_RUN_MAXIMUM_BLOCKS) blocks = DATA_RUN_MAXIMUM_BLOCKS;
            if ((result = device_read_blocks(filesystem, mapping.physical, blocks, buffer + done)) < 0) break;
            chunk = blocks * block_size;
        } else {
            if (!partial && !(partial = kmalloc(block_size))) { result = VFS_ERROR_NO_MEMORY; break; }
            if ((result = device_read_blocks(filesystem, mapping.physical, 1, partial)) < 0) break;
            memory_copy(buffer + done, partial + in_block, chunk);
        }
        done += chunk;
    }
    kfree(partial);
    return done ? (int64_t)done : result;
}

/* Maps the blocks from logical on for writing; a hole gets up to wanted new blocks in one run. */
static int file_map_for_write(ext2_node_t *node, uint64_t logical, uint64_t wanted, block_mapping_t *mapping) {
    int result = map_block(node, logical, mapping);
    if (result == 0 && mapping->uninitialized) {
        if ((result = extent_initialize(node, logical)) == 0) result = map_block(node, logical, mapping);
    }
    if (result < 0 || mapping->physical) return result;
    uint64_t goal = 0;
    block_mapping_t previous;
    if (logical && map_block(node, logical - 1, &previous) == 0 && previous.physical) goal = previous.physical + 1;
    if (wanted > mapping->count) wanted = mapping->count;
    if (wanted > EXTENT_INITIALIZED_MAXIMUM) wanted = EXTENT_INITIALIZED_MAXIMUM;
    block_run_t run;
    if ((result = node_blocks_allocate(node, goal, wanted, &run)) < 0) return result;
    if ((result = extent_map_range(node, logical, run.first, (uint32_t)run.count)) < 0) {
        node_blocks_free(node, run.first, run.count);
        return result;
    }
    *mapping = (block_mapping_t){ run.first, run.count, 0 };
    return 1;
}

typedef struct block_piece {
    uint64_t physical;
    uint32_t offset;          /* bytes into the block */
    uint32_t length;
    int      fresh;           /* allocated by this write: the rest of the block is zeros */
} block_piece_t;

/* A partial block is read and merged, unless it is fresh: then the rest of it is zeros, never stale data. */
static int partial_block_write(ext2_filesystem_t *filesystem, const block_piece_t *piece, const uint8_t *source) {
    uint8_t *block = kmalloc(filesystem->block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    int result = 0;
    if (piece->fresh) memory_zero(block, filesystem->block_size);
    else result = device_read_blocks(filesystem, piece->physical, 1, block);
    memory_copy(block + piece->offset, source, piece->length);
    if (result == 0) result = device_write_blocks(filesystem, piece->physical, 1, block);
    kfree(block);
    return result;
}

/* Full blocks go straight from the caller's buffer, a whole mapped or newly allocated run per request. */
static int64_t file_write(ext2_node_t *node, const uint8_t *buffer, uint64_t offset, uint64_t length) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint32_t block_size = filesystem->block_size;
    if (!(node->flags & INODE_FLAG_EXTENTS)) return VFS_ERROR_READ_ONLY;
    if (offset >= filesystem->maximum_file_size) return VFS_ERROR_FILE_TOO_BIG;
    if (length > filesystem->maximum_file_size - offset) length = filesystem->maximum_file_size - offset;
    uint64_t done = 0;
    block_run_t fresh = { 0, 0 };
    int result = 0;
    while (done < length) {
        uint64_t position = offset + done, in_block = position % block_size;
        uint64_t wanted = (in_block + length - done + block_size - 1) / block_size;
        block_mapping_t mapping;
        if ((result = file_map_for_write(node, position / block_size, wanted, &mapping)) < 0) break;
        if (result == 1) fresh = (block_run_t){ mapping.physical, mapping.count };
        if (in_block == 0 && length - done >= block_size) {
            uint64_t blocks = (length - done) / block_size;
            if (blocks > mapping.count) blocks = mapping.count;
            if ((result = device_write_blocks(filesystem, mapping.physical, blocks, buffer + done)) < 0) break;
            done += blocks * block_size;
            continue;
        }
        uint64_t chunk = block_size - in_block < length - done ? block_size - in_block : length - done;
        const block_piece_t piece = { mapping.physical, (uint32_t)in_block, (uint32_t)chunk,
                                      mapping.physical >= fresh.first && mapping.physical - fresh.first < fresh.count };
        if ((result = partial_block_write(filesystem, &piece, buffer + done)) < 0) break;
        done += chunk;
    }
    if (done) {
        if (offset + done > node->vnode.size) node->vnode.size = offset + done;
        node->vnode.modification_time = current_time();
        int stored = inode_store(node);
        if (result >= 0) result = stored;
    }
    return result < 0 && !done ? result : (int64_t)done;
}

/* Zeroes the rest of the block that holds the new end of file, so growing the file later reads zeros. */
static int block_tail_zero(ext2_node_t *node, uint64_t size) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint32_t block_size = filesystem->block_size;
    block_mapping_t mapping;
    if (!(size % block_size)) return 0;
    int result = map_block(node, size / block_size, &mapping);
    if (result < 0 || !mapping.physical || mapping.uninitialized) return result;
    uint8_t *data = kmalloc(block_size);
    if (!data) return VFS_ERROR_NO_MEMORY;
    result = device_read_blocks(filesystem, mapping.physical, 1, data);
    memory_zero(data + size % block_size, block_size - size % block_size);
    if (result == 0) result = device_write_blocks(filesystem, mapping.physical, 1, data);
    kfree(data);
    return result;
}

static int node_shrink(ext2_node_t *node, uint64_t first_block);

/* The new size is stored with the first batch, so a crash mid-way leaves an orphan that mount finishes truncating. */
static int file_truncate(ext2_node_t *node, uint64_t size) {
    uint32_t block_size = node->filesystem->block_size;
    if (size == node->vnode.size) return 0;
    if (!(node->flags & INODE_FLAG_EXTENTS)) return VFS_ERROR_READ_ONLY;
    if (size > node->filesystem->maximum_file_size) return VFS_ERROR_FILE_TOO_BIG;
    int shrinking = size < node->vnode.size, result = 0;
    node->vnode.size = size;
    if (shrinking && (result = block_tail_zero(node, size)) == 0) result = node_shrink(node, (size + block_size - 1) / block_size);
    if (result < 0) return result;
    node->vnode.modification_time = current_time();
    return inode_store(node);
}

static int64_t symlink_read(ext2_node_t *node, char *buffer, uint64_t size) {
    uint64_t length = node->vnode.size < size ? node->vnode.size : size;
    if (!node_has_blocks(node)) {
        memory_copy(buffer, node->block_map, length);
        return (int64_t)length;
    }
    return file_read(node, (uint8_t *)buffer, 0, length);
}

/* ── htree name hashes (Linux fs/ext4/hash.c: legacy, half MD4 and TEA, signed or unsigned characters) ── */

#define HASH_LEGACY                  0
#define HASH_HALF_MD4                1
#define HASH_TEA                     2
#define HASH_UNSIGNED_OFFSET         3          /* versions 3 to 5: the same hashes over unsigned characters */
#define HASH_VERSIONS                6
#define HASH_HALF_MD4_CHUNK          32
#define HASH_TEA_CHUNK               16
#define HASH_TEA_ROUNDS              16
#define HASH_TEA_DELTA               0x9E3779B9u
#define HASH_ROUND2_CONSTANT         0x5A827999u
#define HASH_ROUND3_CONSTANT         0x6ED9EBA1u
#define HASH_LEGACY_SEED0            0x12A3FE2Du
#define HASH_LEGACY_SEED1            0x37ABE8F9u
#define HASH_LEGACY_MULTIPLIER       7152373
#define HTREE_END_OF_FILE_HASH       0x7FFFFFFFu

typedef struct hash_input {
    const uint8_t *name;
    int32_t        length;                      /* bytes left from name on */
    int            unsigned_characters;
} hash_input_t;

static int hash_character(const hash_input_t *input, int32_t index) {
    return input->unsigned_characters ? input->name[index] : (signed char)input->name[index];
}

/* Linux str2hashbuf: packs up to count words of the name, padded with its remaining length. */
static void hash_words(const hash_input_t *input, uint32_t *words, int count) {
    uint32_t pad = (uint32_t)input->length | ((uint32_t)input->length << 8);
    pad |= pad << 16;
    uint32_t value = pad;
    int32_t length = input->length < count * 4 ? input->length : count * 4;
    for (int32_t index = 0; index < length; index++) {
        value = (uint32_t)hash_character(input, index) + (value << 8);
        if (index % 4 == 3) { *words++ = value; value = pad; count--; }
    }
    if (--count >= 0) *words++ = value;
    while (--count >= 0) *words++ = pad;
}

static uint32_t rotate_left(uint32_t value, int shift) { return (value << shift) | (value >> (32 - shift)); }

#define HASH_F(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define HASH_G(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define HASH_H(x, y, z) ((x) ^ (y) ^ (z))
#define HASH_ROUND(f, a, b, c, d, x, s) ((a) = rotate_left((a) + f((b), (c), (d)) + (x), (s)))

static void half_md4_transform(uint32_t state[4], const uint32_t in[8]) {
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    HASH_ROUND(HASH_F, a, b, c, d, in[0], 3);  HASH_ROUND(HASH_F, d, a, b, c, in[1], 7);
    HASH_ROUND(HASH_F, c, d, a, b, in[2], 11); HASH_ROUND(HASH_F, b, c, d, a, in[3], 19);
    HASH_ROUND(HASH_F, a, b, c, d, in[4], 3);  HASH_ROUND(HASH_F, d, a, b, c, in[5], 7);
    HASH_ROUND(HASH_F, c, d, a, b, in[6], 11); HASH_ROUND(HASH_F, b, c, d, a, in[7], 19);
    HASH_ROUND(HASH_G, a, b, c, d, in[1] + HASH_ROUND2_CONSTANT, 3);  HASH_ROUND(HASH_G, d, a, b, c, in[3] + HASH_ROUND2_CONSTANT, 5);
    HASH_ROUND(HASH_G, c, d, a, b, in[5] + HASH_ROUND2_CONSTANT, 9);  HASH_ROUND(HASH_G, b, c, d, a, in[7] + HASH_ROUND2_CONSTANT, 13);
    HASH_ROUND(HASH_G, a, b, c, d, in[0] + HASH_ROUND2_CONSTANT, 3);  HASH_ROUND(HASH_G, d, a, b, c, in[2] + HASH_ROUND2_CONSTANT, 5);
    HASH_ROUND(HASH_G, c, d, a, b, in[4] + HASH_ROUND2_CONSTANT, 9);  HASH_ROUND(HASH_G, b, c, d, a, in[6] + HASH_ROUND2_CONSTANT, 13);
    HASH_ROUND(HASH_H, a, b, c, d, in[3] + HASH_ROUND3_CONSTANT, 3);  HASH_ROUND(HASH_H, d, a, b, c, in[7] + HASH_ROUND3_CONSTANT, 9);
    HASH_ROUND(HASH_H, c, d, a, b, in[2] + HASH_ROUND3_CONSTANT, 11); HASH_ROUND(HASH_H, b, c, d, a, in[6] + HASH_ROUND3_CONSTANT, 15);
    HASH_ROUND(HASH_H, a, b, c, d, in[1] + HASH_ROUND3_CONSTANT, 3);  HASH_ROUND(HASH_H, d, a, b, c, in[5] + HASH_ROUND3_CONSTANT, 9);
    HASH_ROUND(HASH_H, c, d, a, b, in[0] + HASH_ROUND3_CONSTANT, 11); HASH_ROUND(HASH_H, b, c, d, a, in[4] + HASH_ROUND3_CONSTANT, 15);
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

static void tea_transform(uint32_t state[4], const uint32_t in[4]) {
    uint32_t sum = 0, b0 = state[0], b1 = state[1];
    for (int round = 0; round < HASH_TEA_ROUNDS; round++) {
        sum += HASH_TEA_DELTA;
        b0 += ((b1 << 4) + in[0]) ^ (b1 + sum) ^ ((b1 >> 5) + in[1]);
        b1 += ((b0 << 4) + in[2]) ^ (b0 + sum) ^ ((b0 >> 5) + in[3]);
    }
    state[0] += b0;
    state[1] += b1;
}

static uint32_t hash_legacy(const hash_input_t *input) {
    uint32_t hash0 = HASH_LEGACY_SEED0, hash1 = HASH_LEGACY_SEED1;
    for (int32_t index = 0; index < input->length; index++) {
        uint32_t hash = hash1 + (hash0 ^ (uint32_t)(hash_character(input, index) * HASH_LEGACY_MULTIPLIER));
        if (hash & 0x80000000u) hash -= 0x7FFFFFFFu;
        hash1 = hash0;
        hash0 = hash;
    }
    return hash0 << 1;
}

/* The major hash of a name for an htree of the given version (ext4fs_dirhash). */
static uint32_t htree_hash(const ext2_filesystem_t *filesystem, uint32_t version, const char *name, uint32_t length) {
    static const uint32_t default_seed[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };
    uint32_t state[4], words[HASH_HALF_MD4_CHUNK / 4], hash;
    int seeded = filesystem->hash_seed[0] | filesystem->hash_seed[1] | filesystem->hash_seed[2] | filesystem->hash_seed[3];
    memory_copy(state, seeded ? filesystem->hash_seed : default_seed, sizeof(state));
    hash_input_t input = { (const uint8_t *)name, (int32_t)length, version >= HASH_UNSIGNED_OFFSET };
    switch (version % HASH_UNSIGNED_OFFSET) {
    case HASH_LEGACY:
        hash = hash_legacy(&input);
        break;
    case HASH_HALF_MD4:
        for (; input.length > 0; input.name += HASH_HALF_MD4_CHUNK, input.length -= HASH_HALF_MD4_CHUNK) {
            hash_words(&input, words, HASH_HALF_MD4_CHUNK / 4);
            half_md4_transform(state, words);
        }
        hash = state[1];
        break;
    default:
        for (; input.length > 0; input.name += HASH_TEA_CHUNK, input.length -= HASH_TEA_CHUNK) {
            hash_words(&input, words, HASH_TEA_CHUNK / 4);
            tea_transform(state, words);
        }
        hash = state[0];
        break;
    }
    hash &= ~1u;
    return hash == HTREE_END_OF_FILE_HASH << 1 ? (HTREE_END_OF_FILE_HASH - 1) << 1 : hash;
}

/* ── Directories ─────────────────────────────────────────────────────── */

static uint32_t record_length(const ext2_filesystem_t *filesystem, const uint8_t *entry) {
    uint32_t length = little_endian_read16(entry, DIRECTORY_ENTRY_LENGTH);
    if (filesystem->block_size == MAXIMUM_RECORD_LENGTH && (length == 0 || length == ENCODED_MAXIMUM_RECORD))
        return MAXIMUM_RECORD_LENGTH;
    return length;
}

static void record_length_set(uint8_t *entry, uint32_t length) {
    little_endian_write16(entry, DIRECTORY_ENTRY_LENGTH, length == MAXIMUM_RECORD_LENGTH ? ENCODED_MAXIMUM_RECORD : length);
}

static uint32_t entry_size(uint32_t name_length) {
    return (DIRECTORY_ENTRY_HEADER + name_length + DIRECTORY_ENTRY_ALIGNMENT - 1) & ~(uint32_t)(DIRECTORY_ENTRY_ALIGNMENT - 1);
}

static int entry_valid(const ext2_filesystem_t *filesystem, const uint8_t *block, uint32_t offset) {
    if (offset % DIRECTORY_ENTRY_ALIGNMENT || offset + DIRECTORY_ENTRY_MINIMUM > filesystem->block_size) return 0;
    uint32_t length = record_length(filesystem, block + offset);
    return length >= DIRECTORY_ENTRY_MINIMUM && length % DIRECTORY_ENTRY_ALIGNMENT == 0 &&
           offset + length <= filesystem->block_size &&
           (uint32_t)block[offset + DIRECTORY_ENTRY_NAME_LENGTH] + DIRECTORY_ENTRY_HEADER <= length;
}

static int entry_is_tail(const uint8_t *entry) {
    return little_endian_read32(entry, 0) == 0 && little_endian_read16(entry, DIRECTORY_ENTRY_LENGTH) == DIRECTORY_TAIL_SIZE &&
           entry[DIRECTORY_ENTRY_NAME_LENGTH] == 0 && entry[DIRECTORY_ENTRY_FILE_TYPE] == DIRECTORY_TAIL_FILE_TYPE;
}

static uint32_t directory_tail_size(const ext2_filesystem_t *filesystem) {
    return filesystem->metadata_checksums ? DIRECTORY_TAIL_SIZE : 0;
}

static void directory_tail_initialize(const ext2_filesystem_t *filesystem, uint8_t *block) {
    if (!filesystem->metadata_checksums) return;
    uint8_t *tail = block + filesystem->block_size - DIRECTORY_TAIL_SIZE;
    memory_zero(tail, DIRECTORY_TAIL_SIZE);
    little_endian_write16(tail, DIRECTORY_ENTRY_LENGTH, DIRECTORY_TAIL_SIZE);
    tail[DIRECTORY_ENTRY_FILE_TYPE] = DIRECTORY_TAIL_FILE_TYPE;
}

/* ── htree directory index (Linux fs/ext4/namei.c dx_*); see docs/kernel/filesystems.md, "ext4 directories" ── */

#define HTREE_ROOT_INFO              24         /* dx_root_info after the "." and ".." entries */
#define HTREE_INFO_HASH_VERSION      28
#define HTREE_INFO_LENGTH            29
#define HTREE_INFO_LEVELS            30
#define HTREE_INFO_BYTES             8
#define HTREE_ROOT_ENTRIES           32
#define HTREE_NODE_ENTRIES           8
#define HTREE_ENTRY_SIZE             8
#define HTREE_TAIL_SIZE              8
#define HTREE_LEVELS_MAXIMUM         3          /* with largedir; two levels without */
#define HTREE_BLOCK_MASK             0x0FFFFFFFu
#define HTREE_UNUSABLE               2          /* an index this driver cannot follow: use the entries linearly */
#define HTREE_RESTRUCTURE_LIMIT      (2 * HTREE_LEVELS_MAXIMUM)

typedef struct htree_frame {
    uint8_t *block;           /* copy of the index block */
    uint64_t physical;
    uint32_t entries;         /* offset of the count/limit header, which is entry 0 */
    uint32_t position;        /* the entry followed down */
} htree_frame_t;

typedef struct htree_path {
    htree_frame_t frames[HTREE_LEVELS_MAXIMUM];
    uint32_t      levels;
    uint32_t      hash;
    uint32_t      version;
    uint64_t      leaf;       /* logical block the deepest entry points at */
} htree_path_t;

typedef struct new_entry {
    const char *name;
    uint32_t    name_length;
    uint32_t    inode_number;
    uint16_t    type;
} new_entry_t;

static uint32_t htree_limit(const ext2_filesystem_t *filesystem, uint32_t entries) {
    return (filesystem->block_size - entries - (filesystem->metadata_checksums ? HTREE_TAIL_SIZE : 0)) / HTREE_ENTRY_SIZE;
}

static uint32_t frame_count(const htree_frame_t *frame) { return little_endian_read16(frame->block, frame->entries + 2); }
static uint32_t frame_limit(const htree_frame_t *frame) { return little_endian_read16(frame->block, frame->entries); }
static uint32_t entry_hash(const uint8_t *block, uint32_t entries, uint32_t index) {
    return index ? little_endian_read32(block, entries + index * HTREE_ENTRY_SIZE) : 0;
}
static uint32_t entry_child(const uint8_t *block, uint32_t entries, uint32_t index) {
    return little_endian_read32(block, entries + index * HTREE_ENTRY_SIZE + 4) & HTREE_BLOCK_MASK;
}

/* Offset of the count/limit header of an htree index block, 0 for an entry block (Linux get_dx_countlimit). */
static uint32_t htree_count_offset(const ext2_filesystem_t *filesystem, const uint8_t *block) {
    uint32_t length = record_length(filesystem, block);
    if (length == filesystem->block_size && block[DIRECTORY_ENTRY_NAME_LENGTH] == 0) return HTREE_NODE_ENTRIES;
    if (length != DIRECTORY_ENTRY_MINIMUM || record_length(filesystem, block + DIRECTORY_ENTRY_MINIMUM) != filesystem->block_size - DIRECTORY_ENTRY_MINIMUM)
        return 0;
    return !little_endian_read32(block, HTREE_ROOT_INFO) && block[HTREE_INFO_LENGTH] == HTREE_INFO_BYTES ? HTREE_ROOT_ENTRIES : 0;
}

/* Linux ext4_dx_csum: the header and used entries, then the tail's reserved word and a zero checksum. */
static void htree_checksum_update(const ext2_node_t *directory, uint8_t *block, uint32_t entries) {
    uint32_t limit = little_endian_read16(block, entries), count = little_endian_read16(block, entries + 2);
    uint32_t tail = entries + limit * HTREE_ENTRY_SIZE;
    if (count > limit || tail + HTREE_TAIL_SIZE > directory->filesystem->block_size) return;
    uint32_t checksum = crc32c_update(directory->checksum_seed, block, entries + count * HTREE_ENTRY_SIZE);
    checksum = crc32c_update(checksum, block + tail, 4);
    checksum = crc32c_update(checksum, zero_padding, 4);
    little_endian_write32(block, tail + 4, checksum);
}


/* Seals a directory block: an htree index block gets the dx checksum, an entry block the one in its tail. */
static void directory_block_checksum_update(const ext2_node_t *directory, uint8_t *block) {
    const ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t tail = filesystem->block_size - DIRECTORY_TAIL_SIZE, entries = htree_count_offset(filesystem, block);
    if (!filesystem->metadata_checksums) return;
    if (entries) htree_checksum_update(directory, block, entries);
    else if (entry_is_tail(block + tail)) little_endian_write32(block, tail + DIRECTORY_TAIL_CHECKSUM, crc32c_update(directory->checksum_seed, block, tail));
}

static uint8_t entry_file_type(const ext2_filesystem_t *filesystem, uint16_t type) {
    if (!(filesystem->incompatible_features & INCOMPATIBLE_FILETYPE)) return 0;
    switch (type) {
    case VFS_TYPE_REG:  return FILE_TYPE_REGULAR;
    case VFS_TYPE_DIR:  return FILE_TYPE_DIRECTORY;
    case VFS_TYPE_CHR:  return FILE_TYPE_CHARACTER;
    case VFS_TYPE_BLK:  return FILE_TYPE_BLOCK;
    case VFS_TYPE_FIFO: return FILE_TYPE_FIFO;
    case VFS_TYPE_SOCK: return FILE_TYPE_SOCKET;
    case VFS_TYPE_LNK:  return FILE_TYPE_SYMLINK;
    default:            return 0;
    }
}

static uint16_t entry_vfs_type(uint8_t file_type) {
    static const uint16_t types[] = { 0, VFS_TYPE_REG, VFS_TYPE_DIR, VFS_TYPE_CHR, VFS_TYPE_BLK, VFS_TYPE_FIFO,
                                      VFS_TYPE_SOCK, VFS_TYPE_LNK };
    return file_type < sizeof(types) / sizeof(types[0]) ? types[file_type] : 0;
}

static uint64_t directory_block_count(const ext2_node_t *directory) {
    return directory->vnode.size / directory->filesystem->block_size;
}

static int directory_block_load(ext2_node_t *directory, uint64_t logical, uint8_t *buffer, uint64_t *physical) {
    block_mapping_t mapping;
    int result = map_block(directory, logical, &mapping);
    if (result < 0) return result;
    if (!mapping.physical || mapping.uninitialized) return filesystem_corrupt(directory->filesystem, "hole in a directory");
    *physical = mapping.physical;
    return metadata_read(directory->filesystem, mapping.physical, buffer);
}

static void htree_path_release(htree_path_t *path) {
    for (uint32_t level = 0; level < HTREE_LEVELS_MAXIMUM; level++) {
        kfree(path->frames[level].block);
        path->frames[level].block = NULL;
    }
}

static int htree_frame_load(ext2_node_t *directory, htree_frame_t *frame, uint64_t logical) {
    if (logical >= directory_block_count(directory)) return HTREE_UNUSABLE;
    if (!frame->block && !(frame->block = kmalloc(directory->filesystem->block_size))) return VFS_ERROR_NO_MEMORY;
    return directory_block_load(directory, logical, frame->block, &frame->physical);
}

/* Index of the last entry whose hash is at most hash (entry 0 covers everything below entry 1). */
static uint32_t htree_frame_search(const htree_frame_t *frame, uint32_t hash) {
    uint32_t low = 1, high = frame_count(frame);
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (entry_hash(frame->block, frame->entries, middle) <= hash) low = middle + 1;
        else high = middle;
    }
    return low - 1;
}

static int htree_frame_valid(const ext2_filesystem_t *filesystem, const htree_frame_t *frame) {
    uint32_t count = frame_count(frame);
    return frame_limit(frame) == htree_limit(filesystem, frame->entries) && count && count <= frame_limit(frame);
}

/* Reads the root, picks the hash version and follows the index down to the leaf for hash (Linux dx_probe). */
static int htree_probe(ext2_node_t *directory, const char *name, uint32_t name_length, htree_path_t *path) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    htree_frame_t *root = &path->frames[0];
    int result = htree_frame_load(directory, root, 0);
    if (result != 0) return result;
    root->entries = HTREE_ROOT_ENTRIES;
    uint32_t version = root->block[HTREE_INFO_HASH_VERSION], maximum = (filesystem->incompatible_features & INCOMPATIBLE_LARGEDIR) ? 3 : 2;
    if (version <= HASH_TEA) version += filesystem->hash_unsigned;
    path->levels = (uint32_t)root->block[HTREE_INFO_LEVELS] + 1;
    if (htree_count_offset(filesystem, root->block) != HTREE_ROOT_ENTRIES || version >= HASH_VERSIONS || path->levels > maximum ||
        !htree_frame_valid(filesystem, root)) return HTREE_UNUSABLE;
    path->version = version;
    path->hash = htree_hash(filesystem, version, name, name_length);
    for (uint32_t level = 0;; level++) {
        htree_frame_t *frame = &path->frames[level];
        frame->position = htree_frame_search(frame, path->hash);
        uint32_t child = entry_child(frame->block, frame->entries, frame->position);
        if (level + 1 == path->levels) {
            path->leaf = child;
            return child && child < directory_block_count(directory) ? 0 : HTREE_UNUSABLE;
        }
        htree_frame_t *next = &path->frames[level + 1];
        if ((result = htree_frame_load(directory, next, child)) != 0) return result;
        next->entries = HTREE_NODE_ENTRIES;
        if (htree_count_offset(filesystem, next->block) != HTREE_NODE_ENTRIES || !htree_frame_valid(filesystem, next)) return HTREE_UNUSABLE;
    }
}

/* Steps to the next leaf when it continues the same hash (a collision split across leaves); 0 when it does not. */
static int htree_next_leaf(ext2_node_t *directory, htree_path_t *path) {
    int32_t level = (int32_t)path->levels - 1;
    while (level >= 0 && path->frames[level].position + 1 >= frame_count(&path->frames[level])) level--;
    if (level < 0) return 0;
    htree_frame_t *frame = &path->frames[level];
    frame->position++;
    if ((entry_hash(frame->block, frame->entries, frame->position) & ~1u) != path->hash) return 0;
    for (; (uint32_t)level + 1 < path->levels; level++) {
        htree_frame_t *next = &path->frames[level + 1];
        int result = htree_frame_load(directory, next, entry_child(path->frames[level].block, path->frames[level].entries,
                                                                    path->frames[level].position));
        if (result != 0) return result < 0 ? result : 0;
        if (!htree_frame_valid(directory->filesystem, next)) return 0;
        next->position = 0;
    }
    frame = &path->frames[path->levels - 1];
    path->leaf = entry_child(frame->block, frame->entries, frame->position);
    return path->leaf < directory_block_count(directory);
}

/* Pins an index block of the path for a change; htree_frame_store seals it and refreshes the path's copy. */
static int htree_frame_modify(ext2_node_t *directory, const htree_frame_t *frame, uint8_t **data) {
    return metadata_modify(directory->filesystem, frame->physical, data);
}

static void htree_frame_store(ext2_node_t *directory, htree_frame_t *frame, uint8_t *data) {
    directory_block_checksum_update(directory, data);
    memory_copy(frame->block, data, directory->filesystem->block_size);
}

/* Searches one entry block for name: 0 with its position, VFS_ERROR_NOT_FOUND, or an error. */
static int directory_block_search(ext2_filesystem_t *filesystem, const uint8_t *block, const char *name, directory_position_t *position) {
    uint32_t name_length = (uint32_t)string_length(name), previous = NO_PREVIOUS_ENTRY;
    for (uint32_t offset = 0; offset < filesystem->block_size; offset += record_length(filesystem, block + offset)) {
        if (!entry_valid(filesystem, block, offset)) return filesystem_corrupt(filesystem, "bad directory entry");
        const uint8_t *entry = block + offset;
        if (little_endian_read32(entry, 0) && entry[DIRECTORY_ENTRY_NAME_LENGTH] == name_length &&
            memory_equal(entry + DIRECTORY_ENTRY_HEADER, name, name_length)) {
            position->offset = offset;
            position->previous_offset = previous;
            position->inode_number = little_endian_read32(entry, 0);
            return 0;
        }
        previous = offset;
    }
    return VFS_ERROR_NOT_FOUND;
}

/* Reads only the leaves the name's hash points at (Linux ext4_dx_find_entry); HTREE_UNUSABLE when the index is not usable. */
static int htree_find(ext2_node_t *directory, const char *name, uint8_t *block, directory_position_t *position) {
    htree_path_t path = {0};
    int result = htree_probe(directory, name, (uint32_t)string_length(name), &path);
    while (result == 0) {
        if ((result = directory_block_load(directory, path.leaf, block, &position->physical)) < 0) break;
        if ((result = directory_block_search(directory->filesystem, block, name, position)) != VFS_ERROR_NOT_FOUND) break;
        int next = htree_next_leaf(directory, &path);
        result = next < 0 ? next : next ? 0 : VFS_ERROR_NOT_FOUND;
    }
    htree_path_release(&path);
    return result;
}

/* "." and ".." are always in the first block, as on Linux; other names go through the htree when there is one. */
static int directory_find(ext2_node_t *directory, const char *name, directory_position_t *position) {
    uint8_t *block = kmalloc(directory->filesystem->block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    int dot = is_dot_name(name), result = HTREE_UNUSABLE;
    if ((directory->flags & INODE_FLAG_INDEX) && !dot) result = htree_find(directory, name, block, position);
    if (result == HTREE_UNUSABLE) {
        uint64_t blocks = dot && directory_block_count(directory) ? 1 : directory_block_count(directory);
        result = VFS_ERROR_NOT_FOUND;
        for (uint64_t logical = 0; logical < blocks && result == VFS_ERROR_NOT_FOUND; logical++)
            if ((result = directory_block_load(directory, logical, block, &position->physical)) == 0)
                result = directory_block_search(directory->filesystem, block, name, position);
    }
    kfree(block);
    return result;
}

/* Returns 1 with the entry at *cursor (a byte offset), 0 at the end. */
static int directory_next(ext2_node_t *directory, uint64_t *cursor, uint32_t *inode_number, uint8_t *file_type, char *name) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t block_size = filesystem->block_size;
    uint8_t *block = kmalloc(block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    uint64_t loaded = UINT64_MAX;
    int result = 0;
    while (*cursor < directory_block_count(directory) * block_size) {
        uint64_t logical = *cursor / block_size, physical;
        uint32_t offset = (uint32_t)(*cursor % block_size);
        if (logical != loaded) {
            if ((result = directory_block_load(directory, logical, block, &physical)) < 0) break;
            loaded = logical;
        }
        if (!entry_valid(filesystem, block, offset)) { result = filesystem_corrupt(filesystem, "bad directory entry"); break; }
        uint8_t *entry = block + offset;
        *cursor += record_length(filesystem, entry);
        uint32_t name_length = entry[DIRECTORY_ENTRY_NAME_LENGTH];
        if (!little_endian_read32(entry, 0) || !name_length) continue;
        *inode_number = little_endian_read32(entry, 0);
        *file_type = entry[DIRECTORY_ENTRY_FILE_TYPE];
        memory_copy(name, entry + DIRECTORY_ENTRY_HEADER, name_length);
        name[name_length] = '\0';
        result = 1;
        break;
    }
    kfree(block);
    return result;
}

/* Turns an htree directory into a plain linear one: the index blocks become empty entry blocks. */
static int directory_convert_linear(ext2_node_t *directory) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t block_size = filesystem->block_size, tail = directory_tail_size(filesystem);
    uint8_t *block = kmalloc(block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    int result = 0;
    for (uint64_t logical = 0; logical < directory_block_count(directory) && result == 0; logical++) {
        uint64_t physical;
        uint8_t *data = NULL;
        if ((result = directory_block_load(directory, logical, block, &physical)) < 0) break;
        if (logical == 0) {
            uint32_t dot_length = record_length(filesystem, block);
            if (!entry_valid(filesystem, block, 0) || !entry_valid(filesystem, block, dot_length) ||
                block[dot_length + DIRECTORY_ENTRY_NAME_LENGTH] != 2) {
                result = filesystem_corrupt(filesystem, "bad htree root");
                break;
            }
            if ((result = metadata_modify(filesystem, physical, &data)) < 0) break;
            uint32_t rest = dot_length + entry_size(2);
            memory_zero(data + rest, block_size - rest);
            record_length_set(data + dot_length, block_size - dot_length - tail);
        } else if (!little_endian_read32(block, 0) && record_length(filesystem, block) == block_size) {
            if ((result = metadata_modify(filesystem, physical, &data)) < 0) break;
            memory_zero(data, block_size);
            record_length_set(data, block_size - tail);
        } else {
            continue;
        }
        directory_tail_initialize(filesystem, data);
        directory_block_checksum_update(directory, data);
    }
    kfree(block);
    if (result < 0) return result;
    directory->flags &= ~(uint32_t)INODE_FLAG_INDEX;
    return inode_store(directory);
}

/* Appends one empty directory block and returns its physical number. */
static int directory_grow(ext2_node_t *directory, uint64_t goal, uint64_t *physical) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint8_t *data = NULL;
    int result = node_block_allocate(directory, goal, physical);
    if (result < 0) return result;
    if ((result = extent_map_range(directory, directory_block_count(directory), *physical, 1)) < 0 ||
        (result = metadata_create(filesystem, *physical, &data)) < 0) {
        node_blocks_free(directory, *physical, 1);
        return result;
    }
    record_length_set(data, filesystem->block_size - directory_tail_size(filesystem));
    directory_tail_initialize(filesystem, data);
    directory->vnode.size += filesystem->block_size;
    return 0;
}

typedef struct htree_entry {
    uint32_t hash;
    uint32_t child;
} htree_entry_t;

static void htree_entry_insert(uint8_t *block, uint32_t entries, uint32_t after, htree_entry_t entry) {
    uint32_t count = little_endian_read16(block, entries + 2), at = entries + (after + 1) * HTREE_ENTRY_SIZE;
    memory_move(block + at + HTREE_ENTRY_SIZE, block + at, (uint64_t)(count - after - 1) * HTREE_ENTRY_SIZE);
    little_endian_write32(block, at, entry.hash);
    little_endian_write32(block, at + 4, entry.child);
    little_endian_write16(block, entries + 2, count + 1);
}

/* Appends an index block holding count entries copied from source (entry 0 first). */
static int htree_node_append(ext2_node_t *directory, const uint8_t *source, uint32_t count, uint64_t *logical) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint64_t physical;
    uint8_t *node = NULL;
    *logical = directory_block_count(directory);
    int result = directory_grow(directory, 0, &physical);
    if (result == 0) result = metadata_modify(filesystem, physical, &node);
    if (result < 0) return result;
    memory_zero(node, filesystem->block_size);
    record_length_set(node, filesystem->block_size);
    memory_copy(node + HTREE_NODE_ENTRIES, source, (uint64_t)count * HTREE_ENTRY_SIZE);
    little_endian_write16(node, HTREE_NODE_ENTRIES, htree_limit(filesystem, HTREE_NODE_ENTRIES));
    little_endian_write16(node, HTREE_NODE_ENTRIES + 2, count);
    directory_block_checksum_update(directory, node);
    return 0;
}

/* A full root moves its entries into a new index block below it. */
static int htree_add_level(ext2_node_t *directory, htree_path_t *path) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    htree_frame_t *root = &path->frames[0];
    if (path->levels == ((filesystem->incompatible_features & INCOMPATIBLE_LARGEDIR) ? HTREE_LEVELS_MAXIMUM : HTREE_LEVELS_MAXIMUM - 1))
        return VFS_ERROR_NO_SPACE;
    uint8_t *data = NULL;
    uint64_t logical;
    int result = htree_node_append(directory, root->block + root->entries, frame_count(root), &logical);
    if (result == 0) result = htree_frame_modify(directory, root, &data);
    if (result < 0) return result;
    little_endian_write16(data, root->entries + 2, 1);
    little_endian_write32(data, root->entries + 4, (uint32_t)logical);
    data[HTREE_INFO_LEVELS]++;
    htree_frame_store(directory, root, data);
    return 0;
}

/* A full index block below the root gives its upper half to a new block, entered in the parent. */
static int htree_split_index(ext2_node_t *directory, htree_path_t *path, uint32_t level) {
    htree_frame_t *frame = &path->frames[level], *parent = &path->frames[level - 1];
    uint32_t count = frame_count(frame), half = count / 2, hash = entry_hash(frame->block, frame->entries, half);
    uint8_t *data = NULL, *parent_data = NULL;
    uint64_t logical;
    int result = htree_node_append(directory, frame->block + frame->entries + half * HTREE_ENTRY_SIZE, count - half, &logical);
    if (result == 0) result = htree_frame_modify(directory, frame, &data);
    if (result == 0) result = htree_frame_modify(directory, parent, &parent_data);
    if (result < 0) return result;
    little_endian_write16(data, frame->entries + 2, half);
    htree_frame_store(directory, frame, data);
    htree_entry_insert(parent_data, parent->entries, parent->position, (htree_entry_t){ hash, (uint32_t)logical });
    htree_frame_store(directory, parent, parent_data);
    return 0;
}

/* Makes room for one more entry in the deepest index block, then probes again (Linux ext4_dx_add_entry). */
static int htree_make_room(ext2_node_t *directory, const new_entry_t *entry, htree_path_t *path) {
    for (int attempt = 0; attempt < HTREE_RESTRUCTURE_LIMIT; attempt++) {
        int result = htree_probe(directory, entry->name, entry->name_length, path);
        if (result != 0) return result;
        uint32_t level = path->levels - 1;
        if (frame_count(&path->frames[level]) < frame_limit(&path->frames[level])) return 0;
        while (level > 0 && frame_count(&path->frames[level - 1]) == frame_limit(&path->frames[level - 1])) level--;
        result = level ? htree_split_index(directory, path, level) : htree_add_level(directory, path);
        if (result < 0) return result;
    }
    return filesystem_corrupt(directory->filesystem, "htree index does not settle");
}

typedef struct htree_map {
    uint32_t hash;
    uint16_t offset;
    uint16_t size;
} htree_map_t;

static void htree_map_sift(htree_map_t *map, uint32_t root, uint32_t count) {
    for (uint32_t child = 2 * root + 1; child < count; root = child, child = 2 * root + 1) {
        if (child + 1 < count && map[child + 1].hash > map[child].hash) child++;
        if (map[root].hash >= map[child].hash) return;
        htree_map_t swap = map[root];
        map[root] = map[child];
        map[child] = swap;
    }
}

/* Heap sort by hash: O(n log n) with no extra memory. */
static void htree_map_sort(htree_map_t *map, uint32_t count) {
    for (uint32_t index = count / 2; index-- > 0;) htree_map_sift(map, index, count);
    for (uint32_t end = count; end-- > 1;) {
        htree_map_t swap = map[0];
        map[0] = map[end];
        map[end] = swap;
        htree_map_sift(map, 0, end);
    }
}

/* The live entries of an entry block; NULL on corruption or no memory (count is 0 then). */
static htree_map_t *htree_map_build(ext2_node_t *directory, const uint8_t *block, uint32_t version, uint32_t *count) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    htree_map_t *map = kmalloc((filesystem->block_size / DIRECTORY_ENTRY_MINIMUM) * sizeof(htree_map_t));
    *count = 0;
    for (uint32_t offset = 0; map && offset < filesystem->block_size; offset += record_length(filesystem, block + offset)) {
        if (!entry_valid(filesystem, block, offset)) {
            filesystem_corrupt(filesystem, "bad directory entry");
            kfree(map);
            *count = 0;
            return NULL;
        }
        const uint8_t *record = block + offset;
        if (!little_endian_read32(record, 0)) continue;
        uint32_t name_length = record[DIRECTORY_ENTRY_NAME_LENGTH];
        map[(*count)++] = (htree_map_t){ htree_hash(filesystem, version, (const char *)record + DIRECTORY_ENTRY_HEADER, name_length),
                                         (uint16_t)offset, (uint16_t)entry_size(name_length) };
    }
    return map;
}

typedef struct htree_entries {
    const uint8_t     *source;   /* the entry block before the change */
    const htree_map_t *map;
    uint32_t           first;
    uint32_t           end;
} htree_entries_t;

/* Packs the mapped entries into an entry block; the last record reaches the checksum tail. */
static void htree_leaf_fill(const ext2_node_t *directory, uint8_t *block, const htree_entries_t *entries) {
    const ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t end = filesystem->block_size - directory_tail_size(filesystem), offset = 0, last = 0;
    memory_zero(block, filesystem->block_size);
    for (uint32_t index = entries->first; index < entries->end; index++) {
        const htree_map_t *entry = &entries->map[index];
        memory_copy(block + offset, entries->source + entry->offset, entry->size);
        record_length_set(block + offset, entry->size);
        last = offset;
        offset += entry->size;
    }
    record_length_set(block + last, end - last);
    directory_tail_initialize(filesystem, block);
    directory_block_checksum_update(directory, block);
}

typedef struct htree_leaf {
    uint8_t *copy;            /* the full leaf before the split */
    uint64_t physical;        /* after the split: the half the new name belongs in */
} htree_leaf_t;

/* Splits a full leaf by hash at half its size into a new leaf entered in the deepest index block (Linux do_split). */
static int htree_split_leaf(ext2_node_t *directory, htree_path_t *path, htree_leaf_t *leaf) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t count, moved = 0;
    htree_map_t *map = htree_map_build(directory, leaf->copy, path->version, &count);
    if (!map) return filesystem->corrupt ? VFS_ERROR_IO : VFS_ERROR_NO_MEMORY;
    if (count < 2) { kfree(map); return VFS_ERROR_NO_SPACE; }
    htree_map_sort(map, count);
    uint32_t split = count;
    while (split > 1 && moved + map[split - 1].size <= filesystem->block_size / 2) moved += map[--split].size;
    if (split == count) split = count - 1;
    uint32_t hash = map[split].hash | (map[split].hash == map[split - 1].hash);
    htree_frame_t *frame = &path->frames[path->levels - 1];
    uint64_t logical = directory_block_count(directory), physical;
    uint8_t *low = NULL, *high = NULL, *index = NULL;
    int result = directory_grow(directory, leaf->physical + 1, &physical);
    if (result == 0) result = metadata_modify(filesystem, leaf->physical, &low);
    if (result == 0) result = metadata_modify(filesystem, physical, &high);
    if (result == 0) result = htree_frame_modify(directory, frame, &index);
    if (result == 0) {
        htree_leaf_fill(directory, low, &(htree_entries_t){ leaf->copy, map, 0, split });
        htree_leaf_fill(directory, high, &(htree_entries_t){ leaf->copy, map, split, count });
        htree_entry_insert(index, frame->entries, frame->position, (htree_entry_t){ hash, (uint32_t)logical });
        htree_frame_store(directory, frame, index);
        if (path->hash >= (hash & ~1u)) leaf->physical = physical;
    }
    kfree(map);
    return result;
}

/* Finds a record with room for needed more bytes: 1 with its offset, 0 when the block is full. */
static int directory_block_room(ext2_filesystem_t *filesystem, const uint8_t *block, uint32_t needed, uint32_t *found) {
    for (uint32_t offset = 0; offset < filesystem->block_size; offset += record_length(filesystem, block + offset)) {
        if (!entry_valid(filesystem, block, offset)) return filesystem_corrupt(filesystem, "bad directory entry");
        const uint8_t *entry = block + offset;
        if (entry_is_tail(entry)) break;
        uint32_t used = little_endian_read32(entry, 0) ? entry_size(entry[DIRECTORY_ENTRY_NAME_LENGTH]) : 0;
        if (record_length(filesystem, entry) - used >= needed) { *found = offset; return 1; }
    }
    return 0;
}

/* Writes the entry into the free part of the record at offset. */
static int directory_entry_write(ext2_node_t *directory, uint64_t physical, uint32_t offset, const new_entry_t *entry) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint8_t *data = NULL;
    int result = metadata_modify(filesystem, physical, &data);
    if (result < 0) return result;
    uint8_t *record = data + offset;
    uint32_t length = record_length(filesystem, record);
    uint32_t used = little_endian_read32(record, 0) ? entry_size(record[DIRECTORY_ENTRY_NAME_LENGTH]) : 0;
    if (used) {
        record_length_set(record, used);
        record += used;
        length -= used;
    }
    little_endian_write32(record, 0, entry->inode_number);
    record_length_set(record, length);
    record[DIRECTORY_ENTRY_NAME_LENGTH] = (uint8_t)entry->name_length;
    record[DIRECTORY_ENTRY_FILE_TYPE] = entry_file_type(filesystem, entry->type);
    memory_copy(record + DIRECTORY_ENTRY_HEADER, entry->name, entry->name_length);
    directory_block_checksum_update(directory, data);
    return 0;
}

static int htree_add(ext2_node_t *directory, const new_entry_t *entry) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t needed = entry_size(entry->name_length), offset = 0;
    htree_path_t path = {0};
    htree_leaf_t leaf = { kmalloc(filesystem->block_size), 0 };
    int result = leaf.copy ? htree_probe(directory, entry->name, entry->name_length, &path) : VFS_ERROR_NO_MEMORY;
    if (result == 0) result = directory_block_load(directory, path.leaf, leaf.copy, &leaf.physical);
    if (result == 0 && (result = directory_block_room(filesystem, leaf.copy, needed, &offset)) == 0) {
        if ((result = htree_make_room(directory, entry, &path)) == 0) result = htree_split_leaf(directory, &path, &leaf);
        if (result == 0) result = metadata_read(filesystem, leaf.physical, leaf.copy);
        if (result == 0) result = directory_block_room(filesystem, leaf.copy, needed, &offset);
        if (result == 0) result = VFS_ERROR_NO_SPACE;
    }
    if (result == 1) result = directory_entry_write(directory, leaf.physical, offset, entry);
    htree_path_release(&path);
    kfree(leaf.copy);
    return result;
}

static int htree_wanted(const ext2_filesystem_t *filesystem) {
    return (filesystem->compatible_features & COMPATIBLE_DIR_INDEX) && filesystem->default_hash_version <= HASH_TEA;
}

/* A full one-block directory becomes an htree (Linux make_indexed_dir): its entries move to leaf block 1. */
static int htree_create(ext2_node_t *directory) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint32_t block_size = filesystem->block_size, count = 0;
    uint64_t root_physical, leaf_physical;
    uint8_t *copy = kmalloc(block_size), *root = NULL, *leaf = NULL;
    if (!copy) return VFS_ERROR_NO_MEMORY;
    int result = directory_block_load(directory, 0, copy, &root_physical);
    uint32_t dot_length = result == 0 ? record_length(filesystem, copy) : 0;
    if (result == 0 && (!entry_valid(filesystem, copy, 0) || !entry_valid(filesystem, copy, dot_length) ||
                        copy[dot_length + DIRECTORY_ENTRY_NAME_LENGTH] != 2))
        result = filesystem_corrupt(filesystem, "bad directory start");
    uint32_t parent = result == 0 ? little_endian_read32(copy, dot_length) : 0;
    htree_map_t *map = NULL;
    if (result == 0) {
        uint32_t rest = dot_length + record_length(filesystem, copy + dot_length);
        map = htree_map_build(directory, copy, HASH_LEGACY, &count);
        if (!map) result = filesystem->corrupt ? VFS_ERROR_IO : VFS_ERROR_NO_MEMORY;
        uint32_t first = 0;
        while (first < count && map[first].offset < rest) first++;
        if (result == 0 && (result = directory_grow(directory, root_physical + 1, &leaf_physical)) == 0 &&
            (result = metadata_modify(filesystem, leaf_physical, &leaf)) == 0)
            htree_leaf_fill(directory, leaf, &(htree_entries_t){ copy, map, first, count });
    }
    if (result == 0) result = metadata_modify(filesystem, root_physical, &root);
    if (result == 0) {
        memory_zero(root, block_size);
        uint8_t type = entry_file_type(filesystem, VFS_TYPE_DIR);
        little_endian_write32(root, 0, (uint32_t)directory->vnode.inode_number);
        record_length_set(root, DIRECTORY_ENTRY_MINIMUM);
        root[DIRECTORY_ENTRY_NAME_LENGTH] = 1;
        root[DIRECTORY_ENTRY_FILE_TYPE] = type;
        root[DIRECTORY_ENTRY_HEADER] = '.';
        uint8_t *dot_dot = root + DIRECTORY_ENTRY_MINIMUM;
        little_endian_write32(dot_dot, 0, parent);
        record_length_set(dot_dot, block_size - DIRECTORY_ENTRY_MINIMUM);
        dot_dot[DIRECTORY_ENTRY_NAME_LENGTH] = 2;
        dot_dot[DIRECTORY_ENTRY_FILE_TYPE] = type;
        dot_dot[DIRECTORY_ENTRY_HEADER] = '.';
        dot_dot[DIRECTORY_ENTRY_HEADER + 1] = '.';
        root[HTREE_INFO_HASH_VERSION] = (uint8_t)filesystem->default_hash_version;
        root[HTREE_INFO_LENGTH] = HTREE_INFO_BYTES;
        little_endian_write16(root, HTREE_ROOT_ENTRIES, htree_limit(filesystem, HTREE_ROOT_ENTRIES));
        little_endian_write16(root, HTREE_ROOT_ENTRIES + 2, 1);
        little_endian_write32(root, HTREE_ROOT_ENTRIES + 4, 1);
        directory_block_checksum_update(directory, root);
        directory->flags |= INODE_FLAG_INDEX;
    }
    kfree(map);
    kfree(copy);
    return result;
}

static int directory_linear_add(ext2_node_t *directory, const new_entry_t *entry) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint8_t *block = kmalloc(filesystem->block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    uint64_t physical = 0;
    uint32_t offset = 0;
    int result = 0;
    for (uint64_t logical = 0; logical < directory_block_count(directory) && result == 0; logical++)
        if ((result = directory_block_load(directory, logical, block, &physical)) == 0)
            result = directory_block_room(filesystem, block, entry_size(entry->name_length), &offset);
    kfree(block);
    if (result < 0) return result;
    if (result == 1) return directory_entry_write(directory, physical, offset, entry);
    if (directory_block_count(directory) == 1 && htree_wanted(filesystem)) {
        if ((result = htree_create(directory)) < 0) return result;
        result = htree_add(directory, entry);
        return result == HTREE_UNUSABLE ? filesystem_corrupt(filesystem, "new htree unusable") : result;
    }
    if ((result = directory_grow(directory, physical ? physical + 1 : 0, &physical)) < 0) return result;
    return directory_entry_write(directory, physical, 0, entry);
}

static int directory_add(ext2_node_t *directory, const char *name, uint32_t inode_number, uint16_t type) {
    if (!(directory->flags & INODE_FLAG_EXTENTS)) return VFS_ERROR_READ_ONLY;
    const new_entry_t entry = { name, (uint32_t)string_length(name), inode_number, type };
    int result = HTREE_UNUSABLE;
    if (directory->flags & INODE_FLAG_INDEX) {
        result = htree_add(directory, &entry);
        if (result == HTREE_UNUSABLE && (result = directory_convert_linear(directory)) == 0) result = HTREE_UNUSABLE;
    }
    if (result == HTREE_UNUSABLE) result = directory_linear_add(directory, &entry);
    if (result < 0) return result;
    directory->vnode.modification_time = current_time();
    return inode_store(directory);
}

static int directory_remove(ext2_node_t *directory, const char *name) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    directory_position_t position;
    uint8_t *data = NULL;
    int result = directory_find(directory, name, &position);
    if (result == 0) result = metadata_modify(filesystem, position.physical, &data);
    if (result < 0) return result;
    uint8_t *entry = data + position.offset;
    if (position.previous_offset != NO_PREVIOUS_ENTRY) {
        uint8_t *previous = data + position.previous_offset;
        record_length_set(previous, record_length(filesystem, previous) + record_length(filesystem, entry));
    } else {
        little_endian_write32(entry, 0, 0);
    }
    directory_block_checksum_update(directory, data);
    directory->vnode.modification_time = current_time();
    return inode_store(directory);
}

/* Points an existing name at another inode: rename over an existing target without a window where it is missing. */
static int directory_replace(ext2_node_t *directory, const char *name, uint32_t inode_number, uint16_t type) {
    directory_position_t position;
    uint8_t *data = NULL;
    int result = directory_find(directory, name, &position);
    if (result == 0) result = metadata_modify(directory->filesystem, position.physical, &data);
    if (result < 0) return result;
    little_endian_write32(data + position.offset, 0, inode_number);
    data[position.offset + DIRECTORY_ENTRY_FILE_TYPE] = entry_file_type(directory->filesystem, type);
    directory_block_checksum_update(directory, data);
    directory->vnode.modification_time = current_time();
    return inode_store(directory);
}

static int directory_set_parent(ext2_node_t *directory, uint32_t parent) {
    directory_position_t position;
    uint8_t *data = NULL;
    int result = directory_find(directory, "..", &position);
    if (result == 0) result = metadata_modify(directory->filesystem, position.physical, &data);
    if (result < 0) return result;
    little_endian_write32(data + position.offset, 0, parent);
    directory_block_checksum_update(directory, data);
    return 0;
}

static int directory_empty(ext2_node_t *directory) {
    char *name = kmalloc(VFS_NAME_MAX + 1);
    if (!name) return VFS_ERROR_NO_MEMORY;
    uint64_t cursor = 0;
    uint32_t inode_number = 0;
    uint8_t file_type;
    int result;
    while ((result = directory_next(directory, &cursor, &inode_number, &file_type, name)) == 1)
        if (!is_dot_name(name)) break;
    kfree(name);
    return result < 0 ? result : !result;
}

/* With dir_nlink a directory with too many subdirectories keeps link count 1, as Linux does. */
static void directory_link_increment(ext2_node_t *directory) {
    if (directory->vnode.link_count == 1) return;
    directory->vnode.link_count = directory->vnode.link_count + 1 >= LINK_COUNT_MAXIMUM ? 1 : directory->vnode.link_count + 1;
}

static void directory_link_decrement(ext2_node_t *directory) {
    if (directory->vnode.link_count > 2) directory->vnode.link_count--;
}

/* ── Node lifetime: orphans and freeing ──────────────────────────────── */

static int orphan_add(ext2_node_t *node) {
    uint8_t *superblock = NULL;
    int result = superblock_modify(node->filesystem, &superblock);
    if (result < 0) return result;
    node->deletion_time = little_endian_read32(superblock, SUPERBLOCK_LAST_ORPHAN);
    little_endian_write32(superblock, SUPERBLOCK_LAST_ORPHAN, (uint32_t)node->vnode.inode_number);
    superblock_checksum_update(node->filesystem, superblock);
    node->orphan = 1;
    return inode_store(node);
}

static int orphan_remove(ext2_node_t *node) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint8_t *superblock = NULL;
    int result = superblock_modify(filesystem, &superblock);
    if (result < 0) return result;
    node->orphan = 0;
    if (little_endian_read32(superblock, SUPERBLOCK_LAST_ORPHAN) == node->vnode.inode_number) {
        little_endian_write32(superblock, SUPERBLOCK_LAST_ORPHAN, node->deletion_time);
        superblock_checksum_update(filesystem, superblock);
        return 0;
    }
    uint32_t head = little_endian_read32(superblock, SUPERBLOCK_LAST_ORPHAN);
    for (ext2_node_t *other; head && (other = node_cached(filesystem, head)) && other->orphan; head = other->deletion_time)
        if (other->deletion_time == node->vnode.inode_number) {
            other->deletion_time = node->deletion_time;
            return inode_store(other);
        }
    return 0;
}

/* Linux ext4_ext_truncate: one committed transaction per batch, the node on the orphan list while more than one is needed. */
static int node_truncate_blocks(ext2_node_t *node, uint64_t first) {
    ext2_filesystem_t *filesystem = node->filesystem;
    int result = extent_root_check(node);
    while (result == 0 && (result = extent_node_truncate(node, node->block_map, first)) == TRUNCATE_BATCH_FULL) {
        result = node->orphan ? inode_store(node) : orphan_add(node);
        if (result == 0) result = transaction_commit(filesystem);
    }
    return result;
}

static int node_shrink(ext2_node_t *node, uint64_t first_block) {
    int was_orphan = node->orphan;
    int result = node_truncate_blocks(node, first_block);
    if (result == 0) result = extent_tree_collapse(node);
    if (result == 0 && node->orphan && !was_orphan) result = orphan_remove(node);
    return result;
}

static int node_destroy(ext2_node_t *node) {
    ext2_filesystem_t *filesystem = node->filesystem;
    page_cache_invalidate(&node->vnode, 0, UINT64_MAX);
    int result = node_blocks_release(node);
    if (result == 0 && node->orphan) result = orphan_remove(node);
    if (result < 0) return result;
    node->vnode.size = 0;
    node->vnode.link_count = 0;
    node->deletion_time = current_time();
    if ((result = inode_store(node)) == 0)
        result = inode_free(filesystem, (uint32_t)node->vnode.inode_number, node->vnode.type == VFS_TYPE_DIR);
    if (result == 0) node_forget(node);
    return result;
}

/* With no references left: an unlinked inode is freed on disk (it sat on the orphan list), a linked one leaves memory. */
static int node_evict(ext2_node_t *node) {
    if (!node->vnode.link_count && !node->filesystem->read_only) return node_destroy(node);
    page_cache_invalidate(&node->vnode, 0, UINT64_MAX);
    node_forget(node);
    return 0;
}

/* Nodes the filesystem looked up for itself leave memory again unless someone references them. */
static void node_forget_if_unused(ext2_node_t *node) {
    if (!vnode_in_use(&node->vnode)) node_forget(node);
}

/* As in Linux, a referenced inode losing its last link goes on the orphan list until its last reference. */
static int node_unlinked(ext2_node_t *node) {
    int result = inode_store(node);
    if (result < 0 || node->vnode.link_count) return result;
    return vnode_in_use(&node->vnode) ? orphan_add(node) : node_destroy(node);
}

/* A linked orphan is a truncate that a crash interrupted: its blocks beyond the stored size are freed now. */
static int orphan_truncate_finish(ext2_node_t *node) {
    uint32_t block_size = node->filesystem->block_size;
    uint64_t size = node->vnode.size;
    int result = 0;
    if (node->vnode.type == VFS_TYPE_REG && (node->flags & INODE_FLAG_EXTENTS))
        result = node_shrink(node, size / block_size + (size % block_size != 0));
    return result == 0 ? inode_store(node) : result;
}

/* A crash while unlinked files were open leaves them on the orphan list; free them at mount. */
static int orphans_cleanup(ext2_filesystem_t *filesystem) {
    for (uint32_t steps = 0; steps < filesystem->inode_count; steps++) {
        int result = metadata_read(filesystem, filesystem->superblock_block, filesystem->scratch);
        if (result < 0) return result;
        uint32_t head = little_endian_read32(filesystem->scratch + filesystem->superblock_offset, SUPERBLOCK_LAST_ORPHAN);
        if (!head) return 0;
        ext2_node_t *node = NULL;
        uint8_t *superblock = NULL;
        if ((result = node_get(filesystem, head, NULL, &node)) < 0) return result;
        if ((result = superblock_modify(filesystem, &superblock)) < 0) return result;
        little_endian_write32(superblock, SUPERBLOCK_LAST_ORPHAN, node->deletion_time);
        superblock_checksum_update(filesystem, superblock);
        node->deletion_time = 0;
        result = node->vnode.link_count ? orphan_truncate_finish(node) : node_destroy(node);
        if (result == 0) result = transaction_commit(filesystem);
        if (result < 0) return result;
        if (node->vnode.link_count) node_forget_if_unused(node);
    }
    return filesystem_corrupt(filesystem, "orphan list loops");
}

/* ── Node creation, unlink and rename ────────────────────────────────── */

static int node_initialize(ext2_node_t *directory, uint32_t inode_number, uint16_t type, uint16_t permissions,
                           ext2_node_t **out) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint64_t block;
    uint32_t offset, now = current_time(), generation = filesystem->next_generation++;
    uint8_t *data = NULL;
    int result = inode_location(filesystem, inode_number, &block, &offset);
    if (result == 0) result = metadata_modify(filesystem, block, &data);
    if (result < 0) return result;
    uint8_t *inode = data + offset;
    memory_zero(inode, filesystem->inode_size);
    little_endian_write16(inode, INODE_MODE, type | permissions);
    little_endian_write32(inode, INODE_ACCESS_TIME, now);
    little_endian_write32(inode, INODE_MODIFICATION_TIME, now);
    little_endian_write32(inode, INODE_GENERATION, generation);
    if (filesystem->inode_size > GOOD_OLD_INODE_SIZE) {
        little_endian_write16(inode, INODE_EXTRA_SIZE, filesystem->extra_inode_size);
        if (GOOD_OLD_INODE_SIZE + filesystem->extra_inode_size >= INODE_CREATION_TIME_END) little_endian_write32(inode, INODE_CREATION_TIME, now);
    }
    if (type == VFS_TYPE_REG || type == VFS_TYPE_DIR || type == VFS_TYPE_LNK) {
        little_endian_write32(inode, INODE_FLAGS, INODE_FLAG_EXTENTS);
        extent_header_initialize(inode + INODE_BLOCK, EXTENT_ROOT_ENTRIES, 0);
    }
    ext2_node_t *node = node_cache_fresh(filesystem, inode_number, inode);
    if (!node) return VFS_ERROR_NO_MEMORY;
    node->vnode.link_count = type == VFS_TYPE_DIR ? 2 : 1;
    node->vnode.mount = directory->vnode.mount;
    *out = node;
    return inode_store(node);
}

static int directory_initialize(ext2_node_t *directory, uint32_t parent) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    uint64_t physical;
    uint8_t *data = NULL;
    int result = directory_grow(directory, 0, &physical);
    if (result == 0) result = metadata_modify(filesystem, physical, &data);
    if (result < 0) return result;
    uint32_t dot_length = entry_size(1), block_size = filesystem->block_size;
    little_endian_write32(data, 0, (uint32_t)directory->vnode.inode_number);
    record_length_set(data, dot_length);
    data[DIRECTORY_ENTRY_NAME_LENGTH] = 1;
    data[DIRECTORY_ENTRY_FILE_TYPE] = entry_file_type(filesystem, VFS_TYPE_DIR);
    data[DIRECTORY_ENTRY_HEADER] = '.';
    uint8_t *dot_dot = data + dot_length;
    little_endian_write32(dot_dot, 0, parent);
    record_length_set(dot_dot, block_size - dot_length - directory_tail_size(filesystem));
    dot_dot[DIRECTORY_ENTRY_NAME_LENGTH] = 2;
    dot_dot[DIRECTORY_ENTRY_FILE_TYPE] = entry_file_type(filesystem, VFS_TYPE_DIR);
    dot_dot[DIRECTORY_ENTRY_HEADER] = '.';
    dot_dot[DIRECTORY_ENTRY_HEADER + 1] = '.';
    directory_block_checksum_update(directory, data);
    return inode_store(directory);
}

static int symlink_initialize(ext2_node_t *node, const char *target) {
    uint32_t length = (uint32_t)string_length(target);
    if (length < FAST_SYMLINK_MAXIMUM) {
        node->flags &= ~(uint32_t)INODE_FLAG_EXTENTS;
        memory_zero(node->block_map, INODE_BLOCK_BYTES);
        memory_copy(node->block_map, target, length);
        node->vnode.size = length;
        return inode_store(node);
    }
    int64_t written = file_write(node, (const uint8_t *)target, 0, length);
    return written < 0 ? (int)written : written == length ? 0 : VFS_ERROR_NO_SPACE;
}

static int node_create(ext2_node_t *directory, const char *name, uint16_t type, uint16_t permissions,
                       const char *symlink_target, ext2_node_t **out) {
    ext2_filesystem_t *filesystem = directory->filesystem;
    if (type != VFS_TYPE_REG && type != VFS_TYPE_DIR && type != VFS_TYPE_FIFO && type != VFS_TYPE_LNK) return VFS_ERROR_INVALID;
    if (!name[0] || is_dot_name(name)) return VFS_ERROR_EXISTS;
    if (string_length(name) > VFS_NAME_MAX) return VFS_ERROR_NAME_TOO_LONG;
    if (!directory->vnode.link_count) return VFS_ERROR_NOT_FOUND;
    directory_position_t position;
    int result = directory_find(directory, name, &position);
    if (result == 0) return VFS_ERROR_EXISTS;
    if (result != VFS_ERROR_NOT_FOUND) return result;
    uint32_t inode_number = 0;
    uint32_t group = (uint32_t)((directory->vnode.inode_number - 1) / filesystem->inodes_per_group);
    if ((result = inode_allocate(filesystem, group, type == VFS_TYPE_DIR, &inode_number)) < 0) return result;
    ext2_node_t *node = NULL;
    if ((result = node_initialize(directory, inode_number, type, permissions, &node)) < 0) {
        inode_free(filesystem, inode_number, type == VFS_TYPE_DIR);
        return result;
    }
    if (type == VFS_TYPE_DIR) result = directory_initialize(node, (uint32_t)directory->vnode.inode_number);
    else if (type == VFS_TYPE_LNK) result = symlink_initialize(node, symlink_target);
    if (result == 0) result = directory_add(directory, name, inode_number, type);
    if (result < 0) {
        node->vnode.link_count = 0;
        node_destroy(node);
        return result;
    }
    if (type == VFS_TYPE_DIR) {
        directory_link_increment(directory);
        if ((result = inode_store(directory)) < 0) return result;
    }
    *out = node;
    return 0;
}

static int node_unlink(ext2_node_t *directory, const char *name, int remove_directory) {
    if (is_dot_name(name)) return name[1] ? VFS_ERROR_NOT_EMPTY : VFS_ERROR_INVALID;
    directory_position_t position;
    ext2_node_t *child = NULL;
    int result = directory_find(directory, name, &position);
    if (result == 0) result = node_get(directory->filesystem, position.inode_number, directory->vnode.mount, &child);
    if (result < 0) return result;
    int is_directory = child->vnode.type == VFS_TYPE_DIR;
    if (remove_directory && !is_directory) return VFS_ERROR_NOT_DIRECTORY;
    if (!remove_directory && is_directory) return VFS_ERROR_IS_DIRECTORY;
    if (is_directory) {
        int empty = directory_empty(child);
        if (empty < 0) return empty;
        if (!empty) return VFS_ERROR_NOT_EMPTY;
    }
    if ((result = directory_remove(directory, name)) < 0) return result;
    if (is_directory) {
        child->vnode.link_count = 0;
        directory_link_decrement(directory);
        if ((result = inode_store(directory)) < 0) return result;
    } else if (child->vnode.link_count) {
        child->vnode.link_count--;
    }
    return node_unlinked(child);
}

/* Refuses to move a directory into its own subtree by walking ".." up from the destination. */
static int directory_inside(ext2_node_t *directory, uint32_t ancestor) {
    ext2_node_t *current = directory;
    for (uint32_t depth = 0; depth < DIRECTORY_DEPTH_LIMIT; depth++) {
        if (current->vnode.inode_number == ancestor) return 1;
        if (current->vnode.inode_number == ROOT_INODE) return 0;
        directory_position_t position;
        ext2_node_t *parent = NULL;
        int result = directory_find(current, "..", &position);
        if (result == 0) result = node_get(current->filesystem, position.inode_number, current->vnode.mount, &parent);
        if (current != directory) node_forget_if_unused(current);
        if (result < 0) return result;
        current = parent;
    }
    return filesystem_corrupt(directory->filesystem, "directory tree loops");
}

static int rename_check_target(ext2_node_t *source, ext2_node_t *target) {
    if (source->vnode.type != VFS_TYPE_DIR) return target->vnode.type == VFS_TYPE_DIR ? VFS_ERROR_IS_DIRECTORY : 0;
    if (target->vnode.type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    int empty = directory_empty(target);
    return empty < 0 ? empty : empty ? 0 : VFS_ERROR_NOT_EMPTY;
}

static int node_rename(ext2_node_t *old_directory, const char *old_name, ext2_node_t *new_directory, const char *new_name) {
    ext2_filesystem_t *filesystem = old_directory->filesystem;
    if (is_dot_name(old_name) || is_dot_name(new_name)) return VFS_ERROR_INVALID;
    if (string_length(new_name) > VFS_NAME_MAX) return VFS_ERROR_NAME_TOO_LONG;
    directory_position_t position;
    ext2_node_t *source, *target = NULL;
    int result = directory_find(old_directory, old_name, &position);
    if (result == 0) result = node_get(filesystem, position.inode_number, old_directory->vnode.mount, &source);
    if (result < 0) return result;
    result = directory_find(new_directory, new_name, &position);
    if (result == 0) {
        if (position.inode_number == source->vnode.inode_number) return 0;
        if ((result = node_get(filesystem, position.inode_number, new_directory->vnode.mount, &target)) < 0) return result;
        if ((result = rename_check_target(source, target)) < 0) return result;
    } else if (result != VFS_ERROR_NOT_FOUND) {
        return result;
    }
    int is_directory = source->vnode.type == VFS_TYPE_DIR;
    if (is_directory) {
        int inside = directory_inside(new_directory, (uint32_t)source->vnode.inode_number);
        if (inside) return inside < 0 ? inside : VFS_ERROR_INVALID;
    }
    uint32_t source_number = (uint32_t)source->vnode.inode_number;
    result = target ? directory_replace(new_directory, new_name, source_number, source->vnode.type)
                    : directory_add(new_directory, new_name, source_number, source->vnode.type);
    if (result == 0) result = directory_remove(old_directory, old_name);
    if (result == 0 && is_directory && old_directory != new_directory) {
        result = directory_set_parent(source, (uint32_t)new_directory->vnode.inode_number);
        directory_link_decrement(old_directory);
        directory_link_increment(new_directory);
    }
    if (result == 0 && target) {
        if (target->vnode.type == VFS_TYPE_DIR) {
            target->vnode.link_count = 0;
            directory_link_decrement(new_directory);
        } else if (target->vnode.link_count) {
            target->vnode.link_count--;
        }
    }
    if (result == 0) result = inode_store(source);
    if (result == 0) result = inode_store(old_directory);
    if (result == 0) result = inode_store(new_directory);
    if (result == 0 && target) result = node_unlinked(target);
    return result;
}

/* ── Journal ─────────────────────────────────────────────────────────── */

static int journal_checksummed(const ext2_filesystem_t *filesystem) {
    return (filesystem->journal_features & (JOURNAL_FEATURE_CSUM_V2 | JOURNAL_FEATURE_CSUM_V3)) != 0;
}

static uint64_t journal_physical(ext2_filesystem_t *filesystem, uint32_t logical) {
    block_mapping_t mapping;
    if (logical >= filesystem->journal_length || map_block(filesystem->journal, logical, &mapping) < 0 ||
        mapping.uninitialized) return 0;
    return mapping.physical;
}

static int journal_block_transfer(ext2_filesystem_t *filesystem, uint32_t logical, uint8_t *buffer, int writing) {
    uint64_t physical = journal_physical(filesystem, logical);
    if (!physical) return filesystem_corrupt(filesystem, "journal block outside the journal");
    return writing ? device_write_blocks(filesystem, physical, 1, buffer) : device_read_blocks(filesystem, physical, 1, buffer);
}

static uint32_t journal_next(const ext2_filesystem_t *filesystem, uint32_t position) {
    return position + 1 >= filesystem->journal_length ? filesystem->journal_first : position + 1;
}

static int journal_superblock_write(ext2_filesystem_t *filesystem, uint32_t start, uint32_t sequence) {
    uint8_t *superblock = filesystem->journal_superblock;
    big_endian_write32(superblock, JOURNAL_START, start);
    big_endian_write32(superblock, JOURNAL_SEQUENCE, sequence);
    if (journal_checksummed(filesystem)) {
        big_endian_write32(superblock, JOURNAL_SUPERBLOCK_CHECKSUM, 0);
        big_endian_write32(superblock, JOURNAL_SUPERBLOCK_CHECKSUM, crc32c_update(~0u, superblock, JOURNAL_SUPERBLOCK_BYTES));
    }
    return journal_block_transfer(filesystem, 0, superblock, 1);
}

static uint32_t journal_tag_flags(const ext2_filesystem_t *filesystem, const uint8_t *tag) {
    return (filesystem->journal_features & JOURNAL_FEATURE_CSUM_V3) ? big_endian_read32(tag, 4) : big_endian_read16(tag, 6);
}

static uint64_t journal_tag_block(const ext2_filesystem_t *filesystem, const uint8_t *tag) {
    uint64_t block = big_endian_read32(tag, 0);
    if (filesystem->journal_features & JOURNAL_FEATURE_64BIT) block |= (uint64_t)big_endian_read32(tag, 8) << 32;
    return block;
}

static void journal_tag_write(const ext2_filesystem_t *filesystem, uint8_t *tag, uint64_t block, uint32_t flags,
                              uint32_t checksum) {
    big_endian_write32(tag, 0, (uint32_t)block);
    if (filesystem->journal_features & JOURNAL_FEATURE_CSUM_V3) {
        big_endian_write32(tag, 4, flags);
        big_endian_write32(tag, 8, (uint32_t)(block >> 32));
        big_endian_write32(tag, 12, checksum);
        return;
    }
    big_endian_write16(tag, 4, (filesystem->journal_features & JOURNAL_FEATURE_CSUM_V2) ? checksum : 0);
    big_endian_write16(tag, 6, flags);
    if (filesystem->journal_features & JOURNAL_FEATURE_64BIT) big_endian_write32(tag, 8, (uint32_t)(block >> 32));
}

static uint32_t journal_block_checksum(const ext2_filesystem_t *filesystem, uint32_t sequence, const uint8_t *data) {
    uint8_t sequence_bytes[4];
    big_endian_write32(sequence_bytes, 0, sequence);
    uint32_t checksum = crc32c_update(filesystem->journal_checksum_seed, sequence_bytes, sizeof(sequence_bytes));
    return crc32c_update(checksum, data, filesystem->block_size);
}

/* Checksum over a whole journal block whose checksum field (at offset) reads as zero. */
static void journal_block_seal(const ext2_filesystem_t *filesystem, uint8_t *block, uint32_t offset) {
    if (!journal_checksummed(filesystem)) return;
    big_endian_write32(block, offset, 0);
    big_endian_write32(block, offset, crc32c_update(filesystem->journal_checksum_seed, block, filesystem->block_size));
}

static void journal_header_write(uint8_t *block, uint32_t type, uint32_t sequence) {
    big_endian_write32(block, 0, JOURNAL_MAGIC);
    big_endian_write32(block, JOURNAL_HEADER_TYPE, type);
    big_endian_write32(block, JOURNAL_HEADER_SEQUENCE, sequence);
}

/* Journal blocks a transaction of count blocks takes: its descriptor blocks, the copies and the commit block. */
static uint32_t journal_blocks_needed(const ext2_filesystem_t *filesystem, uint32_t count) {
    uint32_t tags = filesystem->journal_tags_per_descriptor;
    return count + (count + tags - 1) / tags + 1;
}

/* Blocks staged for one write request while their numbers stay contiguous. */
typedef struct write_batch {
    uint8_t *buffer;          /* WRITE_BATCH_BLOCKS blocks */
    uint64_t first;
    uint32_t count;
} write_batch_t;

static int write_batch_flush(ext2_filesystem_t *filesystem, write_batch_t *batch) {
    int result = batch->count ? device_write_blocks(filesystem, batch->first, batch->count, batch->buffer) : 0;
    batch->count = 0;
    return result;
}

/* The staging slot for block physical; the batch is written first when physical does not continue it or it is full. */
static int write_batch_slot(ext2_filesystem_t *filesystem, write_batch_t *batch, uint64_t physical, uint8_t **slot) {
    if (batch->count && (physical != batch->first + batch->count || batch->count == WRITE_BATCH_BLOCKS)) {
        int result = write_batch_flush(filesystem, batch);
        if (result < 0) return result;
    }
    if (!batch->count) batch->first = physical;
    *slot = batch->buffer + (uint64_t)batch->count++ * filesystem->block_size;
    return 0;
}

typedef struct journal_writer {
    uint8_t             *descriptor;
    write_batch_t        batch;
    transaction_block_t *entry;          /* next block to log */
    uint32_t             sequence;
    uint32_t             position;       /* next free journal block */
} journal_writer_t;

/* Writes one descriptor block and up to a descriptor's worth of escaped block copies behind it. */
static int journal_log_descriptor(ext2_filesystem_t *filesystem, journal_writer_t *writer, uint32_t remaining) {
    uint32_t block_size = filesystem->block_size, offset = JOURNAL_HEADER_SIZE, descriptor_position = writer->position++;
    uint32_t count = remaining < filesystem->journal_tags_per_descriptor ? remaining : filesystem->journal_tags_per_descriptor;
    memory_zero(writer->descriptor, block_size);
    journal_header_write(writer->descriptor, JOURNAL_DESCRIPTOR_BLOCK, writer->sequence);
    for (uint32_t index = 0; index < count; index++) {
        while (writer->entry->absent) writer->entry = writer->entry->next;
        transaction_block_t *entry = writer->entry;
        writer->entry = entry->next;
        uint32_t flags = (index ? JOURNAL_TAG_SAME_UUID : 0) | (index + 1 == count ? JOURNAL_TAG_LAST : 0);
        uint64_t physical = journal_physical(filesystem, writer->position++);
        uint8_t *copy = NULL;
        if (!physical) return filesystem_corrupt(filesystem, "journal block outside the journal");
        int result = write_batch_slot(filesystem, &writer->batch, physical, &copy);
        if (result < 0) return result;
        memory_copy(copy, entry->data, block_size);
        if (big_endian_read32(copy, 0) == JOURNAL_MAGIC) { big_endian_write32(copy, 0, 0); flags |= JOURNAL_TAG_ESCAPE; }
        journal_tag_write(filesystem, writer->descriptor + offset, entry->hash_link.key, flags,
                          journal_block_checksum(filesystem, writer->sequence, copy));
        offset += filesystem->journal_tag_size;
        if (!index) {
            memory_copy(writer->descriptor + offset, filesystem->journal_superblock + JOURNAL_UUID, UUID_SIZE);
            offset += UUID_SIZE;
        }
    }
    journal_block_seal(filesystem, writer->descriptor, block_size - JOURNAL_TAIL_SIZE);
    return journal_block_transfer(filesystem, descriptor_position, writer->descriptor, 1);
}

static int journal_write_commit_block(ext2_filesystem_t *filesystem, journal_writer_t *writer) {
    uint64_t seconds = (uint64_t)linux_realtime_seconds();
    memory_zero(writer->descriptor, filesystem->block_size);
    journal_header_write(writer->descriptor, JOURNAL_COMMIT_BLOCK, writer->sequence);
    big_endian_write32(writer->descriptor, JOURNAL_COMMIT_SECONDS, (uint32_t)(seconds >> 32));
    big_endian_write32(writer->descriptor, JOURNAL_COMMIT_SECONDS + 4, (uint32_t)seconds);
    journal_block_seal(filesystem, writer->descriptor, JOURNAL_COMMIT_CHECKSUM);
    return journal_block_transfer(filesystem, writer->position++, writer->descriptor, 1);
}

/* Ordered mode: data is already on disk; log the metadata after the previous transaction, flush, commit, flush. */
static int journal_commit(ext2_filesystem_t *filesystem, uint32_t count, uint8_t *staging) {
    int result = filesystem->recover_flag_set ? 0 : superblock_write_recover_flag(filesystem, 1);
    if (result == 0 && !filesystem->journal_in_use) {
        result = journal_superblock_write(filesystem, filesystem->journal_first, filesystem->journal_sequence);
        filesystem->journal_in_use = result == 0;
    }
    if (result < 0) return result;
    journal_writer_t writer = { kmalloc(filesystem->block_size), { staging, 0, 0 }, filesystem->transaction_blocks,
                                filesystem->journal_sequence, filesystem->journal_head };
    if (!writer.descriptor) result = VFS_ERROR_NO_MEMORY;
    for (uint32_t logged = 0; logged < count && result == 0; logged += filesystem->journal_tags_per_descriptor)
        result = journal_log_descriptor(filesystem, &writer, count - logged);
    if (result == 0) result = write_batch_flush(filesystem, &writer.batch);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    if (result == 0) result = journal_write_commit_block(filesystem, &writer);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    kfree(writer.descriptor);
    if (result == 0) {
        filesystem->journal_sequence++;
        filesystem->journal_head = writer.position;
    }
    return result;
}

/* Once the home locations are durable the journal is empty again and its space can be reused. */
static int journal_empty(ext2_filesystem_t *filesystem) {
    if (!filesystem->journal_in_use) return 0;
    if (block_flush(filesystem->device) < 0) return VFS_ERROR_IO;
    filesystem->journal_head = filesystem->journal_first;
    filesystem->journal_in_use = 0;
    return journal_superblock_write(filesystem, 0, filesystem->journal_sequence);
}

/* Freed blocks may be reused for data, so no logged copy of them may stay replayable (no revoke records needed). */
static int journal_must_empty(const ext2_filesystem_t *filesystem) {
    return filesystem->transaction_freed ||
           filesystem->journal_length - filesystem->journal_head < journal_blocks_needed(filesystem, filesystem->transaction_limit);
}

/* Merge sort by block number, so neighbouring blocks go to the journal and home in shared requests. */
static transaction_block_t *transaction_sort(transaction_block_t *list) {
    if (!list || !list->next) return list;
    transaction_block_t *slow = list, *fast = list->next;
    while (fast && fast->next) { slow = slow->next; fast = fast->next->next; }
    transaction_block_t *second = transaction_sort(slow->next), *head = NULL, **tail = &head;
    slow->next = NULL;
    for (transaction_block_t *first = transaction_sort(list); first || second; tail = &(*tail)->next) {
        if (!second || (first && first->hash_link.key < second->hash_link.key)) { *tail = first; first = first->next; }
        else { *tail = second; second = second->next; }
    }
    return head;
}

static int transaction_write_home(ext2_filesystem_t *filesystem, uint8_t *staging) {
    write_batch_t batch = { staging, 0, 0 };
    int result = 0;
    for (transaction_block_t *entry = filesystem->transaction_blocks; entry && result == 0; entry = entry->next) {
        if (entry->absent) continue;
        uint8_t *slot = NULL;
        if ((result = write_batch_slot(filesystem, &batch, entry->hash_link.key, &slot)) < 0) break;
        memory_copy(slot, entry->data, filesystem->block_size);
        cache_store(filesystem, entry->hash_link.key, entry->data);
        descriptors_committed(filesystem, entry);
    }
    return result == 0 ? write_batch_flush(filesystem, &batch) : result;
}

static int transaction_commit(ext2_filesystem_t *filesystem) {
    uint32_t count = 0;
    for (transaction_block_t *entry = filesystem->transaction_blocks; entry; entry = entry->next) count += !entry->absent;
    if (!count) { transaction_discard(filesystem); return 0; }
    if (filesystem->corrupt) { transaction_discard(filesystem); return VFS_ERROR_IO; }
    uint8_t *staging = kmalloc((uint64_t)WRITE_BATCH_BLOCKS * filesystem->block_size);
    filesystem->transaction_blocks = transaction_sort(filesystem->transaction_blocks);
    int result = !staging ? VFS_ERROR_NO_MEMORY : filesystem->journal ? journal_commit(filesystem, count, staging) : 0;
    if (result == 0) result = transaction_write_home(filesystem, staging);
    kfree(staging);
    if (result == 0 && filesystem->journal && journal_must_empty(filesystem)) result = journal_empty(filesystem);
    transaction_discard(filesystem);
    filesystem->commits++;
    if (result < 0) filesystem_corrupt(filesystem, "metadata write failed");
    return result;
}

static int revoke_record(revoke_table_t *table, uint64_t block, uint32_t sequence) {
    for (uint32_t index = 0; index < table->count; index++) {
        if (table->entries[index].block != block) continue;
        if ((int32_t)(sequence - table->entries[index].sequence) > 0) table->entries[index].sequence = sequence;
        return 0;
    }
    if (table->count == table->capacity) {
        uint32_t capacity = table->capacity ? table->capacity * 2 : REVOKE_TABLE_INITIAL_CAPACITY;
        revoke_entry_t *entries = kmalloc(capacity * sizeof(revoke_entry_t));
        if (!entries) return VFS_ERROR_NO_MEMORY;
        memory_copy(entries, table->entries, table->count * sizeof(revoke_entry_t));
        kfree(table->entries);
        table->entries = entries;
        table->capacity = capacity;
    }
    table->entries[table->count++] = (revoke_entry_t){ block, sequence };
    return 0;
}

static int revoke_covers(const revoke_table_t *table, uint64_t block, uint32_t sequence) {
    for (uint32_t index = 0; index < table->count; index++)
        if (table->entries[index].block == block) return (int32_t)(table->entries[index].sequence - sequence) >= 0;
    return 0;
}

static int journal_replay_tags(ext2_filesystem_t *filesystem, const uint8_t *descriptor, uint32_t *position,
                               uint32_t sequence, int pass, const revoke_table_t *revokes, uint8_t *data) {
    uint32_t end = filesystem->block_size - (journal_checksummed(filesystem) ? JOURNAL_TAIL_SIZE : 0);
    for (uint32_t offset = JOURNAL_HEADER_SIZE; offset + filesystem->journal_tag_size <= end;) {
        const uint8_t *tag = descriptor + offset;
        uint32_t flags = journal_tag_flags(filesystem, tag);
        uint64_t home = journal_tag_block(filesystem, tag);
        offset += filesystem->journal_tag_size + ((flags & JOURNAL_TAG_SAME_UUID) ? 0 : UUID_SIZE);
        if (pass == JOURNAL_PASS_REPLAY && !revoke_covers(revokes, home, sequence)) {
            if (!block_valid(filesystem, home) && home != filesystem->superblock_block)
                return filesystem_corrupt(filesystem, "journal names a block outside the volume");
            int result = journal_block_transfer(filesystem, *position, data, 0);
            if (result < 0) return result;
            if (flags & JOURNAL_TAG_ESCAPE) big_endian_write32(data, 0, JOURNAL_MAGIC);
            if ((result = device_write_blocks(filesystem, home, 1, data)) < 0) return result;
        }
        *position = journal_next(filesystem, *position);
        if (flags & JOURNAL_TAG_LAST) break;
    }
    return 0;
}

static int journal_record_revokes(ext2_filesystem_t *filesystem, const uint8_t *block, uint32_t sequence, revoke_table_t *revokes) {
    uint32_t entry = (filesystem->journal_features & JOURNAL_FEATURE_64BIT) ? 8 : 4;
    uint32_t count = big_endian_read32(block, JOURNAL_REVOKE_COUNT);
    if (count > filesystem->block_size) count = filesystem->block_size;
    for (uint32_t offset = JOURNAL_REVOKE_HEADER_SIZE; offset + entry <= count; offset += entry) {
        uint64_t revoked = entry == 8 ? (uint64_t)big_endian_read32(block, offset) << 32 | big_endian_read32(block, offset + 4)
                                      : big_endian_read32(block, offset);
        int result = revoke_record(revokes, revoked, sequence);
        if (result < 0) return result;
    }
    return 0;
}

/* One jbd2 recovery pass: scan finds the last committed transaction, then revokes, then replay. */
static int journal_walk(ext2_filesystem_t *filesystem, int pass, revoke_table_t *revokes, uint32_t *end_sequence) {
    uint8_t *block = kmalloc(filesystem->block_size), *data = kmalloc(filesystem->block_size);
    uint32_t position = big_endian_read32(filesystem->journal_superblock, JOURNAL_START);
    uint32_t sequence = big_endian_read32(filesystem->journal_superblock, JOURNAL_SEQUENCE);
    int result = block && data ? 0 : VFS_ERROR_NO_MEMORY;
    for (uint32_t steps = 0; steps < filesystem->journal_length && result == 0; steps++) {
        if (pass != JOURNAL_PASS_SCAN && sequence == *end_sequence) break;
        if ((result = journal_block_transfer(filesystem, position, block, 0)) < 0) break;
        if (big_endian_read32(block, 0) != JOURNAL_MAGIC || big_endian_read32(block, JOURNAL_HEADER_SEQUENCE) != sequence) break;
        uint32_t type = big_endian_read32(block, JOURNAL_HEADER_TYPE);
        position = journal_next(filesystem, position);
        if (type == JOURNAL_DESCRIPTOR_BLOCK) {
            result = journal_replay_tags(filesystem, block, &position, sequence, pass, revokes, data);
        } else if (type == JOURNAL_COMMIT_BLOCK) {
            if (pass == JOURNAL_PASS_SCAN) *end_sequence = sequence + 1;
            sequence++;
        } else if (type == JOURNAL_REVOKE_BLOCK) {
            if (pass == JOURNAL_PASS_REVOKE) result = journal_record_revokes(filesystem, block, sequence, revokes);
        } else {
            break;
        }
    }
    kfree(block);
    kfree(data);
    return result;
}

static int journal_recover(ext2_filesystem_t *filesystem, int recover_flag) {
    if (!recover_flag && !big_endian_read32(filesystem->journal_superblock, JOURNAL_START)) return 0;
    uint32_t first_sequence = big_endian_read32(filesystem->journal_superblock, JOURNAL_SEQUENCE), end_sequence = first_sequence;
    revoke_table_t revokes = { NULL, 0, 0 };
    int result = 0;
    if (big_endian_read32(filesystem->journal_superblock, JOURNAL_START)) {
        result = journal_walk(filesystem, JOURNAL_PASS_SCAN, &revokes, &end_sequence);
        if (result == 0) result = journal_walk(filesystem, JOURNAL_PASS_REVOKE, &revokes, &end_sequence);
        if (result == 0) result = journal_walk(filesystem, JOURNAL_PASS_REPLAY, &revokes, &end_sequence);
    }
    kfree(revokes.entries);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    if (result < 0) return result;
    filesystem->journal_sequence = end_sequence;
    if ((result = journal_superblock_write(filesystem, 0, end_sequence)) == 0) result = superblock_write_recover_flag(filesystem, 0);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    if (result == 0 && end_sequence != first_sequence) log_device(filesystem->device, "journal replayed");
    return result;
}

static int journal_open(ext2_filesystem_t *filesystem, uint32_t inode_number) {
    uint32_t block_size = filesystem->block_size;
    int result = node_get(filesystem, inode_number, NULL, &filesystem->journal);
    if (result < 0) return result;
    vnode_retain(&filesystem->journal->vnode);       /* the filesystem keeps its journal inode */
    filesystem->journal_length = 1;                  /* only the journal superblock is readable until it is parsed */
    filesystem->journal_superblock = kmalloc(block_size);
    if (!filesystem->journal_superblock) return VFS_ERROR_NO_MEMORY;
    if ((result = journal_block_transfer(filesystem, 0, filesystem->journal_superblock, 0)) < 0) return result;
    const uint8_t *superblock = filesystem->journal_superblock;
    uint32_t type = big_endian_read32(superblock, JOURNAL_HEADER_TYPE);
    uint32_t length = big_endian_read32(superblock, JOURNAL_LENGTH), first = big_endian_read32(superblock, JOURNAL_FIRST);
    if (big_endian_read32(superblock, 0) != JOURNAL_MAGIC || (type != JOURNAL_SUPERBLOCK_V1 && type != JOURNAL_SUPERBLOCK_V2) ||
        big_endian_read32(superblock, JOURNAL_BLOCK_SIZE) != block_size || length > filesystem->journal->vnode.size / block_size ||
        !first || first + JOURNAL_COMMIT_OVERHEAD + 1 > length) return VFS_ERROR_INVALID;
    filesystem->journal_features = type == JOURNAL_SUPERBLOCK_V2 ? big_endian_read32(superblock, JOURNAL_INCOMPATIBLE) : 0;
    if (filesystem->journal_features & ~(uint32_t)JOURNAL_FEATURES_SUPPORTED) return VFS_ERROR_NOT_SUPPORTED;
    filesystem->journal_first = first;
    filesystem->journal_head = first;
    filesystem->journal_length = length;
    filesystem->journal_sequence = big_endian_read32(superblock, JOURNAL_SEQUENCE);
    filesystem->journal_checksum_seed = crc32c_update(~0u, superblock + JOURNAL_UUID, UUID_SIZE);
    if (filesystem->journal_features & JOURNAL_FEATURE_CSUM_V3) {
        filesystem->journal_tag_size = JOURNAL_TAG3_SIZE;
    } else {
        filesystem->journal_tag_size = JOURNAL_TAG_BASE_SIZE +
            ((filesystem->journal_features & JOURNAL_FEATURE_64BIT) ? JOURNAL_TAG_HIGH_SIZE : 0) +
            ((filesystem->journal_features & JOURNAL_FEATURE_CSUM_V2) ? JOURNAL_TAG_CSUM_V2_EXTRA : 0);
    }
    uint32_t tag_space = block_size - JOURNAL_HEADER_SIZE - UUID_SIZE - (journal_checksummed(filesystem) ? JOURNAL_TAIL_SIZE : 0);
    filesystem->journal_tags_per_descriptor = tag_space / filesystem->journal_tag_size;
    while (filesystem->transaction_limit > 1 && journal_blocks_needed(filesystem, filesystem->transaction_limit) > length - first)
        filesystem->transaction_limit = (length - first - 1) * filesystem->journal_tags_per_descriptor / (filesystem->journal_tags_per_descriptor + 1);
    if (filesystem->transaction_target > filesystem->transaction_limit / 2) filesystem->transaction_target = filesystem->transaction_limit / 2;
    return 0;
}

/* ── VFS operations ──────────────────────────────────────────────────── */

/* Marks the node as used by the running operation, so a failure reloads it. */
static ext2_node_t *node_of(vnode_t *vnode) {
    ext2_node_t *node = vnode->private;
    node->touched_operation = node->filesystem->operation_sequence;
    return node;
}

static ext2_filesystem_t *operation_begin(vnode_t *vnode) {
    ext2_filesystem_t *filesystem = ((ext2_node_t *)vnode->private)->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    filesystem->operation_sequence++;
    return filesystem;
}

static void node_reload(ext2_node_t *node) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint8_t *inode = kmalloc(filesystem->inode_size);
    if (inode && inode_read(filesystem, (uint32_t)node->vnode.inode_number, inode) == 0) node_load_inode(node, inode);
    else filesystem_corrupt(filesystem, "inode unreadable after a failed operation");
    kfree(inode);
    node->orphan = 0;
}

/* The on-disk orphan chain says which cached nodes are orphans (all runtime orphans are cached). */
static void orphans_mark(ext2_filesystem_t *filesystem) {
    if (metadata_read(filesystem, filesystem->superblock_block, filesystem->scratch) < 0) return;
    uint32_t head = little_endian_read32(filesystem->scratch + filesystem->superblock_offset, SUPERBLOCK_LAST_ORPHAN);
    for (uint32_t steps = 0; head && steps < filesystem->inode_count; steps++) {
        ext2_node_t *node = node_cached(filesystem, head);
        if (!node) return;
        node->orphan = 1;
        head = node->deletion_time;
    }
}

/* After a failed operation its transaction is dropped and every node it touched is read back from disk. */
static void nodes_reload_touched(ext2_filesystem_t *filesystem) {
    node_hash_t *nodes = &filesystem->nodes;
    for (uint32_t bucket = 0; bucket < nodes->bucket_count; bucket++)
        for (node_hash_link_t *link = nodes->buckets[bucket]; link; link = link->next) {
            ext2_node_t *node = node_from_link(link);
            if (node->touched_operation == filesystem->operation_sequence && node != filesystem->journal) node_reload(node);
        }
    orphans_mark(filesystem);
    for (uint32_t bucket = 0; bucket < nodes->bucket_count; bucket++)
        for (node_hash_link_t *link = nodes->buckets[bucket], *following; link; link = following) {
            following = link->next;
            ext2_node_t *node = node_from_link(link);
            if (node->touched_operation == filesystem->operation_sequence && !node->vnode.link_count &&
                !vnode_in_use(&node->vnode) && !node->orphan) node_forget(node);
        }
}

/* A failed mount start drops everything it changed. */
static void transaction_abort(ext2_filesystem_t *filesystem) {
    transaction_discard(filesystem);
    nodes_reload_touched(filesystem);
}

/* ── Group commit ────────────────────────────────────────────────────── */

static wait_queue_t commit_queue = WAIT_QUEUE_INITIALIZER;
static ext2_filesystem_t *commit_filesystems;
static sleep_lock_t commit_list_lock = SLEEP_LOCK_INITIALIZER;   /* held across a commit pass, so umount never frees a volume in use */
static int commit_thread_started;

static uint64_t commit_earliest_deadline(void) {
    uint64_t earliest = 0;
    for (ext2_filesystem_t *filesystem = __atomic_load_n(&commit_filesystems, __ATOMIC_ACQUIRE); filesystem;
         filesystem = filesystem->commit_next) {
        uint64_t deadline = __atomic_load_n(&filesystem->commit_deadline, __ATOMIC_RELAXED);
        if (deadline && (!earliest || deadline < earliest)) earliest = deadline;
    }
    return earliest;
}

static int commit_pending(void *context) {
    (void)context;
    return commit_earliest_deadline() != 0;
}

/* jbd2's kjournald2: sleeps until a transaction is due, commits it, and sleeps on the queue while nothing is pending. */
static void commit_thread(void) {
    for (;;) {
        wait_queue_wait(&commit_queue, commit_pending, NULL);
        sched_sleep_until(commit_earliest_deadline());
        sleep_lock_acquire(&commit_list_lock);
        for (ext2_filesystem_t *filesystem = __atomic_load_n(&commit_filesystems, __ATOMIC_ACQUIRE); filesystem;
             filesystem = filesystem->commit_next) {
            uint64_t deadline = __atomic_load_n(&filesystem->commit_deadline, __ATOMIC_RELAXED);
            if (!deadline || deadline > tick_count) continue;
            sleep_lock_acquire(&filesystem->lock);
            if (filesystem->commit_deadline && filesystem->commit_deadline <= tick_count) transaction_commit(filesystem);
            sleep_lock_release(&filesystem->lock);
        }
        sleep_lock_release(&commit_list_lock);
    }
}

static void commit_schedule(ext2_filesystem_t *filesystem) {
    __atomic_store_n(&filesystem->commit_deadline, tick_count + COMMIT_INTERVAL_TICKS, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&commit_thread_started, 1, __ATOMIC_ACQ_REL)) kernel_thread_start(commit_thread);
    wait_queue_wake_all(&commit_queue);
}

/* The caller holds commit_list_lock, and readers never sleep while they walk, so unlinking needs no atomics. */
static void commit_unregister(ext2_filesystem_t *filesystem) {
    ext2_filesystem_t **link = &commit_filesystems;
    while (*link && *link != filesystem) link = &(*link)->commit_next;
    if (*link) *link = filesystem->commit_next;
}

static void commit_register(ext2_filesystem_t *filesystem) {
    filesystem->commit_next = __atomic_load_n(&commit_filesystems, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&commit_filesystems, &filesystem->commit_next, filesystem, 0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {}
}

/* A failed operation is undone alone; a finished one joins the running transaction, which commits when it is large,
   when it freed blocks (they must not be reused before the free is durable) or when the commit thread's timer runs out. */
static int64_t operation_end(ext2_filesystem_t *filesystem, int64_t result) {
    int committed = 0;
    if (result < 0 && filesystem->operation_blocks) {
        operation_undo(filesystem);
        filesystem->transaction_freed = 0;
        nodes_reload_touched(filesystem);
    } else {
        operation_keep(filesystem);
        if (filesystem->transaction_freed || filesystem->transaction_count >= filesystem->transaction_target)
            committed = transaction_commit(filesystem);
        else if (filesystem->transaction_count && !filesystem->commit_deadline)
            commit_schedule(filesystem);
    }
    sleep_lock_release(&filesystem->lock);
    return result < 0 ? result : committed < 0 ? committed : result;
}

static void ext2_release(vnode_t *vnode) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    int result = vnode_release_finish(vnode) ? node_evict(node_of(vnode)) : 0;
    if (operation_end(filesystem, result) < 0) log_device(filesystem->device, "freeing an unlinked inode failed");
}

static int64_t locked_write(vnode_t *vnode, const uint8_t *chunk, uint64_t offset, uint64_t length) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    int64_t result = filesystem->read_only ? VFS_ERROR_READ_ONLY
                   : vnode->type != VFS_TYPE_REG ? VFS_ERROR_INVALID
                   : file_write(node_of(vnode), chunk, offset, length);
    return operation_end(filesystem, result);
}

/* buffer is kernel memory: the syscall layer copies user memory outside every filesystem lock (docs/kernel/filesystems.md). */
static int64_t ext2_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    return operation_end(filesystem, file_read(node_of(vnode), buffer, offset, length));
}

/* Long writes go in pieces, so one operation never pins more metadata blocks than a transaction holds. */
static int64_t ext2_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    uint64_t done = 0;
    int64_t result = 0;
    while (done < length) {
        uint64_t piece = length - done < WRITE_PIECE_BYTES ? length - done : WRITE_PIECE_BYTES;
        result = locked_write(vnode, (const uint8_t *)buffer + done, offset + done, piece);
        if (result <= 0) break;
        done += (uint64_t)result;
        if ((uint64_t)result < piece) break;
    }
    return done ? (int64_t)done : result;
}

static int ext2_truncate(vnode_t *vnode, uint64_t size) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    int result = filesystem->read_only ? VFS_ERROR_READ_ONLY
               : vnode->type != VFS_TYPE_REG ? VFS_ERROR_INVALID
               : file_truncate(node_of(vnode), size);
    return (int)operation_end(filesystem, result);
}

static int ext2_lookup(vnode_t *directory, const char *name, vnode_t **out) {
    ext2_filesystem_t *filesystem = operation_begin(directory);
    directory_position_t position;
    ext2_node_t *child = NULL;
    int result = directory_find(node_of(directory), name, &position);
    if (result == 0) result = node_get(filesystem, position.inode_number, directory->mount, &child);
    if (result == 0) {
        vnode_retain(&child->vnode);
        *out = &child->vnode;
    }
    return (int)operation_end(filesystem, result);
}

static int ext2_readdir(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    ext2_filesystem_t *filesystem = operation_begin(directory);
    uint32_t inode_number = 0;
    uint8_t file_type;
    int result = directory_next(node_of(directory), cursor, &inode_number, &file_type, entry->name);
    if (result == 1) {
        entry->inode_number = inode_number;
        entry->type = entry_vfs_type(file_type);
    }
    return (int)operation_end(filesystem, result);
}

static int ext2_create(vnode_t *directory, const char *name, uint32_t mode, vnode_t **out) {
    ext2_filesystem_t *filesystem = operation_begin(directory);
    ext2_node_t *created = NULL;
    int result = filesystem->read_only ? VFS_ERROR_READ_ONLY
               : node_create(node_of(directory), name, mode & VFS_TYPE_MASK, mode & 07777, NULL, &created);
    if (result == 0) {
        vnode_retain(&created->vnode);
        *out = &created->vnode;
    }
    return (int)operation_end(filesystem, result);
}

static int ext2_symlink(vnode_t *directory, const char *name, const char *target) {
    ext2_filesystem_t *filesystem = operation_begin(directory);
    ext2_node_t *created = NULL;
    int result = filesystem->read_only ? VFS_ERROR_READ_ONLY
               : string_length(target) >= filesystem->block_size ? VFS_ERROR_NAME_TOO_LONG
               : node_create(node_of(directory), name, VFS_TYPE_LNK, 0777, target, &created);
    if (result == 0) node_forget_if_unused(created);
    return (int)operation_end(filesystem, result);
}

static int ext2_unlink(vnode_t *directory, const char *name, int remove_directory) {
    ext2_filesystem_t *filesystem = operation_begin(directory);
    int result = filesystem->read_only ? VFS_ERROR_READ_ONLY : node_unlink(node_of(directory), name, remove_directory);
    return (int)operation_end(filesystem, result);
}

static int ext2_rename(vnode_t *old_directory, const char *old_name, vnode_t *new_directory, const char *new_name) {
    ext2_filesystem_t *filesystem = operation_begin(old_directory);
    int result = filesystem->read_only ? VFS_ERROR_READ_ONLY
               : node_of(new_directory)->filesystem != filesystem ? VFS_ERROR_CROSS_DEVICE
               : node_rename(node_of(old_directory), old_name, node_of(new_directory), new_name);
    return (int)operation_end(filesystem, result);
}

static int64_t ext2_readlink(vnode_t *vnode, char *buffer, uint64_t size) {
    ext2_filesystem_t *filesystem = node_of(vnode)->filesystem;
    if (size > filesystem->block_size) size = filesystem->block_size;
    char *target = kmalloc(size ? size : 1);
    if (!target) return VFS_ERROR_NO_MEMORY;
    operation_begin(vnode);
    int64_t result = operation_end(filesystem, symlink_read(node_of(vnode), target, size));
    if (result > 0) memory_copy(buffer, target, (uint64_t)result);
    kfree(target);
    return result;
}

static int ext2_set_attributes(vnode_t *vnode, const vfs_attributes_t *attributes) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    int result = VFS_ERROR_READ_ONLY;
    if (!filesystem->read_only) {
        vnode->permissions = (uint16_t)(attributes->permissions & VFS_PERMISSION_BITS);
        vnode->uid = attributes->uid;
        vnode->gid = attributes->gid;
        result = inode_store(node_of(vnode));
    }
    return (int)operation_end(filesystem, result);
}

/* Commits the running transaction now, marks the journal clean and drains the device cache. */
static int ext2_sync(vnode_t *vnode) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    filesystem->commits_requested += filesystem->transaction_count != 0;
    int result = transaction_commit(filesystem);
    if (result == 0 && filesystem->journal) result = journal_empty(filesystem);
    if (result == 0 && filesystem->recover_flag_set) result = superblock_write_recover_flag(filesystem, 0);
    if (result == 0 && !filesystem->read_only && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    return (int)operation_end(filesystem, result);
}

/* Block counts of the superblock as the running transaction left them; blocks reserved for root are not available. */
static int ext2_statistics(vnode_t *vnode, vfs_statistics_t *out) {
    ext2_filesystem_t *filesystem = operation_begin(vnode);
    uint8_t *block = kmalloc(filesystem->block_size);
    int result = block ? metadata_read(filesystem, filesystem->superblock_block, block) : VFS_ERROR_NO_MEMORY;
    if (result == 0) {
        const uint8_t *superblock = block + filesystem->superblock_offset;
        int wide = (filesystem->incompatible_features & INCOMPATIBLE_64BIT) != 0;
        uint64_t free_blocks = little_endian_read32(superblock, SUPERBLOCK_FREE_BLOCKS_LOW);
        uint64_t reserved = little_endian_read32(superblock, SUPERBLOCK_RESERVED_BLOCKS_LOW);
        if (wide) free_blocks |= (uint64_t)little_endian_read32(superblock, SUPERBLOCK_FREE_BLOCKS_HIGH) << 32;
        if (wide) reserved |= (uint64_t)little_endian_read32(superblock, SUPERBLOCK_RESERVED_BLOCKS_HIGH) << 32;
        *out = (vfs_statistics_t){ .magic = EXT4_MAGIC, .block_size = filesystem->block_size, .blocks = filesystem->block_count,
                                   .free_blocks = free_blocks, .available_blocks = free_blocks > reserved ? free_blocks - reserved : 0,
                                   .files = filesystem->inode_count, .free_files = little_endian_read32(superblock, SUPERBLOCK_FREE_INODES),
                                   .name_length_max = VFS_NAME_MAX, .read_only = filesystem->read_only };
    }
    kfree(block);
    return (int)operation_end(filesystem, result);
}

static vnode_ops_t ext2_ops = {
    .statistics = ext2_statistics, .release = ext2_release, .read = ext2_read, .write = ext2_write, .lookup = ext2_lookup,
    .readdir = ext2_readdir, .create = ext2_create, .unlink = ext2_unlink, .rename = ext2_rename,
    .symlink = ext2_symlink, .readlink = ext2_readlink, .truncate = ext2_truncate, .sync = ext2_sync,
    .set_attributes = ext2_set_attributes, .unmount = ext2_unmount,
    .page = page_cache_shared_page, .read_page = page_cache_read_page,
};

/* ── /proc/fs/jbd2/<device>-<journal inode>/info ─────────────────────── */

#define JOURNAL_INFO_CAPACITY        128

/* The first line of the Linux file: how many transactions committed, how many sync asked for, their maximum size. */
static int64_t journal_info_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    const ext2_filesystem_t *filesystem = vnode->private;
    if (!filesystem) return 0;
    char characters[JOURNAL_INFO_CAPACITY];
    text_t text = TEXT_INITIALIZER(characters);
    text_append_decimal(&text, filesystem->commits);
    text_append(&text, " transactions (");
    text_append_decimal(&text, filesystem->commits_requested);
    text_append(&text, " requested), each up to ");
    text_append_decimal(&text, filesystem->transaction_limit);
    text_append(&text, " blocks\n");
    if (offset >= text.length) return 0;
    if (length > text.length - offset) length = text.length - offset;
    memory_copy(buffer, characters + offset, length);
    return (int64_t)length;
}

/* An open descriptor may outlive the volume; the node goes once it is unlinked and unreferenced. */
static void journal_info_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode) && !vnode->link_count) kfree(vnode);
}

static vnode_ops_t journal_info_ops = { .read = journal_info_read, .release = journal_info_release };

#define JOURNAL_INFO_PARENT "fs/jbd2"

static void journal_info_name(const ext2_filesystem_t *filesystem, text_t *text) {
    text_append(text, filesystem->device->name);
    text_append(text, "-");
    text_append_decimal(text, filesystem->journal->vnode.inode_number);
}

static void journal_info_register(ext2_filesystem_t *filesystem) {
    char directory[VFS_NAME_MAX + 1];
    text_t text = TEXT_INITIALIZER(directory);
    text_append(&text, JOURNAL_INFO_PARENT "/");
    journal_info_name(filesystem, &text);
    filesystem->journal_info = procfs_create_file(directory, "info", &journal_info_ops, filesystem);
}

static void journal_info_unregister(ext2_filesystem_t *filesystem) {
    if (!filesystem->journal_info) return;
    filesystem->journal_info->private = NULL;
    char name[VFS_NAME_MAX + 1];
    text_t text = TEXT_INITIALIZER(name);
    journal_info_name(filesystem, &text);
    procfs_remove(JOURNAL_INFO_PARENT, name);
}

/* ── Mount ───────────────────────────────────────────────────────────── */

static int power_of_two(uint32_t value) { return value && !(value & (value - 1)); }

/* Returns NULL when the superblock is consistent, or what is wrong with it. */
static const char *superblock_problem(const uint8_t *superblock, const block_device_t *device) {
    uint32_t log_block_size = little_endian_read32(superblock, SUPERBLOCK_LOG_BLOCK_SIZE);
    if (log_block_size > MAXIMUM_LOG_BLOCK_SIZE) return "block size out of range";
    uint32_t block_size = SUPERBLOCK_SIZE << log_block_size, bitmap_bits = block_size * BITS_PER_BYTE;
    uint32_t incompatible = little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE);
    uint64_t block_count = little_endian_read32(superblock, SUPERBLOCK_BLOCK_COUNT_LOW);
    if (incompatible & INCOMPATIBLE_64BIT) block_count |= (uint64_t)little_endian_read32(superblock, SUPERBLOCK_BLOCK_COUNT_HIGH) << 32;
    uint32_t first_data_block = little_endian_read32(superblock, SUPERBLOCK_FIRST_DATA_BLOCK);
    uint32_t blocks_per_group = little_endian_read32(superblock, SUPERBLOCK_BLOCKS_PER_GROUP);
    uint32_t inodes_per_group = little_endian_read32(superblock, SUPERBLOCK_INODES_PER_GROUP);
    if (block_size < device->sector_size) return "block smaller than a sector";
    if (!block_count || first_data_block >= block_count ||
        block_count > device->sector_count / (block_size / device->sector_size)) return "block count does not fit the device";
    if (!blocks_per_group || blocks_per_group > bitmap_bits || blocks_per_group % BITS_PER_BYTE) return "bad blocks per group";
    if (!inodes_per_group || inodes_per_group > bitmap_bits || inodes_per_group % BITS_PER_BYTE) return "bad inodes per group";
    uint64_t group_count = (block_count - first_data_block + blocks_per_group - 1) / blocks_per_group;
    uint32_t inode_count = little_endian_read32(superblock, SUPERBLOCK_INODE_COUNT);
    if (!inode_count || inode_count > group_count * inodes_per_group) return "bad inode count";
    if (little_endian_read32(superblock, SUPERBLOCK_REVISION) != GOOD_OLD_REVISION) {
        uint32_t inode_size = little_endian_read16(superblock, SUPERBLOCK_INODE_SIZE);
        if (!power_of_two(inode_size) || inode_size < GOOD_OLD_INODE_SIZE || inode_size > block_size) return "bad inode size";
        if (little_endian_read32(superblock, SUPERBLOCK_FIRST_INODE) > inode_count) return "bad first inode";
    }
    uint32_t descriptor_size = DESCRIPTOR_SIZE_32BIT;
    if (incompatible & INCOMPATIBLE_64BIT) {
        descriptor_size = little_endian_read16(superblock, SUPERBLOCK_DESCRIPTOR_SIZE);
        if (!power_of_two(descriptor_size) || descriptor_size < DESCRIPTOR_SIZE_64BIT || descriptor_size > block_size)
            return "bad group descriptor size";
    }
    if ((group_count * descriptor_size + block_size - 1) / block_size >= blocks_per_group) return "group descriptors do not fit";
    if (little_endian_read32(superblock, SUPERBLOCK_READ_ONLY_COMPATIBLE) & READ_ONLY_METADATA_CSUM) {
        if (superblock[SUPERBLOCK_CHECKSUM_TYPE] != CHECKSUM_TYPE_CRC32C) return "unknown checksum type";
        if (crc32c_update(~0u, superblock, SUPERBLOCK_CHECKSUM) != little_endian_read32(superblock, SUPERBLOCK_CHECKSUM)) return "bad superblock checksum";
    }
    return NULL;
}

/* Reads the whole sectors around the superblock, so 4096-byte-sector disks work too. */
static int superblock_read(block_device_t *device, uint64_t byte_offset, uint8_t *superblock) {
    uint32_t sector_size = device->sector_size, skip = (uint32_t)(byte_offset % sector_size);
    uint32_t sector_count = (skip + SUPERBLOCK_SIZE + sector_size - 1) / sector_size;
    uint8_t *sectors = kmalloc((uint64_t)sector_count * sector_size);
    if (!sectors) return 0;
    int read = block_read(device, byte_offset / sector_size, sector_count, sectors) == 0;
    if (read) memory_copy(superblock, sectors + skip, SUPERBLOCK_SIZE);
    kfree(sectors);
    return read && little_endian_read16(superblock, SUPERBLOCK_MAGIC) == EXT2_MAGIC;
}

/* The group 1 backup sits at blocks_per_group (8 x block size) plus the first data block. */
static uint64_t superblock_backup_find(block_device_t *device, uint8_t *superblock) {
    for (uint32_t log_block_size = 0; log_block_size < BACKUP_LOG_BLOCK_SIZES; log_block_size++) {
        uint64_t block_size = SUPERBLOCK_SIZE << log_block_size;
        uint64_t byte_offset = (block_size * BITS_PER_BYTE + (log_block_size == 0)) * block_size;
        if (byte_offset + SUPERBLOCK_SIZE > device->sector_count * device->sector_size) continue;
        if (superblock_read(device, byte_offset, superblock) && !superblock_problem(superblock, device) &&
            little_endian_read32(superblock, SUPERBLOCK_LOG_BLOCK_SIZE) == log_block_size) return byte_offset;
    }
    return 0;
}

static void filesystem_destroy(ext2_filesystem_t *filesystem) {
    node_hash_t *nodes = &filesystem->nodes;
    for (uint32_t bucket = 0; bucket < nodes->bucket_count; bucket++)
        for (node_hash_link_t *link = nodes->buckets[bucket], *following; link; link = following) {
            following = link->next;
            page_cache_invalidate(&node_from_link(link)->vnode, 0, UINT64_MAX);
            kfree(node_from_link(link));
        }
    node_hash_destroy(nodes);
    transaction_discard(filesystem);
    node_hash_destroy(&filesystem->transaction);
    cache_clear(filesystem);
    node_hash_destroy(&filesystem->cache);
    kfree(filesystem->descriptors);
    kfree(filesystem->journal_superblock);
    kfree(filesystem->scratch);
    kfree(filesystem);
}

/* Only the mount's root and the filesystem's journal may hold references, and no release may be waiting for the lock. */
static int volume_in_use(const ext2_filesystem_t *filesystem, const vnode_t *root) {
    const node_hash_t *nodes = &filesystem->nodes;
    for (uint32_t bucket = 0; bucket < nodes->bucket_count; bucket++)
        for (node_hash_link_t *link = nodes->buckets[bucket]; link; link = link->next) {
            const vnode_t *vnode = &node_from_link(link)->vnode;
            uint32_t kept = vnode == root || (filesystem->journal && vnode == &filesystem->journal->vnode);
            if (vnode->reference_count > kept || (vnode->flags & VNODE_FLAG_RELEASE_PENDING)) return 1;
        }
    return 0;
}

/* Linux ext4 put_super: commit and empty the journal, flush the disk, leave the commit thread, free the volume; a broken disk still lets go. */
static int ext2_unmount(vnode_t *root) {
    ext2_filesystem_t *filesystem = node_of(root)->filesystem;
    sleep_lock_acquire(&commit_list_lock);
    if (ext2_sync(root) < 0) log_device(filesystem->device, "writing back at umount failed");
    sleep_lock_acquire(&filesystem->lock);
    int result = volume_in_use(filesystem, root) ? VFS_ERROR_BUSY : 0;
    if (result == 0) commit_unregister(filesystem);
    sleep_lock_release(&filesystem->lock);
    sleep_lock_release(&commit_list_lock);
    if (result < 0) return result;
    journal_info_unregister(filesystem);
    serial_puts("[ext2] unmounted ");
    serial_puts(filesystem->device->name);
    serial_puts("\n");
    filesystem_destroy(filesystem);
    return 0;
}

/* Linux ext4_max_size: 32-bit logical block numbers, and without huge_file a 32-bit i_blocks in 512-byte units. */
static uint64_t maximum_file_size(uint32_t block_size, int huge_files) {
    uint64_t size = (uint64_t)UINT32_MAX * block_size;
    uint64_t without_huge_files = ((uint64_t)UINT32_MAX / (block_size / INODE_BLOCK_UNIT)) * block_size;
    return huge_files || size < without_huge_files ? size : without_huge_files;
}

/* What lazy block group initialization needs: descriptor and inode table sizes and the backup superblock groups. */
static void filesystem_read_layout(ext2_filesystem_t *filesystem, const uint8_t *superblock) {
    uint32_t block_size = filesystem->block_size;
    filesystem->descriptor_blocks = (uint32_t)(((uint64_t)filesystem->group_count * filesystem->descriptor_size + block_size - 1) / block_size);
    filesystem->reserved_descriptor_blocks = little_endian_read16(superblock, SUPERBLOCK_RESERVED_DESCRIPTOR_BLOCKS);
    filesystem->inode_table_blocks = (uint32_t)(((uint64_t)filesystem->inodes_per_group * filesystem->inode_size + block_size - 1) / block_size);
    filesystem->backup_groups[0] = little_endian_read32(superblock, SUPERBLOCK_BACKUP_GROUPS);
    filesystem->backup_groups[1] = little_endian_read32(superblock, SUPERBLOCK_BACKUP_GROUPS + 4);
    filesystem->maximum_file_size = maximum_file_size(block_size, (filesystem->read_only_features & READ_ONLY_HUGE_FILE) != 0);
}

static void filesystem_read_geometry(ext2_filesystem_t *filesystem, const uint8_t *superblock, uint64_t superblock_byte) {
    uint32_t block_size = SUPERBLOCK_SIZE << little_endian_read32(superblock, SUPERBLOCK_LOG_BLOCK_SIZE);
    int old_revision = little_endian_read32(superblock, SUPERBLOCK_REVISION) == GOOD_OLD_REVISION;
    filesystem->block_size        = block_size;
    filesystem->sectors_per_block = block_size / filesystem->device->sector_size;
    filesystem->block_units       = block_size / INODE_BLOCK_UNIT;
    filesystem->compatible_features = little_endian_read32(superblock, SUPERBLOCK_COMPATIBLE);
    filesystem->incompatible_features = little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE);
    for (uint32_t word = 0; word < 4; word++) filesystem->hash_seed[word] = little_endian_read32(superblock, SUPERBLOCK_HASH_SEED + word * 4);
    filesystem->default_hash_version = superblock[SUPERBLOCK_DEFAULT_HASH_VERSION];
    filesystem->hash_unsigned = (little_endian_read32(superblock, SUPERBLOCK_FLAGS) & SUPERBLOCK_FLAG_UNSIGNED_HASH) ? HASH_UNSIGNED_OFFSET : 0;
    filesystem->read_only_features = little_endian_read32(superblock, SUPERBLOCK_READ_ONLY_COMPATIBLE);
    filesystem->block_count       = little_endian_read32(superblock, SUPERBLOCK_BLOCK_COUNT_LOW);
    if (filesystem->incompatible_features & INCOMPATIBLE_64BIT)
        filesystem->block_count |= (uint64_t)little_endian_read32(superblock, SUPERBLOCK_BLOCK_COUNT_HIGH) << 32;
    filesystem->first_data_block  = little_endian_read32(superblock, SUPERBLOCK_FIRST_DATA_BLOCK);
    filesystem->blocks_per_group  = little_endian_read32(superblock, SUPERBLOCK_BLOCKS_PER_GROUP);
    filesystem->inodes_per_group  = little_endian_read32(superblock, SUPERBLOCK_INODES_PER_GROUP);
    filesystem->inode_count       = little_endian_read32(superblock, SUPERBLOCK_INODE_COUNT);
    filesystem->group_count       = (uint32_t)((filesystem->block_count - filesystem->first_data_block +
                                                filesystem->blocks_per_group - 1) / filesystem->blocks_per_group);
    filesystem->inode_size        = old_revision ? GOOD_OLD_INODE_SIZE : little_endian_read16(superblock, SUPERBLOCK_INODE_SIZE);
    filesystem->first_inode       = old_revision ? GOOD_OLD_FIRST_INODE : little_endian_read32(superblock, SUPERBLOCK_FIRST_INODE);
    filesystem->descriptor_size   = (filesystem->incompatible_features & INCOMPATIBLE_64BIT)
                                    ? little_endian_read16(superblock, SUPERBLOCK_DESCRIPTOR_SIZE) : DESCRIPTOR_SIZE_32BIT;
    filesystem->superblock_block  = superblock_byte / block_size;
    filesystem->superblock_offset = (uint32_t)(superblock_byte % block_size);
    filesystem->descriptor_table_block = filesystem->superblock_block + 1;
    filesystem->metadata_checksums = (little_endian_read32(superblock, SUPERBLOCK_READ_ONLY_COMPATIBLE) & READ_ONLY_METADATA_CSUM) != 0;
    filesystem->checksum_seed = (filesystem->incompatible_features & INCOMPATIBLE_CSUM_SEED)
                                ? little_endian_read32(superblock, SUPERBLOCK_CHECKSUM_SEED)
                                : crc32c_update(~0u, superblock + SUPERBLOCK_UUID, UUID_SIZE);
    uint32_t extra = little_endian_read16(superblock, SUPERBLOCK_WANT_EXTRA_ISIZE);
    if (!extra) extra = DEFAULT_EXTRA_INODE_SIZE;
    if (GOOD_OLD_INODE_SIZE + extra > filesystem->inode_size) extra = filesystem->inode_size - GOOD_OLD_INODE_SIZE;
    filesystem->extra_inode_size  = extra;
    filesystem->next_generation   = (uint32_t)linux_realtime_seconds();
    filesystem->transaction_target = TRANSACTION_TARGET_BYTES / block_size;
    uint64_t cache_bytes = (uint64_t)pmm_total_pages() * VMM_PAGE_SIZE / METADATA_CACHE_RAM_DIVISOR;
    filesystem->cache_capacity = (uint32_t)((cache_bytes < METADATA_CACHE_BYTES ? cache_bytes : METADATA_CACHE_BYTES) / block_size);
    filesystem->transaction_limit = filesystem->transaction_target * TRANSACTION_HARD_FACTOR;
    filesystem_read_layout(filesystem, superblock);
}

/* Writes need ext4 extents and only features this driver keeps consistent. */
static const char *read_only_reason(const uint8_t *superblock) {
    if (little_endian_read16(superblock, SUPERBLOCK_STATE) & STATE_ERRORS) return "errors flag set, mounted read-only";
    if (!(little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE) & INCOMPATIBLE_EXTENTS)) return "";
    if (little_endian_read32(superblock, SUPERBLOCK_READ_ONLY_COMPATIBLE) & ~(uint32_t)READ_ONLY_WRITABLE)
        return "features this driver cannot write, mounted read-only";
    return NULL;
}

/* A replayed journal may have rewritten the descriptors and the root inode read before it. */
static int filesystem_start_writing(ext2_filesystem_t *filesystem, const uint8_t *superblock, ext2_node_t *root) {
    int result = 0;
    if (little_endian_read32(superblock, SUPERBLOCK_COMPATIBLE) & COMPATIBLE_HAS_JOURNAL) {
        result = journal_open(filesystem, little_endian_read32(superblock, SUPERBLOCK_JOURNAL_INODE));
        if (result == 0)
            result = journal_recover(filesystem, (little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE) & INCOMPATIBLE_RECOVER) != 0);
        cache_clear(filesystem);
        if (result == 0) result = descriptors_load(filesystem);
        if (result < 0) return result;
        node_reload(root);
    }
    result = orphans_cleanup(filesystem);
    if (result == 0) result = transaction_commit(filesystem);
    return result;
}

vnode_t *ext2_mount(block_device_t *device) {
    uint8_t *superblock = kmalloc(SUPERBLOCK_SIZE);
    if (!superblock) return NULL;
    if (!superblock_read(device, SUPERBLOCK_OFFSET, superblock)) { kfree(superblock); return NULL; }
    uint64_t superblock_byte = SUPERBLOCK_OFFSET;
    const char *problem = superblock_problem(superblock, device), *read_only = NULL;
    if (problem) {
        superblock_byte = superblock_backup_find(device, superblock);
        log_device(device, problem);
        if (!superblock_byte) { log_device(device, "no usable backup superblock, rejected"); kfree(superblock); return NULL; }
        read_only = "using the backup superblock, mounted read-only";
    }
    if (little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE) & ~(uint32_t)INCOMPATIBLE_SUPPORTED) {
        log_device(device, "unsupported incompatible features, rejected");
        kfree(superblock);
        return NULL;
    }
    ext2_filesystem_t *filesystem = kmalloc(sizeof(ext2_filesystem_t));
    if (!filesystem) { kfree(superblock); return NULL; }
    *filesystem = (ext2_filesystem_t){0};
    filesystem->device = device;
    filesystem_read_geometry(filesystem, superblock, superblock_byte);
    if (!read_only) read_only = read_only_reason(superblock);
    filesystem->read_only = read_only != NULL;
    if (read_only && read_only[0]) log_device(device, read_only);
    ext2_node_t *root = NULL;
    filesystem->scratch = kmalloc(filesystem->block_size);
    int result = filesystem->scratch && node_hash_initialize(&filesystem->nodes) == 0 &&
                 node_hash_initialize(&filesystem->transaction) == 0 && node_hash_initialize(&filesystem->cache) == 0
                 ? descriptors_load(filesystem) : VFS_ERROR_NO_MEMORY;
    if (result == 0) result = node_get(filesystem, ROOT_INODE, NULL, &root);
    if (result == 0 && (root->vnode.type != VFS_TYPE_DIR || !root->vnode.link_count))
        result = filesystem_corrupt(filesystem, "root is not a linked directory");
    if (result == 0 && !filesystem->read_only && filesystem_start_writing(filesystem, superblock, root) < 0) {
        transaction_abort(filesystem);
        filesystem->read_only = 1;
        if (!filesystem->corrupt) log_device(device, "journal unusable, mounted read-only");
    }
    int recover_pending = (little_endian_read32(superblock, SUPERBLOCK_INCOMPATIBLE) & INCOMPATIBLE_RECOVER) && filesystem->read_only;
    kfree(superblock);
    if (result < 0) {
        log_device(device, "unreadable root directory, rejected");
        filesystem_destroy(filesystem);
        return NULL;
    }
    if (!filesystem->read_only) commit_register(filesystem);
    if (filesystem->journal) journal_info_register(filesystem);
    serial_puts((filesystem->incompatible_features & INCOMPATIBLE_EXTENTS) ? "[ext2] ext4 volume on " : "[ext2] ext2 volume on ");
    serial_puts(device->name);
    serial_puts(filesystem->read_only ? " (read-only)\n" : "\n");
    if (recover_pending) log_device(device, "journal needs recovery; reading without replay");
    return &root->vnode;
}
