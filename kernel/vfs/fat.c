#include "fat.h"
#include "platform/serial.h"
#include "mm/heap.h"
#include "page_cache.h"
#include <stddef.h>

/* FAT16/FAT32 with long file names, read and write; layouts follow the Microsoft FAT specification (fatgen103). */

#define BOOT_SIGNATURE_OFFSET   510
#define BOOT_SIGNATURE          0xAA55
#define FAT12_CLUSTER_LIMIT     4085
#define FAT16_CLUSTER_LIMIT     65525
#define FAT32_ENTRY_MASK        0x0FFFFFFF
#define FAT16_END_OF_CHAIN      0xFFF8
#define FAT32_END_OF_CHAIN      0x0FFFFFF8
#define FAT16_END_MARK          0xFFFF
#define FAT32_END_MARK          0x0FFFFFFF
#define FIRST_DATA_CLUSTER      2
#define ENTRY_SIZE              32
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
    uint8_t          *sector_buffer;
    struct fat_node  *cache[VNODE_CACHE_BUCKETS];
} fat_filesystem_t;

typedef struct fat_node {
    vnode_t          vnode;
    fat_filesystem_t *filesystem;
    uint32_t          first_cluster;
    struct fat_node  *parent;                 /* directory holding the entry, NULL for the root */
    uint64_t          entry_offset;           /* byte offset of the short entry in the parent */
    uint64_t          first_entry_offset;     /* first long-name entry, == entry_offset without one */
    int               deleted;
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

/* ── File allocation table ───────────────────────────────────────────── */

static uint32_t end_of_chain(const fat_filesystem_t *filesystem) { return filesystem->is_fat32 ? FAT32_END_OF_CHAIN : FAT16_END_OF_CHAIN; }

static int fat_locate(fat_filesystem_t *filesystem, uint32_t cluster, uint32_t *sector, uint32_t *offset) {
    uint32_t byte_offset = cluster * (filesystem->is_fat32 ? 4 : 2);
    *sector = filesystem->reserved_sectors + byte_offset / filesystem->sector_size;
    *offset = byte_offset % filesystem->sector_size;
    return block_read(filesystem->device, *sector, 1, filesystem->sector_buffer);
}

static uint32_t fat_get(fat_filesystem_t *filesystem, uint32_t cluster) {
    uint32_t sector, offset;
    if (fat_locate(filesystem, cluster, &sector, &offset) < 0) return end_of_chain(filesystem);
    return filesystem->is_fat32 ? read32(filesystem->sector_buffer, offset) & FAT32_ENTRY_MASK
                                : read16(filesystem->sector_buffer, offset);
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

static int cluster_valid(const fat_filesystem_t *filesystem, uint32_t cluster) {
    return cluster >= FIRST_DATA_CLUSTER && cluster < filesystem->cluster_count + FIRST_DATA_CLUSTER;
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
        if (fat_get(filesystem, cluster) != 0) continue;
        int result = fat_set(filesystem, cluster, filesystem->is_fat32 ? FAT32_END_MARK : FAT16_END_MARK);
        if (result == 0) result = zero_cluster(filesystem, cluster);
        if (result == 0 && previous) result = fat_set(filesystem, previous, cluster);
        if (result < 0) return result;
        filesystem->free_search_start = cluster - FIRST_DATA_CLUSTER + 1;
        return cluster;
    }
    return VFS_ERROR_NO_SPACE;
}

static void free_chain(fat_filesystem_t *filesystem, uint32_t cluster) {
    while (cluster_valid(filesystem, cluster)) {
        uint32_t following = fat_get(filesystem, cluster);
        fat_set(filesystem, cluster, 0);
        cluster = following;
    }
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
                previous = cluster;
                cluster = fat_get(filesystem, cluster);
                unit_index++;
            }
            sector = cluster_sector(filesystem, cluster);
        }
        uint32_t sectors = unit / filesystem->sector_size;
        uint64_t in_unit = position % unit;
        uint64_t chunk = unit - in_unit;
        if (chunk > length - done) chunk = length - done;
        if (block_read(filesystem->device, sector, sectors, data) < 0) { result = VFS_ERROR_IO; break; }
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

static vnode_t *node_for_entry(fat_node_t *directory, const directory_entry_t *entry) {
    fat_filesystem_t *filesystem = directory->filesystem;
    uint32_t bucket = (uint32_t)((entry->entry_offset / ENTRY_SIZE + directory->first_cluster) % VNODE_CACHE_BUCKETS);
    for (fat_node_t *node = filesystem->cache[bucket]; node; node = node->cache_next)
        if (node->parent == directory && node->entry_offset == entry->entry_offset && !node->deleted) return &node->vnode;
    fat_node_t *node = kmalloc(sizeof(fat_node_t));
    if (!node) return NULL;
    int is_directory = entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_DIRECTORY;
    node->vnode = (vnode_t){
        .type         = is_directory ? VFS_TYPE_DIR : VFS_TYPE_REG,
        .permissions  = (entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_READ_ONLY) ? 0555 : (is_directory ? 0755 : 0644),
        .link_count   = 1,
        .size         = is_directory ? 0 : read32(entry->raw, ENTRY_FILE_SIZE),
        .ops          = &fat_ops,
        .private      = node,
        .mount        = directory->vnode.mount,
    };
    node->filesystem         = filesystem;
    node->first_cluster      = entry_cluster(entry->raw);
    node->parent             = directory;
    node->entry_offset       = entry->entry_offset;
    node->first_entry_offset = entry->first_entry_offset;
    node->deleted            = 0;
    node->vnode.inode_number = (uint64_t)(uintptr_t)node;
    node->cache_next = filesystem->cache[bucket];
    filesystem->cache[bucket] = node;
    return &node->vnode;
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

static int fat_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    directory_entry_t entry;
    int result = find_entry(dir->private, name, &entry);
    if (result < 0) return result;
    vnode_t *child = node_for_entry(dir->private, &entry);
    if (!child) return VFS_ERROR_NO_MEMORY;
    *out = child;
    return 0;
}

static int fat_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *out) {
    directory_scan_t *scan = kmalloc(sizeof(directory_scan_t));
    directory_entry_t *entry = kmalloc(sizeof(directory_entry_t));
    if (!scan || !entry) { kfree(scan); kfree(entry); return VFS_ERROR_NO_MEMORY; }
    scan->offset = *cursor;
    scan->long_valid = 0;
    int result = directory_next(dir->private, scan, entry);
    if (result == 1) {
        *cursor = scan->offset;
        out->inode_number = entry->entry_offset + 1;
        out->type = (entry->raw[ENTRY_ATTRIBUTES] & ATTRIBUTE_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_REG;
        int index = 0;
        while (entry->name[index]) { out->name[index] = entry->name[index]; index++; }
        out->name[index] = '\0';
    }
    kfree(scan);
    kfree(entry);
    return result;
}

/* Rewrites size and first cluster in the node's short directory entry. */
static int update_entry(fat_node_t *node) {
    if (!node->parent) return 0;
    uint8_t raw[ENTRY_SIZE];
    if (node_transfer(node->parent, node->entry_offset, raw, ENTRY_SIZE, 0) != ENTRY_SIZE) return VFS_ERROR_IO;
    write16(raw, ENTRY_CLUSTER_HIGH, (uint16_t)(node->first_cluster >> 16));
    write16(raw, ENTRY_CLUSTER_LOW, (uint16_t)node->first_cluster);
    write32(raw, ENTRY_FILE_SIZE, node->vnode.type == VFS_TYPE_DIR ? 0 : (uint32_t)node->vnode.size);
    return node_transfer(node->parent, node->entry_offset, raw, ENTRY_SIZE, 1) == ENTRY_SIZE ? 0 : VFS_ERROR_IO;
}

static int64_t fat_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    if (offset >= vn->size) return 0;
    if (length > vn->size - offset) length = vn->size - offset;
    return node_transfer(vn->private, offset, buffer, length, 0);
}

static int64_t fat_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    fat_node_t *node = vn->private;
    if (offset + length > UINT32_MAX) return VFS_ERROR_NO_SPACE;
    int64_t written = node_transfer(node, offset, (void *)buffer, length, 1);
    if (written <= 0) return written;
    if (offset + (uint64_t)written > vn->size) vn->size = offset + (uint64_t)written;
    int result = update_entry(node);
    return result < 0 ? result : written;
}

static int fat_truncate(vnode_t *vn, uint64_t size) {
    fat_node_t *node = vn->private;
    fat_filesystem_t *filesystem = node->filesystem;
    if (size > UINT32_MAX) return VFS_ERROR_NO_SPACE;
    uint64_t keep_clusters = (size + filesystem->cluster_bytes - 1) / filesystem->cluster_bytes;
    if (keep_clusters == 0) {
        free_chain(filesystem, node->first_cluster);
        node->first_cluster = 0;
    } else if (node->first_cluster) {
        uint32_t cluster = node->first_cluster;
        for (uint64_t index = 1; index < keep_clusters && cluster_valid(filesystem, fat_get(filesystem, cluster)); index++)
            cluster = fat_get(filesystem, cluster);
        uint32_t rest = fat_get(filesystem, cluster);
        if (cluster_valid(filesystem, rest)) {
            fat_set(filesystem, cluster, filesystem->is_fat32 ? FAT32_END_MARK : FAT16_END_MARK);
            free_chain(filesystem, rest);
        }
    }
    if (size > vn->size) {
        uint8_t zero = 0;
        if (node_transfer(node, size - 1, &zero, 1, 1) != 1) return VFS_ERROR_NO_SPACE;
    }
    vn->size = size;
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
    for (uint64_t offset = 0; ; offset += ENTRY_SIZE) {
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
}

static int write_entries(fat_node_t *directory, const char *name, const uint8_t *alias, uint8_t attributes,
                         uint32_t cluster, directory_entry_t *created) {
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
    zero_bytes(created->raw, ENTRY_SIZE);
    copy_bytes(created->raw, alias, SHORT_NAME_LENGTH);
    created->raw[ENTRY_ATTRIBUTES] = attributes;
    write16(created->raw, ENTRY_CLUSTER_HIGH, (uint16_t)(cluster >> 16));
    write16(created->raw, ENTRY_CLUSTER_LOW, (uint16_t)cluster);
    created->first_entry_offset = (uint64_t)start;
    created->entry_offset = (uint64_t)start + (uint64_t)long_entries * ENTRY_SIZE;
    int index = 0;
    while (name[index]) { created->name[index] = name[index]; index++; }
    created->name[index] = '\0';
    return node_transfer(directory, created->entry_offset, created->raw, ENTRY_SIZE, 1) == ENTRY_SIZE ? 0 : VFS_ERROR_IO;
}

static int fat_create(vnode_t *dir, const char *name, uint32_t mode, vnode_t **out) {
    fat_node_t *directory = dir->private;
    fat_filesystem_t *filesystem = directory->filesystem;
    uint32_t type = mode & VFS_TYPE_MASK;
    if (type != VFS_TYPE_REG && type != VFS_TYPE_DIR) return VFS_ERROR_NOT_SUPPORTED;
    directory_entry_t entry;
    if (find_entry(directory, name, &entry) == 0) return VFS_ERROR_EXISTS;
    uint8_t alias[SHORT_NAME_LENGTH];
    int result = make_alias(directory, name, alias);
    if (result < 0) return result;
    uint32_t cluster = 0;
    if (type == VFS_TYPE_DIR) {
        int64_t allocated = allocate_cluster(filesystem, 0);
        if (allocated < 0) return (int)allocated;
        cluster = (uint32_t)allocated;
        uint8_t *dots = kmalloc(filesystem->sector_size);
        if (!dots) return VFS_ERROR_NO_MEMORY;
        zero_bytes(dots, filesystem->sector_size);
        uint32_t parent_cluster = directory->parent ? directory->first_cluster : 0;
        for (int index = 0; index < 2; index++) {
            uint8_t *raw = dots + index * ENTRY_SIZE;
            for (int character = 0; character < SHORT_NAME_LENGTH; character++) raw[character] = ' ';
            raw[0] = '.';
            if (index) raw[1] = '.';
            raw[ENTRY_ATTRIBUTES] = ATTRIBUTE_DIRECTORY;
            uint32_t target = index ? parent_cluster : cluster;
            write16(raw, ENTRY_CLUSTER_HIGH, (uint16_t)(target >> 16));
            write16(raw, ENTRY_CLUSTER_LOW, (uint16_t)target);
        }
        result = block_write(filesystem->device, cluster_sector(filesystem, cluster), 1, dots);
        kfree(dots);
        if (result < 0) return VFS_ERROR_IO;
    }
    result = write_entries(directory, name, alias, type == VFS_TYPE_DIR ? ATTRIBUTE_DIRECTORY : ATTRIBUTE_ARCHIVE,
                           cluster, &entry);
    if (result < 0) { free_chain(filesystem, cluster); return result; }
    vnode_t *created = node_for_entry(directory, &entry);
    if (!created) return VFS_ERROR_NO_MEMORY;
    if (out) *out = created;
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

static int fat_unlink(vnode_t *dir, const char *name, int remove_directory) {
    fat_node_t *directory = dir->private;
    vnode_t *child_vnode;
    int result = fat_lookup(dir, name, &child_vnode);
    if (result < 0) return result;
    fat_node_t *child = child_vnode->private;
    if (remove_directory && child_vnode->type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    if (!remove_directory && child_vnode->type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (remove_directory) {
        int empty = directory_empty(child);
        if (empty < 0) return empty;
        if (!empty) return VFS_ERROR_NOT_EMPTY;
    }
    uint8_t marker = ENTRY_FREE;
    for (uint64_t offset = child->first_entry_offset; offset <= child->entry_offset; offset += ENTRY_SIZE)
        if (node_transfer(directory, offset, &marker, 1, 1) != 1) return VFS_ERROR_IO;
    free_chain(directory->filesystem, child->first_cluster);
    child->deleted = 1;
    child_vnode->link_count = 0;
    return 0;
}

static vnode_ops_t fat_ops = {
    .read = fat_read, .write = fat_write, .lookup = fat_lookup, .readdir = fat_readdir, .read_page = page_cache_read_page,
    .create = fat_create, .unlink = fat_unlink, .truncate = fat_truncate,
};

/* ── Mount ───────────────────────────────────────────────────────────── */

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
    filesystem->sector_size         = device->sector_size;
    filesystem->sectors_per_cluster = boot[BPB_SECTORS_PER_CLUSTER];
    filesystem->cluster_bytes       = filesystem->sectors_per_cluster * filesystem->sector_size;
    filesystem->reserved_sectors    = read16(boot, BPB_RESERVED_SECTORS);
    filesystem->fat_count           = boot[BPB_FAT_COUNT];
    filesystem->fat_sectors         = read16(boot, BPB_FAT_SIZE_16) ? read16(boot, BPB_FAT_SIZE_16) : read32(boot, BPB_FAT_SIZE_32);
    uint32_t total_sectors          = read16(boot, BPB_TOTAL_SECTORS_16) ? read16(boot, BPB_TOTAL_SECTORS_16)
                                                                         : read32(boot, BPB_TOTAL_SECTORS_32);
    filesystem->root_directory_sector  = filesystem->reserved_sectors + filesystem->fat_count * filesystem->fat_sectors;
    filesystem->root_directory_sectors = (read16(boot, BPB_ROOT_ENTRIES) * ENTRY_SIZE + filesystem->sector_size - 1) /
                                         filesystem->sector_size;
    filesystem->first_data_sector      = filesystem->root_directory_sector + filesystem->root_directory_sectors;
    filesystem->cluster_count = total_sectors > filesystem->first_data_sector
        ? (total_sectors - filesystem->first_data_sector) / filesystem->sectors_per_cluster : 0;
    filesystem->is_fat32     = filesystem->cluster_count >= FAT16_CLUSTER_LIMIT;
    filesystem->root_cluster = filesystem->is_fat32 ? read32(boot, BPB_ROOT_CLUSTER) : 0;
    filesystem->sector_buffer = kmalloc(filesystem->sector_size);
    kfree(boot);
    if (filesystem->cluster_count < FAT12_CLUSTER_LIMIT || !filesystem->sector_buffer ||
        (filesystem->is_fat32 && !cluster_valid(filesystem, filesystem->root_cluster))) {
        kfree(filesystem->sector_buffer);
        kfree(filesystem);
        kfree(root);
        return NULL;
    }
    *root = (fat_node_t){0};
    root->vnode = (vnode_t){ .type = VFS_TYPE_DIR, .permissions = 0755, .link_count = 1, .inode_number = 1,
                             .ops = &fat_ops, .private = root };
    root->filesystem    = filesystem;
    root->first_cluster = filesystem->root_cluster;
    serial_puts(filesystem->is_fat32 ? "[FAT] FAT32 volume on " : "[FAT] FAT16 volume on ");
    serial_puts(device->name);
    serial_puts("\n");
    return &root->vnode;
}
