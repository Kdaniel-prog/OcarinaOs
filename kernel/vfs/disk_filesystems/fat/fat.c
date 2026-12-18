/* kernel/vfs/disk_filesystems/fat/fat.c — FAT16/FAT32 with long file names, read and write; see docs/kernel/filesystems.md. */
#include "fat.h"
#include "lib/byte_order.h"
#include "lib/memory.h"
#include "lib/locks/sleep_lock.h"
#include "lib/text/unicode.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"
#include "cluster_cache.h"
#include "vfs/cache/node_hash.h"
#include "vfs/cache/page_cache.h"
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
#define LONG_NAME_UNITS_MAXIMUM 255
#define LONG_NAME_PADDING       0xFFFF
#define ENTRY_FREE              0xE5
#define ENTRY_END               0x00
#define ATTRIBUTE_READ_ONLY     0x01
#define ATTRIBUTE_VOLUME_ID     0x08
#define ATTRIBUTE_DIRECTORY     0x10
#define ATTRIBUTE_ARCHIVE       0x20
#define ATTRIBUTE_LONG_NAME     0x0F
#define CASE_LOWER_BASE         0x08
#define CASE_LOWER_EXTENSION    0x10
#define ALIAS_PLAIN_TAILS       4              /* ~1 to ~4 after six name characters, as in Linux vfat_create_shortname */
#define ALIAS_HASHED_TAILS      9              /* then two name characters, four hex digits of a name hash and ~1 to ~9 */
#define ALIAS_CANDIDATES        (ALIAS_PLAIN_TAILS + ALIAS_HASHED_TAILS)
#define ALIAS_HASH_ROUNDS       64
#define FNV_OFFSET_BASIS        2166136261u
#define FNV_PRIME               16777619u
#define GOLDEN_RATIO_32         0x9E3779B9u
#define ZERO_CHUNK_BYTES        (64 * 1024)
#define NO_BUFFERED_SECTOR      UINT32_MAX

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
#define FAT_MAGIC               0x4D44      /* Linux f_type of msdos and vfat */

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
    uint8_t          *sector_buffer;            /* one FAT sector, written back to every FAT copy when it changes */
    uint32_t          buffered_sector;          /* FAT sector held in sector_buffer */
    int               buffer_dirty;             /* sector_buffer holds changes not yet on disk */
    uint8_t          *data_sector;              /* partial-sector file and directory I/O */
    sleep_lock_t      lock;                     /* every vnode operation holds it */
    node_hash_t       nodes;                    /* fat_node_t by location inode number */
} fat_filesystem_t;

typedef struct fat_node {
    vnode_t          vnode;
    fat_filesystem_t *filesystem;
    uint32_t          first_cluster;
    struct fat_node  *parent;                 /* directory holding the entry (referenced), NULL for the root */
    uint64_t          entry_offset;           /* byte offset of the short entry in the parent */
    uint64_t          first_entry_offset;     /* first long-name entry, == entry_offset without one */
    int               deleted;                /* name removed; clusters freed with the last reference */
    node_hash_link_t  hash_link;
    cluster_cache_t   clusters;               /* known runs of the cluster chain */
} fat_node_t;

static vnode_ops_t fat_ops;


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

/* Writes the buffered FAT sector to every FAT copy, once per change of buffered sector or operation. */
static int fat_write_back(fat_filesystem_t *filesystem) {
    if (!filesystem->buffer_dirty) return 0;
    for (uint32_t copy = 0; copy < filesystem->fat_count; copy++)
        if (block_write(filesystem->device, filesystem->buffered_sector + copy * filesystem->fat_sectors, 1, filesystem->sector_buffer) < 0)
            return VFS_ERROR_IO;
    filesystem->buffer_dirty = 0;
    return 0;
}

static int fat_locate(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t *offset) {
    uint32_t byte_offset = cluster * (filesystem->is_fat32 ? 4 : 2);
    uint32_t sector = filesystem->reserved_sectors + byte_offset / filesystem->sector_size;
    *offset = byte_offset % filesystem->sector_size;
    if (sector == filesystem->buffered_sector) return 0;
    if (fat_write_back(filesystem) < 0) return VFS_ERROR_IO;
    filesystem->buffered_sector = NO_BUFFERED_SECTOR;
    if (block_read(filesystem->device, sector, 1, filesystem->sector_buffer) < 0) return VFS_ERROR_IO;
    filesystem->buffered_sector = sector;
    return 0;
}

static int fat_get(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t *value) {
    uint32_t offset;
    if (fat_locate(filesystem, cluster, &offset) < 0) return VFS_ERROR_IO;
    *value = filesystem->is_fat32 ? little_endian_read32(filesystem->sector_buffer, offset) & FAT32_ENTRY_MASK
                                  : little_endian_read16(filesystem->sector_buffer, offset);
    return 0;
}

static int fat_set(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t value) {
    uint32_t offset;
    if (fat_locate(filesystem, cluster, &offset) < 0) return VFS_ERROR_IO;
    if (filesystem->is_fat32)
        little_endian_write32(filesystem->sector_buffer, offset, (little_endian_read32(filesystem->sector_buffer, offset) & ~FAT32_ENTRY_MASK) | value);
    else
        little_endian_write16(filesystem->sector_buffer, offset, (uint16_t)value);
    filesystem->buffer_dirty = 1;
    return 0;
}

static uint64_t cluster_sector(const fat_filesystem_t *filesystem, uint32_t cluster) {
    return filesystem->first_data_sector + (uint64_t)(cluster - FIRST_DATA_CLUSTER) * filesystem->sectors_per_cluster;
}

/* Zeros a whole cluster with one request. */
static int zero_cluster(fat_filesystem_t *filesystem, uint32_t cluster) {
    uint8_t *contents = kmalloc(filesystem->cluster_bytes);
    if (!contents) return VFS_ERROR_NO_MEMORY;
    memory_zero(contents, filesystem->cluster_bytes);
    int result = block_write(filesystem->device, cluster_sector(filesystem, cluster), filesystem->sectors_per_cluster, contents);
    kfree(contents);
    return result < 0 ? VFS_ERROR_IO : 0;
}

/* Allocates a cluster and links it after previous (0 = start of a new chain); its contents are left as they were. */
static int64_t allocate_cluster(fat_filesystem_t *filesystem, uint32_t previous) {
    for (uint32_t step = 0; step < filesystem->cluster_count; step++) {
        uint32_t cluster = FIRST_DATA_CLUSTER + (filesystem->free_search_start + step) % filesystem->cluster_count;
        uint32_t value;
        if (fat_get(filesystem, cluster, &value) < 0) return VFS_ERROR_IO;
        if (value != 0) continue;
        int result = fat_set(filesystem, cluster, end_mark(filesystem));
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
    if (fat_set(filesystem, VOLUME_STATE_CLUSTER, clean ? value | bit : value & ~bit) < 0 || fat_write_back(filesystem) < 0) return VFS_ERROR_IO;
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
        little_endian_write32(sector, FSINFO_FREE_COUNT, filesystem->free_count);
        little_endian_write32(sector, FSINFO_NEXT_FREE, filesystem->free_search_start + FIRST_DATA_CLUSTER);
        result = block_write(filesystem->device, filesystem->fsinfo_sector, 1, sector);
    }
    kfree(sector);
    return result < 0 ? VFS_ERROR_IO : 0;
}

/* Data and FAT reach the medium before FAT[1] says "clean", so a crash never leaves a clean-marked broken volume. */
static int volume_sync(fat_filesystem_t *filesystem) {
    if (!filesystem->dirty_on_disk || filesystem->read_only) return block_flush(filesystem->device) < 0 ? VFS_ERROR_IO : 0;
    int result = fat_write_back(filesystem);
    if (result == 0) result = fsinfo_write(filesystem);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    if (result == 0) result = volume_state_write(filesystem, 1);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    return result;
}

/* ── Node data (cluster chains, or the fixed FAT16 root directory) ───── */

static int node_is_fixed_root(const fat_node_t *node) { return !node->parent && !node->filesystem->is_fat32; }

typedef struct transfer {
    uint8_t *buffer;
    uint64_t length;
    int      writing;
} transfer_t;

/* Moves piece at a disk byte address: whole sectors go straight to or from the buffer, partial ones through data_sector. */
static int disk_transfer(fat_filesystem_t *filesystem, uint64_t disk_byte, const transfer_t *piece) {
    uint32_t sector_size = filesystem->sector_size;
    uint64_t sector = disk_byte / sector_size, within_sector = disk_byte % sector_size;
    uint8_t *bytes = piece->buffer, *data = filesystem->data_sector;
    for (uint64_t remaining = piece->length, chunk; remaining; remaining -= chunk, bytes += chunk) {
        int result;
        if (!within_sector && remaining >= sector_size) {
            uint64_t sectors = remaining / sector_size;
            if (sectors > UINT32_MAX) sectors = UINT32_MAX;
            result = piece->writing ? block_write(filesystem->device, sector, (uint32_t)sectors, bytes)
                                    : block_read(filesystem->device, sector, (uint32_t)sectors, bytes);
            chunk = sectors * sector_size;
            sector += sectors;
        } else {
            chunk = sector_size - within_sector < remaining ? sector_size - within_sector : remaining;
            result = block_read(filesystem->device, sector, 1, data);
            if (result == 0 && piece->writing) {
                memory_copy(data + within_sector, bytes, chunk);
                result = block_write(filesystem->device, sector, 1, data);
            } else if (result == 0) {
                memory_copy(bytes, data + within_sector, chunk);
            }
            sector++;
            within_sector = 0;
        }
        if (result < 0) return VFS_ERROR_IO;
    }
    return 0;
}

/* A cluster appended to a directory is zeroed, so its entries read as the end of the directory. */
static int64_t node_append_cluster(fat_node_t *node, uint32_t previous) {
    int64_t cluster = allocate_cluster(node->filesystem, previous);
    if (cluster < 0) return cluster;
    if (!previous) node->first_cluster = (uint32_t)cluster;
    if (node->vnode.type == VFS_TYPE_DIR && zero_cluster(node->filesystem, (uint32_t)cluster) < 0) return VFS_ERROR_IO;
    return cluster;
}

/* The disk cluster of file cluster index, from the run cache and then the FAT; writing appends clusters, reading returns 0 past the end. */
static int64_t node_cluster(fat_node_t *node, uint32_t index, int writing) {
    fat_filesystem_t *filesystem = node->filesystem;
    uint32_t known = 0, cluster = node->first_cluster;
    if (!cluster_valid(filesystem, cluster)) {
        if (!writing) return 0;
        int64_t allocated = node_append_cluster(node, 0);
        if (allocated < 0) return allocated;
        cluster = (uint32_t)allocated;
        cluster_cache_add(&node->clusters, 0, cluster);
    } else if (!cluster_cache_lookup(&node->clusters, index, &known, &cluster)) {
        cluster_cache_add(&node->clusters, 0, cluster);
    }
    while (known < index) {
        if (known >= filesystem->cluster_count) { mark_corrupt(filesystem, ": cyclic cluster chain, read-only\n"); return VFS_ERROR_IO; }
        uint32_t next;
        if (fat_get(filesystem, cluster, &next) < 0) return VFS_ERROR_IO;
        if (!cluster_valid(filesystem, next)) {
            if (!writing) return 0;
            int64_t allocated = node_append_cluster(node, cluster);
            if (allocated < 0) return allocated;
            next = (uint32_t)allocated;
        }
        cluster = next;
        cluster_cache_add(&node->clusters, ++known, cluster);
    }
    return cluster;
}

/* Where the next piece of a transfer at position lives on disk and how long it runs contiguously; 0 past the end. */
static int64_t node_extent(fat_node_t *node, uint64_t position, const transfer_t *rest, uint64_t *disk_byte) {
    fat_filesystem_t *filesystem = node->filesystem;
    if (node_is_fixed_root(node)) {
        uint64_t root_bytes = (uint64_t)filesystem->root_directory_sectors * filesystem->sector_size;
        if (position >= root_bytes) return rest->writing ? VFS_ERROR_NO_SPACE : 0;
        *disk_byte = (uint64_t)filesystem->root_directory_sector * filesystem->sector_size + position;
        return (int64_t)(root_bytes - position < rest->length ? root_bytes - position : rest->length);
    }
    uint32_t index = (uint32_t)(position / filesystem->cluster_bytes);
    int64_t cluster = node_cluster(node, index, rest->writing);
    if (cluster <= 0) return cluster;
    uint64_t length = filesystem->cluster_bytes - position % filesystem->cluster_bytes;
    for (uint32_t following = 1; length < rest->length; following++, length += filesystem->cluster_bytes)
        if (node_cluster(node, index + following, rest->writing) != cluster + following) break;
    *disk_byte = cluster_sector(filesystem, (uint32_t)cluster) * filesystem->sector_size + position % filesystem->cluster_bytes;
    return (int64_t)(length < rest->length ? length : rest->length);
}

/* Moves the request at offset, one contiguous disk extent per I/O; writing extends the chain. Returns bytes moved or an error. */
static int64_t node_transfer(fat_node_t *node, uint64_t offset, const transfer_t *request) {
    uint64_t done = 0;
    while (done < request->length) {
        transfer_t piece = { request->buffer + done, request->length - done, request->writing };
        uint64_t disk_byte = 0;
        int64_t length = node_extent(node, offset + done, &piece, &disk_byte);
        if (length > 0) {
            piece.length = (uint64_t)length;
            if (disk_transfer(node->filesystem, disk_byte, &piece) < 0) length = VFS_ERROR_IO;
        }
        if (length <= 0) return done ? (int64_t)done : length;
        done += (uint64_t)length;
    }
    return (int64_t)done;
}

static int64_t node_read(fat_node_t *node, uint64_t offset, void *buffer, uint64_t length) {
    return node_transfer(node, offset, &(transfer_t){ buffer, length, 0 });
}

static int64_t node_write(fat_node_t *node, uint64_t offset, const void *buffer, uint64_t length) {
    return node_transfer(node, offset, &(transfer_t){ (uint8_t *)buffer, length, 1 });
}

/* Writes zeros over [from, to), so bytes past the old end of a file never show stale disk contents. */
static int node_zero_range(fat_node_t *node, uint64_t from, uint64_t to) {
    uint64_t chunk_bytes = to - from < ZERO_CHUNK_BYTES ? to - from : ZERO_CHUNK_BYTES;
    uint8_t *zeros = kmalloc(chunk_bytes);
    if (!zeros) return VFS_ERROR_NO_MEMORY;
    memory_zero(zeros, chunk_bytes);
    int result = 0;
    for (uint64_t position = from; position < to && result == 0; position += chunk_bytes) {
        uint64_t chunk = to - position < chunk_bytes ? to - position : chunk_bytes;
        int64_t written = node_write(node, position, zeros, chunk);
        if (written != (int64_t)chunk) result = written < 0 ? (int)written : VFS_ERROR_NO_SPACE;
    }
    kfree(zeros);
    return result;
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
    uint8_t *block;                  /* one cluster of directory data, read at a time */
    uint64_t block_offset;
    uint64_t block_length;
    uint16_t long_units[LONG_NAME_ENTRIES_MAX * LONG_NAME_CHARACTERS];
    uint32_t long_length;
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

/* Stores one long-name entry's 13 UTF-16 units; the name ends at the first 0 unit. */
static void long_entry_collect(directory_scan_t *scan, const uint8_t *raw, int order) {
    for (uint32_t index = 0; index < LONG_NAME_CHARACTERS; index++) {
        uint32_t position = (uint32_t)(order - 1) * LONG_NAME_CHARACTERS + index;
        uint16_t unit = little_endian_read16(raw, long_name_offsets[index]);
        if (unit == 0 && position < scan->long_length) scan->long_length = position;
        scan->long_units[position] = unit;
    }
}

/* The UTF-8 long name, when the preceding long entries belong to this short entry and convert. */
static int long_name_take(const directory_scan_t *scan, const uint8_t *raw, char *name) {
    if (!scan->long_valid || !scan->long_length || scan->long_checksum != short_name_checksum(raw)) return 0;
    return unicode_utf16_to_utf8(scan->long_units, scan->long_length, name, VFS_NAME_MAX + 1) >= 0;
}

static directory_scan_t *scan_begin(const fat_node_t *directory, uint64_t offset) {
    directory_scan_t *scan = kmalloc(sizeof(directory_scan_t));
    uint8_t *block = kmalloc(directory->filesystem->cluster_bytes);
    if (!scan || !block) { kfree(scan); kfree(block); return NULL; }
    scan->offset = offset;
    scan->block = block;
    scan->block_offset = scan->block_length = 0;
    scan->long_valid = 0;
    return scan;
}

static void scan_end(directory_scan_t *scan) {
    if (!scan) return;
    kfree(scan->block);
    kfree(scan);
}

/* Points raw at the entry at scan->offset, reading a cluster when needed; 1, 0 past the directory data, or an error. */
static int scan_raw(fat_node_t *directory, directory_scan_t *scan, const uint8_t **raw) {
    if (scan->offset >= DIRECTORY_BYTES_MAXIMUM) return 0;
    if (scan->offset < scan->block_offset || scan->offset + ENTRY_SIZE > scan->block_offset + scan->block_length) {
        uint32_t unit = directory->filesystem->cluster_bytes;
        scan->block_offset = scan->offset - scan->offset % unit;
        int64_t read = node_read(directory, scan->block_offset, scan->block, unit);
        scan->block_length = read > 0 ? (uint64_t)read : 0;
        if (read < 0) return (int)read;
        if (scan->offset + ENTRY_SIZE > scan->block_offset + scan->block_length) return 0;
    }
    *raw = scan->block + (scan->offset - scan->block_offset);
    return 1;
}

/* Returns 1 with the next live entry, 0 at the end of the directory. */
static int directory_next(fat_node_t *directory, directory_scan_t *scan, directory_entry_t *entry) {
    for (;;) {
        const uint8_t *raw;
        int result = scan_raw(directory, scan, &raw);
        if (result <= 0) return result;
        memory_copy(entry->raw, raw, ENTRY_SIZE);
        uint64_t offset = scan->offset;
        scan->offset += ENTRY_SIZE;
        if (raw[0] == ENTRY_END) return 0;
        if (raw[0] == ENTRY_FREE) { scan->long_valid = 0; continue; }
        if (raw[ENTRY_ATTRIBUTES] == ATTRIBUTE_LONG_NAME) {
            int order = raw[0] & LONG_NAME_ORDER_MASK;
            if (!order || order > LONG_NAME_ENTRIES_MAX) { scan->long_valid = 0; continue; }
            if (raw[0] & LONG_NAME_LAST) {
                scan->long_valid = 1;
                scan->long_checksum = raw[LONG_ENTRY_CHECKSUM];
                scan->long_start = offset;
                scan->long_length = (uint32_t)order * LONG_NAME_CHARACTERS;
            } else if (!scan->long_valid || raw[LONG_ENTRY_CHECKSUM] != scan->long_checksum) {
                scan->long_valid = 0;
                continue;
            }
            long_entry_collect(scan, raw, order);
            continue;
        }
        if (raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_VOLUME_ID) { scan->long_valid = 0; continue; }
        entry->entry_offset = offset;
        entry->first_entry_offset = offset;
        if (long_name_take(scan, raw, entry->name)) entry->first_entry_offset = scan->long_start;
        else format_short_name(raw, entry->name);
        scan->long_valid = 0;
        return 1;
    }
}

static int names_equal_ignoring_case(const char *left, const char *right) {
    while (*left && upper(*left) == upper(*right)) { left++; right++; }
    return upper(*left) == upper(*right);
}

static uint32_t entry_cluster(const uint8_t *raw) {
    return (uint32_t)little_endian_read16(raw, ENTRY_CLUSTER_HIGH) << 16 | little_endian_read16(raw, ENTRY_CLUSTER_LOW);
}

/* ── Vnodes ──────────────────────────────────────────────────────────── */

/* Stable while the entry stays put, and the same number readdir reports. */
static uint64_t location_inode_number(const fat_node_t *directory, uint64_t entry_offset) {
    return (uint64_t)directory->first_cluster << INODE_CLUSTER_SHIFT | (entry_offset / ENTRY_SIZE + FIRST_ENTRY_INODE);
}

/* Nodes are hashed by location inode number, which is unique among the live names of the volume. */
static void node_cache_insert(fat_node_t *node) {
    node_hash_insert(&node->filesystem->nodes, &node->hash_link, node->vnode.inode_number);
}

static void node_cache_remove(fat_node_t *node) {
    node_hash_remove(&node->filesystem->nodes, &node->hash_link);
}

static vnode_t *node_for_entry(fat_node_t *directory, const directory_entry_t *entry) {
    fat_filesystem_t *filesystem = directory->filesystem;
    node_hash_link_t *cached = node_hash_find(&filesystem->nodes, location_inode_number(directory, entry->entry_offset));
    if (cached) return &((fat_node_t *)((uint8_t *)cached - offsetof(fat_node_t, hash_link)))->vnode;
    fat_node_t *node = kmalloc(sizeof(fat_node_t));
    if (!node) return NULL;
    int is_directory = entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_DIRECTORY;
    *node = (fat_node_t){0};
    node->vnode = (vnode_t){
        .type         = is_directory ? VFS_TYPE_DIR : VFS_TYPE_REG,
        .permissions  = (entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_READ_ONLY) ? 0555 : 0755,
        .link_count   = 1,
        .size         = is_directory ? 0 : little_endian_read32(entry->raw, ENTRY_FILE_SIZE),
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
    page_cache_invalidate(&node->vnode, 0, UINT64_MAX);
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
    directory_scan_t *scan = scan_begin(directory, 0);
    if (!scan) return VFS_ERROR_NO_MEMORY;
    int result;
    while ((result = directory_next(directory, scan, entry)) == 1)
        if (names_equal_ignoring_case(entry->name, name)) break;
    scan_end(scan);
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
    if (node_read(node->parent, node->entry_offset, raw, ENTRY_SIZE) != ENTRY_SIZE) return VFS_ERROR_IO;
    little_endian_write16(raw, ENTRY_CLUSTER_HIGH, (uint16_t)(node->first_cluster >> 16));
    little_endian_write16(raw, ENTRY_CLUSTER_LOW, (uint16_t)node->first_cluster);
    little_endian_write32(raw, ENTRY_FILE_SIZE, node->vnode.type == VFS_TYPE_DIR ? 0 : (uint32_t)node->vnode.size);
    return node_write(node->parent, node->entry_offset, raw, ENTRY_SIZE) == ENTRY_SIZE ? 0 : VFS_ERROR_IO;
}

/* A write past the end first zeros the gap, so the file never shows what the clusters held before. */
static int64_t write_locked(fat_node_t *node, const void *buffer, uint64_t offset, uint64_t length) {
    int result = change_begin(node->filesystem);
    if (result < 0) return result;
    uint32_t first_cluster = node->first_cluster;
    uint64_t old_size = node->vnode.size;
    if (offset > old_size && (result = node_zero_range(node, old_size, offset)) == 0) node->vnode.size = offset;
    int64_t written = result < 0 ? result : node_write(node, offset, buffer, length);
    if (written > 0 && offset + (uint64_t)written > node->vnode.size) node->vnode.size = offset + (uint64_t)written;
    if (node->vnode.size != old_size || node->first_cluster != first_cluster) result = update_entry(node);
    return written <= 0 ? written : result < 0 ? result : written;
}

/* Cuts the chain after keep_clusters clusters and forgets the cached runs past the cut. */
static int chain_cut(fat_node_t *node, uint64_t keep_clusters) {
    fat_filesystem_t *filesystem = node->filesystem;
    cluster_cache_truncate(&node->clusters, (uint32_t)keep_clusters);
    if (!keep_clusters) {
        int result = free_chain(filesystem, node->first_cluster);
        node->first_cluster = 0;
        return result;
    }
    int64_t last = node_cluster(node, (uint32_t)keep_clusters - 1, 0);
    uint32_t rest;
    if (last <= 0) return (int)last;
    if (fat_get(filesystem, (uint32_t)last, &rest) < 0) return VFS_ERROR_IO;
    if (!cluster_valid(filesystem, rest)) return 0;
    int result = fat_set(filesystem, (uint32_t)last, end_mark(filesystem));
    return result == 0 ? free_chain(filesystem, rest) : result;
}

static int truncate_locked(fat_node_t *node, uint64_t size) {
    fat_filesystem_t *filesystem = node->filesystem;
    int result = change_begin(filesystem);
    if (result < 0) return result;
    if (size < node->vnode.size || !size)
        result = chain_cut(node, (size + filesystem->cluster_bytes - 1) / filesystem->cluster_bytes);
    else if (size > node->vnode.size)
        result = node_zero_range(node, node->vnode.size, size);
    if (result < 0) return result;
    node->vnode.size = size;
    return update_entry(node);
}

/* ── Creating and removing entries ───────────────────────────────────── */

static int short_name_character(char character) {
    if (character >= 'a' && character <= 'z') return 1;
    if ((character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9')) return 1;
    return character == '_' || character == '-' || character == '$' || character == '~' || character == '!';
}

typedef struct alias_parts {
    const char *name;
    char        base[9];
    char        extension[4];
} alias_parts_t;

typedef struct alias_candidates {
    uint8_t  names[ALIAS_CANDIDATES][SHORT_NAME_LENGTH];
    uint8_t  taken[ALIAS_CANDIDATES];
    uint32_t count;
} alias_candidates_t;

/* Upper-case base and extension of name with the characters an 8.3 name cannot hold left out. */
static void alias_parts_split(alias_parts_t *parts) {
    const char *dot = NULL;
    for (const char *cursor = parts->name; *cursor; cursor++) if (*cursor == '.') dot = cursor;
    int base_length = 0, extension_length = 0;
    for (const char *cursor = parts->name; *cursor && cursor != dot && base_length < 8; cursor++)
        if (short_name_character(*cursor)) parts->base[base_length++] = upper(*cursor);
    for (const char *cursor = dot ? dot + 1 : ""; *cursor && extension_length < 3; cursor++)
        if (short_name_character(*cursor)) parts->extension[extension_length++] = upper(*cursor);
    if (!base_length) parts->base[base_length++] = '_';
    parts->base[base_length] = '\0';
    parts->extension[extension_length] = '\0';
}

/* FNV-1a over the long name, seeded by round, folded to the four hex digits of a hashed alias. */
static uint16_t alias_hash(const char *name, uint32_t round) {
    uint32_t hash = FNV_OFFSET_BASIS ^ (round * GOLDEN_RATIO_32);
    for (const char *cursor = name; *cursor; cursor++) hash = (hash ^ (uint8_t)*cursor) * FNV_PRIME;
    return (uint16_t)(hash ^ hash >> 16);
}

/* Adds the alias made of up to keep base characters, then tail, then the extension. */
static void candidate_add(alias_candidates_t *candidates, const alias_parts_t *parts, int keep, const char *tail) {
    uint8_t *alias = candidates->names[candidates->count++];
    int length = 0;
    for (int index = 0; index < SHORT_NAME_LENGTH; index++) alias[index] = ' ';
    for (int index = 0; index < keep && parts->base[index]; index++) alias[length++] = (uint8_t)parts->base[index];
    for (int index = 0; tail[index]; index++) alias[length++] = (uint8_t)tail[index];
    for (int index = 0; parts->extension[index]; index++) alias[8 + index] = (uint8_t)parts->extension[index];
}

/* Round 0 offers BASE~1 to BASE~4, every round nine hashed aliases (BAxxxx~1 to ~9) with a fresh hash. */
static void candidates_build(alias_candidates_t *candidates, const alias_parts_t *parts, uint32_t round) {
    static const char hex_digits[] = "0123456789ABCDEF";
    char tail[8] = "~0";
    candidates->count = 0;
    for (uint32_t number = 1; round == 0 && number <= ALIAS_PLAIN_TAILS; number++) {
        tail[1] = (char)('0' + number);
        candidate_add(candidates, parts, 8 - 2, tail);
    }
    uint16_t hash = alias_hash(parts->name, round);
    for (int digit = 0; digit < 4; digit++) tail[digit] = hex_digits[hash >> (12 - 4 * digit) & 0xF];
    tail[4] = '~';
    tail[6] = '\0';
    for (uint32_t number = 1; number <= ALIAS_HASHED_TAILS; number++) {
        tail[5] = (char)('0' + number);
        candidate_add(candidates, parts, 2, tail);
    }
    memory_zero(candidates->taken, sizeof candidates->taken);
}

static int short_names_equal(const uint8_t *raw, const uint8_t *alias) {
    for (int index = 0; index < SHORT_NAME_LENGTH; index++) if (upper((char)raw[index]) != (char)alias[index]) return 0;
    return 1;
}

/* One pass over the directory marks every candidate that a short entry already uses. */
static int candidates_mark_taken(fat_node_t *directory, alias_candidates_t *candidates) {
    directory_scan_t *scan = scan_begin(directory, 0);
    if (!scan) return VFS_ERROR_NO_MEMORY;
    const uint8_t *raw;
    int result;
    for (; (result = scan_raw(directory, scan, &raw)) == 1 && raw[0] != ENTRY_END; scan->offset += ENTRY_SIZE) {
        if (raw[0] == ENTRY_FREE || raw[ENTRY_ATTRIBUTES] == ATTRIBUTE_LONG_NAME) continue;
        for (uint32_t index = 0; index < candidates->count; index++)
            if (short_names_equal(raw, candidates->names[index])) candidates->taken[index] = 1;
    }
    scan_end(scan);
    return result < 0 ? result : 0;
}

/* Builds an 8.3 alias that no short entry in directory uses yet; one directory pass unless thirteen candidates are taken. */
static int make_alias(fat_node_t *directory, const char *name, uint8_t *alias) {
    alias_parts_t parts = { .name = name };
    alias_parts_split(&parts);
    alias_candidates_t candidates;
    for (uint32_t round = 0; round < ALIAS_HASH_ROUNDS; round++) {
        candidates_build(&candidates, &parts, round);
        int result = candidates_mark_taken(directory, &candidates);
        if (result < 0) return result;
        for (uint32_t index = 0; index < candidates.count; index++)
            if (!candidates.taken[index]) { memory_copy(alias, candidates.names[index], SHORT_NAME_LENGTH); return 0; }
    }
    return VFS_ERROR_EXISTS;
}

/* Finds count consecutive free slots; past the directory data the entry write grows the directory. Returns the byte offset. */
static int64_t find_free_slots(fat_node_t *directory, int count) {
    directory_scan_t *scan = scan_begin(directory, 0);
    if (!scan) return VFS_ERROR_NO_MEMORY;
    const uint8_t *raw;
    uint64_t run_start = 0;
    int run = 0, result = 0;
    for (; run < count && (result = scan_raw(directory, scan, &raw)) == 1; scan->offset += ENTRY_SIZE) {
        if (raw[0] != ENTRY_END && raw[0] != ENTRY_FREE) run = 0;
        else if (!run++) run_start = scan->offset;
    }
    uint64_t end = scan->offset;
    scan_end(scan);
    if (result < 0) return result;
    if (run == count) return (int64_t)run_start;
    if (!run) run_start = end;
    if (node_is_fixed_root(directory) || run_start + (uint64_t)count * ENTRY_SIZE > DIRECTORY_BYTES_MAXIMUM) return VFS_ERROR_NO_SPACE;
    return (int64_t)run_start;
}

/* Writes the long-name entries and short_entry (alias included) in one transfer; created gets the short entry. */
static int write_entries(fat_node_t *directory, const char *name, const uint8_t *short_entry, directory_entry_t *created) {
    uint16_t units[LONG_NAME_UNITS_MAXIMUM];
    int unit_count = unicode_utf8_to_utf16(name, units, LONG_NAME_UNITS_MAXIMUM);
    if (unit_count == UNICODE_TOO_LONG) return VFS_ERROR_NAME_TOO_LONG;
    if (unit_count <= 0) return VFS_ERROR_INVALID;
    int long_entries = (unit_count + LONG_NAME_CHARACTERS - 1) / LONG_NAME_CHARACTERS;
    int64_t start = find_free_slots(directory, long_entries + 1);
    if (start < 0) return (int)start;
    uint8_t entries[(LONG_NAME_ENTRIES_MAX + 1) * ENTRY_SIZE] = {0};
    uint8_t checksum = short_name_checksum(short_entry);
    for (int order = long_entries; order >= 1; order--) {
        uint8_t *raw = entries + (long_entries - order) * ENTRY_SIZE;
        raw[0] = (uint8_t)(order | (order == long_entries ? LONG_NAME_LAST : 0));
        raw[ENTRY_ATTRIBUTES] = ATTRIBUTE_LONG_NAME;
        raw[LONG_ENTRY_CHECKSUM] = checksum;
        for (int index = 0; index < LONG_NAME_CHARACTERS; index++) {
            int position = (order - 1) * LONG_NAME_CHARACTERS + index;
            uint16_t unit = position < unit_count ? units[position] : (position == unit_count ? 0 : LONG_NAME_PADDING);
            little_endian_write16(raw, long_name_offsets[index], unit);
        }
    }
    memory_copy(created->raw, short_entry, ENTRY_SIZE);
    created->raw[ENTRY_CASE] = 0;
    memory_copy(entries + long_entries * ENTRY_SIZE, created->raw, ENTRY_SIZE);
    created->first_entry_offset = (uint64_t)start;
    created->entry_offset = (uint64_t)start + (uint64_t)long_entries * ENTRY_SIZE;
    uint64_t name_length = 0;
    while (name[name_length]) name_length++;
    memory_copy(created->name, name, name_length + 1);
    uint64_t bytes = (uint64_t)(long_entries + 1) * ENTRY_SIZE;
    return node_write(directory, (uint64_t)start, entries, bytes) == (int64_t)bytes ? 0 : VFS_ERROR_IO;
}

/* Marks the entries free with one read and one write per group of entries. */
static int remove_entries(fat_node_t *directory, uint64_t first_entry_offset, uint64_t entry_offset) {
    uint8_t entries[(LONG_NAME_ENTRIES_MAX + 1) * ENTRY_SIZE];
    for (uint64_t offset = first_entry_offset, chunk; offset <= entry_offset; offset += chunk) {
        chunk = entry_offset + ENTRY_SIZE - offset < sizeof entries ? entry_offset + ENTRY_SIZE - offset : sizeof entries;
        if (node_read(directory, offset, entries, chunk) != (int64_t)chunk) return VFS_ERROR_IO;
        for (uint64_t index = 0; index < chunk; index += ENTRY_SIZE) entries[index] = ENTRY_FREE;
        if (node_write(directory, offset, entries, chunk) != (int64_t)chunk) return VFS_ERROR_IO;
    }
    return 0;
}

static void entry_set_cluster(uint8_t *raw, uint32_t cluster) {
    little_endian_write16(raw, ENTRY_CLUSTER_HIGH, (uint16_t)(cluster >> 16));
    little_endian_write16(raw, ENTRY_CLUSTER_LOW, (uint16_t)cluster);
}

/* The ".." entry of a directory names its parent's first cluster, 0 for the root. */
static uint32_t parent_reference(const fat_node_t *directory) { return directory->parent ? directory->first_cluster : 0; }

/* A new directory cluster holds "." and ".." and zeros, written with one request. */
static int64_t directory_cluster_create(fat_node_t *parent) {
    fat_filesystem_t *filesystem = parent->filesystem;
    uint8_t *contents = kmalloc(filesystem->cluster_bytes);
    if (!contents) return VFS_ERROR_NO_MEMORY;
    int64_t cluster = allocate_cluster(filesystem, 0);
    if (cluster >= 0) {
        memory_zero(contents, filesystem->cluster_bytes);
        for (int index = 0; index < 2; index++) {
            uint8_t *raw = contents + index * ENTRY_SIZE;
            for (int character = 0; character < SHORT_NAME_LENGTH; character++) raw[character] = ' ';
            raw[0] = '.';
            if (index) raw[1] = '.';
            raw[ENTRY_ATTRIBUTES] = ATTRIBUTE_DIRECTORY;
            entry_set_cluster(raw, index ? parent_reference(parent) : (uint32_t)cluster);
        }
        if (block_write(filesystem->device, cluster_sector(filesystem, (uint32_t)cluster), filesystem->sectors_per_cluster, contents) < 0) {
            free_chain(filesystem, (uint32_t)cluster);
            cluster = VFS_ERROR_IO;
        }
    }
    kfree(contents);
    return cluster;
}

static int create_locked(fat_node_t *directory, const char *name, uint32_t type, fat_node_t **out) {
    fat_filesystem_t *filesystem = directory->filesystem;
    int result = change_begin(filesystem);
    if (result < 0) return result;
    directory_entry_t entry;
    if (find_entry(directory, name, &entry) == 0) return VFS_ERROR_EXISTS;
    uint8_t short_entry[ENTRY_SIZE] = {0};
    if ((result = make_alias(directory, name, short_entry)) < 0) return result;
    uint32_t cluster = 0;
    if (type == VFS_TYPE_DIR) {
        int64_t allocated = directory_cluster_create(directory);
        if (allocated < 0) return (int)allocated;
        cluster = (uint32_t)allocated;
    }
    short_entry[ENTRY_ATTRIBUTES] = type == VFS_TYPE_DIR ? ATTRIBUTE_DIRECTORY : ATTRIBUTE_ARCHIVE;
    entry_set_cluster(short_entry, cluster);
    result = write_entries(directory, name, short_entry, &entry);
    if (result < 0) { free_chain(filesystem, cluster); return result; }
    vnode_t *created = node_for_entry(directory, &entry);
    if (!created) return VFS_ERROR_NO_MEMORY;
    *out = created->private;
    return 0;
}

static int directory_empty(fat_node_t *directory) {
    directory_scan_t *scan = scan_begin(directory, 0);
    directory_entry_t *entry = kmalloc(sizeof(directory_entry_t));
    if (!scan || !entry) { scan_end(scan); kfree(entry); return VFS_ERROR_NO_MEMORY; }
    int result, empty = 1;
    while ((result = directory_next(directory, scan, entry)) == 1) {
        if (entry->raw[0] == '.' && (entry->raw[1] == ' ' || (entry->raw[1] == '.' && entry->raw[2] == ' '))) continue;
        empty = 0;
        break;
    }
    scan_end(scan);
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
    memory_copy(short_entry, source.raw, ENTRY_SIZE);
    entry_set_cluster(short_entry, child->first_cluster);
    little_endian_write32(short_entry, ENTRY_FILE_SIZE, child->vnode.type == VFS_TYPE_DIR ? 0 : (uint32_t)child->vnode.size);
    directory_entry_t created;
    if (replaced) {
        memory_copy(short_entry, target.raw, SHORT_NAME_LENGTH);
        short_entry[ENTRY_CASE] = target.raw[ENTRY_CASE];
        if (node_write(new_directory, target.entry_offset, short_entry, ENTRY_SIZE) != ENTRY_SIZE) return VFS_ERROR_IO;
        created = target;
    } else {
        if ((result = make_alias(new_directory, new_name, short_entry)) < 0) return result;
        if ((result = write_entries(new_directory, new_name, short_entry, &created)) < 0) return result;
    }
    if ((result = remove_entries(old_directory, source.first_entry_offset, source.entry_offset)) < 0) return result;
    if (child->vnode.type == VFS_TYPE_DIR && old_directory != new_directory) {
        uint8_t dot_dot[ENTRY_SIZE];
        if (node_read(child, ENTRY_SIZE, dot_dot, ENTRY_SIZE) != ENTRY_SIZE) return VFS_ERROR_IO;
        entry_set_cluster(dot_dot, parent_reference(new_directory));
        if (node_write(child, ENTRY_SIZE, dot_dot, ENTRY_SIZE) != ENTRY_SIZE) return VFS_ERROR_IO;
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
    child->vnode.inode_number = location_inode_number(new_directory, created.entry_offset);
    node_cache_insert(child);
    return 0;
}

/* ── Vnode operations (each holds the volume lock) ───────────────────── */

/* Every changing operation ends here, so the FAT sector it changed reaches the disk before the lock is released. */
static int64_t change_finish(fat_filesystem_t *filesystem, int64_t result) {
    int written = fat_write_back(filesystem);
    if (written < 0) mark_corrupt(filesystem, ": writing the FAT failed, read-only\n");
    return result < 0 ? result : written < 0 ? written : result;
}

static void fat_release(vnode_t *vn) {
    fat_node_t *node = vn->private, *parent = NULL;
    fat_filesystem_t *filesystem = node->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    int result = vnode_release_finish(vn) ? node_evict(node, &parent) : 0;
    if (change_finish(filesystem, result) < 0) volume_log(filesystem, ": freeing a deleted file failed\n");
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
    directory_scan_t *scan = scan_begin(directory, *cursor);
    directory_entry_t *entry = kmalloc(sizeof(directory_entry_t));
    if (!scan || !entry) { scan_end(scan); kfree(entry); return VFS_ERROR_NO_MEMORY; }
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
    scan_end(scan);
    kfree(entry);
    return result;
}

/* buffer is kernel memory: the syscall layer copies user memory outside every filesystem lock (docs/kernel/filesystems.md). */
static int64_t fat_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    fat_node_t *node = vn->private;
    sleep_lock_acquire(&node->filesystem->lock);
    int64_t result = 0;
    if (offset < vn->size) result = node_read(node, offset, buffer, length < vn->size - offset ? length : vn->size - offset);
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int64_t fat_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    fat_node_t *node = vn->private;
    if (offset + length > UINT32_MAX) return VFS_ERROR_NO_SPACE;
    if (!length) return 0;
    sleep_lock_acquire(&node->filesystem->lock);
    int64_t result = change_finish(node->filesystem, write_locked(node, buffer, offset, length));
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int fat_truncate(vnode_t *vn, uint64_t size) {
    fat_node_t *node = vn->private;
    if (size > UINT32_MAX) return VFS_ERROR_NO_SPACE;
    sleep_lock_acquire(&node->filesystem->lock);
    int result = (int)change_finish(node->filesystem, truncate_locked(node, size));
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int fat_create(vnode_t *dir, const char *name, uint32_t mode, vnode_t **out) {
    fat_node_t *directory = dir->private, *created = NULL;
    uint32_t type = mode & VFS_TYPE_MASK;
    if (type != VFS_TYPE_REG && type != VFS_TYPE_DIR) return VFS_ERROR_NOT_SUPPORTED;
    sleep_lock_acquire(&directory->filesystem->lock);
    int created_result = create_locked(directory, name, type, &created);
    if (created_result == 0) vnode_retain(&created->vnode);
    int result = (int)change_finish(directory->filesystem, created_result);
    sleep_lock_release(&directory->filesystem->lock);
    if (created_result == 0 && result < 0) vnode_release(&created->vnode);
    if (result == 0) *out = &created->vnode;
    return result;
}

static int fat_unlink(vnode_t *dir, const char *name, int remove_directory) {
    fat_node_t *directory = dir->private;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = (int)change_finish(directory->filesystem, unlink_locked(directory, name, remove_directory));
    sleep_lock_release(&directory->filesystem->lock);
    return result;
}

static int fat_rename(vnode_t *old_dir, const char *old_name, vnode_t *new_dir, const char *new_name) {
    fat_node_t *old_directory = old_dir->private, *new_directory = new_dir->private;
    if (old_directory->filesystem != new_directory->filesystem) return VFS_ERROR_CROSS_DEVICE;
    sleep_lock_acquire(&old_directory->filesystem->lock);
    int result = (int)change_finish(old_directory->filesystem, rename_locked(old_directory, old_name, new_directory, new_name));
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

/* Free clusters: the FSInfo count, else one pass over the FAT whose result the allocator keeps current. */
static int free_clusters_count(fat_filesystem_t *filesystem) {
    if (filesystem->free_count != FREE_COUNT_UNKNOWN) return 0;
    uint32_t free_clusters = 0;
    for (uint32_t cluster = FIRST_DATA_CLUSTER; cluster < filesystem->cluster_count + FIRST_DATA_CLUSTER; cluster++) {
        uint32_t value;
        if (fat_get(filesystem, cluster, &value) < 0) return VFS_ERROR_IO;
        free_clusters += value == 0;
    }
    filesystem->free_count = free_clusters;
    return 0;
}

static int fat_statistics(vnode_t *vn, vfs_statistics_t *out) {
    fat_filesystem_t *filesystem = ((fat_node_t *)vn->private)->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    int result = free_clusters_count(filesystem);
    if (result == 0)
        *out = (vfs_statistics_t){ .magic = FAT_MAGIC, .block_size = filesystem->cluster_bytes, .blocks = filesystem->cluster_count,
                                   .free_blocks = filesystem->free_count, .available_blocks = filesystem->free_count,
                                   .name_length_max = VFS_NAME_MAX, .read_only = filesystem->read_only };
    sleep_lock_release(&filesystem->lock);
    return result;
}

static void volume_free(fat_filesystem_t *filesystem, fat_node_t *root) {
    node_hash_destroy(&filesystem->nodes);
    kfree(filesystem->sector_buffer);
    kfree(filesystem->data_sector);
    kfree(filesystem);
    kfree(root);
}

/* Linux fat_put_super; every node holds its parent, so a root only the mount references means no node is in use. */
static int fat_unmount(vnode_t *root) {
    fat_filesystem_t *filesystem = ((fat_node_t *)root->private)->filesystem;
    if (fat_sync(root) < 0) volume_log(filesystem, ": writing back at umount failed\n");
    sleep_lock_acquire(&filesystem->lock);
    int busy = root->reference_count > 1 || (root->flags & VNODE_FLAG_RELEASE_PENDING) || filesystem->nodes.count;
    sleep_lock_release(&filesystem->lock);
    if (busy) return VFS_ERROR_BUSY;
    volume_log(filesystem, ": unmounted\n");
    page_cache_invalidate(root, 0, UINT64_MAX);
    volume_free(filesystem, root->private);
    return 0;
}

static vnode_ops_t fat_ops = {
    .statistics = fat_statistics, .release = fat_release, .read = fat_read, .write = fat_write, .lookup = fat_lookup,
    .readdir = fat_readdir, .create = fat_create, .unlink = fat_unlink, .rename = fat_rename, .truncate = fat_truncate,
    .sync = fat_sync, .unmount = fat_unmount, .page = page_cache_shared_page, .read_page = page_cache_read_page,
};

/* ── Mount ───────────────────────────────────────────────────────────── */

static void fsinfo_load(fat_filesystem_t *filesystem, uint32_t sector_number) {
    filesystem->free_count = FREE_COUNT_UNKNOWN;
    if (!sector_number || sector_number >= filesystem->reserved_sectors) return;
    uint8_t *sector = kmalloc(filesystem->sector_size);
    if (!sector) return;
    if (block_read(filesystem->device, sector_number, 1, sector) == 0 && little_endian_read32(sector, FSINFO_LEAD) == FSINFO_LEAD_SIGNATURE &&
        little_endian_read32(sector, FSINFO_STRUCT) == FSINFO_STRUCT_SIGNATURE && little_endian_read32(sector, FSINFO_TRAIL) == FSINFO_TRAIL_SIGNATURE) {
        filesystem->fsinfo_sector = sector_number;
        uint32_t free_count = little_endian_read32(sector, FSINFO_FREE_COUNT), next_free = little_endian_read32(sector, FSINFO_NEXT_FREE);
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
    if (block_read(device, 0, 1, boot) < 0 || little_endian_read16(boot, BOOT_SIGNATURE_OFFSET) != BOOT_SIGNATURE ||
        little_endian_read16(boot, BPB_BYTES_PER_SECTOR) != device->sector_size || !boot[BPB_SECTORS_PER_CLUSTER] ||
        !boot[BPB_FAT_COUNT] || !little_endian_read16(boot, BPB_RESERVED_SECTORS)) {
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
    filesystem->reserved_sectors    = little_endian_read16(boot, BPB_RESERVED_SECTORS);
    filesystem->fat_count           = boot[BPB_FAT_COUNT];
    filesystem->fat_sectors         = little_endian_read16(boot, BPB_FAT_SIZE_16) ? little_endian_read16(boot, BPB_FAT_SIZE_16) : little_endian_read32(boot, BPB_FAT_SIZE_32);
    uint32_t total_sectors          = little_endian_read16(boot, BPB_TOTAL_SECTORS_16) ? little_endian_read16(boot, BPB_TOTAL_SECTORS_16)
                                                                         : little_endian_read32(boot, BPB_TOTAL_SECTORS_32);
    uint64_t root_directory_sector  = filesystem->reserved_sectors + (uint64_t)filesystem->fat_count * filesystem->fat_sectors;
    filesystem->root_directory_sector  = root_directory_sector > UINT32_MAX ? UINT32_MAX : (uint32_t)root_directory_sector;
    filesystem->root_directory_sectors = (little_endian_read16(boot, BPB_ROOT_ENTRIES) * ENTRY_SIZE + filesystem->sector_size - 1) /
                                         filesystem->sector_size;
    uint64_t first_data_sector         = root_directory_sector + filesystem->root_directory_sectors;
    filesystem->first_data_sector      = first_data_sector > UINT32_MAX ? UINT32_MAX : (uint32_t)first_data_sector;
    filesystem->cluster_count = total_sectors > filesystem->first_data_sector
        ? (total_sectors - filesystem->first_data_sector) / filesystem->sectors_per_cluster : 0;
    filesystem->is_fat32     = filesystem->cluster_count >= FAT16_CLUSTER_LIMIT;
    filesystem->root_cluster = filesystem->is_fat32 ? little_endian_read32(boot, BPB_ROOT_CLUSTER) : 0;
    filesystem->sector_buffer = kmalloc(filesystem->sector_size);
    filesystem->data_sector = kmalloc(filesystem->sector_size);
    uint32_t fsinfo_sector = filesystem->is_fat32 ? little_endian_read16(boot, BPB_FSINFO_SECTOR) : 0;
    kfree(boot);
    const char *problem = geometry_check(filesystem, total_sectors);
    uint32_t volume_state = 0;
    if (!problem && (!filesystem->sector_buffer || !filesystem->data_sector || fat_get(filesystem, VOLUME_STATE_CLUSTER, &volume_state) < 0))
        problem = ": unreadable FAT, rejected\n";
    if (!problem && node_hash_initialize(&filesystem->nodes) < 0) problem = ": out of memory, rejected\n";
    if (problem) {
        volume_log(filesystem, problem);
        volume_free(filesystem, root);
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
