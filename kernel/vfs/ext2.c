#include "ext2.h"
#include "platform/serial.h"
#include "mm/heap.h"
#include "page_cache.h"
#include <stddef.h>

/* Read-only ext2/ext3/ext4 driver; layouts follow the Linux "ext4 Data Structures and Algorithms" documentation. */

#define SUPERBLOCK_OFFSET          1024
#define SUPERBLOCK_SIZE            1024
#define EXT2_MAGIC                 0xEF53
#define ROOT_INODE                 2
#define GOOD_OLD_INODE_SIZE        128
#define GOOD_OLD_REVISION          0
#define DESCRIPTOR_SIZE_32BIT      32
#define DIRECT_BLOCKS              12
#define INDIRECT_SLOT              12
#define DOUBLE_INDIRECT_SLOT       13
#define TRIPLE_INDIRECT_SLOT       14
#define FAST_SYMLINK_MAXIMUM       60
#define EXTENT_MAGIC               0xF30A
#define EXTENT_UNINITIALIZED_LIMIT 32768
#define DIRECTORY_ENTRY_HEADER     8
#define VNODE_CACHE_BUCKETS        64

#define INCOMPAT_FILETYPE    0x0002
#define INCOMPAT_RECOVER     0x0004
#define INCOMPAT_EXTENTS     0x0040
#define INCOMPAT_64BIT       0x0080
#define INCOMPAT_FLEX_BG     0x0200
#define INCOMPAT_CSUM_SEED   0x2000
#define INCOMPAT_LARGEDIR    0x4000
#define INCOMPAT_SUPPORTED   (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS | INCOMPAT_64BIT | \
                              INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR)
#define INODE_FLAG_EXTENTS   0x00080000

/* Superblock field offsets */
#define SB_INODES_PER_GROUP  40
#define SB_LOG_BLOCK_SIZE    24
#define SB_FIRST_DATA_BLOCK  20
#define SB_MAGIC             56
#define SB_REVISION          76
#define SB_INODE_SIZE        88
#define SB_FEATURE_INCOMPAT  96
#define SB_DESCRIPTOR_SIZE   254

/* Group descriptor field offsets */
#define GD_INODE_TABLE_LOW   8
#define GD_INODE_TABLE_HIGH  40

/* Inode field offsets */
#define INODE_MODE           0
#define INODE_UID            2
#define INODE_SIZE_LOW       4
#define INODE_MTIME          16
#define INODE_GID            24
#define INODE_LINKS          26
#define INODE_FLAGS          32
#define INODE_BLOCK          40
#define INODE_SIZE_HIGH      108
#define INODE_BLOCK_BYTES    60

typedef struct ext2_filesystem {
    block_device_t *device;
    uint32_t        block_size;
    uint32_t        sectors_per_block;
    uint32_t        inodes_per_group;
    uint32_t        inode_size;
    uint32_t        descriptor_size;
    uint64_t        descriptor_table_block;
    uint8_t        *block_buffer;          /* one block, reused by metadata reads */
    struct ext2_node *cache[VNODE_CACHE_BUCKETS];
} ext2_filesystem_t;

typedef struct ext2_node {
    vnode_t            vnode;
    ext2_filesystem_t *filesystem;
    uint32_t           flags;
    uint8_t            block_map[INODE_BLOCK_BYTES];   /* i_block: block pointers, extent tree root or symlink text */
    struct ext2_node  *cache_next;
} ext2_node_t;

static vnode_ops_t ext2_ops;

static uint16_t read16(const uint8_t *data, uint32_t offset) { return (uint16_t)(data[offset] | data[offset + 1] << 8); }
static uint32_t read32(const uint8_t *data, uint32_t offset) {
    return (uint32_t)data[offset] | (uint32_t)data[offset + 1] << 8 | (uint32_t)data[offset + 2] << 16 |
           (uint32_t)data[offset + 3] << 24;
}

static void copy_bytes(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
}

static int read_block(ext2_filesystem_t *filesystem, uint64_t block, void *buffer) {
    return block_read(filesystem->device, block * filesystem->sectors_per_block, filesystem->sectors_per_block, buffer);
}

/* ── Inodes ──────────────────────────────────────────────────────────── */

static int read_inode(ext2_filesystem_t *filesystem, uint32_t inode_number, uint8_t *inode) {
    uint32_t group = (inode_number - 1) / filesystem->inodes_per_group;
    uint32_t index = (inode_number - 1) % filesystem->inodes_per_group;
    uint64_t descriptor_offset = (uint64_t)group * filesystem->descriptor_size;
    uint64_t descriptor_block = filesystem->descriptor_table_block + descriptor_offset / filesystem->block_size;
    if (read_block(filesystem, descriptor_block, filesystem->block_buffer) < 0) return VFS_ERROR_IO;
    const uint8_t *descriptor = filesystem->block_buffer + descriptor_offset % filesystem->block_size;
    uint64_t table = read32(descriptor, GD_INODE_TABLE_LOW);
    if (filesystem->descriptor_size > DESCRIPTOR_SIZE_32BIT) table |= (uint64_t)read32(descriptor, GD_INODE_TABLE_HIGH) << 32;
    uint64_t byte_offset = (uint64_t)index * filesystem->inode_size;
    if (read_block(filesystem, table + byte_offset / filesystem->block_size, filesystem->block_buffer) < 0) return VFS_ERROR_IO;
    copy_bytes(inode, filesystem->block_buffer + byte_offset % filesystem->block_size, GOOD_OLD_INODE_SIZE);
    return 0;
}

static vnode_t *node_get(ext2_filesystem_t *filesystem, uint32_t inode_number, struct mount *mount) {
    uint32_t bucket = inode_number % VNODE_CACHE_BUCKETS;
    for (ext2_node_t *node = filesystem->cache[bucket]; node; node = node->cache_next)
        if (node->vnode.inode_number == inode_number) return &node->vnode;
    uint8_t inode[GOOD_OLD_INODE_SIZE];
    if (read_inode(filesystem, inode_number, inode) < 0) return NULL;
    ext2_node_t *node = kmalloc(sizeof(ext2_node_t));
    if (!node) return NULL;
    uint16_t mode = read16(inode, INODE_MODE);
    node->vnode = (vnode_t){
        .type              = mode & VFS_TYPE_MASK,
        .permissions       = mode & 07777,
        .link_count        = read16(inode, INODE_LINKS),
        .size              = read32(inode, INODE_SIZE_LOW) | (uint64_t)read32(inode, INODE_SIZE_HIGH) << 32,
        .inode_number      = inode_number,
        .uid               = read16(inode, INODE_UID),
        .gid               = read16(inode, INODE_GID),
        .modification_time = read32(inode, INODE_MTIME),
        .ops               = &ext2_ops,
        .private           = node,
        .mount             = mount,
    };
    node->filesystem = filesystem;
    node->flags      = read32(inode, INODE_FLAGS);
    copy_bytes(node->block_map, inode + INODE_BLOCK, INODE_BLOCK_BYTES);
    node->cache_next = filesystem->cache[bucket];
    filesystem->cache[bucket] = node;
    return &node->vnode;
}

/* ── Logical → physical block mapping ────────────────────────────────── */

/* Walks the extent tree; returns the physical block or 0 for a hole. */
static uint64_t extent_lookup(ext2_node_t *node, uint64_t logical) {
    ext2_filesystem_t *filesystem = node->filesystem;
    const uint8_t *header = node->block_map;
    for (;;) {
        if (read16(header, 0) != EXTENT_MAGIC) return 0;
        uint16_t entries = read16(header, 2);
        uint16_t depth   = read16(header, 6);
        const uint8_t *entry = header + 12;
        if (depth == 0) {
            for (uint16_t index = 0; index < entries; index++, entry += 12) {
                uint32_t first = read32(entry, 0);
                uint32_t length = read16(entry, 4);
                int uninitialized = length > EXTENT_UNINITIALIZED_LIMIT;
                if (uninitialized) length -= EXTENT_UNINITIALIZED_LIMIT;
                if (logical < first || logical >= (uint64_t)first + length) continue;
                if (uninitialized) return 0;
                uint64_t start = (uint64_t)read16(entry, 6) << 32 | read32(entry, 8);
                return start + (logical - first);
            }
            return 0;
        }
        const uint8_t *chosen = NULL;
        for (uint16_t index = 0; index < entries; index++, entry += 12)
            if (read32(entry, 0) <= logical) chosen = entry;
        if (!chosen) return 0;
        uint64_t child = (uint64_t)read16(chosen, 8) << 32 | read32(chosen, 4);
        if (read_block(filesystem, child, filesystem->block_buffer) < 0) return 0;
        header = filesystem->block_buffer;
    }
}

static uint64_t indirect_lookup(ext2_node_t *node, uint64_t logical) {
    ext2_filesystem_t *filesystem = node->filesystem;
    uint64_t pointers = filesystem->block_size / sizeof(uint32_t);
    if (logical < DIRECT_BLOCKS) return read32(node->block_map, (uint32_t)logical * 4);
    logical -= DIRECT_BLOCKS;
    int slot, levels;
    if (logical < pointers) { slot = INDIRECT_SLOT; levels = 1; }
    else if ((logical -= pointers) < pointers * pointers) { slot = DOUBLE_INDIRECT_SLOT; levels = 2; }
    else { logical -= pointers * pointers; slot = TRIPLE_INDIRECT_SLOT; levels = 3; }
    uint64_t block = read32(node->block_map, (uint32_t)slot * 4);
    for (int level = levels - 1; level >= 0 && block; level--) {
        uint64_t span = 1;
        for (int power = 0; power < level; power++) span *= pointers;
        if (read_block(filesystem, block, filesystem->block_buffer) < 0) return 0;
        block = read32(filesystem->block_buffer, (uint32_t)((logical / span) % pointers) * 4);
    }
    return block;
}

static uint64_t map_block(ext2_node_t *node, uint64_t logical) {
    return (node->flags & INODE_FLAG_EXTENTS) ? extent_lookup(node, logical) : indirect_lookup(node, logical);
}

/* ── File data ───────────────────────────────────────────────────────── */

static int64_t ext2_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    ext2_node_t *node = vn->private;
    ext2_filesystem_t *filesystem = node->filesystem;
    if (offset >= vn->size) return 0;
    if (length > vn->size - offset) length = vn->size - offset;
    uint8_t *data = kmalloc(filesystem->block_size);
    if (!data) return VFS_ERROR_NO_MEMORY;
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint64_t in_block = position % filesystem->block_size;
        uint64_t chunk = filesystem->block_size - in_block;
        if (chunk > length - done) chunk = length - done;
        uint64_t physical = map_block(node, position / filesystem->block_size);
        if (!physical) {
            for (uint64_t index = 0; index < chunk; index++) ((uint8_t *)buffer)[done + index] = 0;
        } else {
            if (read_block(filesystem, physical, data) < 0) { kfree(data); return done ? (int64_t)done : VFS_ERROR_IO; }
            copy_bytes((uint8_t *)buffer + done, data + in_block, chunk);
        }
        done += chunk;
    }
    kfree(data);
    return (int64_t)done;
}

static int64_t ext2_readlink(vnode_t *vn, char *buffer, uint64_t size) {
    ext2_node_t *node = vn->private;
    uint64_t length = vn->size < size ? vn->size : size;
    if (vn->size < FAST_SYMLINK_MAXIMUM && !(node->flags & INODE_FLAG_EXTENTS)) {
        copy_bytes(buffer, node->block_map, length);
        return (int64_t)length;
    }
    return ext2_read(vn, buffer, 0, length);
}

/* ── Directories ─────────────────────────────────────────────────────── */

/* Reads the entry at *cursor (a byte offset); returns 1 with the entry, 0 at the end. */
static int next_entry(vnode_t *dir, uint64_t *cursor, uint32_t *inode_number, uint8_t *file_type, char *name) {
    ext2_node_t *node = dir->private;
    uint32_t block_size = node->filesystem->block_size;
    uint8_t *block = kmalloc(block_size);
    if (!block) return VFS_ERROR_NO_MEMORY;
    int result = 0;
    while (*cursor < dir->size) {
        uint64_t block_start = *cursor - *cursor % block_size;
        if (ext2_read(dir, block, block_start, block_size) < (int64_t)DIRECTORY_ENTRY_HEADER) { result = VFS_ERROR_IO; break; }
        uint32_t offset = (uint32_t)(*cursor - block_start);
        uint16_t record_length = read16(block, offset + 4);
        uint8_t name_length = block[offset + 6];
        if (record_length < DIRECTORY_ENTRY_HEADER || offset + record_length > block_size) { result = VFS_ERROR_IO; break; }
        *cursor += record_length;
        uint32_t number = read32(block, offset);
        if (!number || !name_length) continue;
        *inode_number = number;
        *file_type = block[offset + 7];
        copy_bytes(name, block + offset + DIRECTORY_ENTRY_HEADER, name_length);
        name[name_length] = '\0';
        result = 1;
        break;
    }
    kfree(block);
    return result;
}

static int names_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

static int ext2_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    ext2_node_t *node = dir->private;
    char entry_name[VFS_NAME_MAX + 1];
    uint64_t cursor = 0;
    uint32_t inode_number;
    uint8_t file_type;
    int result;
    while ((result = next_entry(dir, &cursor, &inode_number, &file_type, entry_name)) == 1) {
        if (!names_equal(entry_name, name)) continue;
        vnode_t *child = node_get(node->filesystem, inode_number, dir->mount);
        if (!child) return VFS_ERROR_IO;
        *out = child;
        return 0;
    }
    return result < 0 ? result : VFS_ERROR_NOT_FOUND;
}

/* Directory entry file_type codes (EXT4_FT_*) to VFS types. */
static uint16_t entry_type(uint8_t file_type) {
    static const uint16_t types[] = { 0, VFS_TYPE_REG, VFS_TYPE_DIR, VFS_TYPE_CHR, VFS_TYPE_BLK, VFS_TYPE_FIFO,
                                      VFS_TYPE_SOCK, VFS_TYPE_LNK };
    return file_type < sizeof(types) / sizeof(types[0]) ? types[file_type] : 0;
}

static int ext2_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry) {
    uint32_t inode_number;
    uint8_t file_type;
    int result = next_entry(dir, cursor, &inode_number, &file_type, entry->name);
    if (result != 1) return result;
    entry->inode_number = inode_number;
    entry->type = entry_type(file_type);
    return 1;
}

static vnode_ops_t ext2_ops = {
    .read = ext2_read, .lookup = ext2_lookup, .readdir = ext2_readdir, .readlink = ext2_readlink,
    .read_page = page_cache_read_page,
};

/* ── Mount ───────────────────────────────────────────────────────────── */

vnode_t *ext2_mount(block_device_t *device) {
    uint8_t *superblock = kmalloc(SUPERBLOCK_SIZE);
    if (!superblock) return NULL;
    uint32_t sector_size = device->sector_size;
    vnode_t *root = NULL;
    if (sector_size > SUPERBLOCK_SIZE || SUPERBLOCK_SIZE % sector_size ||
        block_read(device, SUPERBLOCK_OFFSET / sector_size, SUPERBLOCK_SIZE / sector_size, superblock) < 0 ||
        read16(superblock, SB_MAGIC) != EXT2_MAGIC) {
        kfree(superblock);
        return NULL;
    }
    uint32_t incompatible = read32(superblock, SB_FEATURE_INCOMPAT);
    if (incompatible & ~(uint32_t)INCOMPAT_SUPPORTED) {
        serial_puts("[ext2] unsupported incompatible features, not mounted\n");
        kfree(superblock);
        return NULL;
    }
    ext2_filesystem_t *filesystem = kmalloc(sizeof(ext2_filesystem_t));
    if (!filesystem) { kfree(superblock); return NULL; }
    *filesystem = (ext2_filesystem_t){0};
    filesystem->device            = device;
    filesystem->block_size        = SUPERBLOCK_SIZE << read32(superblock, SB_LOG_BLOCK_SIZE);
    filesystem->sectors_per_block = filesystem->block_size / sector_size;
    filesystem->inodes_per_group  = read32(superblock, SB_INODES_PER_GROUP);
    filesystem->inode_size        = read32(superblock, SB_REVISION) == GOOD_OLD_REVISION ? GOOD_OLD_INODE_SIZE
                                                                                         : read16(superblock, SB_INODE_SIZE);
    filesystem->descriptor_size   = (incompatible & INCOMPAT_64BIT) ? read16(superblock, SB_DESCRIPTOR_SIZE)
                                                                    : DESCRIPTOR_SIZE_32BIT;
    filesystem->descriptor_table_block = read32(superblock, SB_FIRST_DATA_BLOCK) + 1;
    filesystem->block_buffer = kmalloc(filesystem->block_size);
    if (filesystem->block_buffer && filesystem->inodes_per_group && filesystem->inode_size >= GOOD_OLD_INODE_SIZE)
        root = node_get(filesystem, ROOT_INODE, NULL);
    if (!root || root->type != VFS_TYPE_DIR) {
        kfree(filesystem->block_buffer);
        kfree(filesystem);
        root = NULL;
    } else {
        serial_puts((incompatible & INCOMPAT_EXTENTS) ? "[ext2] ext4 volume on " : "[ext2] ext2 volume on ");
        serial_puts(device->name);
        serial_puts(" (read-only)\n");
        if (incompatible & INCOMPAT_RECOVER) serial_puts("[ext2] journal needs recovery; reading without replay\n");
    }
    kfree(superblock);
    return root;
}
