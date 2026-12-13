/* kernel/vfs/fat.c — FAT16/FAT32 with long file names, read and write; see docs/filesystems.md. */
#include "fat.h"
#include "lib/sleep_lock.h"
#include "platform/serial.h"
#include "mm/heap.h"
#include "page_cache.h"
#include <stddef.h>

/* Layouts follow the Microsoft FAT specification (fatgen103). */

#define BOOT_SIGNATURE_OFFSET   510
#define BOOT_SIGNATURE          0xAA55
#define FAT12_CLUSTER_LIMIT     4085
#define FAT16_CLUSTER_LIMIT     65525
#define FAT32_CLUSTER_LIMIT     0x0FFFFFF5
#define FAT32_ENTRY_MASK        0x0FFFFFFF
#define FAT16_END_OF_CHAIN      0xFFF8
#define FAT32_END_OF_CHAIN      0x0FFFFFF8
#define FAT16_END_MARK          0xFFFF
#define FAT32_END_MARK          0x0FFFFFFF
#define FAT16_CLEAN_BIT         0x8000         /* FAT[1]: set = volume cleanly unmounted */
#define FAT32_CLEAN_BIT         0x08000000
#define VOLUME_STATE_CLUSTER    1
#define FIRST_DATA_CLUSTER      2
#define ENTRY_SIZE              32
#define DIRECTORY_BYTES_MAXIMUM (65536 * ENTRY_SIZE)
#define INODE_CLUSTER_SHIFT     32             /* inode number = directory cluster, then entry index */
#define FIRST_ENTRY_INODE       2              /* 1 is the root */
#define SHORT_NAME_LENGTH       11
#define LONG_NAME_CHARACTERS    13
#define LONG_NAME_LAST          0x40
#define LONG_NAME_ORDER_MASK    0x1F
#define LONG_NAME_ENTRIES_MAX   20
#define ENTRY_FREE              0xE5
#define ENTRY_END               0x00
#define ATTRIBUTE_READ_ONLY     0x01
#define ATTRIBUTE_VOLUME_ID     0x08
#define ATTRIBUTE_DIRECTORY     0x10
#define ATTRIBUTE_ARCHIVE       0x20
#define ATTRIBUTE_LONG_NAME     0x0F
#define CASE_LOWER_BASE         0x08
#define CASE_LOWER_EXTENSION    0x10
#define ALIAS_SUFFIX_MAX        999999
#define VNODE_CACHE_BUCKETS     64
#define NO_BUFFERED_SECTOR      UINT32_MAX
#define TRANSFER_CHUNK_BYTES    (64 * 1024)    /* caller memory is copied outside the volume lock */

/* BIOS parameter block offsets */
#define BPB_BYTES_PER_SECTOR    11
#define BPB_SECTORS_PER_CLUSTER 13
#define BPB_RESERVED_SECTORS    14
#define BPB_FAT_COUNT           16
#define BPB_ROOT_ENTRIES        17
#define BPB_TOTAL_SECTORS_16    19
#define BPB_FAT_SIZE_16         22
#define BPB_TOTAL_SECTORS_32    32
#define BPB_FAT_SIZE_32         36
#define BPB_ROOT_CLUSTER        44
#define BPB_FSINFO_SECTOR       48

/* FAT32 FSInfo sector */
#define FSINFO_LEAD_SIGNATURE   0x41615252
#define FSINFO_STRUCT_SIGNATURE 0x61417272
#define FSINFO_TRAIL_SIGNATURE  0xAA550000
#define FSINFO_LEAD             0
#define FSINFO_STRUCT           484
#define FSINFO_FREE_COUNT       488
#define FSINFO_NEXT_FREE        492
#define FSINFO_TRAIL            508
#define FREE_COUNT_UNKNOWN      0xFFFFFFFF

/* Directory entry offsets */
#define ENTRY_ATTRIBUTES        11
#define ENTRY_CASE              12
#define ENTRY_CLUSTER_HIGH      20
#define ENTRY_CLUSTER_LOW       26
#define ENTRY_FILE_SIZE         28
#define LONG_ENTRY_CHECKSUM     13

typedef struct fat_filesystem {
    block_device_t   *device;
    uint32_t          sector_size;
    uint32_t          sectors_per_cluster;
    uint32_t          cluster_bytes;
    uint32_t          reserved_sectors;
    uint32_t          fat_count;
    uint32_t          fat_sectors;
    uint32_t          root_directory_sector;    /* FAT16 fixed root directory */
    uint32_t          root_directory_sectors;
    uint32_t          first_data_sector;
    uint32_t          cluster_count;
    int               is_fat32;
    uint32_t          root_cluster;
    uint32_t          free_search_start;
    uint32_t          free_count;               /* FREE_COUNT_UNKNOWN until FSInfo provides it */
    uint32_t          fsinfo_sector;            /* 0 = none */
    int               read_only;                /* corruption found: no more writes (errors=remount-ro) */
    int               dirty_on_disk;            /* FAT[1] says "not cleanly unmounted" */
    uint8_t          *sector_buffer;            /* one FAT sector */
    uint32_t          buffered_sector;          /* FAT sector held in sector_buffer */
    sleep_lock_t      lock;                     /* every vnode operation holds it */
    struct fat_node  *cache[VNODE_CACHE_BUCKETS];
} fat_filesystem_t;

typedef struct fat_node {
    vnode_t          vnode;
    fat_filesystem_t *filesystem;
    uint32_t          first_cluster;
    struct fat_node  *parent;                 /* directory holding the entry (referenced), NULL for the root */
    uint64_t          entry_offset;           /* byte offset of the short entry in the parent */
    uint64_t          first_entry_offset;     /* first long-name entry, == entry_offset without one */
    int               deleted;                /* name removed; clusters freed with the last reference */
    struct fat_node  *cache_next;
} fat_node_t;

static vnode_ops_t fat_ops;

static uint16_t read16(const uint8_t *data, uint32_t offset) { return (uint16_t)(data[offset] | data[offset + 1] << 8); }
static uint32_t read32(const uint8_t *data, uint32_t offset) { return read16(data, offset) | (uint32_t)read16(data, offset + 2) << 16; }
static void write16(uint8_t *data, uint32_t offset, uint16_t value) { data[offset] = (uint8_t)value; data[offset + 1] = (uint8_t)(value >> 8); }
static void write32(uint8_t *data, uint32_t offset, uint32_t value) { write16(data, offset, (uint16_t)value); write16(data, offset + 2, (uint16_t)(value >> 16)); }

static void copy_bytes(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
}

static void zero_bytes(void *destination, uint64_t length) {
    uint8_t *to = destination;
    for (uint64_t index = 0; index < length; index++) to[index] = 0;
}

static char upper(char character) { return (character >= 'a' && character <= 'z') ? (char)(character - 32) : character; }
static char lower(char character) { return (character >= 'A' && character <= 'Z') ? (char)(character + 32) : character; }

static void volume_log(const fat_filesystem_t *filesystem, const char *message) {
    serial_puts("[FAT] ");
    serial_puts(filesystem->device->name);
    serial_puts(message);
}

/* Logs once and stops all writes, like Linux errors=remount-ro. */
static void mark_corrupt(fat_filesystem_t *filesystem, const char *message) {
    if (filesystem->read_only) return;
    filesystem->read_only = 1;
    volume_log(filesystem, message);
}

/* ── File allocation table ───────────────────────────────────────────── */

static uint32_t end_mark(const fat_filesystem_t *filesystem) { return filesystem->is_fat32 ? FAT32_END_MARK : FAT16_END_MARK; }

static int cluster_valid(const fat_filesystem_t *filesystem, uint32_t cluster) {
    return cluster >= FIRST_DATA_CLUSTER && cluster < filesystem->cluster_count + FIRST_DATA_CLUSTER;
}

static int fat_locate(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t *sector, uint32_t *offset) {
    uint32_t byte_offset = cluster * (filesystem->is_fat32 ? 4 : 2);
    *sector = filesystem->reserved_sectors + byte_offset / filesystem->sector_size;
    *offset = byte_offset % filesystem->sector_size;
    if (*sector == filesystem->buffered_sector) return 0;
    filesystem->buffered_sector = NO_BUFFERED_SECTOR;
    if (block_read(filesystem->device, *sector, 1, filesystem->sector_buffer) < 0) return VFS_ERROR_IO;
    filesystem->buffered_sector = *sector;
    return 0;
}

static int fat_get(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t *value) {
    uint32_t sector, offset;
    if (fat_locate(filesystem, cluster, &sector, &offset) < 0) return VFS_ERROR_IO;
    *value = filesystem->is_fat32 ? read32(filesystem->sector_buffer, offset) & FAT32_ENTRY_MASK
                                  : read16(filesystem->sector_buffer, offset);
    return 0;
}

static int fat_set(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t value) {
    uint32_t sector, offset;
    if (fat_locate(filesystem, cluster, &sector, &offset) < 0) return VFS_ERROR_IO;
    if (filesystem->is_fat32)
        write32(filesystem->sector_buffer, offset, (read32(filesystem->sector_buffer, offset) & ~FAT32_ENTRY_MASK) | value);
    else
        write16(filesystem->sector_buffer, offset, (uint16_t)value);
    for (uint32_t copy = 0; copy < filesystem->fat_count; copy++)
        if (block_write(filesystem->device, sector + copy * filesystem->fat_sectors, 1, filesystem->sector_buffer) < 0)
            return VFS_ERROR_IO;
    return 0;
}

static uint64_t cluster_sector(const fat_filesystem_t *filesystem, uint32_t cluster) {
    return filesystem->first_data_sector + (uint64_t)(cluster - FIRST_DATA_CLUSTER) * filesystem->sectors_per_cluster;
}

static int zero_cluster(fat_filesystem_t *filesystem, uint32_t cluster) {
    uint8_t *zeros = kmalloc(filesystem->cluster_bytes);
    if (!zeros) return VFS_ERROR_NO_MEMORY;
    zero_bytes(zeros, filesystem->cluster_bytes);
    int result = block_write(filesystem->device, cluster_sector(filesystem, cluster), filesystem->sectors_per_cluster, zeros);
    kfree(zeros);
    return result < 0 ? VFS_ERROR_IO : 0;
}

/* Allocates a zeroed cluster and links it after previous (0 = start of a new chain). */
static int64_t allocate_cluster(fat_filesystem_t *filesystem, uint32_t previous) {
    for (uint32_t step = 0; step < filesystem->cluster_count; step++) {
        uint32_t cluster = FIRST_DATA_CLUSTER + (filesystem->free_search_start + step) % filesystem->cluster_count;
        uint32_t value;
        if (fat_get(filesystem, cluster, &value) < 0) return VFS_ERROR_IO;
        if (value != 0) continue;
        int result = fat_set(filesystem, cluster, end_mark(filesystem));
        if (result == 0) result = zero_cluster(filesystem, cluster);
        if (result == 0 && previous) result = fat_set(filesystem, previous, cluster);
        if (result < 0) return result;
        filesystem->free_search_start = cluster - FIRST_DATA_CLUSTER + 1;
        if (filesystem->free_count != FREE_COUNT_UNKNOWN && filesystem->free_count) filesystem->free_count--;
        return cluster;
    }
    return VFS_ERROR_NO_SPACE;
}

static int free_chain(fat_filesystem_t *filesystem, uint32_t cluster) {
    for (uint32_t step = 0; cluster_valid(filesystem, cluster); step++) {
        if (step >= filesystem->cluster_count) { mark_corrupt(filesystem, ": cyclic cluster chain, read-only\n"); return VFS_ERROR_IO; }
        uint32_t following;
        if (fat_get(filesystem, cluster, &following) < 0 || fat_set(filesystem, cluster, 0) < 0) return VFS_ERROR_IO;
        if (filesystem->free_count != FREE_COUNT_UNKNOWN) filesystem->free_count++;
        cluster = following;
    }
    return 0;
}

/* ── Volume state: dirty bit and FSInfo ──────────────────────────────── */

static int volume_state_write(fat_filesystem_t *filesystem, int clean) {
    uint32_t value, bit = filesystem->is_fat32 ? FAT32_CLEAN_BIT : FAT16_CLEAN_BIT;
    if (fat_get(filesystem, VOLUME_STATE_CLUSTER, &value) < 0) return VFS_ERROR_IO;
    if (fat_set(filesystem, VOLUME_STATE_CLUSTER, clean ? value | bit : value & ~bit) < 0) return VFS_ERROR_IO;
    filesystem->dirty_on_disk = !clean;
    return 0;
}

/* Every change starts here: refuses writes on a read-only volume and marks the volume dirty before the first one. */
static int change_begin(fat_filesystem_t *filesystem) {
    if (filesystem->read_only) return VFS_ERROR_READ_ONLY;
    return filesystem->dirty_on_disk ? 0 : volume_state_write(filesystem, 0);
}

static int fsinfo_write(fat_filesystem_t *filesystem) {
    if (!filesystem->fsinfo_sector) return 0;
    uint8_t *sector = kmalloc(filesystem->sector_size);
    if (!sector) return VFS_ERROR_NO_MEMORY;
    int result = block_read(filesystem->device, filesystem->fsinfo_sector, 1, sector);
    if (result == 0) {
        write32(sector, FSINFO_FREE_COUNT, filesystem->free_count);
        write32(sector, FSINFO_NEXT_FREE, filesystem->free_search_start + FIRST_DATA_CLUSTER);
        result = block_write(filesystem->device, filesystem->fsinfo_sector, 1, sector);
    }
    kfree(sector);
    return result < 0 ? VFS_ERROR_IO : 0;
}

/* Data and FAT reach the medium before FAT[1] says "clean", so a crash never leaves a clean-marked broken volume. */
static int volume_sync(fat_filesystem_t *filesystem) {
    if (!filesystem->dirty_on_disk || filesystem->read_only) return block_flush(filesystem->device) < 0 ? VFS_ERROR_IO : 0;
    int result = fsinfo_write(filesystem);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    if (result == 0) result = volume_state_write(filesystem, 1);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    return result;
}

/* ── Node data (cluster chains, or the fixed FAT16 root directory) ───── */

static int node_is_fixed_root(const fat_node_t *node) { return !node->parent && !node->filesystem->is_fat32; }

/* Transfers length bytes at offset; writing extends the chain. Returns bytes moved or an error. */
static int64_t node_transfer(fat_node_t *node, uint64_t offset, void *buffer, uint64_t length, int writing) {
    fat_filesystem_t *filesystem = node->filesystem;
    uint32_t unit = node_is_fixed_root(node) ? filesystem->sector_size : filesystem->cluster_bytes;
    uint8_t *data = kmalloc(unit);
    if (!data) return VFS_ERROR_NO_MEMORY;
    uint64_t done = 0;
    uint32_t cluster = node->first_cluster, previous = 0;
    uint64_t unit_index = 0;
    int64_t result = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint64_t wanted = position / unit;
        uint64_t sector;
        if (node_is_fixed_root(node)) {
            if (wanted >= filesystem->root_directory_sectors) { result = writing ? VFS_ERROR_NO_SPACE : 0; break; }
            sector = filesystem->root_directory_sector + wanted;
        } else {
            while (unit_index < wanted || !cluster_valid(filesystem, cluster)) {
                if (!cluster_valid(filesystem, cluster)) {
                    if (!writing) goto finished;
                    int64_t allocated = allocate_cluster(filesystem, previous);
                    if (allocated < 0) { result = allocated; goto finished; }
                    cluster = (uint32_t)allocated;
                    if (!node->first_cluster) node->first_cluster = cluster;
                    continue;
                }
                if (unit_index == wanted) break;
                if (unit_index >= filesystem->cluster_count) {
                    mark_corrupt(filesystem, ": cyclic cluster chain, read-only\n");
                    result = VFS_ERROR_IO;
                    goto finished;
                }
                previous = cluster;
                if (fat_get(filesystem, cluster, &cluster) < 0) { result = VFS_ERROR_IO; goto finished; }
                unit_index++;
            }
            sector = cluster_sector(filesystem, cluster);
        }
        uint32_t sectors = unit / filesystem->sector_size;
        uint64_t in_unit = position % unit;
        uint64_t chunk = unit - in_unit;
        if (chunk > length - done) chunk = length - done;
        int whole_unit = writing && in_unit == 0 && chunk == unit;
        if (!whole_unit && block_read(filesystem->device, sector, sectors, data) < 0) { result = VFS_ERROR_IO; break; }
        if (writing) {
            copy_bytes(data + in_unit, (uint8_t *)buffer + done, chunk);
            if (block_write(filesystem->device, sector, sectors, data) < 0) { result = VFS_ERROR_IO; break; }
        } else {
            copy_bytes((uint8_t *)buffer + done, data + in_unit, chunk);
        }
        done += chunk;
    }
finished:
    kfree(data);
    return done ? (int64_t)done : result;
}

/* ── Directory entries ───────────────────────────────────────────────── */

static uint8_t short_name_checksum(const uint8_t *short_name) {
    uint8_t sum = 0;
    for (int index = 0; index < SHORT_NAME_LENGTH; index++) sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + short_name[index]);
    return sum;
}

static const uint8_t long_name_offsets[LONG_NAME_CHARACTERS] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

typedef struct directory_scan {
    uint64_t offset;                 /* next entry to read */
    char     long_name[LONG_NAME_ENTRIES_MAX * LONG_NAME_CHARACTERS + 1];
    uint8_t  long_checksum;
    int      long_valid;
    uint64_t long_start;
} directory_scan_t;

typedef struct directory_entry {
    uint8_t  raw[ENTRY_SIZE];
    char     name[VFS_NAME_MAX + 1];
    uint64_t entry_offset;
    uint64_t first_entry_offset;
} directory_entry_t;

static void format_short_name(const uint8_t *raw, char *name) {
    int length = 0;
    for (int index = 0; index < 8 && raw[index] != ' '; index++)
        name[length++] = (raw[ENTRY_CASE] & CASE_LOWER_BASE) ? lower((char)raw[index]) : (char)raw[index];
    if (raw[8] != ' ') {
        name[length++] = '.';
        for (int index = 8; index < SHORT_NAME_LENGTH && raw[index] != ' '; index++)
            name[length++] = (raw[ENTRY_CASE] & CASE_LOWER_EXTENSION) ? lower((char)raw[index]) : (char)raw[index];
    }
    name[length] = '\0';
}

/* Returns 1 with the next live entry, 0 at the end of the directory. */
static int directory_next(fat_node_t *directory, directory_scan_t *scan, directory_entry_t *entry) {
    for (;;) {
        if (scan->offset >= DIRECTORY_BYTES_MAXIMUM) return 0;
        int64_t result = node_transfer(directory, scan->offset, entry->raw, ENTRY_SIZE, 0);
        if (result < ENTRY_SIZE) return result < 0 ? (int)result : 0;
        uint64_t offset = scan->offset;
        scan->offset += ENTRY_SIZE;
        const uint8_t *raw = entry->raw;
        if (raw[0] == ENTRY_END) return 0;
        if (raw[0] == ENTRY_FREE) { scan->long_valid = 0; continue; }
        if (raw[ENTRY_ATTRIBUTES] == ATTRIBUTE_LONG_NAME) {
            int order = raw[0] & LONG_NAME_ORDER_MASK;
            if (!order || order > LONG_NAME_ENTRIES_MAX) { scan->long_valid = 0; continue; }
            if (raw[0] & LONG_NAME_LAST) {
                scan->long_valid = 1;
                scan->long_checksum = raw[LONG_ENTRY_CHECKSUM];
                scan->long_start = offset;
                scan->long_name[order * LONG_NAME_CHARACTERS] = '\0';
            } else if (!scan->long_valid || raw[LONG_ENTRY_CHECKSUM] != scan->long_checksum) {
                scan->long_valid = 0;
                continue;
            }
            for (int index = 0; index < LONG_NAME_CHARACTERS; index++) {
                uint16_t character = read16(raw, long_name_offsets[index]);
                char *slot = &scan->long_name[(order - 1) * LONG_NAME_CHARACTERS + index];
                *slot = character == 0 ? '\0' : (character < 0x80 ? (char)character : '?');
                if (character == 0) break;
            }
            continue;
        }
        if (raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_VOLUME_ID) { scan->long_valid = 0; continue; }
        entry->entry_offset = offset;
        entry->first_entry_offset = offset;
        if (scan->long_valid && scan->long_checksum == short_name_checksum(raw)) {
            int length = 0;
            while (scan->long_name[length] && length < VFS_NAME_MAX) { entry->name[length] = scan->long_name[length]; length++; }
            entry->name[length] = '\0';
            entry->first_entry_offset = scan->long_start;
        } else {
            format_short_name(raw, entry->name);
        }
        scan->long_valid = 0;
        return 1;
    }
}

static int names_equal_ignoring_case(const char *left, const char *right) {
    while (*left && upper(*left) == upper(*right)) { left++; right++; }
    return upper(*left) == upper(*right);
}

static uint32_t entry_cluster(const uint8_t *raw) {
    return (uint32_t)read16(raw, ENTRY_CLUSTER_HIGH) << 16 | read16(raw, ENTRY_CLUSTER_LOW);
}

/* ── Vnodes ──────────────────────────────────────────────────────────── */

static fat_node_t **cache_bucket(fat_node_t *directory, uint64_t entry_offset) {
    return &directory->filesystem->cache[(entry_offset / ENTRY_SIZE + directory->first_cluster) % VNODE_CACHE_BUCKETS];
}

static void node_cache_insert(fat_node_t *node) {
    fat_node_t **bucket = cache_bucket(node->parent, node->entry_offset);
    node->cache_next = *bucket;
    *bucket = node;
}

static void node_cache_remove(fat_node_t *node) {
    fat_node_t **link = cache_bucket(node->parent, node->entry_offset);
    while (*link && *link != node) link = &(*link)->cache_next;
    if (*link) *link = node->cache_next;
}

/* Stable while the entry stays put, and the same number readdir reports. */
static uint64_t location_inode_number(const fat_node_t *directory, uint64_t entry_offset) {
    return (uint64_t)directory->first_cluster << INODE_CLUSTER_SHIFT | (entry_offset / ENTRY_SIZE + FIRST_ENTRY_INODE);
}

static vnode_t *node_for_entry(fat_node_t *directory, const directory_entry_t *entry) {
    fat_filesystem_t *filesystem = directory->filesystem;
    for (fat_node_t *node = *cache_bucket(directory, entry->entry_offset); node; node = node->cache_next)
        if (node->parent == directory && node->entry_offset == entry->entry_offset) return &node->vnode;
    fat_node_t *node = kmalloc(sizeof(fat_node_t));
    if (!node) return NULL;
    int is_directory = entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_DIRECTORY;
    *node = (fat_node_t){0};
    node->vnode = (vnode_t){
        .type         = is_directory ? VFS_TYPE_DIR : VFS_TYPE_REG,
        .permissions  = (entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_READ_ONLY) ? 0555 : (is_directory ? 0755 : 0644),
        .link_count   = 1,
        .size         = is_directory ? 0 : read32(entry->raw, ENTRY_FILE_SIZE),
        .flags        = is_directory ? VNODE_FLAG_CASE_INSENSITIVE : 0,
        .ops          = &fat_ops,
        .private      = node,
        .mount        = directory->vnode.mount,
    };
    vnode_retain(&directory->vnode);
    node->filesystem         = filesystem;
    node->first_cluster      = entry_cluster(entry->raw);
    node->parent             = directory;
    node->entry_offset       = entry->entry_offset;
    node->first_entry_offset = entry->first_entry_offset;
    node->vnode.inode_number = location_inode_number(directory, entry->entry_offset);
    node_cache_insert(node);
    return &node->vnode;
}

/* Drops an unreferenced node, and its clusters once deleted; *parent is the caller's to release outside the lock. */
static int node_evict(fat_node_t *node, fat_node_t **parent) {
    page_cache_invalidate(&node->vnode, 0, node->vnode.size);
    int result = node->deleted ? free_chain(node->filesystem, node->first_cluster) : 0;
    if (!node->deleted) node_cache_remove(node);
    *parent = node->parent;
    kfree(node);
    return result;
}

/* Takes the name away; the clusters stay until the last reference goes. The caller holds the directory. */
static int node_delete(fat_node_t *node) {
    node_cache_remove(node);
    node->deleted = 1;
    node->vnode.link_count = 0;
    if (vnode_in_use(&node->vnode)) return 0;
    fat_node_t *parent;
    int result = node_evict(node, &parent);
    vnode_release(&parent->vnode);
    return result;
}

static int find_entry(fat_node_t *directory, const char *name, directory_entry_t *entry) {
    directory_scan_t *scan = kmalloc(sizeof(directory_scan_t));
    if (!scan) return VFS_ERROR_NO_MEMORY;
    scan->offset = 0;
    scan->long_valid = 0;
    int result;
    while ((result = directory_next(directory, scan, entry)) == 1)
        if (names_equal_ignoring_case(entry->name, name)) break;
    kfree(scan);
    return result == 1 ? 0 : (result < 0 ? result : VFS_ERROR_NOT_FOUND);
}

static int lookup_locked(fat_node_t *directory, const char *name, fat_node_t **out) {
    directory_entry_t entry;
    int result = find_entry(directory, name, &entry);
    if (result < 0) return result;
    vnode_t *child = node_for_entry(directory, &entry);
    if (!child) return VFS_ERROR_NO_MEMORY;
    *out = child->private;
    return 0;
}

/* Rewrites size and first cluster in the node's short directory entry. */
static int update_entry(fat_node_t *node) {
    if (!node->parent || node->deleted) return 0;
    uint8_t raw[ENTRY_SIZE];
    if (node_transfer(node->parent, node->entry_offset, raw, ENTRY_SIZE, 0) != ENTRY_SIZE) return VFS_ERROR_IO;
    write16(raw, ENTRY_CLUSTER_HIGH, (uint16_t)(node->first_cluster >> 16));
    write16(raw, ENTRY_CLUSTER_LOW, (uint16_t)node->first_cluster);
    write32(raw, ENTRY_FILE_SIZE, node->vnode.type == VFS_TYPE_DIR ? 0 : (uint32_t)node->vnode.size);
    return node_transfer(node->parent, node->entry_offset, raw, ENTRY_SIZE, 1) == ENTRY_SIZE ? 0 : VFS_ERROR_IO;
}

static int64_t write_locked(fat_node_t *node, const void *buffer, uint64_t offset, uint64_t length) {
    int result = change_begin(node->filesystem);
    if (result < 0) return result;
    uint32_t first_cluster = node->first_cluster;
    uint64_t old_size = node->vnode.size;
    int64_t written = node_transfer(node, offset, (void *)buffer, length, 1);
    if (written <= 0) return written;
    if (offset + (uint64_t)written > old_size) node->vnode.size = offset + (uint64_t)written;
    if (node->vnode.size != old_size || node->first_cluster != first_cluster) result = update_entry(node);
    return result < 0 ? result : written;
}

static int truncate_locked(fat_node_t *node, uint64_t size) {
    fat_filesystem_t *filesystem = node->filesystem;
    int result = change_begin(filesystem);
    if (result < 0) return result;
    uint64_t keep_clusters = (size + filesystem->cluster_bytes - 1) / filesystem->cluster_bytes;
    if (keep_clusters == 0) {
        result = free_chain(filesystem, node->first_cluster);
        node->first_cluster = 0;
    } else if (node->first_cluster) {
        uint32_t cluster = node->first_cluster, rest = 0;
        for (uint64_t index = 1; result == 0; index++) {
            if ((result = fat_get(filesystem, cluster, &rest)) < 0 || index >= keep_clusters || !cluster_valid(filesystem, rest)) break;
            if (index > filesystem->cluster_count) { mark_corrupt(filesystem, ": cyclic cluster chain, read-only\n"); return VFS_ERROR_IO; }
            cluster = rest;
        }
        if (result == 0 && cluster_valid(filesystem, rest)) {
            result = fat_set(filesystem, cluster, end_mark(filesystem));
            if (result == 0) result = free_chain(filesystem, rest);
        }
    }
    if (result < 0) return result;
    if (size > node->vnode.size) {
        uint8_t zero = 0;
        if (node_transfer(node, size - 1, &zero, 1, 1) != 1) return VFS_ERROR_NO_SPACE;
    }
    node->vnode.size = size;
    return update_entry(node);
}

/* ── Creating and removing entries ───────────────────────────────────── */

static int short_name_character(char character) {
    if (character >= 'a' && character <= 'z') return 1;
    if ((character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9')) return 1;
    return character == '_' || character == '-' || character == '$' || character == '~' || character == '!';
}

static void decimal_text(uint32_t value, char *text) {
    char digits[10];
    int count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    for (int index = 0; index < count; index++) text[index] = digits[count - 1 - index];
    text[count] = '\0';
}

/* Builds an 8.3 alias "BASE~N.EXT" that does not exist yet in directory. */
static int make_alias(fat_node_t *directory, const char *name, uint8_t *alias) {
    const char *dot = NULL;
    for (const char *cursor = name; *cursor; cursor++) if (*cursor == '.') dot = cursor;
    char base[9] = {0}, extension[4] = {0};
    int base_length = 0, extension_length = 0;
    for (const char *cursor = name; *cursor && cursor != dot && base_length < 8; cursor++)
        if (short_name_character(*cursor)) base[base_length++] = upper(*cursor);
    for (const char *cursor = dot ? dot + 1 : ""; *cursor && extension_length < 3; cursor++)
        if (short_name_character(*cursor)) extension[extension_length++] = upper(*cursor);
    if (!base_length) base[base_length++] = '_';
    directory_entry_t existing;
    for (uint32_t suffix = 1; suffix <= ALIAS_SUFFIX_MAX; suffix++) {
        char number[12] = "~";
        decimal_text(suffix, number + 1);
        int number_length = 0;
        while (number[number_length]) number_length++;
        int keep = base_length + number_length > 8 ? 8 - number_length : base_length;
        for (int index = 0; index < SHORT_NAME_LENGTH; index++) alias[index] = ' ';
        for (int index = 0; index < keep; index++) alias[index] = (uint8_t)base[index];
        for (int index = 0; index < number_length; index++) alias[keep + index] = (uint8_t)number[index];
        for (int index = 0; index < extension_length; index++) alias[8 + index] = (uint8_t)extension[index];
        char formatted[13];
        uint8_t raw[ENTRY_SIZE] = {0};
        copy_bytes(raw, alias, SHORT_NAME_LENGTH);
        format_short_name(raw, formatted);
        if (find_entry(directory, formatted, &existing) == VFS_ERROR_NOT_FOUND) return 0;
    }
    return VFS_ERROR_EXISTS;
}

/* Finds count consecutive free slots, growing the directory if needed; returns the byte offset. */
static int64_t find_free_slots(fat_node_t *directory, int count) {
    uint8_t raw[ENTRY_SIZE];
    uint64_t run_start = 0;
    int run = 0;
    for (uint64_t offset = 0; offset < DIRECTORY_BYTES_MAXIMUM; offset += ENTRY_SIZE) {
        int64_t result = node_transfer(directory, offset, raw, ENTRY_SIZE, 0);
        if (result < 0) return result;
        if (result < ENTRY_SIZE || raw[0] == ENTRY_END || raw[0] == ENTRY_FREE) {
            if (!run) run_start = offset;
            if (++run == count) return (int64_t)run_start;
            if (result < ENTRY_SIZE) {
                uint8_t empty[ENTRY_SIZE] = {0};
                if (node_transfer(directory, offset, empty, ENTRY_SIZE, 1) != ENTRY_SIZE) return VFS_ERROR_NO_SPACE;
            }
            continue;
        }
        run = 0;
    }
    return VFS_ERROR_NO_SPACE;
}

/* Writes the long-name entries and a short entry made of alias plus bytes 11..31 of template. */
static int write_entries(fat_node_t *directory, const char *name, const uint8_t *alias, const uint8_t *template,
                         directory_entry_t *created) {
    int name_length = 0;
    while (name[name_length]) name_length++;
    int long_entries = (name_length + LONG_NAME_CHARACTERS - 1) / LONG_NAME_CHARACTERS;
    if (long_entries > LONG_NAME_ENTRIES_MAX) return VFS_ERROR_NAME_TOO_LONG;
    int64_t start = find_free_slots(directory, long_entries + 1);
    if (start < 0) return (int)start;
    uint8_t checksum = short_name_checksum(alias);
    for (int order = long_entries; order >= 1; order--) {
        uint8_t raw[ENTRY_SIZE] = {0};
        raw[0] = (uint8_t)(order | (order == long_entries ? LONG_NAME_LAST : 0));
        raw[ENTRY_ATTRIBUTES] = ATTRIBUTE_LONG_NAME;
        raw[LONG_ENTRY_CHECKSUM] = checksum;
        for (int index = 0; index < LONG_NAME_CHARACTERS; index++) {
            int position = (order - 1) * LONG_NAME_CHARACTERS + index;
            uint16_t character = position < name_length ? (uint8_t)name[position] : (position == name_length ? 0 : 0xFFFF);
            write16(raw, long_name_offsets[index], character);
        }
        uint64_t offset = (uint64_t)start + (uint64_t)(long_entries - order) * ENTRY_SIZE;
        if (node_transfer(directory, offset, raw, ENTRY_SIZE, 1) != ENTRY_SIZE) return VFS_ERROR_IO;
    }
    copy_bytes(created->raw, template, ENTRY_SIZE);
    copy_bytes(created->raw, alias, SHORT_NAME_LENGTH);
    created->raw[ENTRY_CASE] = 0;
    created->first_entry_offset = (uint64_t)start;
    created->entry_offset = (uint64_t)start + (uint64_t)long_entries * ENTRY_SIZE;
    int index = 0;
    while (name[index]) { created->name[index] = name[index]; index++; }
    created->name[index] = '\0';
    return node_transfer(directory, created->entry_offset, created->raw, ENTRY_SIZE, 1) == ENTRY_SIZE ? 0 : VFS_ERROR_IO;
}

static int remove_entries(fat_node_t *directory, uint64_t first_entry_offset, uint64_t entry_offset) {
    uint8_t marker = ENTRY_FREE;
    for (uint64_t offset = first_entry_offset; offset <= entry_offset; offset += ENTRY_SIZE)
        if (node_transfer(directory, offset, &marker, 1, 1) != 1) return VFS_ERROR_IO;
    return 0;
}

static void entry_set_cluster(uint8_t *raw, uint32_t cluster) {
    write16(raw, ENTRY_CLUSTER_HIGH, (uint16_t)(cluster >> 16));
    write16(raw, ENTRY_CLUSTER_LOW, (uint16_t)cluster);
}

/* The ".." entry of a directory names its parent's first cluster, 0 for the root. */
static uint32_t parent_reference(const fat_node_t *directory) { return directory->parent ? directory->first_cluster : 0; }

static int create_locked(fat_node_t *directory, const char *name, uint32_t type, fat_node_t **out) {
    fat_filesystem_t *filesystem = directory->filesystem;
    int result = change_begin(filesystem);
    if (result < 0) return result;
    directory_entry_t entry;
    if (find_entry(directory, name, &entry) == 0) return VFS_ERROR_EXISTS;
    uint8_t alias[SHORT_NAME_LENGTH];
    if ((result = make_alias(directory, name, alias)) < 0) return result;
    uint32_t cluster = 0;
    if (type == VFS_TYPE_DIR) {
        int64_t allocated = allocate_cluster(filesystem, 0);
        if (allocated < 0) return (int)allocated;
        cluster = (uint32_t)allocated;
        uint8_t *dots = kmalloc(filesystem->sector_size);
        if (!dots) return VFS_ERROR_NO_MEMORY;
        zero_bytes(dots, filesystem->sector_size);
        for (int index = 0; index < 2; index++) {
            uint8_t *raw = dots + index * ENTRY_SIZE;
            for (int character = 0; character < SHORT_NAME_LENGTH; character++) raw[character] = ' ';
            raw[0] = '.';
            if (index) raw[1] = '.';
            raw[ENTRY_ATTRIBUTES] = ATTRIBUTE_DIRECTORY;
            entry_set_cluster(raw, index ? parent_reference(directory) : cluster);
        }
        result = block_write(filesystem->device, cluster_sector(filesystem, cluster), 1, dots);
        kfree(dots);
        if (result < 0) return VFS_ERROR_IO;
    }
    uint8_t template[ENTRY_SIZE] = {0};
    template[ENTRY_ATTRIBUTES] = type == VFS_TYPE_DIR ? ATTRIBUTE_DIRECTORY : ATTRIBUTE_ARCHIVE;
    entry_set_cluster(template, cluster);
    result = write_entries(directory, name, alias, template, &entry);
    if (result < 0) { free_chain(filesystem, cluster); return result; }
    vnode_t *created = node_for_entry(directory, &entry);
    if (!created) return VFS_ERROR_NO_MEMORY;
    *out = created->private;
    return 0;
}

static int directory_empty(fat_node_t *directory) {
    directory_scan_t *scan = kmalloc(sizeof(directory_scan_t));
    directory_entry_t *entry = kmalloc(sizeof(directory_entry_t));
    if (!scan || !entry) { kfree(scan); kfree(entry); return VFS_ERROR_NO_MEMORY; }
    scan->offset = 0;
    scan->long_valid = 0;
    int result, empty = 1;
    while ((result = directory_next(directory, scan, entry)) == 1) {
        if (entry->raw[0] == '.' && (entry->raw[1] == ' ' || (entry->raw[1] == '.' && entry->raw[2] == ' '))) continue;
        empty = 0;
        break;
    }
    kfree(scan);
    kfree(entry);
    return result < 0 ? result : empty;
}

/* Checks that target may be replaced by (or removed for) a node of type source_type. */
static int replace_allowed(fat_node_t *target, uint16_t source_type) {
    if (source_type == VFS_TYPE_DIR && target->vnode.type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    if (source_type != VFS_TYPE_DIR && target->vnode.type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (target->vnode.type != VFS_TYPE_DIR) return 0;
    int empty = directory_empty(target);
    return empty < 0 ? empty : (empty ? 0 : VFS_ERROR_NOT_EMPTY);
}

static int unlink_locked(fat_node_t *directory, const char *name, int remove_directory) {
    int result = change_begin(directory->filesystem);
    if (result < 0) return result;
    fat_node_t *child;
    if ((result = lookup_locked(directory, name, &child)) < 0) return result;
    if ((result = replace_allowed(child, remove_directory ? VFS_TYPE_DIR : VFS_TYPE_REG)) < 0) return result;
    if ((result = remove_entries(directory, child->first_entry_offset, child->entry_offset)) < 0) return result;
    return node_delete(child);
}

static int is_dot_name(const char *name) { return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])); }

/* An existing target is switched by rewriting its short entry in one sector write, so the new name never disappears. */
static int rename_locked(fat_node_t *old_directory, const char *old_name, fat_node_t *new_directory, const char *new_name) {
    if (is_dot_name(old_name) || is_dot_name(new_name)) return VFS_ERROR_INVALID;
    int result = change_begin(old_directory->filesystem);
    if (result < 0) return result;
    directory_entry_t source, target;
    if ((result = find_entry(old_directory, old_name, &source)) < 0) return result;
    vnode_t *child_vnode = node_for_entry(old_directory, &source);
    if (!child_vnode) return VFS_ERROR_NO_MEMORY;
    fat_node_t *child = child_vnode->private;
    for (fat_node_t *ancestor = new_directory; ancestor; ancestor = ancestor->parent)
        if (ancestor == child) return VFS_ERROR_INVALID;
    fat_node_t *replaced = NULL;
    result = find_entry(new_directory, new_name, &target);
    if (result < 0 && result != VFS_ERROR_NOT_FOUND) return result;
    if (result == 0) {
        vnode_t *target_vnode = node_for_entry(new_directory, &target);
        if (!target_vnode) return VFS_ERROR_NO_MEMORY;
        replaced = target_vnode->private;
        if (replaced == child) replaced = NULL;
        else if ((result = replace_allowed(replaced, child->vnode.type)) < 0) return result;
    }
    uint8_t short_entry[ENTRY_SIZE];
    copy_bytes(short_entry, source.raw, ENTRY_SIZE);
    entry_set_cluster(short_entry, child->first_cluster);
    write32(short_entry, ENTRY_FILE_SIZE, child->vnode.type == VFS_TYPE_DIR ? 0 : (uint32_t)child->vnode.size);
    directory_entry_t created;
    if (replaced) {
        copy_bytes(short_entry, target.raw, SHORT_NAME_LENGTH);
        short_entry[ENTRY_CASE] = target.raw[ENTRY_CASE];
        if (node_transfer(new_directory, target.entry_offset, short_entry, ENTRY_SIZE, 1) != ENTRY_SIZE) return VFS_ERROR_IO;
        created = target;
    } else {
        uint8_t alias[SHORT_NAME_LENGTH];
        if ((result = make_alias(new_directory, new_name, alias)) < 0) return result;
        if ((result = write_entries(new_directory, new_name, alias, short_entry, &created)) < 0) return result;
    }
    if ((result = remove_entries(old_directory, source.first_entry_offset, source.entry_offset)) < 0) return result;
    if (child->vnode.type == VFS_TYPE_DIR && old_directory != new_directory) {
        uint8_t dot_dot[ENTRY_SIZE];
        if (node_transfer(child, ENTRY_SIZE, dot_dot, ENTRY_SIZE, 0) != ENTRY_SIZE) return VFS_ERROR_IO;
        entry_set_cluster(dot_dot, parent_reference(new_directory));
        if (node_transfer(child, ENTRY_SIZE, dot_dot, ENTRY_SIZE, 1) != ENTRY_SIZE) return VFS_ERROR_IO;
    }
    node_cache_remove(child);
    if (replaced && (result = node_delete(replaced)) < 0) return result;
    if (child->parent != new_directory) {
        vnode_retain(&new_directory->vnode);
        vnode_release(&old_directory->vnode);   /* the caller still holds old_directory */
        child->parent = new_directory;
    }
    child->entry_offset = created.entry_offset;
    child->first_entry_offset = created.first_entry_offset;
    node_cache_insert(child);
    return 0;
}

/* ── Vnode operations (each holds the volume lock) ───────────────────── */

static void fat_release(vnode_t *vn) {
    fat_node_t *node = vn->private, *parent = NULL;
    fat_filesystem_t *filesystem = node->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    if (vnode_release_finish(vn) && node_evict(node, &parent) < 0) volume_log(filesystem, ": freeing a deleted file failed\n");
    sleep_lock_release(&filesystem->lock);
    if (parent) vnode_release(&parent->vnode);
}

static int fat_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    fat_node_t *directory = dir->private, *child = NULL;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = lookup_locked(directory, name, &child);
    if (result == 0) vnode_retain(&child->vnode);
    sleep_lock_release(&directory->filesystem->lock);
    if (result == 0) *out = &child->vnode;
    return result;
}

static int fat_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *out) {
    fat_node_t *directory = dir->private;
    directory_scan_t *scan = kmalloc(sizeof(directory_scan_t));
    directory_entry_t *entry = kmalloc(sizeof(directory_entry_t));
    if (!scan || !entry) { kfree(scan); kfree(entry); return VFS_ERROR_NO_MEMORY; }
    scan->offset = *cursor;
    scan->long_valid = 0;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = directory_next(directory, scan, entry);
    sleep_lock_release(&directory->filesystem->lock);
    if (result == 1) {
        *cursor = scan->offset;
        out->inode_number = location_inode_number(directory, entry->entry_offset);
        out->type = (entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_REG;
        int index = 0;
        while (entry->name[index]) { out->name[index] = entry->name[index]; index++; }
        out->name[index] = '\0';
    }
    kfree(scan);
    kfree(entry);
    return result;
}

static int64_t fat_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    fat_node_t *node = vn->private;
    uint8_t *bounce = kmalloc(TRANSFER_CHUNK_BYTES);
    if (!bounce) return VFS_ERROR_NO_MEMORY;
    uint64_t done = 0;
    int64_t result = 0;
    while (done < length) {
        uint64_t chunk = length - done < TRANSFER_CHUNK_BYTES ? length - done : TRANSFER_CHUNK_BYTES;
        sleep_lock_acquire(&node->filesystem->lock);
        uint64_t position = offset + done;
        if (position >= vn->size) result = 0;
        else result = node_transfer(node, position, bounce, chunk < vn->size - position ? chunk : vn->size - position, 0);
        sleep_lock_release(&node->filesystem->lock);
        if (result <= 0) break;
        copy_bytes((uint8_t *)buffer + done, bounce, (uint64_t)result);
        done += (uint64_t)result;
        if ((uint64_t)result < chunk) break;
    }
    kfree(bounce);
    return done ? (int64_t)done : result;
}

static int64_t fat_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    fat_node_t *node = vn->private;
    if (offset + length > UINT32_MAX) return VFS_ERROR_NO_SPACE;
    uint8_t *bounce = kmalloc(TRANSFER_CHUNK_BYTES);
    if (!bounce) return VFS_ERROR_NO_MEMORY;
    uint64_t done = 0;
    int64_t result = 0;
    while (done < length) {
        uint64_t chunk = length - done < TRANSFER_CHUNK_BYTES ? length - done : TRANSFER_CHUNK_BYTES;
        copy_bytes(bounce, (const uint8_t *)buffer + done, chunk);
        sleep_lock_acquire(&node->filesystem->lock);
        result = write_locked(node, bounce, offset + done, chunk);
        sleep_lock_release(&node->filesystem->lock);
        if (result <= 0) break;
        done += (uint64_t)result;
        if ((uint64_t)result < chunk) break;
    }
    kfree(bounce);
    return done ? (int64_t)done : result;
}

static int fat_truncate(vnode_t *vn, uint64_t size) {
    fat_node_t *node = vn->private;
    if (size > UINT32_MAX) return VFS_ERROR_NO_SPACE;
    sleep_lock_acquire(&node->filesystem->lock);
    int result = truncate_locked(node, size);
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int fat_create(vnode_t *dir, const char *name, uint32_t mode, vnode_t **out) {
    fat_node_t *directory = dir->private, *created = NULL;
    uint32_t type = mode & VFS_TYPE_MASK;
    if (type != VFS_TYPE_REG && type != VFS_TYPE_DIR) return VFS_ERROR_NOT_SUPPORTED;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = create_locked(directory, name, type, &created);
    if (result == 0) vnode_retain(&created->vnode);
    sleep_lock_release(&directory->filesystem->lock);
    if (result == 0) *out = &created->vnode;
    return result;
}

static int fat_unlink(vnode_t *dir, const char *name, int remove_directory) {
    fat_node_t *directory = dir->private;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = unlink_locked(directory, name, remove_directory);
    sleep_lock_release(&directory->filesystem->lock);
    return result;
}

static int fat_rename(vnode_t *old_dir, const char *old_name, vnode_t *new_dir, const char *new_name) {
    fat_node_t *old_directory = old_dir->private, *new_directory = new_dir->private;
    if (old_directory->filesystem != new_directory->filesystem) return VFS_ERROR_CROSS_DEVICE;
    sleep_lock_acquire(&old_directory->filesystem->lock);
    int result = rename_locked(old_directory, old_name, new_directory, new_name);
    sleep_lock_release(&old_directory->filesystem->lock);
    return result;
}

static int fat_sync(vnode_t *vn) {
    fat_filesystem_t *filesystem = ((fat_node_t *)vn->private)->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    int result = volume_sync(filesystem);
    sleep_lock_release(&filesystem->lock);
    return result;
}

static vnode_ops_t fat_ops = {
    .release = fat_release, .read = fat_read, .write = fat_write, .lookup = fat_lookup,
    .readdir = fat_readdir, .create = fat_create, .unlink = fat_unlink, .rename = fat_rename, .truncate = fat_truncate,
    .sync = fat_sync, .page = page_cache_shared_page, .read_page = page_cache_read_page,
};

/* ── Mount ───────────────────────────────────────────────────────────── */

static void fsinfo_load(fat_filesystem_t *filesystem, uint32_t sector_number) {
    filesystem->free_count = FREE_COUNT_UNKNOWN;
    if (!sector_number || sector_number >= filesystem->reserved_sectors) return;
    uint8_t *sector = kmalloc(filesystem->sector_size);
    if (!sector) return;
    if (block_read(filesystem->device, sector_number, 1, sector) == 0 && read32(sector, FSINFO_LEAD) == FSINFO_LEAD_SIGNATURE &&
        read32(sector, FSINFO_STRUCT) == FSINFO_STRUCT_SIGNATURE && read32(sector, FSINFO_TRAIL) == FSINFO_TRAIL_SIGNATURE) {
        filesystem->fsinfo_sector = sector_number;
        uint32_t free_count = read32(sector, FSINFO_FREE_COUNT), next_free = read32(sector, FSINFO_NEXT_FREE);
        if (free_count <= filesystem->cluster_count) filesystem->free_count = free_count;
        if (cluster_valid(filesystem, next_free)) filesystem->free_search_start = next_free - FIRST_DATA_CLUSTER;
    }
    kfree(sector);
}

/* Validates the BPB against the specification; returns NULL or a reason to reject the volume. */
static const char *geometry_check(fat_filesystem_t *filesystem, uint32_t total_sectors) {
    uint32_t sectors_per_cluster = filesystem->sectors_per_cluster;
    if (sectors_per_cluster & (sectors_per_cluster - 1)) return ": sectors per cluster not a power of two, rejected\n";
    if (!filesystem->fat_sectors) return ": FAT size is zero, rejected\n";
    if (total_sectors > filesystem->device->sector_count) return ": volume larger than the device, rejected\n";
    if (filesystem->first_data_sector >= total_sectors) return ": no data region, rejected\n";
    if (filesystem->cluster_count < FAT12_CLUSTER_LIMIT) return ": FAT12 is not supported, rejected\n";
    if (filesystem->cluster_count > FAT32_CLUSTER_LIMIT - FIRST_DATA_CLUSTER) return ": too many clusters, rejected\n";
    uint64_t entries = (uint64_t)filesystem->fat_sectors * filesystem->sector_size / (filesystem->is_fat32 ? 4 : 2);
    if (entries < (uint64_t)filesystem->cluster_count + FIRST_DATA_CLUSTER) return ": FAT too small for the cluster count, rejected\n";
    if (filesystem->is_fat32 && !cluster_valid(filesystem, filesystem->root_cluster)) return ": bad root cluster, rejected\n";
    return NULL;
}

vnode_t *fat_mount(block_device_t *device) {
    if (device->sector_size < ENTRY_SIZE * 16) return NULL;
    uint8_t *boot = kmalloc(device->sector_size);
    if (!boot) return NULL;
    if (block_read(device, 0, 1, boot) < 0 || read16(boot, BOOT_SIGNATURE_OFFSET) != BOOT_SIGNATURE ||
        read16(boot, BPB_BYTES_PER_SECTOR) != device->sector_size || !boot[BPB_SECTORS_PER_CLUSTER] ||
        !boot[BPB_FAT_COUNT] || !read16(boot, BPB_RESERVED_SECTORS)) {
        kfree(boot);
        return NULL;
    }
    fat_filesystem_t *filesystem = kmalloc(sizeof(fat_filesystem_t));
    fat_node_t *root = kmalloc(sizeof(fat_node_t));
    if (!filesystem || !root) { kfree(boot); kfree(filesystem); kfree(root); return NULL; }
    *filesystem = (fat_filesystem_t){0};
    filesystem->device              = device;
    filesystem->lock                = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    filesystem->buffered_sector     = NO_BUFFERED_SECTOR;
    filesystem->sector_size         = device->sector_size;
    filesystem->sectors_per_cluster = boot[BPB_SECTORS_PER_CLUSTER];
    filesystem->cluster_bytes       = filesystem->sectors_per_cluster * filesystem->sector_size;
    filesystem->reserved_sectors    = read16(boot, BPB_RESERVED_SECTORS);
    filesystem->fat_count           = boot[BPB_FAT_COUNT];
    filesystem->fat_sectors         = read16(boot, BPB_FAT_SIZE_16) ? read16(boot, BPB_FAT_SIZE_16) : read32(boot, BPB_FAT_SIZE_32);
    uint32_t total_sectors          = read16(boot, BPB_TOTAL_SECTORS_16) ? read16(boot, BPB_TOTAL_SECTORS_16)
                                                                         : read32(boot, BPB_TOTAL_SECTORS_32);
    uint64_t root_directory_sector  = filesystem->reserved_sectors + (uint64_t)filesystem->fat_count * filesystem->fat_sectors;
    filesystem->root_directory_sector  = root_directory_sector > UINT32_MAX ? UINT32_MAX : (uint32_t)root_directory_sector;
    filesystem->root_directory_sectors = (read16(boot, BPB_ROOT_ENTRIES) * ENTRY_SIZE + filesystem->sector_size - 1) /
                                         filesystem->sector_size;
    uint64_t first_data_sector         = root_directory_sector + filesystem->root_directory_sectors;
    filesystem->first_data_sector      = first_data_sector > UINT32_MAX ? UINT32_MAX : (uint32_t)first_data_sector;
    filesystem->cluster_count = total_sectors > filesystem->first_data_sector
        ? (total_sectors - filesystem->first_data_sector) / filesystem->sectors_per_cluster : 0;
    filesystem->is_fat32     = filesystem->cluster_count >= FAT16_CLUSTER_LIMIT;
    filesystem->root_cluster = filesystem->is_fat32 ? read32(boot, BPB_ROOT_CLUSTER) : 0;
    filesystem->sector_buffer = kmalloc(filesystem->sector_size);
    uint32_t fsinfo_sector = filesystem->is_fat32 ? read16(boot, BPB_FSINFO_SECTOR) : 0;
    kfree(boot);
    const char *problem = geometry_check(filesystem, total_sectors);
    uint32_t volume_state = 0;
    if (!problem && (!filesystem->sector_buffer || fat_get(filesystem, VOLUME_STATE_CLUSTER, &volume_state) < 0))
        problem = ": unreadable FAT, rejected\n";
    if (problem) {
        volume_log(filesystem, problem);
        kfree(filesystem->sector_buffer);
        kfree(filesystem);
        kfree(root);
        return NULL;
    }
    fsinfo_load(filesystem, fsinfo_sector);
    filesystem->dirty_on_disk = !(volume_state & (filesystem->is_fat32 ? FAT32_CLEAN_BIT : FAT16_CLEAN_BIT));
    *root = (fat_node_t){0};
    root->vnode = (vnode_t){ .type = VFS_TYPE_DIR, .permissions = 0755, .link_count = 1, .inode_number = 1,
                             .flags = VNODE_FLAG_CASE_INSENSITIVE, .ops = &fat_ops, .private = root };
    root->filesystem    = filesystem;
    root->first_cluster = filesystem->root_cluster;
    serial_puts(filesystem->is_fat32 ? "[FAT] FAT32 volume on " : "[FAT] FAT16 volume on ");
    serial_puts(device->name);
    serial_puts("\n");
    if (filesystem->dirty_on_disk) volume_log(filesystem, ": volume was not cleanly unmounted, run fsck.fat\n");
    return &root->vnode;
}
