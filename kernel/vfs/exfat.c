/* kernel/vfs/exfat.c — exFAT read and write; layouts follow Microsoft's "exFAT file system specification" (2019). */
#include "exfat.h"
#include "lib/sleep_lock.h"
#include "page_cache.h"
#include "linux/task.h"
#include "mm/heap.h"
#include "platform/serial.h"
#include <stddef.h>

/* Main boot sector offsets */
#define BOOT_JUMP_FIRST                0xEB
#define BOOT_JUMP_SECOND               0x76
#define BOOT_JUMP_THIRD                0x90
#define BOOT_NAME_OFFSET               3
#define BOOT_NAME                      "EXFAT   "
#define BOOT_NAME_LENGTH               8
#define BOOT_MUST_BE_ZERO_OFFSET       11
#define BOOT_MUST_BE_ZERO_END          64
#define BOOT_VOLUME_LENGTH             72
#define BOOT_FAT_OFFSET                80
#define BOOT_FAT_LENGTH                84
#define BOOT_CLUSTER_HEAP_OFFSET       88
#define BOOT_CLUSTER_COUNT             92
#define BOOT_ROOT_CLUSTER              96
#define BOOT_VOLUME_FLAGS              106
#define BOOT_BYTES_PER_SECTOR_SHIFT    108
#define BOOT_SECTORS_PER_CLUSTER_SHIFT 109
#define BOOT_NUMBER_OF_FATS            110
#define BOOT_PERCENT_IN_USE            112
#define BOOT_SIGNATURE_OFFSET          510
#define BOOT_SIGNATURE                 0xAA55
#define BOOT_REGION_SECTORS            12
#define BOOT_CHECKSUM_SECTOR           11
#define BACKUP_BOOT_REGION_SECTOR      12
#define MINIMUM_SECTOR_SHIFT           9
#define MAXIMUM_SECTOR_SHIFT           12
#define MAXIMUM_CLUSTER_SHIFT          25
#define MINIMUM_FAT_OFFSET             24
#define MAXIMUM_CLUSTER_COUNT          0xFFFFFFF5u
#define VOLUME_FLAG_ACTIVE_FAT         0x0001
#define VOLUME_FLAG_DIRTY              0x0002
#define VOLUME_FLAG_MEDIA_FAILURE      0x0004
#define CHECKSUM32_HIGH_BIT            0x80000000u
#define CHECKSUM16_HIGH_BIT            0x8000u

/* File allocation table and cluster heap */
#define FAT_ENTRY_SIZE                 4
#define FAT_END_OF_CHAIN               0xFFFFFFFFu
#define FIRST_CLUSTER                  2
#define BITS_PER_BYTE                  8
#define MAXIMUM_DIRECTORY_BYTES        (256ull * 1024 * 1024)
#define ZERO_CHUNK_BYTES               4096u

/* Directory entries */
#define ENTRY_SIZE                     32
#define ENTRY_TYPE_END                 0x00
#define ENTRY_IN_USE                   0x80
#define ENTRY_SECONDARY_MASK           0xC0
#define ENTRY_TYPE_BITMAP              0x81
#define ENTRY_TYPE_UPCASE              0x82
#define ENTRY_TYPE_FILE                0x85
#define ENTRY_TYPE_STREAM              0xC0
#define ENTRY_TYPE_NAME                0xC1
#define FILE_SECONDARY_COUNT           1
#define FILE_SET_CHECKSUM              2
#define FILE_ATTRIBUTES                4
#define FILE_CREATE_TIMESTAMP          8
#define FILE_MODIFIED_TIMESTAMP        12
#define FILE_ACCESSED_TIMESTAMP        16
#define FILE_CREATE_10MS               20
#define FILE_MODIFIED_10MS             21
#define FILE_CREATE_UTC_OFFSET         22
#define FILE_MODIFIED_UTC_OFFSET       23
#define FILE_ACCESSED_UTC_OFFSET       24
#define STREAM_FLAGS                   1
#define STREAM_NAME_LENGTH             3
#define STREAM_NAME_HASH               4
#define STREAM_VALID_DATA_LENGTH       8
#define STREAM_FIRST_CLUSTER           20
#define STREAM_DATA_LENGTH             24
#define STREAM_FLAG_ALLOCATION_POSSIBLE 0x01
#define STREAM_FLAG_NO_FAT_CHAIN       0x02
#define NAME_CHARACTERS_OFFSET         2
#define NAME_UNITS_PER_ENTRY           15
#define BITMAP_FLAGS                   1
#define BITMAP_FLAG_SECOND_FAT         0x01
#define UPCASE_TABLE_CHECKSUM          4
#define ALLOCATION_FIRST_CLUSTER       20
#define ALLOCATION_DATA_LENGTH         24
#define FILE_AND_STREAM_ENTRIES        2
#define MINIMUM_SECONDARY_COUNT        2
#define MAXIMUM_SECONDARY_COUNT        18
#define MAXIMUM_SET_ENTRIES            (MAXIMUM_SECONDARY_COUNT + 1)
#define MAXIMUM_NAME_UNITS             255
#define ATTRIBUTE_READ_ONLY            0x0001
#define ATTRIBUTE_DIRECTORY            0x0010
#define ATTRIBUTE_ARCHIVE              0x0020

/* Up-case table */
#define UPCASE_IDENTITY_MARK           0xFFFF
#define UPCASE_CHARACTERS              65536u
#define UPCASE_MAXIMUM_BYTES           (4u * UPCASE_CHARACTERS)
#define UPCASE_SEGMENT_IDENTITY        0xFFFFFFFFu

/* Timestamps: DOS-style local date and time plus a UTC offset in 15-minute units */
#define TIMESTAMP_DOUBLE_SECONDS_MASK  0x1F
#define TIMESTAMP_MINUTE_SHIFT         5
#define TIMESTAMP_MINUTE_MASK          0x3F
#define TIMESTAMP_HOUR_SHIFT           11
#define TIMESTAMP_HOUR_MASK            0x1F
#define TIMESTAMP_DAY_SHIFT            16
#define TIMESTAMP_DAY_MASK             0x1F
#define TIMESTAMP_MONTH_SHIFT          21
#define TIMESTAMP_MONTH_MASK           0x0F
#define TIMESTAMP_YEAR_SHIFT           25
#define TIMESTAMP_FIRST_YEAR           1980
#define TIMESTAMP_LAST_YEAR            2107
#define UTC_OFFSET_VALID               0x80
#define UTC_OFFSET_MASK                0x7F
#define UTC_OFFSET_SIGN                0x40
#define UTC_OFFSET_SIGN_EXTEND         0x80
#define SECONDS_PER_UTC_OFFSET_UNIT    (15 * 60)
#define CENTISECONDS_PER_SECOND        100
#define SECONDS_PER_DAY                86400
#define SECONDS_PER_HOUR               3600
#define SECONDS_PER_MINUTE             60
#define DAYS_PER_ERA                   146097
#define DAYS_FROM_CIVIL_ZERO_TO_EPOCH  719468
#define YEARS_PER_ERA                  400

/* Names */
#define REPLACEMENT_CHARACTER          0xFFFD
#define SURROGATE_FIRST                0xD800
#define SURROGATE_HIGH_LAST            0xDBFF
#define SURROGATE_LOW_FIRST            0xDC00
#define SURROGATE_LAST                 0xDFFF
#define SURROGATE_BITS                 10
#define SURROGATE_LOW_MASK             0x3FF
#define SUPPLEMENTARY_FIRST            0x10000
#define UNICODE_LAST                   0x10FFFF
#define FIRST_PRINTABLE_CHARACTER      0x20
#define NAME_INVALID                   (-1)
#define NAME_TOO_LONG                  (-2)

#define VNODE_CACHE_BUCKETS            64
#define INODE_CLUSTER_SHIFT            32
#define FIRST_ENTRY_INODE              2
#define ROOT_INODE                     1
#define NO_SECTOR_LOADED               UINT64_MAX

typedef struct upcase_segment {
    uint32_t first_character;
    uint32_t length;
    uint32_t table_index;            /* first mapped value in the table, UPCASE_SEGMENT_IDENTITY for an identity run */
} upcase_segment_t;

/* One cached metadata sector (FAT or allocation bitmap), written back before reuse and at the end of each change. */
typedef struct metadata_slot {
    uint8_t *data;
    uint64_t sector;
    int      loaded;
    int      dirty;
} metadata_slot_t;

enum { SLOT_FAT, SLOT_BITMAP, SLOT_TOTAL };

typedef struct exfat_filesystem {
    block_device_t     *device;
    sleep_lock_t        lock;
    uint32_t            sector_size;
    uint32_t            sector_shift;
    uint32_t            cluster_shift;
    uint32_t            cluster_bytes;
    uint64_t            fat_sector;              /* first sector of the active FAT */
    uint64_t            cluster_heap_sector;
    uint32_t            cluster_count;
    uint32_t            allocation_hint;
    int                 read_only;
    int                 volume_dirty;            /* VolumeDirty is set on disk */
    uint8_t            *boot_sector;             /* copy of sector 0, rewritten only to change VolumeFlags */
    uint32_t           *bitmap_clusters;
    uint32_t            bitmap_cluster_total;
    uint16_t           *upcase_table;
    upcase_segment_t   *upcase_segments;
    uint32_t            upcase_segment_total;
    metadata_slot_t     slots[SLOT_TOTAL];
    uint8_t            *data_sector;             /* partial-sector file and directory I/O */
    uint8_t            *directory_sector;        /* directory iterator */
    struct exfat_node  *cache[VNODE_CACHE_BUCKETS];
} exfat_filesystem_t;

typedef struct exfat_node {
    vnode_t             vnode;                   /* vnode.size is DataLength */
    exfat_filesystem_t *filesystem;
    uint32_t            first_cluster;
    uint32_t            cluster_total;
    int                 no_fat_chain;
    uint64_t            valid_data_length;
    uint16_t            attributes;
    struct exfat_node  *parent;                  /* directory holding the entry set (referenced), NULL for the root */
    uint64_t            entry_offset;            /* byte offset of the File entry in the parent */
    uint32_t            entry_count;
    int                 unlinked;                /* entry set deleted; clusters stay until the last reference goes */
    struct exfat_node  *cache_next;
} exfat_node_t;

typedef struct entry_set {
    uint8_t  raw[MAXIMUM_SET_ENTRIES * ENTRY_SIZE];
    uint32_t entry_count;
    uint64_t offset;
    uint16_t name_units[MAXIMUM_NAME_UNITS];
    uint32_t name_length;
    char     name[VFS_NAME_MAX + 1];
    int      name_fits;                          /* the UTF-8 form fits in VFS_NAME_MAX bytes */
} entry_set_t;

/* Cluster position carried through sequential accesses, so a pass costs one FAT read per cluster. */
typedef struct cluster_cursor {
    uint32_t index;
    uint32_t cluster;                            /* 0 = not positioned yet */
} cluster_cursor_t;

typedef struct directory_iterator {
    exfat_node_t     *directory;
    cluster_cursor_t  cursor;
    uint64_t          loaded_offset;
} directory_iterator_t;

static vnode_ops_t exfat_ops;

static uint16_t read16(const uint8_t *data, uint32_t offset) { return (uint16_t)(data[offset] | data[offset + 1] << 8); }
static uint32_t read32(const uint8_t *data, uint32_t offset) { return read16(data, offset) | (uint32_t)read16(data, offset + 2) << 16; }
static uint64_t read64(const uint8_t *data, uint32_t offset) { return read32(data, offset) | (uint64_t)read32(data, offset + 4) << 32; }
static void write16(uint8_t *data, uint32_t offset, uint16_t value) { data[offset] = (uint8_t)value; data[offset + 1] = (uint8_t)(value >> 8); }
static void write32(uint8_t *data, uint32_t offset, uint32_t value) { write16(data, offset, (uint16_t)value); write16(data, offset + 2, (uint16_t)(value >> 16)); }
static void write64(uint8_t *data, uint32_t offset, uint64_t value) { write32(data, offset, (uint32_t)value); write32(data, offset + 4, (uint32_t)(value >> 32)); }

static void copy_bytes(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
}

static void zero_bytes(void *destination, uint64_t length) {
    uint8_t *to = destination;
    for (uint64_t index = 0; index < length; index++) to[index] = 0;
}

static int bytes_equal(const uint8_t *data, const char *text, uint32_t length) {
    for (uint32_t index = 0; index < length; index++) if (data[index] != (uint8_t)text[index]) return 0;
    return 1;
}

static uint32_t checksum32_add(uint32_t checksum, uint8_t byte) {
    return ((checksum & 1) ? CHECKSUM32_HIGH_BIT : 0) + (checksum >> 1) + byte;
}

static uint16_t checksum16_add(uint16_t checksum, uint8_t byte) {
    return (uint16_t)(((checksum & 1) ? CHECKSUM16_HIGH_BIT : 0) + (checksum >> 1) + byte);
}

static uint64_t round_up_clusters(const exfat_filesystem_t *filesystem, uint64_t bytes) {
    return (bytes + filesystem->cluster_bytes - 1) >> filesystem->cluster_shift;
}

static int cluster_valid(const exfat_filesystem_t *filesystem, uint64_t cluster) {
    return cluster >= FIRST_CLUSTER && cluster < (uint64_t)filesystem->cluster_count + FIRST_CLUSTER;
}

static uint64_t cluster_sector(const exfat_filesystem_t *filesystem, uint32_t cluster) {
    return filesystem->cluster_heap_sector + ((uint64_t)(cluster - FIRST_CLUSTER) << (filesystem->cluster_shift - filesystem->sector_shift));
}

/* ── Timestamps ──────────────────────────────────────────────────────── */

static int64_t days_from_civil(int64_t year, int64_t month, int64_t day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - (YEARS_PER_ERA - 1)) / YEARS_PER_ERA;
    int64_t year_of_era = year - era * YEARS_PER_ERA;
    int64_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * DAYS_PER_ERA + day_of_era - DAYS_FROM_CIVIL_ZERO_TO_EPOCH;
}

static void civil_from_days(int64_t days, int64_t *year, int64_t *month, int64_t *day) {
    days += DAYS_FROM_CIVIL_ZERO_TO_EPOCH;
    int64_t era = (days >= 0 ? days : days - (DAYS_PER_ERA - 1)) / DAYS_PER_ERA;
    int64_t day_of_era = days - era * DAYS_PER_ERA;
    int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / (DAYS_PER_ERA - 1)) / 365;
    int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    int64_t shifted_month = (5 * day_of_year + 2) / 153;
    *day = day_of_year - (153 * shifted_month + 2) / 5 + 1;
    *month = shifted_month < 10 ? shifted_month + 3 : shifted_month - 9;
    *year = year_of_era + era * YEARS_PER_ERA + (*month <= 2);
}

/* Encodes seconds since the epoch as a UTC exFAT timestamp, clamped to the years the format can hold. */
static uint32_t timestamp_from_epoch(int64_t seconds, uint8_t *ten_milliseconds) {
    int64_t first = days_from_civil(TIMESTAMP_FIRST_YEAR, 1, 1) * SECONDS_PER_DAY;
    int64_t last = days_from_civil(TIMESTAMP_LAST_YEAR + 1, 1, 1) * SECONDS_PER_DAY - 1;
    if (seconds < first) seconds = first;
    if (seconds > last) seconds = last;
    int64_t year, month, day;
    civil_from_days(seconds / SECONDS_PER_DAY, &year, &month, &day);
    int64_t of_day = seconds % SECONDS_PER_DAY;
    *ten_milliseconds = (uint8_t)((of_day % 2) * CENTISECONDS_PER_SECOND);
    return (uint32_t)(year - TIMESTAMP_FIRST_YEAR) << TIMESTAMP_YEAR_SHIFT | (uint32_t)month << TIMESTAMP_MONTH_SHIFT |
           (uint32_t)day << TIMESTAMP_DAY_SHIFT | (uint32_t)(of_day / SECONDS_PER_HOUR) << TIMESTAMP_HOUR_SHIFT |
           (uint32_t)(of_day % SECONDS_PER_HOUR / SECONDS_PER_MINUTE) << TIMESTAMP_MINUTE_SHIFT |
           (uint32_t)(of_day % SECONDS_PER_MINUTE / 2);
}

static int64_t epoch_from_timestamp(uint32_t timestamp, uint8_t ten_milliseconds, uint8_t utc_offset) {
    int64_t second = (timestamp & TIMESTAMP_DOUBLE_SECONDS_MASK) * 2;
    int64_t minute = (timestamp >> TIMESTAMP_MINUTE_SHIFT) & TIMESTAMP_MINUTE_MASK;
    int64_t hour = (timestamp >> TIMESTAMP_HOUR_SHIFT) & TIMESTAMP_HOUR_MASK;
    int64_t day = (timestamp >> TIMESTAMP_DAY_SHIFT) & TIMESTAMP_DAY_MASK;
    int64_t month = (timestamp >> TIMESTAMP_MONTH_SHIFT) & TIMESTAMP_MONTH_MASK;
    int64_t year = (int64_t)(timestamp >> TIMESTAMP_YEAR_SHIFT) + TIMESTAMP_FIRST_YEAR;
    if (!day || !month || month > 12 || hour > 23 || minute > 59 || second > 59) return 0;
    int64_t seconds = days_from_civil(year, month, day) * SECONDS_PER_DAY + hour * SECONDS_PER_HOUR +
                      minute * SECONDS_PER_MINUTE + second + ten_milliseconds / CENTISECONDS_PER_SECOND;
    if (utc_offset & UTC_OFFSET_VALID) {
        int64_t offset = utc_offset & UTC_OFFSET_MASK;
        if (offset & UTC_OFFSET_SIGN) offset -= UTC_OFFSET_SIGN_EXTEND;
        seconds -= offset * SECONDS_PER_UTC_OFFSET_UNIT;
    }
    return seconds;
}

static void file_entry_touch(uint8_t *file_entry, int64_t seconds, int including_creation) {
    uint8_t ten_milliseconds;
    uint32_t timestamp = timestamp_from_epoch(seconds, &ten_milliseconds);
    write32(file_entry, FILE_MODIFIED_TIMESTAMP, timestamp);
    write32(file_entry, FILE_ACCESSED_TIMESTAMP, timestamp);
    file_entry[FILE_MODIFIED_10MS] = ten_milliseconds;
    file_entry[FILE_MODIFIED_UTC_OFFSET] = UTC_OFFSET_VALID;
    file_entry[FILE_ACCESSED_UTC_OFFSET] = UTC_OFFSET_VALID;
    if (!including_creation) return;
    write32(file_entry, FILE_CREATE_TIMESTAMP, timestamp);
    file_entry[FILE_CREATE_10MS] = ten_milliseconds;
    file_entry[FILE_CREATE_UTC_OFFSET] = UTC_OFFSET_VALID;
}

/* ── Names: UTF-8 (VFS) and UTF-16 (disk), up-case table, name hash ──── */

static uint16_t upcase(const exfat_filesystem_t *filesystem, uint16_t character) {
    uint32_t low = 0, high = filesystem->upcase_segment_total;
    while (low < high) {
        uint32_t middle = (low + high) / 2;
        const upcase_segment_t *segment = &filesystem->upcase_segments[middle];
        if (character < segment->first_character) high = middle;
        else if (character >= segment->first_character + segment->length) low = middle + 1;
        else if (segment->table_index == UPCASE_SEGMENT_IDENTITY) return character;
        else return filesystem->upcase_table[segment->table_index + (character - segment->first_character)];
    }
    return character;
}

static uint16_t name_hash(const exfat_filesystem_t *filesystem, const uint16_t *units, uint32_t length) {
    uint16_t hash = 0;
    for (uint32_t index = 0; index < length; index++) {
        uint16_t character = upcase(filesystem, units[index]);
        hash = checksum16_add(hash, (uint8_t)character);
        hash = checksum16_add(hash, (uint8_t)(character >> BITS_PER_BYTE));
    }
    return hash;
}

static int names_match(const exfat_filesystem_t *filesystem, const uint16_t *left, const uint16_t *right, uint32_t length) {
    for (uint32_t index = 0; index < length; index++)
        if (upcase(filesystem, left[index]) != upcase(filesystem, right[index])) return 0;
    return 1;
}

static int character_forbidden(uint32_t code) {
    return code < FIRST_PRINTABLE_CHARACTER || code == '"' || code == '*' || code == '/' || code == ':' || code == '<' ||
           code == '>' || code == '?' || code == '\\' || code == '|';
}

/* Converts a UTF-8 name to UTF-16 units; returns the unit count, NAME_INVALID or NAME_TOO_LONG. */
static int name_from_utf8(const char *name, uint16_t *units) {
    const uint8_t *bytes = (const uint8_t *)name;
    int count = 0;
    while (*bytes) {
        uint32_t code, continuation;
        if (*bytes < 0x80) { code = *bytes; continuation = 0; }
        else if ((*bytes & 0xE0) == 0xC0) { code = *bytes & 0x1F; continuation = 1; }
        else if ((*bytes & 0xF0) == 0xE0) { code = *bytes & 0x0F; continuation = 2; }
        else if ((*bytes & 0xF8) == 0xF0) { code = *bytes & 0x07; continuation = 3; }
        else return NAME_INVALID;
        bytes++;
        for (uint32_t extra = 0; extra < continuation; extra++, bytes++) {
            if ((*bytes & 0xC0) != 0x80) return NAME_INVALID;
            code = code << 6 | (*bytes & 0x3F);
        }
        static const uint32_t smallest[] = { 0, 0x80, 0x800, SUPPLEMENTARY_FIRST };
        if (code < smallest[continuation] || code > UNICODE_LAST || (code >= SURROGATE_FIRST && code <= SURROGATE_LAST) ||
            character_forbidden(code))
            return NAME_INVALID;
        if (code >= SUPPLEMENTARY_FIRST) {
            if (count + 2 > MAXIMUM_NAME_UNITS) return NAME_TOO_LONG;
            code -= SUPPLEMENTARY_FIRST;
            units[count++] = (uint16_t)(SURROGATE_FIRST | code >> SURROGATE_BITS);
            units[count++] = (uint16_t)(SURROGATE_LOW_FIRST | (code & SURROGATE_LOW_MASK));
        } else {
            if (count + 1 > MAXIMUM_NAME_UNITS) return NAME_TOO_LONG;
            units[count++] = (uint16_t)code;
        }
    }
    return count ? count : NAME_INVALID;
}

/* Writes the UTF-8 form of units into name; returns 0 when it does not fit in VFS_NAME_MAX bytes. */
static int name_to_utf8(const uint16_t *units, uint32_t count, char *name) {
    uint32_t length = 0;
    for (uint32_t index = 0; index < count; index++) {
        uint32_t code = units[index];
        if (code >= SURROGATE_FIRST && code <= SURROGATE_HIGH_LAST && index + 1 < count &&
            units[index + 1] >= SURROGATE_LOW_FIRST && units[index + 1] <= SURROGATE_LAST) {
            code = SUPPLEMENTARY_FIRST + ((code - SURROGATE_FIRST) << SURROGATE_BITS) + (units[index + 1] - SURROGATE_LOW_FIRST);
            index++;
        } else if ((code >= SURROGATE_FIRST && code <= SURROGATE_LAST) || code == 0 || code == '/') {
            code = REPLACEMENT_CHARACTER;
        }
        uint8_t encoded[4];
        uint32_t encoded_length;
        if (code < 0x80) { encoded[0] = (uint8_t)code; encoded_length = 1; }
        else if (code < 0x800) { encoded[0] = (uint8_t)(0xC0 | code >> 6); encoded[1] = (uint8_t)(0x80 | (code & 0x3F)); encoded_length = 2; }
        else if (code < SUPPLEMENTARY_FIRST) {
            encoded[0] = (uint8_t)(0xE0 | code >> 12); encoded[1] = (uint8_t)(0x80 | (code >> 6 & 0x3F));
            encoded[2] = (uint8_t)(0x80 | (code & 0x3F)); encoded_length = 3;
        } else {
            encoded[0] = (uint8_t)(0xF0 | code >> 18); encoded[1] = (uint8_t)(0x80 | (code >> 12 & 0x3F));
            encoded[2] = (uint8_t)(0x80 | (code >> 6 & 0x3F)); encoded[3] = (uint8_t)(0x80 | (code & 0x3F)); encoded_length = 4;
        }
        if (length + encoded_length > VFS_NAME_MAX) return 0;
        copy_bytes(name + length, encoded, encoded_length);
        length += encoded_length;
    }
    name[length] = '\0';
    return 1;
}

/* ── Metadata sectors: FAT and allocation bitmap ─────────────────────── */

static int metadata_write_back(exfat_filesystem_t *filesystem, metadata_slot_t *slot) {
    if (!slot->dirty) return 0;
    if (block_write(filesystem->device, slot->sector, 1, slot->data) < 0) return VFS_ERROR_IO;
    slot->dirty = 0;
    return 0;
}

static int metadata_flush(exfat_filesystem_t *filesystem) {
    for (int slot = 0; slot < SLOT_TOTAL; slot++) {
        int result = metadata_write_back(filesystem, &filesystem->slots[slot]);
        if (result < 0) return result;
    }
    return 0;
}

static int metadata_load(exfat_filesystem_t *filesystem, int slot_index, uint64_t sector, uint8_t **data) {
    metadata_slot_t *slot = &filesystem->slots[slot_index];
    if (!slot->loaded || slot->sector != sector) {
        int result = metadata_write_back(filesystem, slot);
        if (result < 0) return result;
        slot->loaded = 0;
        if (block_read(filesystem->device, sector, 1, slot->data) < 0) return VFS_ERROR_IO;
        slot->sector = sector;
        slot->loaded = 1;
    }
    *data = slot->data;
    return 0;
}

static int fat_locate(exfat_filesystem_t *filesystem, uint32_t cluster, uint8_t **entry) {
    uint64_t byte_offset = (uint64_t)cluster * FAT_ENTRY_SIZE;
    uint8_t *sector;
    int result = metadata_load(filesystem, SLOT_FAT, filesystem->fat_sector + (byte_offset >> filesystem->sector_shift), &sector);
    if (result < 0) return result;
    *entry = sector + (byte_offset & (filesystem->sector_size - 1));
    return 0;
}

static int fat_get(exfat_filesystem_t *filesystem, uint32_t cluster, uint32_t *next) {
    uint8_t *entry;
    int result = fat_locate(filesystem, cluster, &entry);
    *next = result == 0 ? read32(entry, 0) : FAT_END_OF_CHAIN;
    return result;
}

static int fat_set(exfat_filesystem_t *filesystem, uint32_t cluster, uint32_t value) {
    uint8_t *entry;
    int result = fat_locate(filesystem, cluster, &entry);
    if (result < 0) return result;
    write32(entry, 0, value);
    filesystem->slots[SLOT_FAT].dirty = 1;
    return 0;
}

static int bitmap_locate(exfat_filesystem_t *filesystem, uint32_t cluster, uint8_t **byte) {
    uint64_t byte_index = (uint64_t)(cluster - FIRST_CLUSTER) / BITS_PER_BYTE;
    uint64_t cluster_index = byte_index >> filesystem->cluster_shift;
    if (cluster_index >= filesystem->bitmap_cluster_total) return VFS_ERROR_IO;
    uint64_t within_cluster = byte_index & (filesystem->cluster_bytes - 1);
    uint64_t sector = cluster_sector(filesystem, filesystem->bitmap_clusters[cluster_index]) + (within_cluster >> filesystem->sector_shift);
    uint8_t *data;
    int result = metadata_load(filesystem, SLOT_BITMAP, sector, &data);
    if (result < 0) return result;
    *byte = data + (within_cluster & (filesystem->sector_size - 1));
    return 0;
}

static int bitmap_test(exfat_filesystem_t *filesystem, uint32_t cluster, int *allocated) {
    uint8_t *byte;
    int result = bitmap_locate(filesystem, cluster, &byte);
    *allocated = result == 0 ? (*byte >> ((cluster - FIRST_CLUSTER) % BITS_PER_BYTE)) & 1 : 1;
    return result;
}

static int bitmap_assign(exfat_filesystem_t *filesystem, uint32_t cluster, int allocated) {
    uint8_t *byte;
    int result = bitmap_locate(filesystem, cluster, &byte);
    if (result < 0) return result;
    uint8_t mask = (uint8_t)(1u << ((cluster - FIRST_CLUSTER) % BITS_PER_BYTE));
    *byte = allocated ? (uint8_t)(*byte | mask) : (uint8_t)(*byte & ~mask);
    filesystem->slots[SLOT_BITMAP].dirty = 1;
    return 0;
}

static int allocate_cluster(exfat_filesystem_t *filesystem, uint32_t *cluster) {
    for (uint32_t step = 0; step < filesystem->cluster_count; step++) {
        uint32_t candidate = FIRST_CLUSTER + (uint32_t)(((uint64_t)filesystem->allocation_hint + step) % filesystem->cluster_count);
        int allocated;
        int result = bitmap_test(filesystem, candidate, &allocated);
        if (result < 0) return result;
        if (allocated) continue;
        result = bitmap_assign(filesystem, candidate, 1);
        if (result < 0) return result;
        filesystem->allocation_hint = candidate - FIRST_CLUSTER + 1;
        *cluster = candidate;
        return 0;
    }
    return VFS_ERROR_NO_SPACE;
}

static int zero_cluster(exfat_filesystem_t *filesystem, uint32_t cluster) {
    uint32_t chunk_bytes = filesystem->cluster_bytes < ZERO_CHUNK_BYTES ? filesystem->cluster_bytes : ZERO_CHUNK_BYTES;
    uint8_t *zeros = kmalloc(chunk_bytes);
    if (!zeros) return VFS_ERROR_NO_MEMORY;
    zero_bytes(zeros, chunk_bytes);
    uint32_t chunk_sectors = chunk_bytes >> filesystem->sector_shift;
    uint64_t sector = cluster_sector(filesystem, cluster);
    int result = 0;
    for (uint32_t written = 0; written < filesystem->cluster_bytes && result == 0; written += chunk_bytes, sector += chunk_sectors)
        if (block_write(filesystem->device, sector, chunk_sectors, zeros) < 0) result = VFS_ERROR_IO;
    kfree(zeros);
    return result;
}

/* ── Cluster chains of a node ────────────────────────────────────────── */

static int cursor_seek(exfat_node_t *node, cluster_cursor_t *cursor, uint32_t wanted) {
    exfat_filesystem_t *filesystem = node->filesystem;
    if (wanted >= node->cluster_total || !cluster_valid(filesystem, node->first_cluster)) return VFS_ERROR_IO;
    if (node->no_fat_chain) {
        uint64_t cluster = (uint64_t)node->first_cluster + wanted;
        if (!cluster_valid(filesystem, cluster)) return VFS_ERROR_IO;
        cursor->index = wanted;
        cursor->cluster = (uint32_t)cluster;
        return 0;
    }
    if (!cursor->cluster || cursor->index > wanted) {
        cursor->index = 0;
        cursor->cluster = node->first_cluster;
    }
    while (cursor->index < wanted) {
        uint32_t next;
        int result = fat_get(filesystem, cursor->cluster, &next);
        if (result < 0) return result;
        if (!cluster_valid(filesystem, next)) return VFS_ERROR_IO;
        cursor->cluster = next;
        cursor->index++;
    }
    return 0;
}

/* Frees the clusters from index keep on; a cluster already free in the bitmap means a corrupt (e.g. cyclic) chain. */
static int node_free_from(exfat_node_t *node, uint32_t keep) {
    exfat_filesystem_t *filesystem = node->filesystem;
    if (keep >= node->cluster_total) return 0;
    cluster_cursor_t cursor = {0, 0};
    uint32_t last_kept = 0, cluster = node->first_cluster;
    int result;
    if (keep) {
        if ((result = cursor_seek(node, &cursor, keep - 1)) < 0) return result;
        last_kept = cursor.cluster;
        if (node->no_fat_chain) cluster = last_kept + 1;
        else if ((result = fat_get(filesystem, last_kept, &cluster)) < 0) return result;
    }
    for (uint32_t index = keep; index < node->cluster_total; index++) {
        if (index > keep) {
            if (node->no_fat_chain) cluster++;
            else if ((result = fat_get(filesystem, cluster, &cluster)) < 0) return result;
        }
        int allocated;
        if (!cluster_valid(filesystem, cluster)) return VFS_ERROR_IO;
        if ((result = bitmap_test(filesystem, cluster, &allocated)) < 0) return result;
        if (!allocated) return VFS_ERROR_IO;
        if ((result = bitmap_assign(filesystem, cluster, 0)) < 0) return result;
    }
    if (keep && !node->no_fat_chain && (result = fat_set(filesystem, last_kept, FAT_END_OF_CHAIN)) < 0) return result;
    node->cluster_total = keep;
    if (!keep) {
        node->first_cluster = 0;
        node->no_fat_chain = 0;
    }
    return 0;
}

/* A contiguous (NoFatChain) file gets real FAT entries before it grows somewhere non-adjacent. */
static int node_convert_to_fat_chain(exfat_node_t *node) {
    for (uint32_t index = 0; index < node->cluster_total; index++) {
        uint32_t cluster = node->first_cluster + index;
        int result = fat_set(node->filesystem, cluster, index + 1 < node->cluster_total ? cluster + 1 : FAT_END_OF_CHAIN);
        if (result < 0) return result;
    }
    node->no_fat_chain = 0;
    return 0;
}

static int node_extend(exfat_node_t *node, uint64_t wanted_total) {
    exfat_filesystem_t *filesystem = node->filesystem;
    if (wanted_total <= node->cluster_total) return 0;
    if (wanted_total > filesystem->cluster_count) return VFS_ERROR_NO_SPACE;
    int result;
    if (node->no_fat_chain && (result = node_convert_to_fat_chain(node)) < 0) return result;
    uint32_t last = 0;
    if (node->cluster_total) {
        cluster_cursor_t cursor = {0, 0};
        if ((result = cursor_seek(node, &cursor, node->cluster_total - 1)) < 0) return result;
        last = cursor.cluster;
    }
    while (node->cluster_total < wanted_total) {
        uint32_t cluster;
        if ((result = allocate_cluster(filesystem, &cluster)) < 0) return result;
        if ((result = fat_set(filesystem, cluster, FAT_END_OF_CHAIN)) < 0) return result;
        if (last) result = fat_set(filesystem, last, cluster);
        else node->first_cluster = cluster;
        if (result < 0) return result;
        last = cluster;
        node->cluster_total++;
    }
    return 0;
}

/* Makes the chain cover bytes; on failure gives back what was added, so the chain still matches DataLength. */
static int node_reserve(exfat_node_t *node, uint64_t bytes) {
    int result = node_extend(node, round_up_clusters(node->filesystem, bytes));
    if (result < 0) node_free_from(node, (uint32_t)round_up_clusters(node->filesystem, node->vnode.size));
    return result;
}

/* Moves bytes inside the allocated clusters; partial sectors that start at or after initialized are zero-filled. */
static int64_t node_transfer(exfat_node_t *node, cluster_cursor_t *cursor, uint64_t offset, void *buffer, uint64_t length,
                             int writing, uint64_t initialized) {
    exfat_filesystem_t *filesystem = node->filesystem;
    cluster_cursor_t local_cursor = {0, 0};
    if (!cursor) cursor = &local_cursor;
    uint64_t allocated_bytes = (uint64_t)node->cluster_total << filesystem->cluster_shift;
    if (offset > allocated_bytes || length > allocated_bytes - offset) return VFS_ERROR_IO;
    uint8_t *bytes = buffer;
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        int result = cursor_seek(node, cursor, (uint32_t)(position >> filesystem->cluster_shift));
        if (result < 0) return done ? (int64_t)done : result;
        uint64_t within_cluster = position & (filesystem->cluster_bytes - 1);
        uint64_t sector = cluster_sector(filesystem, cursor->cluster) + (within_cluster >> filesystem->sector_shift);
        uint64_t within_sector = position & (filesystem->sector_size - 1);
        uint64_t remaining = length - done;
        uint64_t chunk;
        if (!within_sector && remaining >= filesystem->sector_size) {
            uint64_t sectors = (filesystem->cluster_bytes - within_cluster) >> filesystem->sector_shift;
            if (sectors > remaining >> filesystem->sector_shift) sectors = remaining >> filesystem->sector_shift;
            result = writing ? block_write(filesystem->device, sector, (uint32_t)sectors, bytes + done)
                             : block_read(filesystem->device, sector, (uint32_t)sectors, bytes + done);
            chunk = sectors << filesystem->sector_shift;
        } else {
            chunk = filesystem->sector_size - within_sector;
            if (chunk > remaining) chunk = remaining;
            uint8_t *data = filesystem->data_sector;
            if (!writing || position - within_sector < initialized) result = block_read(filesystem->device, sector, 1, data);
            else zero_bytes(data, filesystem->sector_size);
            if (result == 0 && writing) {
                copy_bytes(data + within_sector, bytes + done, chunk);
                result = block_write(filesystem->device, sector, 1, data);
            } else if (result == 0) {
                copy_bytes(bytes + done, data + within_sector, chunk);
            }
        }
        if (result < 0) return done ? (int64_t)done : VFS_ERROR_IO;
        done += chunk;
    }
    return (int64_t)done;
}

static int node_zero_range(exfat_node_t *node, uint64_t from, uint64_t to) {
    uint8_t *zeros = kmalloc(ZERO_CHUNK_BYTES);
    if (!zeros) return VFS_ERROR_NO_MEMORY;
    zero_bytes(zeros, ZERO_CHUNK_BYTES);
    cluster_cursor_t cursor = {0, 0};
    int result = 0;
    for (uint64_t position = from; position < to && result == 0;) {
        uint64_t chunk = to - position < ZERO_CHUNK_BYTES ? to - position : ZERO_CHUNK_BYTES;
        int64_t written = node_transfer(node, &cursor, position, zeros, chunk, 1, from);
        if (written != (int64_t)chunk) result = written < 0 ? (int)written : VFS_ERROR_IO;
        position += chunk;
    }
    kfree(zeros);
    return result;
}

/* ── Volume state ────────────────────────────────────────────────────── */

static int volume_flags_write(exfat_filesystem_t *filesystem, uint16_t flags) {
    uint16_t previous = read16(filesystem->boot_sector, BOOT_VOLUME_FLAGS);
    write16(filesystem->boot_sector, BOOT_VOLUME_FLAGS, flags);
    if (block_write(filesystem->device, 0, 1, filesystem->boot_sector) < 0 || block_flush(filesystem->device) < 0) {
        write16(filesystem->boot_sector, BOOT_VOLUME_FLAGS, previous);
        return VFS_ERROR_IO;
    }
    return 0;
}

/* Sets VolumeDirty on disk before the first change since mount or since the last sync. */
static int change_begin(exfat_filesystem_t *filesystem) {
    if (filesystem->read_only) return VFS_ERROR_READ_ONLY;
    if (filesystem->volume_dirty) return 0;
    int result = volume_flags_write(filesystem, read16(filesystem->boot_sector, BOOT_VOLUME_FLAGS) | VOLUME_FLAG_DIRTY);
    if (result == 0) filesystem->volume_dirty = 1;
    return result;
}

/* ── Directory entry sets ────────────────────────────────────────────── */

static uint16_t entry_set_checksum(const uint8_t *raw, uint32_t entry_count) {
    uint16_t checksum = 0;
    for (uint32_t index = 0; index < entry_count * ENTRY_SIZE; index++)
        if (index != FILE_SET_CHECKSUM && index != FILE_SET_CHECKSUM + 1) checksum = checksum16_add(checksum, raw[index]);
    return checksum;
}

static void iterator_start(directory_iterator_t *iterator, exfat_node_t *directory) {
    iterator->directory = directory;
    iterator->cursor = (cluster_cursor_t){0, 0};
    iterator->loaded_offset = NO_SECTOR_LOADED;
}

static int iterator_entry(directory_iterator_t *iterator, uint64_t offset, const uint8_t **entry) {
    exfat_filesystem_t *filesystem = iterator->directory->filesystem;
    uint64_t sector_offset = offset & ~(uint64_t)(filesystem->sector_size - 1);
    if (iterator->loaded_offset != sector_offset) {
        iterator->loaded_offset = NO_SECTOR_LOADED;
        int64_t result = node_transfer(iterator->directory, &iterator->cursor, sector_offset, filesystem->directory_sector,
                                       filesystem->sector_size, 0, 0);
        if (result != (int64_t)filesystem->sector_size) return result < 0 ? (int)result : VFS_ERROR_IO;
        iterator->loaded_offset = sector_offset;
    }
    *entry = filesystem->directory_sector + (offset - sector_offset);
    return 0;
}

/* Checks the File + Stream + File Name layout and the set checksum, then decodes the name. Returns 1 when valid. */
static int entry_set_decode(entry_set_t *set, uint32_t entry_count) {
    const uint8_t *stream = set->raw + ENTRY_SIZE;
    if (set->raw[0] != ENTRY_TYPE_FILE || stream[0] != ENTRY_TYPE_STREAM) return 0;
    uint32_t name_length = stream[STREAM_NAME_LENGTH];
    uint32_t name_entries = (name_length + NAME_UNITS_PER_ENTRY - 1) / NAME_UNITS_PER_ENTRY;
    if (!name_length || name_entries > entry_count - FILE_AND_STREAM_ENTRIES) return 0;
    for (uint32_t index = FILE_AND_STREAM_ENTRIES; index < entry_count; index++) {
        uint8_t type = set->raw[index * ENTRY_SIZE];
        if (index < FILE_AND_STREAM_ENTRIES + name_entries ? type != ENTRY_TYPE_NAME : (type & ENTRY_SECONDARY_MASK) != ENTRY_SECONDARY_MASK)
            return 0;
    }
    if (entry_set_checksum(set->raw, entry_count) != read16(set->raw, FILE_SET_CHECKSUM)) return 0;
    for (uint32_t unit = 0; unit < name_length; unit++)
        set->name_units[unit] = read16(set->raw + (FILE_AND_STREAM_ENTRIES + unit / NAME_UNITS_PER_ENTRY) * ENTRY_SIZE,
                                       NAME_CHARACTERS_OFFSET + (unit % NAME_UNITS_PER_ENTRY) * 2);
    set->name_length = name_length;
    set->entry_count = entry_count;
    set->name_fits = name_to_utf8(set->name_units, name_length, set->name);
    return 1;
}

/* Copies the set whose File entry is at offset; returns 1 when valid, 0 when it is not a usable set, <0 on I/O errors. */
static int entry_set_read(directory_iterator_t *iterator, uint64_t offset, entry_set_t *set) {
    const uint8_t *entry;
    int result = iterator_entry(iterator, offset, &entry);
    if (result < 0) return result;
    uint32_t secondary_count = entry[FILE_SECONDARY_COUNT];
    if (secondary_count < MINIMUM_SECONDARY_COUNT || secondary_count > MAXIMUM_SECONDARY_COUNT) return 0;
    uint32_t entry_count = secondary_count + 1;
    if (offset + (uint64_t)entry_count * ENTRY_SIZE > iterator->directory->vnode.size) return 0;
    for (uint32_t index = 0; index < entry_count; index++) {
        if ((result = iterator_entry(iterator, offset + (uint64_t)index * ENTRY_SIZE, &entry)) < 0) return result;
        copy_bytes(set->raw + index * ENTRY_SIZE, entry, ENTRY_SIZE);
    }
    set->offset = offset;
    return entry_set_decode(set, entry_count);
}

/* Reads a set straight from the directory (no iterator), used when updating an entry that may sit in any sector. */
static int entry_set_load(exfat_node_t *directory, uint64_t offset, uint32_t entry_count, entry_set_t *set) {
    if (entry_count < FILE_AND_STREAM_ENTRIES + 1 || entry_count > MAXIMUM_SET_ENTRIES) return VFS_ERROR_IO;
    int64_t result = node_transfer(directory, NULL, offset, set->raw, (uint64_t)entry_count * ENTRY_SIZE, 0, 0);
    if (result != (int64_t)entry_count * ENTRY_SIZE) return result < 0 ? (int)result : VFS_ERROR_IO;
    set->offset = offset;
    return entry_set_decode(set, entry_count) ? 0 : VFS_ERROR_IO;
}

/* Returns 1 with the next valid set at or after *offset (and moves past it), 0 at the end of the directory. */
static int directory_next_set(directory_iterator_t *iterator, uint64_t *offset, entry_set_t *set) {
    while (*offset + ENTRY_SIZE <= iterator->directory->vnode.size) {
        const uint8_t *entry;
        int result = iterator_entry(iterator, *offset, &entry);
        if (result < 0) return result;
        if (entry[0] == ENTRY_TYPE_END) return 0;
        if (entry[0] == ENTRY_TYPE_FILE) {
            if ((result = entry_set_read(iterator, *offset, set)) < 0) return result;
            if (result == 1) {
                *offset += (uint64_t)set->entry_count * ENTRY_SIZE;
                return 1;
            }
        }
        *offset += ENTRY_SIZE;
    }
    return 0;
}

static int directory_find_set(exfat_node_t *directory, const uint16_t *units, uint32_t length, entry_set_t *set) {
    exfat_filesystem_t *filesystem = directory->filesystem;
    uint16_t hash = name_hash(filesystem, units, length);
    directory_iterator_t iterator;
    iterator_start(&iterator, directory);
    uint64_t offset = 0;
    int result;
    while ((result = directory_next_set(&iterator, &offset, set)) == 1)
        if (set->name_length == length && read16(set->raw + ENTRY_SIZE, STREAM_NAME_HASH) == hash &&
            names_match(filesystem, set->name_units, units, length))
            return 0;
    return result < 0 ? result : VFS_ERROR_NOT_FOUND;
}

static int directory_is_empty(exfat_node_t *directory, entry_set_t *scratch) {
    directory_iterator_t iterator;
    iterator_start(&iterator, directory);
    uint64_t offset = 0;
    int result = directory_next_set(&iterator, &offset, scratch);
    return result < 0 ? result : !result;
}

static int64_t directory_write(exfat_node_t *directory, uint64_t offset, const void *data, uint64_t length) {
    int64_t result = node_transfer(directory, NULL, offset, (void *)data, length, 1, directory->vnode.size);
    return result == (int64_t)length ? 0 : (result < 0 ? result : VFS_ERROR_IO);
}

/* Writes the set with a fresh checksum; a new set gets its secondaries first, so the File entry makes it appear at once. */
static int entry_set_write(exfat_node_t *directory, entry_set_t *set, int primary_last) {
    int result = metadata_flush(directory->filesystem);
    if (result < 0) return result;
    write16(set->raw, FILE_SET_CHECKSUM, entry_set_checksum(set->raw, set->entry_count));
    if (!primary_last) return (int)directory_write(directory, set->offset, set->raw, (uint64_t)set->entry_count * ENTRY_SIZE);
    result = (int)directory_write(directory, set->offset + ENTRY_SIZE, set->raw + ENTRY_SIZE, (uint64_t)(set->entry_count - 1) * ENTRY_SIZE);
    return result < 0 ? result : (int)directory_write(directory, set->offset, set->raw, ENTRY_SIZE);
}

/* Clears the InUse bit of every entry of the set at offset, File entry first. */
static int entry_set_delete(exfat_node_t *directory, uint64_t offset, uint32_t entry_count) {
    uint8_t raw[MAXIMUM_SET_ENTRIES * ENTRY_SIZE];
    uint64_t bytes = (uint64_t)entry_count * ENTRY_SIZE;
    if (entry_count > MAXIMUM_SET_ENTRIES) return VFS_ERROR_IO;
    int64_t result = node_transfer(directory, NULL, offset, raw, bytes, 0, 0);
    if (result != (int64_t)bytes) return result < 0 ? (int)result : VFS_ERROR_IO;
    for (uint32_t index = 0; index < entry_count; index++) raw[index * ENTRY_SIZE] &= (uint8_t)~ENTRY_IN_USE;
    return (int)directory_write(directory, offset, raw, bytes);
}

/* Fills the File Name entries from units and updates the secondary count, name length and hash. */
static void entry_set_name(const exfat_filesystem_t *filesystem, entry_set_t *set, const uint16_t *units, uint32_t length) {
    uint32_t name_entries = (length + NAME_UNITS_PER_ENTRY - 1) / NAME_UNITS_PER_ENTRY;
    set->entry_count = FILE_AND_STREAM_ENTRIES + name_entries;
    set->raw[FILE_SECONDARY_COUNT] = (uint8_t)(set->entry_count - 1);
    uint8_t *stream = set->raw + ENTRY_SIZE;
    stream[STREAM_NAME_LENGTH] = (uint8_t)length;
    write16(stream, STREAM_NAME_HASH, name_hash(filesystem, units, length));
    for (uint32_t entry_index = 0; entry_index < name_entries; entry_index++) {
        uint8_t *entry = set->raw + (FILE_AND_STREAM_ENTRIES + entry_index) * ENTRY_SIZE;
        zero_bytes(entry, ENTRY_SIZE);
        entry[0] = ENTRY_TYPE_NAME;
        for (uint32_t unit = 0; unit < NAME_UNITS_PER_ENTRY; unit++) {
            uint32_t position = entry_index * NAME_UNITS_PER_ENTRY + unit;
            write16(entry, NAME_CHARACTERS_OFFSET + unit * 2, position < length ? units[position] : 0);
        }
    }
    copy_bytes(set->name_units, units, length * sizeof(uint16_t));
    set->name_length = length;
}

static void stream_store(uint8_t *stream, const exfat_node_t *node) {
    stream[STREAM_FLAGS] = STREAM_FLAG_ALLOCATION_POSSIBLE | (node->no_fat_chain ? STREAM_FLAG_NO_FAT_CHAIN : 0);
    write64(stream, STREAM_VALID_DATA_LENGTH, node->valid_data_length);
    write32(stream, STREAM_FIRST_CLUSTER, node->first_cluster);
    write64(stream, STREAM_DATA_LENGTH, node->vnode.size);
}

/* ── Vnodes ──────────────────────────────────────────────────────────── */

static uint32_t cache_bucket(const exfat_node_t *parent, uint64_t entry_offset) {
    return (uint32_t)(((uintptr_t)parent / sizeof(void *)) ^ (entry_offset / ENTRY_SIZE)) % VNODE_CACHE_BUCKETS;
}

static void node_cache_insert(exfat_node_t *node) {
    uint32_t bucket = cache_bucket(node->parent, node->entry_offset);
    node->cache_next = node->filesystem->cache[bucket];
    node->filesystem->cache[bucket] = node;
}

static void node_cache_remove(exfat_node_t *node) {
    exfat_node_t **link = &node->filesystem->cache[cache_bucket(node->parent, node->entry_offset)];
    while (*link && *link != node) link = &(*link)->cache_next;
    if (*link) *link = node->cache_next;
}

static uint64_t node_inode_number(const exfat_node_t *directory, uint64_t entry_offset) {
    return (uint64_t)directory->first_cluster << INODE_CLUSTER_SHIFT | (entry_offset / ENTRY_SIZE + FIRST_ENTRY_INODE);
}

/* A moved node's old directory is still held by the rename caller, so dropping it here never frees it. */
static void node_place(exfat_node_t *node, exfat_node_t *directory, const entry_set_t *set) {
    if (node->parent != directory) {
        vnode_retain(&directory->vnode);
        if (node->parent) vnode_release(&node->parent->vnode);
    }
    node->parent = directory;
    node->entry_offset = set->offset;
    node->entry_count = set->entry_count;
    node->vnode.inode_number = node_inode_number(directory, set->offset);
    node_cache_insert(node);
}

/* Returns the cached or new node for a set; *error is VFS_ERROR_IO when the stream extension is inconsistent. */
static exfat_node_t *node_for_set(exfat_node_t *directory, const entry_set_t *set, int *error) {
    exfat_filesystem_t *filesystem = directory->filesystem;
    for (exfat_node_t *node = filesystem->cache[cache_bucket(directory, set->offset)]; node; node = node->cache_next)
        if (node->parent == directory && node->entry_offset == set->offset) return node;
    const uint8_t *file_entry = set->raw, *stream = set->raw + ENTRY_SIZE;
    uint16_t attributes = read16(file_entry, FILE_ATTRIBUTES);
    uint64_t data_length = read64(stream, STREAM_DATA_LENGTH), valid_data_length = read64(stream, STREAM_VALID_DATA_LENGTH);
    uint32_t first_cluster = read32(stream, STREAM_FIRST_CLUSTER);
    int no_fat_chain = (stream[STREAM_FLAGS] & STREAM_FLAG_NO_FAT_CHAIN) != 0;
    int is_directory = (attributes & ATTRIBUTE_DIRECTORY) != 0;
    *error = VFS_ERROR_IO;
    if (data_length > UINT64_MAX - filesystem->cluster_bytes) return NULL;
    uint64_t clusters = round_up_clusters(filesystem, data_length);
    if (clusters > filesystem->cluster_count) return NULL;
    if (clusters && (!cluster_valid(filesystem, first_cluster) || (no_fat_chain && !cluster_valid(filesystem, first_cluster + clusters - 1))))
        return NULL;
    if (is_directory && (!data_length || data_length & (filesystem->cluster_bytes - 1))) return NULL;
    exfat_node_t *node = kmalloc(sizeof(exfat_node_t));
    *error = VFS_ERROR_NO_MEMORY;
    if (!node) return NULL;
    *node = (exfat_node_t){0};
    node->vnode = (vnode_t){
        .type              = is_directory ? VFS_TYPE_DIR : VFS_TYPE_REG,
        .permissions       = is_directory ? 0755 : ((attributes & ATTRIBUTE_READ_ONLY) ? 0444 : 0644),
        .link_count        = 1,
        .size              = data_length,
        .modification_time = epoch_from_timestamp(read32(file_entry, FILE_MODIFIED_TIMESTAMP), file_entry[FILE_MODIFIED_10MS],
                                                  file_entry[FILE_MODIFIED_UTC_OFFSET]),
        .flags             = is_directory ? VNODE_FLAG_CASE_INSENSITIVE : 0,
        .ops               = &exfat_ops,
        .private           = node,
        .mount             = directory->vnode.mount,
    };
    node->filesystem = filesystem;
    node->first_cluster = clusters ? first_cluster : 0;
    node->cluster_total = (uint32_t)clusters;
    node->no_fat_chain = clusters ? no_fat_chain : 0;
    node->valid_data_length = valid_data_length < data_length ? valid_data_length : data_length;
    node->attributes = attributes;
    node_place(node, directory, set);
    return node;
}

/* Rewrites the node's stream extension (cluster, sizes, flags) and modification time in its entry set. */
static int node_write_entry(exfat_node_t *node) {
    if (!node->parent || node->unlinked) return 0;
    entry_set_t *set = kmalloc(sizeof(entry_set_t));
    if (!set) return VFS_ERROR_NO_MEMORY;
    int result = entry_set_load(node->parent, node->entry_offset, node->entry_count, set);
    if (result == 0) {
        stream_store(set->raw + ENTRY_SIZE, node);
        write16(set->raw, FILE_ATTRIBUTES, node->attributes);
        file_entry_touch(set->raw, node->vnode.modification_time, 0);
        result = entry_set_write(node->parent, set, 0);
    }
    kfree(set);
    return result;
}

static int directory_grow(exfat_node_t *directory) {
    exfat_filesystem_t *filesystem = directory->filesystem;
    if (directory->vnode.size + filesystem->cluster_bytes > MAXIMUM_DIRECTORY_BYTES) return VFS_ERROR_NO_SPACE;
    uint32_t old_total = directory->cluster_total;
    int result = node_extend(directory, (uint64_t)old_total + 1);
    cluster_cursor_t cursor = {0, 0};
    if (result == 0) result = cursor_seek(directory, &cursor, old_total);
    if (result == 0) result = zero_cluster(filesystem, cursor.cluster);
    if (result < 0) {
        node_free_from(directory, old_total);
        return result;
    }
    directory->vnode.size += filesystem->cluster_bytes;
    directory->valid_data_length = directory->vnode.size;
    if ((result = metadata_flush(filesystem)) < 0) return result;
    return node_write_entry(directory);
}

/* Finds entry_count consecutive unused entries, growing the directory when needed; returns the byte offset. */
static int64_t directory_find_free(exfat_node_t *directory, uint32_t entry_count) {
    directory_iterator_t iterator;
    iterator_start(&iterator, directory);
    uint64_t run_start = 0;
    uint32_t run = 0;
    for (uint64_t offset = 0;; offset += ENTRY_SIZE) {
        if (offset >= directory->vnode.size) {
            int result = directory_grow(directory);
            if (result < 0) return result;
            iterator_start(&iterator, directory);
        }
        const uint8_t *entry;
        int result = iterator_entry(&iterator, offset, &entry);
        if (result < 0) return result;
        if (entry[0] & ENTRY_IN_USE) { run = 0; continue; }
        if (!run) run_start = offset;
        if (++run == entry_count) return (int64_t)run_start;
    }
}

/* Drops an unreferenced node from memory, and the clusters of an unlinked one; *parent is the caller's to release. */
static int node_evict(exfat_node_t *node, exfat_node_t **parent) {
    page_cache_invalidate(&node->vnode, 0, node->vnode.size);
    int result = node->unlinked ? node_free_from(node, 0) : 0;
    if (!node->unlinked) node_cache_remove(node);
    *parent = node->parent;
    kfree(node);
    return result;
}

/* ── Vnode operations (each takes the per-volume lock) ───────────────── */

static void exfat_release(vnode_t *vn) {
    exfat_node_t *node = vn->private, *parent = NULL;
    exfat_filesystem_t *filesystem = node->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    if (vnode_release_finish(vn)) {
        int freeing = node->unlinked && change_begin(filesystem) == 0;   /* a volume gone read-only keeps the clusters */
        node->unlinked = freeing;
        node_evict(node, &parent);
        if (freeing) metadata_flush(filesystem);
    }
    sleep_lock_release(&filesystem->lock);
    if (parent) vnode_release(&parent->vnode);
}

static int64_t exfat_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    exfat_node_t *node = vn->private;
    sleep_lock_acquire(&node->filesystem->lock);
    int64_t result = 0;
    if (offset < vn->size) {
        if (length > vn->size - offset) length = vn->size - offset;
        uint64_t from_disk = offset < node->valid_data_length ? node->valid_data_length - offset : 0;
        if (from_disk > length) from_disk = length;
        result = from_disk ? node_transfer(node, NULL, offset, buffer, from_disk, 0, 0) : 0;
        if (result == (int64_t)from_disk) {
            zero_bytes((uint8_t *)buffer + from_disk, length - from_disk);
            result = (int64_t)length;
        }
    }
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int64_t write_locked(exfat_node_t *node, const void *buffer, uint64_t offset, uint64_t length) {
    exfat_filesystem_t *filesystem = node->filesystem;
    if (offset + length < offset) return VFS_ERROR_INVALID;
    int result = change_begin(filesystem);
    if (result == 0 && offset + length > node->vnode.size) result = node_reserve(node, offset + length);
    if (result == 0 && offset > node->valid_data_length) {
        result = node_zero_range(node, node->valid_data_length, offset);
        if (result == 0) node->valid_data_length = offset;
    }
    if (result < 0) {
        node_free_from(node, (uint32_t)round_up_clusters(filesystem, node->vnode.size));
        metadata_flush(filesystem);
        return result;
    }
    int64_t written = node_transfer(node, NULL, offset, (void *)buffer, length, 1, node->valid_data_length);
    if (written > 0) {
        uint64_t end = offset + (uint64_t)written;
        if (end > node->valid_data_length) node->valid_data_length = end;
        if (end > node->vnode.size) node->vnode.size = end;
    }
    node_free_from(node, (uint32_t)round_up_clusters(filesystem, node->vnode.size));
    node->vnode.modification_time = linux_realtime_seconds();
    result = node_write_entry(node);
    if (result == 0) result = metadata_flush(filesystem);
    return result < 0 ? result : written;
}

static int64_t exfat_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    exfat_node_t *node = vn->private;
    if (!length) return 0;
    sleep_lock_acquire(&node->filesystem->lock);
    int64_t result = write_locked(node, buffer, offset, length);
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int truncate_locked(exfat_node_t *node, uint64_t size) {
    exfat_filesystem_t *filesystem = node->filesystem;
    if (size > UINT64_MAX - filesystem->cluster_bytes) return VFS_ERROR_INVALID;
    int result = change_begin(filesystem);
    if (result < 0) return result;
    if (size > node->vnode.size) result = node_reserve(node, size);
    else result = node_free_from(node, (uint32_t)round_up_clusters(filesystem, size));
    if (result < 0) return result;
    node->vnode.size = size;
    if (node->valid_data_length > size) node->valid_data_length = size;
    node->vnode.modification_time = linux_realtime_seconds();
    result = node_write_entry(node);
    return result < 0 ? result : metadata_flush(filesystem);
}

static int exfat_truncate(vnode_t *vn, uint64_t size) {
    exfat_node_t *node = vn->private;
    sleep_lock_acquire(&node->filesystem->lock);
    int result = truncate_locked(node, size);
    sleep_lock_release(&node->filesystem->lock);
    return result;
}

static int lookup_locked(exfat_node_t *directory, const char *name, vnode_t **out) {
    uint16_t units[MAXIMUM_NAME_UNITS];
    int length = name_from_utf8(name, units);
    if (length < 0) return length == NAME_TOO_LONG ? VFS_ERROR_NAME_TOO_LONG : VFS_ERROR_NOT_FOUND;
    entry_set_t *set = kmalloc(sizeof(entry_set_t));
    if (!set) return VFS_ERROR_NO_MEMORY;
    int result = directory_find_set(directory, units, (uint32_t)length, set);
    if (result == 0) {
        exfat_node_t *child = node_for_set(directory, set, &result);
        if (child) {
            vnode_retain(&child->vnode);
            *out = &child->vnode;
            result = 0;
        }
    }
    kfree(set);
    return result;
}

static int exfat_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    exfat_node_t *directory = dir->private;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = lookup_locked(directory, name, out);
    sleep_lock_release(&directory->filesystem->lock);
    return result;
}

static int exfat_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry) {
    exfat_node_t *directory = dir->private;
    entry_set_t *set = kmalloc(sizeof(entry_set_t));
    if (!set) return VFS_ERROR_NO_MEMORY;
    sleep_lock_acquire(&directory->filesystem->lock);
    directory_iterator_t iterator;
    iterator_start(&iterator, directory);
    int result;
    while ((result = directory_next_set(&iterator, cursor, set)) == 1) {
        if (!set->name_fits) continue;
        uint64_t offset = *cursor - (uint64_t)set->entry_count * ENTRY_SIZE;
        entry->inode_number = node_inode_number(directory, offset);
        entry->type = (read16(set->raw, FILE_ATTRIBUTES) & ATTRIBUTE_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_REG;
        copy_bytes(entry->name, set->name, VFS_NAME_MAX + 1);
        break;
    }
    sleep_lock_release(&directory->filesystem->lock);
    kfree(set);
    return result;
}

static int create_locked(exfat_node_t *directory, const char *name, uint32_t type, vnode_t **out, entry_set_t *set) {
    exfat_filesystem_t *filesystem = directory->filesystem;
    uint16_t units[MAXIMUM_NAME_UNITS];
    int length = name_from_utf8(name, units);
    if (length < 0) return length == NAME_TOO_LONG ? VFS_ERROR_NAME_TOO_LONG : VFS_ERROR_INVALID;
    int result = directory_find_set(directory, units, (uint32_t)length, set);
    if (result == 0) return VFS_ERROR_EXISTS;
    if (result != VFS_ERROR_NOT_FOUND) return result;
    if ((result = change_begin(filesystem)) < 0) return result;

    exfat_node_t created = { .filesystem = filesystem, .attributes = type == VFS_TYPE_DIR ? ATTRIBUTE_DIRECTORY : ATTRIBUTE_ARCHIVE };
    if (type == VFS_TYPE_DIR) {
        if ((result = node_extend(&created, 1)) == 0) result = zero_cluster(filesystem, created.first_cluster);
        if (result < 0) { node_free_from(&created, 0); return result; }
        created.vnode.size = created.valid_data_length = filesystem->cluster_bytes;
    }
    zero_bytes(set->raw, sizeof(set->raw));
    set->raw[0] = ENTRY_TYPE_FILE;
    write16(set->raw, FILE_ATTRIBUTES, created.attributes);
    file_entry_touch(set->raw, linux_realtime_seconds(), 1);
    set->raw[ENTRY_SIZE] = ENTRY_TYPE_STREAM;
    stream_store(set->raw + ENTRY_SIZE, &created);
    entry_set_name(filesystem, set, units, (uint32_t)length);
    int64_t offset = directory_find_free(directory, set->entry_count);
    if (offset < 0) { node_free_from(&created, 0); metadata_flush(filesystem); return (int)offset; }
    set->offset = (uint64_t)offset;
    if ((result = entry_set_write(directory, set, 1)) < 0) { node_free_from(&created, 0); metadata_flush(filesystem); return result; }
    exfat_node_t *node = node_for_set(directory, set, &result);
    if (!node) return result;
    vnode_retain(&node->vnode);
    *out = &node->vnode;
    return 0;
}

static int exfat_create(vnode_t *dir, const char *name, uint32_t mode, vnode_t **out) {
    exfat_node_t *directory = dir->private;
    uint32_t type = mode & VFS_TYPE_MASK;
    if (type != VFS_TYPE_REG && type != VFS_TYPE_DIR) return VFS_ERROR_NOT_SUPPORTED;
    if (directory->filesystem->read_only) return VFS_ERROR_READ_ONLY;
    entry_set_t *set = kmalloc(sizeof(entry_set_t));
    if (!set) return VFS_ERROR_NO_MEMORY;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = create_locked(directory, name, type, out, set);
    sleep_lock_release(&directory->filesystem->lock);
    kfree(set);
    return result;
}

/* Detaches a node whose entry set is gone; its clusters are freed now or with its last reference. */
static int node_unlink(exfat_node_t *node) {
    node_cache_remove(node);
    node->unlinked = 1;
    node->vnode.link_count = 0;
    if (vnode_in_use(&node->vnode)) return 0;
    exfat_node_t *parent;
    int result = node_evict(node, &parent);
    vnode_release(&parent->vnode);
    return result;
}

static int unlink_locked(exfat_node_t *directory, const char *name, int remove_directory, entry_set_t *set) {
    exfat_filesystem_t *filesystem = directory->filesystem;
    uint16_t units[MAXIMUM_NAME_UNITS];
    int length = name_from_utf8(name, units);
    if (length < 0) return VFS_ERROR_NOT_FOUND;
    int result = directory_find_set(directory, units, (uint32_t)length, set);
    if (result < 0) return result;
    exfat_node_t *child = node_for_set(directory, set, &result);
    if (!child) return result;
    if (remove_directory && child->vnode.type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
    if (!remove_directory && child->vnode.type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
    if (remove_directory) {
        entry_set_t *scratch = kmalloc(sizeof(entry_set_t));
        if (!scratch) return VFS_ERROR_NO_MEMORY;
        int empty = directory_is_empty(child, scratch);
        kfree(scratch);
        if (empty < 0) return empty;
        if (!empty) return VFS_ERROR_NOT_EMPTY;
    }
    if ((result = change_begin(filesystem)) < 0) return result;
    if ((result = entry_set_delete(directory, set->offset, set->entry_count)) < 0) return result;
    result = node_unlink(child);
    int flushed = metadata_flush(filesystem);
    return result < 0 ? result : flushed;
}

static int exfat_unlink(vnode_t *dir, const char *name, int remove_directory) {
    exfat_node_t *directory = dir->private;
    entry_set_t *set = kmalloc(sizeof(entry_set_t));
    if (!set) return VFS_ERROR_NO_MEMORY;
    sleep_lock_acquire(&directory->filesystem->lock);
    int result = unlink_locked(directory, name, remove_directory, set);
    sleep_lock_release(&directory->filesystem->lock);
    kfree(set);
    return result;
}

/* Puts the moved set in place of the target set, or in free slots; the old set is deleted only afterwards. */
static int rename_locked(exfat_node_t *old_directory, const char *old_name, exfat_node_t *new_directory, const char *new_name,
                         entry_set_t *source, entry_set_t *target) {
    exfat_filesystem_t *filesystem = old_directory->filesystem;
    uint16_t old_units[MAXIMUM_NAME_UNITS], new_units[MAXIMUM_NAME_UNITS];
    int old_length = name_from_utf8(old_name, old_units), new_length = name_from_utf8(new_name, new_units);
    if (old_length < 0) return VFS_ERROR_NOT_FOUND;
    if (new_length < 0) return new_length == NAME_TOO_LONG ? VFS_ERROR_NAME_TOO_LONG : VFS_ERROR_INVALID;
    int result = directory_find_set(old_directory, old_units, (uint32_t)old_length, source);
    if (result < 0) return result;
    exfat_node_t *moved = node_for_set(old_directory, source, &result);
    if (!moved) return result;
    if (moved->vnode.type == VFS_TYPE_DIR)
        for (exfat_node_t *ancestor = new_directory; ancestor; ancestor = ancestor->parent)
            if (ancestor == moved) return VFS_ERROR_INVALID;

    exfat_node_t *replaced = NULL;
    result = directory_find_set(new_directory, new_units, (uint32_t)new_length, target);
    if (result == 0) {
        if (!(replaced = node_for_set(new_directory, target, &result))) return result;
        if (replaced != moved) {
            if (moved->vnode.type == VFS_TYPE_DIR && replaced->vnode.type != VFS_TYPE_DIR) return VFS_ERROR_NOT_DIRECTORY;
            if (moved->vnode.type != VFS_TYPE_DIR && replaced->vnode.type == VFS_TYPE_DIR) return VFS_ERROR_IS_DIRECTORY;
            if (replaced->vnode.type == VFS_TYPE_DIR) {
                entry_set_t *scratch = kmalloc(sizeof(entry_set_t));
                if (!scratch) return VFS_ERROR_NO_MEMORY;
                int empty = directory_is_empty(replaced, scratch);
                kfree(scratch);
                if (empty < 0) return empty;
                if (!empty) return VFS_ERROR_NOT_EMPTY;
            }
        }
    } else if (result != VFS_ERROR_NOT_FOUND) {
        return result;
    }
    if ((result = change_begin(filesystem)) < 0) return result;

    uint64_t target_offset = replaced ? target->offset : 0;
    uint32_t target_entry_count = replaced ? target->entry_count : 0;
    copy_bytes(target->raw, source->raw, FILE_AND_STREAM_ENTRIES * ENTRY_SIZE);
    entry_set_name(filesystem, target, new_units, (uint32_t)new_length);
    if (replaced == moved) {
        if (target->entry_count != source->entry_count) return VFS_ERROR_IO;
        target->offset = source->offset;
        return entry_set_write(new_directory, target, 0);
    }
    if (replaced && target->entry_count == target_entry_count) {
        target->offset = target_offset;
        result = entry_set_write(new_directory, target, 0);
    } else {
        int64_t offset = directory_find_free(new_directory, target->entry_count);
        if (offset < 0) return (int)offset;
        target->offset = (uint64_t)offset;
        result = entry_set_write(new_directory, target, 1);
        if (result == 0 && replaced) result = entry_set_delete(new_directory, target_offset, target_entry_count);
    }
    if (result == 0) result = entry_set_delete(old_directory, source->offset, source->entry_count);
    if (result < 0) return result;
    node_cache_remove(moved);
    if (replaced) result = node_unlink(replaced);
    node_place(moved, new_directory, target);
    int flushed = metadata_flush(filesystem);
    return result < 0 ? result : flushed;
}

static int exfat_rename(vnode_t *old_dir, const char *old_name, vnode_t *new_dir, const char *new_name) {
    exfat_node_t *old_directory = old_dir->private, *new_directory = new_dir->private;
    if (old_directory->filesystem != new_directory->filesystem) return VFS_ERROR_CROSS_DEVICE;
    if (old_directory->filesystem->read_only) return VFS_ERROR_READ_ONLY;
    entry_set_t *source = kmalloc(sizeof(entry_set_t)), *target = kmalloc(sizeof(entry_set_t));
    int result = VFS_ERROR_NO_MEMORY;
    if (source && target) {
        sleep_lock_acquire(&old_directory->filesystem->lock);
        result = rename_locked(old_directory, old_name, new_directory, new_name, source, target);
        sleep_lock_release(&old_directory->filesystem->lock);
    }
    kfree(source);
    kfree(target);
    return result;
}

/* Writes the cached metadata, flushes the device and only then clears VolumeDirty. */
static int exfat_sync(vnode_t *vn) {
    exfat_filesystem_t *filesystem = ((exfat_node_t *)vn->private)->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    int result = metadata_flush(filesystem);
    if (result == 0 && block_flush(filesystem->device) < 0) result = VFS_ERROR_IO;
    if (result == 0 && filesystem->volume_dirty && !filesystem->read_only) {
        result = volume_flags_write(filesystem, read16(filesystem->boot_sector, BOOT_VOLUME_FLAGS) & ~VOLUME_FLAG_DIRTY);
        if (result == 0) filesystem->volume_dirty = 0;
    }
    sleep_lock_release(&filesystem->lock);
    return result;
}

static vnode_ops_t exfat_ops = {
    .release = exfat_release, .read = exfat_read, .write = exfat_write, .lookup = exfat_lookup,
    .readdir = exfat_readdir, .create = exfat_create, .unlink = exfat_unlink, .rename = exfat_rename,
    .truncate = exfat_truncate, .sync = exfat_sync, .page = page_cache_shared_page, .read_page = page_cache_read_page,
};

/* ── Mount ───────────────────────────────────────────────────────────── */

static uint32_t boot_region_checksum(const uint8_t *region, uint32_t sector_size) {
    uint32_t checksum = 0;
    for (uint64_t index = 0; index < (uint64_t)BOOT_CHECKSUM_SECTOR * sector_size; index++)
        if (index != BOOT_VOLUME_FLAGS && index != BOOT_VOLUME_FLAGS + 1 && index != BOOT_PERCENT_IN_USE)
            checksum = checksum32_add(checksum, region[index]);
    return checksum;
}

/* Checks one boot region (sectors 0-11): every field the driver relies on, then the region checksum. */
static int boot_region_valid(const uint8_t *region, const block_device_t *device, uint32_t sector_shift) {
    if (region[0] != BOOT_JUMP_FIRST || region[1] != BOOT_JUMP_SECOND || region[2] != BOOT_JUMP_THIRD ||
        !bytes_equal(region + BOOT_NAME_OFFSET, BOOT_NAME, BOOT_NAME_LENGTH) || read16(region, BOOT_SIGNATURE_OFFSET) != BOOT_SIGNATURE)
        return 0;
    for (uint32_t index = BOOT_MUST_BE_ZERO_OFFSET; index < BOOT_MUST_BE_ZERO_END; index++) if (region[index]) return 0;
    uint32_t cluster_sector_shift = region[BOOT_SECTORS_PER_CLUSTER_SHIFT], fat_count = region[BOOT_NUMBER_OF_FATS];
    uint64_t volume_length = read64(region, BOOT_VOLUME_LENGTH);
    uint64_t fat_offset = read32(region, BOOT_FAT_OFFSET), fat_length = read32(region, BOOT_FAT_LENGTH);
    uint64_t heap_offset = read32(region, BOOT_CLUSTER_HEAP_OFFSET), cluster_count = read32(region, BOOT_CLUSTER_COUNT);
    uint64_t root_cluster = read32(region, BOOT_ROOT_CLUSTER);
    if (region[BOOT_BYTES_PER_SECTOR_SHIFT] != sector_shift || sector_shift + cluster_sector_shift > MAXIMUM_CLUSTER_SHIFT ||
        (fat_count != 1 && fat_count != 2) || volume_length > device->sector_count || fat_offset < MINIMUM_FAT_OFFSET ||
        !cluster_count || cluster_count > MAXIMUM_CLUSTER_COUNT ||
        (fat_length << sector_shift) < (cluster_count + FIRST_CLUSTER) * FAT_ENTRY_SIZE ||
        fat_offset + fat_length * fat_count > heap_offset || heap_offset + (cluster_count << cluster_sector_shift) > volume_length ||
        root_cluster < FIRST_CLUSTER || root_cluster >= cluster_count + FIRST_CLUSTER)
        return 0;
    uint32_t checksum = boot_region_checksum(region, 1u << sector_shift);
    const uint8_t *checksum_sector = region + ((uint64_t)BOOT_CHECKSUM_SECTOR << sector_shift);
    for (uint32_t offset = 0; offset < (1u << sector_shift); offset += sizeof(uint32_t))
        if (read32(checksum_sector, offset) != checksum) return 0;
    return 1;
}

static void filesystem_destroy(exfat_filesystem_t *filesystem) {
    kfree(filesystem->boot_sector);
    kfree(filesystem->bitmap_clusters);
    kfree(filesystem->upcase_table);
    kfree(filesystem->upcase_segments);
    for (int slot = 0; slot < SLOT_TOTAL; slot++) kfree(filesystem->slots[slot].data);
    kfree(filesystem->data_sector);
    kfree(filesystem->directory_sector);
    kfree(filesystem);
}

/* Finds the allocation bitmap of the active FAT and the up-case table among the root directory's critical entries. */
static int root_find_metadata(exfat_node_t *root, uint32_t active_fat, uint8_t *bitmap_entry, uint8_t *upcase_entry) {
    directory_iterator_t iterator;
    iterator_start(&iterator, root);
    int found_bitmap = 0, found_upcase = 0;
    for (uint64_t offset = 0; offset + ENTRY_SIZE <= root->vnode.size; offset += ENTRY_SIZE) {
        const uint8_t *entry;
        int result = iterator_entry(&iterator, offset, &entry);
        if (result < 0) return result;
        if (entry[0] == ENTRY_TYPE_END) break;
        if (entry[0] == ENTRY_TYPE_BITMAP && !found_bitmap && (entry[BITMAP_FLAGS] & BITMAP_FLAG_SECOND_FAT) == active_fat) {
            copy_bytes(bitmap_entry, entry, ENTRY_SIZE);
            found_bitmap = 1;
        } else if (entry[0] == ENTRY_TYPE_UPCASE && !found_upcase) {
            copy_bytes(upcase_entry, entry, ENTRY_SIZE);
            found_upcase = 1;
        }
    }
    return found_bitmap && found_upcase ? 0 : VFS_ERROR_IO;
}

static int bitmap_load(exfat_filesystem_t *filesystem, const uint8_t *entry) {
    uint64_t length = read64(entry, ALLOCATION_DATA_LENGTH);
    uint32_t cluster = read32(entry, ALLOCATION_FIRST_CLUSTER);
    uint64_t clusters = round_up_clusters(filesystem, length);
    if (length < ((uint64_t)filesystem->cluster_count + BITS_PER_BYTE - 1) / BITS_PER_BYTE || clusters > filesystem->cluster_count)
        return VFS_ERROR_IO;
    filesystem->bitmap_clusters = kmalloc(clusters * sizeof(uint32_t));
    if (!filesystem->bitmap_clusters) return VFS_ERROR_NO_MEMORY;
    for (uint64_t index = 0; index < clusters; index++) {
        if (!cluster_valid(filesystem, cluster)) return VFS_ERROR_IO;
        filesystem->bitmap_clusters[index] = cluster;
        int result = index + 1 < clusters ? fat_get(filesystem, cluster, &cluster) : 0;
        if (result < 0) return result;
    }
    filesystem->bitmap_cluster_total = (uint32_t)clusters;
    return 0;
}

/* Splits the compressed up-case table (0xFFFF + count = identity run) into segments for binary search. */
static int upcase_build_segments(exfat_filesystem_t *filesystem, uint32_t table_entries) {
    filesystem->upcase_segments = kmalloc(table_entries * sizeof(upcase_segment_t));
    if (!filesystem->upcase_segments) return VFS_ERROR_NO_MEMORY;
    const uint16_t *table = filesystem->upcase_table;
    uint32_t character = 0, index = 0, segments = 0;
    while (index < table_entries && character < UPCASE_CHARACTERS) {
        upcase_segment_t *segment = &filesystem->upcase_segments[segments];
        segment->first_character = character;
        if (table[index] == UPCASE_IDENTITY_MARK && index + 1 < table_entries) {
            segment->length = table[index + 1];
            segment->table_index = UPCASE_SEGMENT_IDENTITY;
            index += 2;
        } else {
            uint32_t start = index;
            while (index < table_entries && !(table[index] == UPCASE_IDENTITY_MARK && index + 1 < table_entries)) index++;
            segment->length = index - start;
            segment->table_index = start;
        }
        if (segment->length > UPCASE_CHARACTERS - character) segment->length = UPCASE_CHARACTERS - character;
        character += segment->length;
        if (segment->length) segments++;
    }
    filesystem->upcase_segment_total = segments;
    return 0;
}

static int upcase_load(exfat_filesystem_t *filesystem, const uint8_t *entry) {
    uint64_t length = read64(entry, ALLOCATION_DATA_LENGTH);
    if (length < sizeof(uint16_t) || length > UPCASE_MAXIMUM_BYTES || length % sizeof(uint16_t)) return VFS_ERROR_IO;
    exfat_node_t table_node = { .filesystem = filesystem, .first_cluster = read32(entry, ALLOCATION_FIRST_CLUSTER),
                                .cluster_total = (uint32_t)round_up_clusters(filesystem, length) };
    uint8_t *raw = kmalloc(length);
    if (!raw) return VFS_ERROR_NO_MEMORY;
    filesystem->upcase_table = (uint16_t *)raw;
    if (node_transfer(&table_node, NULL, 0, raw, length, 0, 0) != (int64_t)length) return VFS_ERROR_IO;
    uint32_t checksum = 0;
    for (uint64_t index = 0; index < length; index++) checksum = checksum32_add(checksum, raw[index]);
    if (checksum != read32(entry, UPCASE_TABLE_CHECKSUM)) return VFS_ERROR_IO;
    for (uint64_t index = 0; index < length / sizeof(uint16_t); index++)
        filesystem->upcase_table[index] = read16(raw, (uint32_t)(index * sizeof(uint16_t)));
    return upcase_build_segments(filesystem, (uint32_t)(length / sizeof(uint16_t)));
}

/* Walks the root chain to size the root directory; a chain longer than the volume is cyclic. */
static int root_measure(exfat_node_t *root) {
    exfat_filesystem_t *filesystem = root->filesystem;
    uint32_t cluster = root->first_cluster;
    for (uint32_t total = 1; total <= filesystem->cluster_count; total++) {
        uint32_t next;
        int result = fat_get(filesystem, cluster, &next);
        if (result < 0) return result;
        if (next == FAT_END_OF_CHAIN) {
            root->cluster_total = total;
            root->vnode.size = root->valid_data_length = (uint64_t)total << filesystem->cluster_shift;
            return 0;
        }
        if (!cluster_valid(filesystem, next)) return VFS_ERROR_IO;
        cluster = next;
    }
    return VFS_ERROR_IO;
}

/* Reads boot sectors 0-11 (or the backup copy) and fills the geometry; returns 1 for main, 2 for backup, 0 when invalid. */
static int filesystem_read_geometry(exfat_filesystem_t *filesystem, block_device_t *device) {
    uint8_t *region = kmalloc((uint64_t)BOOT_REGION_SECTORS << filesystem->sector_shift);
    if (!region) return 0;
    int found = 0;
    if (block_read(device, 0, BOOT_REGION_SECTORS, region) == 0 && boot_region_valid(region, device, filesystem->sector_shift)) found = 1;
    else if (block_read(device, BACKUP_BOOT_REGION_SECTOR, BOOT_REGION_SECTORS, region) == 0 &&
             boot_region_valid(region, device, filesystem->sector_shift)) found = 2;
    if (found) {
        filesystem->boot_sector = kmalloc(filesystem->sector_size);
        if (!filesystem->boot_sector) found = 0;
    }
    if (found) {
        copy_bytes(filesystem->boot_sector, region, filesystem->sector_size);
        uint16_t flags = read16(region, BOOT_VOLUME_FLAGS);
        uint32_t active_fat = region[BOOT_NUMBER_OF_FATS] == 2 ? (flags & VOLUME_FLAG_ACTIVE_FAT) : 0;
        filesystem->cluster_shift = filesystem->sector_shift + region[BOOT_SECTORS_PER_CLUSTER_SHIFT];
        filesystem->cluster_bytes = 1u << filesystem->cluster_shift;
        filesystem->fat_sector = read32(region, BOOT_FAT_OFFSET) + (uint64_t)active_fat * read32(region, BOOT_FAT_LENGTH);
        filesystem->cluster_heap_sector = read32(region, BOOT_CLUSTER_HEAP_OFFSET);
        filesystem->cluster_count = read32(region, BOOT_CLUSTER_COUNT);
        filesystem->volume_dirty = (flags & VOLUME_FLAG_DIRTY) != 0;
        filesystem->read_only = found == 2 || (flags & (VOLUME_FLAG_DIRTY | VOLUME_FLAG_MEDIA_FAILURE)) || !device->write;
    }
    kfree(region);
    return found;
}

static void mount_log(const block_device_t *device, const char *message) {
    serial_puts("[exFAT] ");
    serial_puts(device->name);
    serial_puts(message);
}

vnode_t *exfat_mount(block_device_t *device) {
    uint32_t sector_shift = MINIMUM_SECTOR_SHIFT;
    while (sector_shift < MAXIMUM_SECTOR_SHIFT && (1u << sector_shift) != device->sector_size) sector_shift++;
    if ((1u << sector_shift) != device->sector_size) return NULL;
    exfat_filesystem_t *filesystem = kmalloc(sizeof(exfat_filesystem_t));
    exfat_node_t *root = kmalloc(sizeof(exfat_node_t));
    if (!filesystem || !root) { kfree(filesystem); kfree(root); return NULL; }
    *filesystem = (exfat_filesystem_t){0};
    *root = (exfat_node_t){0};
    filesystem->device = device;
    filesystem->sector_size = device->sector_size;
    filesystem->sector_shift = sector_shift;
    int geometry = filesystem_read_geometry(filesystem, device);
    uint32_t root_cluster = 0, active_fat = 0;
    if (geometry) {
        root_cluster = read32(filesystem->boot_sector, BOOT_ROOT_CLUSTER);
        if (filesystem->boot_sector[BOOT_NUMBER_OF_FATS] == 2)
            active_fat = read16(filesystem->boot_sector, BOOT_VOLUME_FLAGS) & VOLUME_FLAG_ACTIVE_FAT;
    }
    for (int slot = 0; slot < SLOT_TOTAL; slot++) filesystem->slots[slot].data = kmalloc(filesystem->sector_size);
    filesystem->data_sector = kmalloc(filesystem->sector_size);
    filesystem->directory_sector = kmalloc(filesystem->sector_size);
    root->vnode = (vnode_t){ .type = VFS_TYPE_DIR, .permissions = 0755, .link_count = 1, .inode_number = ROOT_INODE,
                             .flags = VNODE_FLAG_CASE_INSENSITIVE, .ops = &exfat_ops, .private = root };
    root->filesystem = filesystem;
    root->first_cluster = root_cluster;
    uint8_t bitmap_entry[ENTRY_SIZE], upcase_entry[ENTRY_SIZE];
    int valid = geometry && filesystem->slots[SLOT_FAT].data && filesystem->slots[SLOT_BITMAP].data && filesystem->data_sector &&
                filesystem->directory_sector && root_measure(root) == 0 &&
                root_find_metadata(root, active_fat, bitmap_entry, upcase_entry) == 0 &&
                bitmap_load(filesystem, bitmap_entry) == 0 && upcase_load(filesystem, upcase_entry) == 0;
    if (!valid) {
        if (geometry) mount_log(device, ": damaged exFAT metadata, not mounted\n");
        filesystem_destroy(filesystem);
        kfree(root);
        return NULL;
    }
    serial_puts("[exFAT] exFAT volume on ");
    serial_puts(device->name);
    serial_puts(filesystem->read_only ? " (read-only)\n" : "\n");
    if (geometry == 2) mount_log(device, ": main boot region damaged, using the backup\n");
    if (filesystem->volume_dirty) mount_log(device, ": volume was not cleanly unmounted, run fsck.exfat; mounted read-only\n");
    return &root->vnode;
}
