#include "ntfs.h"
#include "lib/sleep_lock.h"
#include "platform/serial.h"
#include "mm/heap.h"
#include "page_cache.h"
#include <stddef.h>

/* Read-only NTFS 3.x; layouts follow the Linux-NTFS project's "NTFS Documentation" and ntfs-3g's layout.h. */

#define BOOT_OEM_OFFSET                3
#define BOOT_OEM                       "NTFS    "
#define BOOT_OEM_LENGTH                8
#define BOOT_BYTES_PER_SECTOR          11
#define BOOT_SECTORS_PER_CLUSTER       13
#define BOOT_TOTAL_SECTORS             40
#define BOOT_MFT_LCN                   48
#define BOOT_CLUSTERS_PER_MFT_RECORD   64
#define BOOT_CLUSTERS_PER_INDEX_RECORD 68
#define BOOT_SIGNATURE_OFFSET          510
#define BOOT_SIGNATURE                 0xAA55
#define BOOT_SECTOR_MINIMUM            512
#define SECTORS_PER_CLUSTER_DIRECT_MAXIMUM 0x80
#define SECTORS_PER_CLUSTER_SHIFT_MAXIMUM  12     /* 0xF4: 4096 sectors, the largest value Linux ntfs3 accepts */
#define BYTES_PER_SECTOR_MINIMUM       256
#define BYTES_PER_SECTOR_MAXIMUM       4096
#define CLUSTER_SIZE_MAXIMUM           (2u * 1024 * 1024)
#define RECORD_SIZE_MINIMUM            512
#define RECORD_SIZE_MAXIMUM            65536
#define FIXUP_STRIDE                   512

#define MULTI_SECTOR_UPDATE_OFFSET     4
#define MULTI_SECTOR_UPDATE_COUNT      6
#define MULTI_SECTOR_HEADER_MINIMUM    8

#define RECORD_MAGIC                   "FILE"
#define RECORD_LINK_COUNT              18
#define RECORD_FIRST_ATTRIBUTE         20
#define RECORD_FLAGS                   22
#define RECORD_BYTES_IN_USE            24
#define RECORD_BASE_REFERENCE          32
#define RECORD_HEADER_MINIMUM          48
#define RECORD_FLAG_IN_USE             0x0001
#define RECORD_FLAG_DIRECTORY          0x0002
#define REFERENCE_RECORD_MASK          0x0000FFFFFFFFFFFFULL
#define MFT_RECORD_NUMBER              0
#define ROOT_RECORD_NUMBER             5
#define UPCASE_RECORD_NUMBER           10
#define MFT_MINIMUM_RECORDS            16

#define ATTRIBUTE_TYPE                 0
#define ATTRIBUTE_LENGTH               4
#define ATTRIBUTE_NON_RESIDENT         8
#define ATTRIBUTE_NAME_LENGTH          9
#define ATTRIBUTE_NAME_OFFSET          10
#define ATTRIBUTE_FLAGS                12
#define ATTRIBUTE_INSTANCE             14
#define ATTRIBUTE_VALUE_LENGTH         16
#define ATTRIBUTE_VALUE_OFFSET         20
#define ATTRIBUTE_RESIDENT_HEADER      24
#define ATTRIBUTE_LOWEST_VCN           16
#define ATTRIBUTE_RUNLIST_OFFSET       32
#define ATTRIBUTE_DATA_SIZE            48
#define ATTRIBUTE_INITIALIZED_SIZE     56
#define ATTRIBUTE_NON_RESIDENT_HEADER  64
#define ATTRIBUTE_END                  0xFFFFFFFFu
#define ATTRIBUTE_ALIGNMENT            8
#define ATTRIBUTE_FLAG_COMPRESSED      0x0001
#define ATTRIBUTE_FLAG_ENCRYPTED       0x4000

#define TYPE_STANDARD_INFORMATION      0x10
#define TYPE_ATTRIBUTE_LIST            0x20
#define TYPE_FILE_NAME                 0x30
#define TYPE_DATA                      0x80
#define TYPE_INDEX_ROOT                0x90
#define TYPE_INDEX_ALLOCATION          0xA0
#define TYPE_BITMAP                    0xB0

#define STANDARD_MODIFICATION_TIME     8
#define STANDARD_FILE_ATTRIBUTES       32
#define STANDARD_MINIMUM_LENGTH        36
#define FILE_ATTRIBUTE_COMPRESSED      0x0800
#define FILE_ATTRIBUTE_ENCRYPTED       0x4000
#define FILE_ATTRIBUTE_DIRECTORY_INDEX 0x10000000u
#define NT_TICKS_PER_SECOND            10000000LL
#define NT_TO_UNIX_EPOCH_SECONDS       11644473600LL

#define LIST_ENTRY_TYPE                0
#define LIST_ENTRY_LENGTH              4
#define LIST_ENTRY_NAME_LENGTH         6
#define LIST_ENTRY_NAME_OFFSET         7
#define LIST_ENTRY_REFERENCE           16
#define LIST_ENTRY_INSTANCE            24
#define LIST_ENTRY_MINIMUM             26
#define ATTRIBUTE_LIST_MAXIMUM_BYTES   (256u * 1024)

#define RUN_HEADER_LENGTH_MASK         0x0F
#define RUN_HEADER_OFFSET_SHIFT        4
#define RUN_FIELD_MAXIMUM_BYTES        8
#define STREAM_RUNS_MAXIMUM            65536
#define STREAM_RUNS_INITIAL            16
#define STREAM_EXTENTS_MAXIMUM         4096
#define READ_SECTORS_MAXIMUM           2048

#define INDEX_ROOT_INDEXED_TYPE        0
#define INDEX_ROOT_COLLATION           4
#define INDEX_ROOT_BLOCK_SIZE          8
#define INDEX_ROOT_HEADER              16
#define COLLATION_FILE_NAME            1
#define INDEX_HEADER_ENTRIES_OFFSET    0
#define INDEX_HEADER_INDEX_LENGTH      4
#define INDEX_HEADER_ALLOCATED_SIZE    8
#define INDEX_HEADER_SIZE              16
#define INDEX_BLOCK_MAGIC              "INDX"
#define INDEX_BLOCK_VCN                16
#define INDEX_BLOCK_HEADER             24
#define INDEX_ENTRY_REFERENCE          0
#define INDEX_ENTRY_LENGTH             8
#define INDEX_ENTRY_KEY_LENGTH         10
#define INDEX_ENTRY_FLAGS              12
#define INDEX_ENTRY_KEY                16
#define INDEX_ENTRY_FLAG_SUBNODE       0x01
#define INDEX_ENTRY_FLAG_LAST          0x02
#define INDEX_SUBNODE_VCN_SIZE         8
#define INDEX_TREE_DEPTH_MAXIMUM       32
#define INDEX_VCN_SHIFT_SMALL_BLOCKS   9
#define INDEX_BITMAP_MAXIMUM_BYTES     (1024u * 1024)

#define FILE_NAME_ATTRIBUTES           56
#define FILE_NAME_LENGTH               64
#define FILE_NAME_NAMESPACE            65
#define FILE_NAME_CHARACTERS           66
#define FILE_NAME_NAMESPACE_DOS        2
#define NAME_UNITS_MAXIMUM             255

#define UPCASE_ENTRIES                 65536
#define UNICODE_REPLACEMENT            0xFFFD
#define SURROGATE_HIGH_FIRST           0xD800
#define SURROGATE_LOW_FIRST            0xDC00
#define SURROGATE_LAST                 0xDFFF
#define SURROGATE_BASE                 0x10000
#define SURROGATE_BITS                 10
#define SURROGATE_MASK                 0x3FF
#define UNICODE_MAXIMUM                0x10FFFF
#define VNODE_CACHE_BUCKETS            64
#define DIRECTORY_PERMISSIONS          0555
#define FILE_PERMISSIONS               0555

typedef struct ntfs_run {
    uint64_t vcn;
    uint64_t lcn;
    uint64_t length;
    int      sparse;
} ntfs_run_t;

/* One attribute's data: a resident copy or the runlist of every extent. */
typedef struct ntfs_stream {
    int         found;
    int         resident;
    uint8_t    *resident_data;
    uint64_t    data_size;
    uint64_t    initialized_size;
    uint16_t    flags;
    ntfs_run_t *runs;
    uint32_t    run_count;
    uint32_t    run_capacity;
    uint64_t    mapped_clusters;
} ntfs_stream_t;

typedef struct ntfs_filesystem {
    block_device_t    *device;
    uint32_t           cluster_size;
    uint32_t           cluster_shift;
    uint32_t           record_size;
    uint64_t           total_clusters;
    ntfs_stream_t      mft;
    uint16_t          *upcase;             /* $UpCase table, NULL = ASCII case folding */
    sleep_lock_t       lock;
    struct ntfs_node  *cache[VNODE_CACHE_BUCKETS];
} ntfs_filesystem_t;

typedef struct ntfs_node {
    vnode_t            vnode;
    ntfs_filesystem_t *filesystem;
    int                unsupported;        /* compressed or encrypted: reads fail with EIO */
    struct ntfs_node  *cache_next;
} ntfs_node_t;

typedef struct ntfs_directory {
    uint8_t      *root_value;
    uint32_t      root_length;
    uint32_t      block_size;
    uint32_t      vcn_shift;
    ntfs_stream_t allocation;
} ntfs_directory_t;

static const uint16_t index_name[] = { '$', 'I', '3', '0' };
#define INDEX_NAME_LENGTH (sizeof(index_name) / sizeof(index_name[0]))

static vnode_ops_t ntfs_ops;

static uint16_t read16(const uint8_t *data, uint32_t offset) { return (uint16_t)(data[offset] | data[offset + 1] << 8); }
static uint32_t read32(const uint8_t *data, uint32_t offset) { return read16(data, offset) | (uint32_t)read16(data, offset + 2) << 16; }
static uint64_t read64(const uint8_t *data, uint32_t offset) { return read32(data, offset) | (uint64_t)read32(data, offset + 4) << 32; }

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

static int is_power_of_two(uint64_t value) { return value && !(value & (value - 1)); }

static uint32_t log2_of(uint64_t value) {
    uint32_t shift = 0;
    while (value > 1) { value >>= 1; shift++; }
    return shift;
}

/* ── Multi-sector records (update sequence fixups) ───────────────────── */

static int fixup_apply(uint8_t *record, uint32_t size, const char *magic) {
    if (!bytes_equal(record, magic, 4)) return VFS_ERROR_IO;
    uint32_t update_offset = read16(record, MULTI_SECTOR_UPDATE_OFFSET);
    uint32_t update_count = read16(record, MULTI_SECTOR_UPDATE_COUNT);
    if (update_count != size / FIXUP_STRIDE + 1 || update_offset < MULTI_SECTOR_HEADER_MINIMUM || update_offset % 2 ||
        update_offset + update_count * 2 > size)
        return VFS_ERROR_IO;
    uint16_t sequence = read16(record, update_offset);
    for (uint32_t stride = 1; stride < update_count; stride++) {
        uint32_t position = stride * FIXUP_STRIDE - 2;
        if (read16(record, position) != sequence) return VFS_ERROR_IO;
        record[position] = record[update_offset + stride * 2];
        record[position + 1] = record[update_offset + stride * 2 + 1];
    }
    return 0;
}

/* ── Streams: runlists and byte reads ────────────────────────────────── */

static void stream_free(ntfs_stream_t *stream) {
    kfree(stream->resident_data);
    kfree(stream->runs);
    *stream = (ntfs_stream_t){0};
}

static int stream_append_run(ntfs_stream_t *stream, uint64_t lcn, uint64_t length, int sparse) {
    if (stream->run_count == stream->run_capacity) {
        uint32_t capacity = stream->run_capacity ? stream->run_capacity * 2 : STREAM_RUNS_INITIAL;
        if (capacity > STREAM_RUNS_MAXIMUM) return VFS_ERROR_IO;
        ntfs_run_t *runs = kmalloc(capacity * sizeof(ntfs_run_t));
        if (!runs) return VFS_ERROR_NO_MEMORY;
        copy_bytes(runs, stream->runs, stream->run_count * sizeof(ntfs_run_t));
        kfree(stream->runs);
        stream->runs = runs;
        stream->run_capacity = capacity;
    }
    stream->runs[stream->run_count++] = (ntfs_run_t){ stream->mapped_clusters, lcn, length, sparse };
    stream->mapped_clusters += length;
    return 0;
}

/* Little-endian field of size bytes; signed fields are sign-extended from their top byte. */
static uint64_t run_field(const uint8_t *field, uint32_t size, int is_signed) {
    uint64_t value = 0;
    for (uint32_t index = 0; index < size; index++) value |= (uint64_t)field[index] << (8 * index);
    if (is_signed && size < RUN_FIELD_MAXIMUM_BYTES && (field[size - 1] & 0x80)) value |= ~0ULL << (8 * size);
    return value;
}

static int stream_decode_runlist(ntfs_filesystem_t *filesystem, ntfs_stream_t *stream, const uint8_t *attribute,
                                 uint32_t attribute_length) {
    uint32_t position = read16(attribute, ATTRIBUTE_RUNLIST_OFFSET);
    uint64_t lcn = 0;
    while (position < attribute_length && attribute[position]) {
        uint32_t length_size = attribute[position] & RUN_HEADER_LENGTH_MASK;
        uint32_t offset_size = attribute[position] >> RUN_HEADER_OFFSET_SHIFT;
        if (!length_size || length_size > RUN_FIELD_MAXIMUM_BYTES || offset_size > RUN_FIELD_MAXIMUM_BYTES ||
            position + 1 + length_size + offset_size > attribute_length)
            return VFS_ERROR_IO;
        uint64_t length = run_field(attribute + position + 1, length_size, 0);
        if (!length || length > filesystem->total_clusters) return VFS_ERROR_IO;
        int sparse = offset_size == 0;
        if (!sparse) {
            lcn += run_field(attribute + position + 1 + length_size, offset_size, 1);
            if (lcn >= filesystem->total_clusters || length > filesystem->total_clusters - lcn) return VFS_ERROR_IO;
        }
        int result = stream_append_run(stream, sparse ? 0 : lcn, length, sparse);
        if (result < 0) return result;
        position += 1 + length_size + offset_size;
    }
    return 0;
}

static int stream_add_attribute(ntfs_filesystem_t *filesystem, ntfs_stream_t *stream, const uint8_t *attribute) {
    uint32_t attribute_length = read32(attribute, ATTRIBUTE_LENGTH);
    if (!attribute[ATTRIBUTE_NON_RESIDENT]) {
        if (stream->found) return VFS_ERROR_IO;
        uint32_t value_length = read32(attribute, ATTRIBUTE_VALUE_LENGTH);
        stream->resident_data = kmalloc(value_length ? value_length : 1);
        if (!stream->resident_data) return VFS_ERROR_NO_MEMORY;
        copy_bytes(stream->resident_data, attribute + read16(attribute, ATTRIBUTE_VALUE_OFFSET), value_length);
        stream->found = stream->resident = 1;
        stream->data_size = stream->initialized_size = value_length;
        stream->flags = read16(attribute, ATTRIBUTE_FLAGS);
        return 0;
    }
    if (stream->resident || read64(attribute, ATTRIBUTE_LOWEST_VCN) != stream->mapped_clusters) return VFS_ERROR_IO;
    if (!stream->found) {
        stream->found = 1;
        stream->data_size = read64(attribute, ATTRIBUTE_DATA_SIZE);
        stream->initialized_size = read64(attribute, ATTRIBUTE_INITIALIZED_SIZE);
        stream->flags = read16(attribute, ATTRIBUTE_FLAGS);
        if (stream->initialized_size > stream->data_size) stream->initialized_size = stream->data_size;
    }
    return stream_decode_runlist(filesystem, stream, attribute, attribute_length);
}

static const ntfs_run_t *stream_find_run(const ntfs_stream_t *stream, uint64_t vcn) {
    uint32_t low = 0, high = stream->run_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        const ntfs_run_t *run = &stream->runs[middle];
        if (vcn < run->vcn) high = middle;
        else if (vcn >= run->vcn + run->length) low = middle + 1;
        else return run;
    }
    return NULL;
}

/* Reads bytes [offset, offset + length) of a stream; bytes past the initialized size and sparse runs read as zeros. */
static int stream_read_bytes(ntfs_filesystem_t *filesystem, const ntfs_stream_t *stream, uint64_t offset, uint64_t length,
                             void *destination) {
    if (offset > stream->data_size || length > stream->data_size - offset) return VFS_ERROR_IO;
    if (stream->resident) { copy_bytes(destination, stream->resident_data + offset, length); return 0; }
    block_device_t *device = filesystem->device;
    uint32_t sector_size = device->sector_size;
    uint8_t *sector = NULL;
    uint8_t *output = destination;
    int result = 0;
    while (length) {
        uint64_t chunk = length;
        if (offset >= stream->initialized_size) { zero_bytes(output, chunk); break; }
        if (chunk > stream->initialized_size - offset) chunk = stream->initialized_size - offset;
        const ntfs_run_t *run = stream_find_run(stream, offset >> filesystem->cluster_shift);
        if (!run) { result = VFS_ERROR_IO; break; }
        uint64_t run_end = (run->vcn + run->length) << filesystem->cluster_shift;
        if (chunk > run_end - offset) chunk = run_end - offset;
        if (run->sparse) {
            zero_bytes(output, chunk);
        } else {
            uint64_t byte_address = (run->lcn << filesystem->cluster_shift) + (offset - (run->vcn << filesystem->cluster_shift));
            uint64_t in_sector = byte_address % sector_size;
            if (!in_sector && chunk >= sector_size) {
                uint64_t sectors = chunk / sector_size;
                if (sectors > READ_SECTORS_MAXIMUM) sectors = READ_SECTORS_MAXIMUM;
                if (block_read(device, byte_address / sector_size, (uint32_t)sectors, output) < 0) { result = VFS_ERROR_IO; break; }
                chunk = sectors * sector_size;
            } else {
                if (!sector && !(sector = kmalloc(sector_size))) { result = VFS_ERROR_NO_MEMORY; break; }
                if (block_read(device, byte_address / sector_size, 1, sector) < 0) { result = VFS_ERROR_IO; break; }
                if (chunk > sector_size - in_sector) chunk = sector_size - in_sector;
                copy_bytes(output, sector + in_sector, chunk);
            }
        }
        output += chunk;
        offset += chunk;
        length -= chunk;
    }
    kfree(sector);
    return result;
}

/* ── MFT records and attributes ──────────────────────────────────────── */

static int record_read(ntfs_filesystem_t *filesystem, uint64_t record_number, uint8_t *record) {
    uint32_t size = filesystem->record_size;
    if (record_number >= filesystem->mft.data_size / size) return VFS_ERROR_IO;
    if (stream_read_bytes(filesystem, &filesystem->mft, record_number * size, size, record) < 0) return VFS_ERROR_IO;
    if (fixup_apply(record, size, RECORD_MAGIC) < 0) return VFS_ERROR_IO;
    uint32_t first_attribute = read16(record, RECORD_FIRST_ATTRIBUTE);
    uint32_t bytes_in_use = read32(record, RECORD_BYTES_IN_USE);
    if (!(read16(record, RECORD_FLAGS) & RECORD_FLAG_IN_USE) || bytes_in_use > size ||
        first_attribute < RECORD_HEADER_MINIMUM || first_attribute >= bytes_in_use || first_attribute % ATTRIBUTE_ALIGNMENT)
        return VFS_ERROR_IO;
    return 0;
}

/* Returns the next well-formed attribute at *offset and advances it; NULL at the end marker or on corruption. */
static const uint8_t *attribute_next(const uint8_t *record, uint32_t *offset) {
    uint32_t bytes_in_use = read32(record, RECORD_BYTES_IN_USE);
    uint32_t position = *offset;
    if (position + ATTRIBUTE_LENGTH + 4 > bytes_in_use || read32(record, position + ATTRIBUTE_TYPE) == ATTRIBUTE_END) return NULL;
    const uint8_t *attribute = record + position;
    uint32_t length = read32(attribute, ATTRIBUTE_LENGTH);
    if (length < ATTRIBUTE_RESIDENT_HEADER || length % ATTRIBUTE_ALIGNMENT || length > bytes_in_use - position) return NULL;
    if (read16(attribute, ATTRIBUTE_NAME_OFFSET) + attribute[ATTRIBUTE_NAME_LENGTH] * 2u > length) return NULL;
    if (attribute[ATTRIBUTE_NON_RESIDENT]) {
        if (length < ATTRIBUTE_NON_RESIDENT_HEADER || read16(attribute, ATTRIBUTE_RUNLIST_OFFSET) >= length) return NULL;
    } else if ((uint64_t)read16(attribute, ATTRIBUTE_VALUE_OFFSET) + read32(attribute, ATTRIBUTE_VALUE_LENGTH) > length) {
        return NULL;
    }
    *offset = position + length;
    return attribute;
}

static int names_identical(const uint8_t *units, uint32_t count, const uint16_t *name, uint32_t name_length) {
    if (count != name_length) return 0;
    for (uint32_t index = 0; index < count; index++) if (read16(units, index * 2) != name[index]) return 0;
    return 1;
}

static int attribute_matches(const uint8_t *attribute, uint32_t type, const uint16_t *name, uint32_t name_length) {
    return read32(attribute, ATTRIBUTE_TYPE) == type &&
           names_identical(attribute + read16(attribute, ATTRIBUTE_NAME_OFFSET), attribute[ATTRIBUTE_NAME_LENGTH], name, name_length);
}

static const uint8_t *record_find_attribute(const uint8_t *record, uint32_t type, const uint16_t *name, uint32_t name_length) {
    uint32_t offset = read16(record, RECORD_FIRST_ATTRIBUTE);
    for (const uint8_t *attribute; (attribute = attribute_next(record, &offset));)
        if (attribute_matches(attribute, type, name, name_length)) return attribute;
    return NULL;
}

/* Reads the whole $ATTRIBUTE_LIST of a base record into a new buffer. */
static uint8_t *attribute_list_read(ntfs_filesystem_t *filesystem, const uint8_t *list_attribute, uint32_t *list_length) {
    ntfs_stream_t list = {0};
    uint8_t *bytes = NULL;
    if (stream_add_attribute(filesystem, &list, list_attribute) == 0 && list.data_size <= ATTRIBUTE_LIST_MAXIMUM_BYTES &&
        (bytes = kmalloc(list.data_size ? list.data_size : 1)) &&
        stream_read_bytes(filesystem, &list, 0, list.data_size, bytes) < 0) {
        kfree(bytes);
        bytes = NULL;
    }
    *list_length = (uint32_t)list.data_size;
    stream_free(&list);
    return bytes;
}

/* Finds every extent listed in an $ATTRIBUTE_LIST, reading extension records as needed. */
static int stream_load_from_list(ntfs_filesystem_t *filesystem, uint64_t base_number, const uint8_t *base_record,
                                 const uint8_t *list, uint32_t list_length, uint32_t type, const uint16_t *name,
                                 uint32_t name_length, ntfs_stream_t *stream) {
    uint8_t *extension = kmalloc(filesystem->record_size);
    if (!extension) return VFS_ERROR_NO_MEMORY;
    int result = 0;
    uint32_t extents = 0;
    for (uint32_t position = 0; position + LIST_ENTRY_MINIMUM <= list_length && result == 0;) {
        const uint8_t *entry = list + position;
        uint32_t entry_length = read16(entry, LIST_ENTRY_LENGTH);
        if (entry_length < LIST_ENTRY_MINIMUM || entry_length % ATTRIBUTE_ALIGNMENT || entry_length > list_length - position ||
            entry[LIST_ENTRY_NAME_OFFSET] + entry[LIST_ENTRY_NAME_LENGTH] * 2u > entry_length) { result = VFS_ERROR_IO; break; }
        position += entry_length;
        if (read32(entry, LIST_ENTRY_TYPE) != type ||
            !names_identical(entry + entry[LIST_ENTRY_NAME_OFFSET], entry[LIST_ENTRY_NAME_LENGTH], name, name_length))
            continue;
        if (++extents > STREAM_EXTENTS_MAXIMUM) { result = VFS_ERROR_IO; break; }
        uint64_t record_number = read64(entry, LIST_ENTRY_REFERENCE) & REFERENCE_RECORD_MASK;
        const uint8_t *record = base_record;
        if (record_number != base_number) {
            if (record_read(filesystem, record_number, extension) < 0 ||
                (read64(extension, RECORD_BASE_REFERENCE) & REFERENCE_RECORD_MASK) != base_number) { result = VFS_ERROR_IO; break; }
            record = extension;
        }
        const uint8_t *attribute = NULL;
        uint32_t offset = read16(record, RECORD_FIRST_ATTRIBUTE);
        for (const uint8_t *candidate; (candidate = attribute_next(record, &offset));)
            if (attribute_matches(candidate, type, name, name_length) &&
                read16(candidate, ATTRIBUTE_INSTANCE) == read16(entry, LIST_ENTRY_INSTANCE)) { attribute = candidate; break; }
        result = attribute ? stream_add_attribute(filesystem, stream, attribute) : VFS_ERROR_IO;
    }
    kfree(extension);
    return result;
}

/* Loads attribute (type, name) of a base record, following its $ATTRIBUTE_LIST; VFS_ERROR_NOT_FOUND when absent. */
static int stream_load(ntfs_filesystem_t *filesystem, uint64_t record_number, uint32_t type, const uint16_t *name,
                       uint32_t name_length, ntfs_stream_t *stream) {
    *stream = (ntfs_stream_t){0};
    uint8_t *record = kmalloc(filesystem->record_size);
    if (!record) return VFS_ERROR_NO_MEMORY;
    int result = record_read(filesystem, record_number, record);
    const uint8_t *list_attribute = result == 0 ? record_find_attribute(record, TYPE_ATTRIBUTE_LIST, NULL, 0) : NULL;
    if (result == 0 && list_attribute) {
        uint32_t list_length = 0;
        uint8_t *list = attribute_list_read(filesystem, list_attribute, &list_length);
        result = list ? stream_load_from_list(filesystem, record_number, record, list, list_length, type, name, name_length, stream)
                      : VFS_ERROR_IO;
        kfree(list);
    } else if (result == 0) {
        uint32_t offset = read16(record, RECORD_FIRST_ATTRIBUTE);
        for (const uint8_t *attribute; result == 0 && (attribute = attribute_next(record, &offset));)
            if (attribute_matches(attribute, type, name, name_length)) result = stream_add_attribute(filesystem, stream, attribute);
    }
    kfree(record);
    if (result == 0 && !stream->found) result = VFS_ERROR_NOT_FOUND;
    if (result == 0 && !stream->resident && stream->data_size > (stream->mapped_clusters << filesystem->cluster_shift))
        result = VFS_ERROR_IO;
    if (result < 0) stream_free(stream);
    return result;
}

/* ── Names (UTF-16LE on disk, UTF-8 in the VFS) ──────────────────────── */

static uint16_t upcase(const ntfs_filesystem_t *filesystem, uint16_t unit) {
    if (filesystem->upcase) return filesystem->upcase[unit];
    return (unit >= 'a' && unit <= 'z') ? (uint16_t)(unit - ('a' - 'A')) : unit;
}

/* Collation of $FILE_NAME keys ignoring case: negative, zero or positive like strcmp. */
static int names_compare(const ntfs_filesystem_t *filesystem, const uint16_t *name, uint32_t name_length,
                         const uint8_t *units, uint32_t count) {
    uint32_t shorter = name_length < count ? name_length : count;
    for (uint32_t index = 0; index < shorter; index++) {
        uint16_t left = upcase(filesystem, name[index]), right = upcase(filesystem, read16(units, index * 2));
        if (left != right) return left < right ? -1 : 1;
    }
    return (int)name_length - (int)count;
}

/* Returns the UTF-16 unit count, or -1 for invalid UTF-8 or a name over 255 units. */
static int utf8_to_utf16(const char *text, uint16_t *units) {
    const uint8_t *bytes = (const uint8_t *)text;
    int count = 0;
    while (*bytes) {
        uint32_t code_point, extra;
        if (*bytes < 0x80) { code_point = *bytes; extra = 0; }
        else if ((*bytes & 0xE0) == 0xC0) { code_point = *bytes & 0x1F; extra = 1; }
        else if ((*bytes & 0xF0) == 0xE0) { code_point = *bytes & 0x0F; extra = 2; }
        else if ((*bytes & 0xF8) == 0xF0) { code_point = *bytes & 0x07; extra = 3; }
        else return -1;
        bytes++;
        for (uint32_t index = 0; index < extra; index++, bytes++) {
            if ((*bytes & 0xC0) != 0x80) return -1;
            code_point = code_point << 6 | (*bytes & 0x3F);
        }
        if (code_point > UNICODE_MAXIMUM || (code_point >= SURROGATE_HIGH_FIRST && code_point <= SURROGATE_LAST)) return -1;
        if (code_point >= SURROGATE_BASE) {
            if (count + 2 > NAME_UNITS_MAXIMUM) return -1;
            code_point -= SURROGATE_BASE;
            units[count++] = (uint16_t)(SURROGATE_HIGH_FIRST + (code_point >> SURROGATE_BITS));
            units[count++] = (uint16_t)(SURROGATE_LOW_FIRST + (code_point & SURROGATE_MASK));
        } else {
            if (count + 1 > NAME_UNITS_MAXIMUM) return -1;
            units[count++] = (uint16_t)code_point;
        }
    }
    return count;
}

/* Writes a NUL-terminated UTF-8 name; returns 0, or -1 when it would exceed VFS_NAME_MAX bytes. */
static int utf16_to_utf8(const uint8_t *units, uint32_t count, char *text) {
    uint32_t length = 0;
    for (uint32_t index = 0; index < count; index++) {
        uint32_t code_point = read16(units, index * 2);
        if (code_point >= SURROGATE_HIGH_FIRST && code_point < SURROGATE_LOW_FIRST && index + 1 < count &&
            read16(units, (index + 1) * 2) >= SURROGATE_LOW_FIRST && read16(units, (index + 1) * 2) <= SURROGATE_LAST) {
            code_point = SURROGATE_BASE + ((code_point - SURROGATE_HIGH_FIRST) << SURROGATE_BITS) +
                         (read16(units, (index + 1) * 2) - SURROGATE_LOW_FIRST);
            index++;
        } else if (code_point >= SURROGATE_HIGH_FIRST && code_point <= SURROGATE_LAST) {
            code_point = UNICODE_REPLACEMENT;
        }
        uint32_t size = code_point < 0x80 ? 1 : code_point < 0x800 ? 2 : code_point < SURROGATE_BASE ? 3 : 4;
        if (length + size > VFS_NAME_MAX) return -1;
        if (size == 1) { text[length++] = (char)code_point; continue; }
        static const uint8_t lead_bits[] = { 0, 0, 0xC0, 0xE0, 0xF0 };
        for (uint32_t byte = size - 1; byte > 0; byte--) {
            text[length + byte] = (char)(0x80 | (code_point & 0x3F));
            code_point >>= 6;
        }
        text[length] = (char)(lead_bits[size] | code_point);
        length += size;
    }
    text[length] = '\0';
    return 0;
}

/* ── Directory indexes ($INDEX_ROOT + $INDEX_ALLOCATION B+ tree) ─────── */

static void directory_close(ntfs_directory_t *directory) {
    kfree(directory->root_value);
    stream_free(&directory->allocation);
}

static int directory_open(ntfs_filesystem_t *filesystem, uint64_t record_number, ntfs_directory_t *directory) {
    *directory = (ntfs_directory_t){0};
    ntfs_stream_t root;
    int result = stream_load(filesystem, record_number, TYPE_INDEX_ROOT, index_name, INDEX_NAME_LENGTH, &root);
    if (result < 0) return result == VFS_ERROR_NOT_FOUND ? VFS_ERROR_IO : result;
    if (!root.resident || root.data_size < INDEX_ROOT_HEADER + INDEX_HEADER_SIZE ||
        read32(root.resident_data, INDEX_ROOT_INDEXED_TYPE) != TYPE_FILE_NAME ||
        read32(root.resident_data, INDEX_ROOT_COLLATION) != COLLATION_FILE_NAME) {
        stream_free(&root);
        return VFS_ERROR_IO;
    }
    directory->root_value = root.resident_data;
    directory->root_length = (uint32_t)root.data_size;
    root.resident_data = NULL;
    stream_free(&root);
    directory->block_size = read32(directory->root_value, INDEX_ROOT_BLOCK_SIZE);
    if (!is_power_of_two(directory->block_size) || directory->block_size < RECORD_SIZE_MINIMUM ||
        directory->block_size > RECORD_SIZE_MAXIMUM) {
        directory_close(directory);
        return VFS_ERROR_IO;
    }
    directory->vcn_shift = directory->block_size >= filesystem->cluster_size ? filesystem->cluster_shift : INDEX_VCN_SHIFT_SMALL_BLOCKS;
    result = stream_load(filesystem, record_number, TYPE_INDEX_ALLOCATION, index_name, INDEX_NAME_LENGTH, &directory->allocation);
    if (result < 0 && result != VFS_ERROR_NOT_FOUND) { directory_close(directory); return result; }
    return 0;
}

/* Reads the index block at vcn of $INDEX_ALLOCATION into block and checks its fixups and VCN. */
static int directory_read_block(ntfs_filesystem_t *filesystem, const ntfs_directory_t *directory, uint64_t vcn, uint8_t *block) {
    if (!directory->allocation.found || vcn > (directory->allocation.data_size >> directory->vcn_shift)) return VFS_ERROR_IO;
    uint64_t offset = vcn << directory->vcn_shift;
    if (offset + directory->block_size > directory->allocation.data_size) return VFS_ERROR_IO;
    if (stream_read_bytes(filesystem, &directory->allocation, offset, directory->block_size, block) < 0 ||
        fixup_apply(block, directory->block_size, INDEX_BLOCK_MAGIC) < 0 || read64(block, INDEX_BLOCK_VCN) != vcn)
        return VFS_ERROR_IO;
    return 0;
}

/* Validates the index header at header (available bytes follow it); returns the entries' start and end offsets. */
static int index_header_bounds(const uint8_t *header, uint32_t available, uint32_t *first_entry, uint32_t *end) {
    *first_entry = read32(header, INDEX_HEADER_ENTRIES_OFFSET);
    *end = read32(header, INDEX_HEADER_INDEX_LENGTH);
    if (*first_entry < INDEX_HEADER_SIZE || *first_entry % ATTRIBUTE_ALIGNMENT || *end > available || *first_entry >= *end ||
        *end > read32(header, INDEX_HEADER_ALLOCATED_SIZE))
        return VFS_ERROR_IO;
    return 0;
}

/* Validates the entry at offset; returns its length or 0 when it is malformed. */
static uint32_t index_entry_check(const uint8_t *header, uint32_t offset, uint32_t end) {
    if (offset + INDEX_ENTRY_KEY > end) return 0;
    const uint8_t *entry = header + offset;
    uint32_t length = read16(entry, INDEX_ENTRY_LENGTH);
    uint32_t flags = read16(entry, INDEX_ENTRY_FLAGS);
    uint32_t key_length = read16(entry, INDEX_ENTRY_KEY_LENGTH);
    uint32_t subnode_bytes = (flags & INDEX_ENTRY_FLAG_SUBNODE) ? INDEX_SUBNODE_VCN_SIZE : 0;
    if (length < INDEX_ENTRY_KEY + subnode_bytes || length % ATTRIBUTE_ALIGNMENT || length > end - offset) return 0;
    if (flags & INDEX_ENTRY_FLAG_LAST) return length;
    if (key_length < FILE_NAME_CHARACTERS || INDEX_ENTRY_KEY + key_length + subnode_bytes > length ||
        FILE_NAME_CHARACTERS + entry[INDEX_ENTRY_KEY + FILE_NAME_LENGTH] * 2u > key_length)
        return 0;
    return length;
}

static uint64_t index_entry_subnode(const uint8_t *entry) {
    return read64(entry, read16(entry, INDEX_ENTRY_LENGTH) - INDEX_SUBNODE_VCN_SIZE);
}

/* Descends the B+ tree for name; returns the MFT record number or a negative error. */
static int64_t directory_find(ntfs_filesystem_t *filesystem, const ntfs_directory_t *directory, const uint16_t *name,
                              uint32_t name_length) {
    uint8_t *block = NULL;
    const uint8_t *header = directory->root_value + INDEX_ROOT_HEADER;
    uint32_t available = directory->root_length - INDEX_ROOT_HEADER;
    int64_t result = VFS_ERROR_NOT_FOUND;
    for (int depth = 0; depth < INDEX_TREE_DEPTH_MAXIMUM; depth++) {
        uint32_t offset, end, length;
        if (index_header_bounds(header, available, &offset, &end) < 0) { result = VFS_ERROR_IO; break; }
        const uint8_t *descend = NULL;
        for (; (length = index_entry_check(header, offset, end)); offset += length) {
            const uint8_t *entry = header + offset;
            uint32_t flags = read16(entry, INDEX_ENTRY_FLAGS);
            int order = 1;
            if (!(flags & INDEX_ENTRY_FLAG_LAST)) {
                const uint8_t *key = entry + INDEX_ENTRY_KEY;
                order = names_compare(filesystem, name, name_length, key + FILE_NAME_CHARACTERS, key[FILE_NAME_LENGTH]);
                if (order == 0) { result = (int64_t)(read64(entry, INDEX_ENTRY_REFERENCE) & REFERENCE_RECORD_MASK); goto finished; }
            }
            if (order < 0 || (flags & INDEX_ENTRY_FLAG_LAST)) {
                if (flags & INDEX_ENTRY_FLAG_SUBNODE) descend = entry;
                break;
            }
        }
        if (!length) { result = VFS_ERROR_IO; break; }
        if (!descend) break;
        if (!block && !(block = kmalloc(directory->block_size))) { result = VFS_ERROR_NO_MEMORY; break; }
        if (directory_read_block(filesystem, directory, index_entry_subnode(descend), block) < 0) { result = VFS_ERROR_IO; break; }
        header = block + INDEX_BLOCK_HEADER;
        available = directory->block_size - INDEX_BLOCK_HEADER;
    }
finished:
    kfree(block);
    return result;
}

/* ── Vnodes ──────────────────────────────────────────────────────────── */

static int64_t nt_time_to_unix(uint64_t nt_time) {
    return (int64_t)(nt_time / NT_TICKS_PER_SECOND) - NT_TO_UNIX_EPOCH_SECONDS;
}

/* Builds the vnode of a base MFT record; name (UTF-8) is only used for the unsupported-file message. */
static vnode_t *node_get(ntfs_filesystem_t *filesystem, uint64_t record_number, const char *name, struct mount *mount) {
    uint32_t bucket = (uint32_t)(record_number % VNODE_CACHE_BUCKETS);
    for (ntfs_node_t *node = filesystem->cache[bucket]; node; node = node->cache_next)
        if (node->vnode.inode_number == record_number) return &node->vnode;
    uint8_t *record = kmalloc(filesystem->record_size);
    if (!record) return NULL;
    if (record_read(filesystem, record_number, record) < 0 || (read64(record, RECORD_BASE_REFERENCE) & REFERENCE_RECORD_MASK)) {
        kfree(record);
        return NULL;
    }
    int is_directory = read16(record, RECORD_FLAGS) & RECORD_FLAG_DIRECTORY;
    uint32_t link_count = read16(record, RECORD_LINK_COUNT);
    int64_t modification_time = 0;
    int unsupported = 0;
    const uint8_t *standard = record_find_attribute(record, TYPE_STANDARD_INFORMATION, NULL, 0);
    if (standard && !standard[ATTRIBUTE_NON_RESIDENT] && read32(standard, ATTRIBUTE_VALUE_LENGTH) >= STANDARD_MINIMUM_LENGTH) {
        const uint8_t *value = standard + read16(standard, ATTRIBUTE_VALUE_OFFSET);
        modification_time = nt_time_to_unix(read64(value, STANDARD_MODIFICATION_TIME));
        unsupported = (read32(value, STANDARD_FILE_ATTRIBUTES) & (FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_ENCRYPTED)) != 0;
    }
    kfree(record);
    uint64_t size = 0;
    if (!is_directory) {
        ntfs_stream_t data;
        int result = stream_load(filesystem, record_number, TYPE_DATA, NULL, 0, &data);
        if (result < 0 && result != VFS_ERROR_NOT_FOUND) return NULL;
        if (result == 0) {
            size = data.data_size;
            if (data.flags & (ATTRIBUTE_FLAG_COMPRESSED | ATTRIBUTE_FLAG_ENCRYPTED)) unsupported = 1;
            stream_free(&data);
        }
    } else {
        unsupported = 0;   /* a compressed directory only sets the default for new files */
    }
    ntfs_node_t *node = kmalloc(sizeof(ntfs_node_t));
    if (!node) return NULL;
    node->vnode = (vnode_t){
        .type              = is_directory ? VFS_TYPE_DIR : VFS_TYPE_REG,
        .permissions       = is_directory ? DIRECTORY_PERMISSIONS : FILE_PERMISSIONS,
        .link_count        = link_count,
        .size              = size,
        .inode_number      = record_number,
        .modification_time = modification_time,
        .flags             = is_directory ? VNODE_FLAG_CASE_INSENSITIVE : 0,
        .ops               = &ntfs_ops,
        .private           = node,
        .mount             = mount,
    };
    node->filesystem  = filesystem;
    node->unsupported = unsupported;
    node->cache_next  = filesystem->cache[bucket];
    filesystem->cache[bucket] = node;
    if (unsupported && name) {
        serial_puts("[NTFS] ");
        serial_puts(name);
        serial_puts(": compressed and encrypted files are not supported\n");
    }
    return &node->vnode;
}

static int64_t ntfs_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    ntfs_node_t *node = vn->private;
    ntfs_filesystem_t *filesystem = node->filesystem;
    if (node->unsupported) return VFS_ERROR_IO;
    sleep_lock_acquire(&filesystem->lock);
    ntfs_stream_t data;
    int64_t result = stream_load(filesystem, vn->inode_number, TYPE_DATA, NULL, 0, &data);
    if (result == VFS_ERROR_NOT_FOUND) {
        result = 0;
    } else if (result == 0) {
        if (offset < data.data_size) {
            if (length > data.data_size - offset) length = data.data_size - offset;
            result = stream_read_bytes(filesystem, &data, offset, length, buffer) < 0 ? VFS_ERROR_IO : (int64_t)length;
        }
        stream_free(&data);
    }
    sleep_lock_release(&filesystem->lock);
    return result;
}

static int64_t ntfs_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vn; (void)buffer; (void)offset; (void)length;
    return VFS_ERROR_READ_ONLY;
}

static int ntfs_truncate(vnode_t *vn, uint64_t size) {
    (void)vn; (void)size;
    return VFS_ERROR_READ_ONLY;
}

static int ntfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    ntfs_node_t *node = dir->private;
    ntfs_filesystem_t *filesystem = node->filesystem;
    uint16_t units[NAME_UNITS_MAXIMUM];
    int unit_count = utf8_to_utf16(name, units);
    if (unit_count <= 0) return VFS_ERROR_NOT_FOUND;
    sleep_lock_acquire(&filesystem->lock);
    ntfs_directory_t directory;
    int64_t result = directory_open(filesystem, dir->inode_number, &directory);
    if (result == 0) {
        result = directory_find(filesystem, &directory, units, (uint32_t)unit_count);
        directory_close(&directory);
    }
    if (result >= 0) {
        vnode_t *child = node_get(filesystem, (uint64_t)result, name, dir->mount);
        result = child ? 0 : VFS_ERROR_IO;
        if (child) {
            vnode_retain(child);
            *out = child;
        }
    }
    sleep_lock_release(&filesystem->lock);
    return (int)result;
}

/* Hides DOS 8.3 aliases (every file also has a long name), the root's "." entry and the $-prefixed metadata files. */
static int index_entry_visible(const uint8_t *key, int in_root) {
    if (key[FILE_NAME_NAMESPACE] == FILE_NAME_NAMESPACE_DOS) return 0;
    if (!in_root || !key[FILE_NAME_LENGTH]) return 1;
    uint16_t first = read16(key, FILE_NAME_CHARACTERS);
    return first != '$' && !(first == '.' && key[FILE_NAME_LENGTH] == 1);
}

static uint8_t *directory_bitmap_read(ntfs_filesystem_t *filesystem, uint64_t record_number, uint64_t *bitmap_length) {
    ntfs_stream_t bitmap_stream;
    uint8_t *bitmap = NULL;
    *bitmap_length = 0;
    if (stream_load(filesystem, record_number, TYPE_BITMAP, index_name, INDEX_NAME_LENGTH, &bitmap_stream) < 0) return NULL;
    if (bitmap_stream.data_size && bitmap_stream.data_size <= INDEX_BITMAP_MAXIMUM_BYTES &&
        (bitmap = kmalloc(bitmap_stream.data_size))) {
        if (stream_read_bytes(filesystem, &bitmap_stream, 0, bitmap_stream.data_size, bitmap) < 0) { kfree(bitmap); bitmap = NULL; }
        else *bitmap_length = bitmap_stream.data_size;
    }
    stream_free(&bitmap_stream);
    return bitmap;
}

/* Cursor: index node in the high 32 bits (0 = $INDEX_ROOT, n = index block n - 1), next entry offset in the low 32. */
static int directory_next_entry(ntfs_filesystem_t *filesystem, uint64_t record_number, const ntfs_directory_t *directory,
                                uint64_t *cursor, vfs_directory_entry_t *out) {
    uint64_t bitmap_length = 0;
    uint8_t *bitmap = directory->allocation.found ? directory_bitmap_read(filesystem, record_number, &bitmap_length) : NULL;
    uint64_t block_count = directory->allocation.found ? directory->allocation.data_size / directory->block_size : 0;
    uint8_t *block = block_count ? kmalloc(directory->block_size) : NULL;
    int result = (block_count && !block) ? VFS_ERROR_NO_MEMORY : 0;
    uint64_t node_number = *cursor >> 32;
    uint32_t resume_offset = (uint32_t)*cursor;
    for (; result == 0 && node_number <= block_count; node_number++, resume_offset = 0) {
        const uint8_t *header = directory->root_value + INDEX_ROOT_HEADER;
        uint32_t available = directory->root_length - INDEX_ROOT_HEADER;
        if (node_number) {
            uint64_t block_number = node_number - 1;
            if (block_number / 8 >= bitmap_length || !(bitmap[block_number / 8] & (1u << (block_number % 8)))) continue;
            if (directory_read_block(filesystem, directory, (block_number * directory->block_size) >> directory->vcn_shift, block) < 0) {
                result = VFS_ERROR_IO;
                break;
            }
            header = block + INDEX_BLOCK_HEADER;
            available = directory->block_size - INDEX_BLOCK_HEADER;
        }
        uint32_t offset, end, length;
        if (index_header_bounds(header, available, &offset, &end) < 0) { result = VFS_ERROR_IO; break; }
        for (; (length = index_entry_check(header, offset, end)); offset += length) {
            const uint8_t *entry = header + offset;
            if (read16(entry, INDEX_ENTRY_FLAGS) & INDEX_ENTRY_FLAG_LAST) break;
            const uint8_t *key = entry + INDEX_ENTRY_KEY;
            if (offset < resume_offset || !index_entry_visible(key, record_number == ROOT_RECORD_NUMBER) ||
                utf16_to_utf8(key + FILE_NAME_CHARACTERS, key[FILE_NAME_LENGTH], out->name) < 0)
                continue;
            out->inode_number = read64(entry, INDEX_ENTRY_REFERENCE) & REFERENCE_RECORD_MASK;
            out->type = (read32(key, FILE_NAME_ATTRIBUTES) & FILE_ATTRIBUTE_DIRECTORY_INDEX) ? VFS_TYPE_DIR : VFS_TYPE_REG;
            *cursor = node_number << 32 | (offset + length);
            result = 1;
            break;
        }
        if (result == 1) break;
        if (!length) result = VFS_ERROR_IO;
    }
    if (result == 0) *cursor = (block_count + 1) << 32;
    kfree(block);
    kfree(bitmap);
    return result;
}

static int ntfs_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry) {
    ntfs_filesystem_t *filesystem = ((ntfs_node_t *)dir->private)->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    ntfs_directory_t directory;
    int result = directory_open(filesystem, dir->inode_number, &directory);
    if (result == 0) {
        result = directory_next_entry(filesystem, dir->inode_number, &directory, cursor, entry);
        directory_close(&directory);
    }
    sleep_lock_release(&filesystem->lock);
    return result;
}

/* Nodes are rebuilt from the MFT on the next lookup, so an unreferenced one just leaves the cache. */
static void ntfs_release(vnode_t *vn) {
    ntfs_node_t *node = vn->private;
    ntfs_filesystem_t *filesystem = node->filesystem;
    sleep_lock_acquire(&filesystem->lock);
    if (vnode_release_finish(vn)) {
        ntfs_node_t **link = &filesystem->cache[vn->inode_number % VNODE_CACHE_BUCKETS];
        while (*link != node) link = &(*link)->cache_next;
        *link = node->cache_next;
        page_cache_invalidate(vn, 0, UINT64_MAX);
        kfree(node);
    }
    sleep_lock_release(&filesystem->lock);
}

static vnode_ops_t ntfs_ops = {
    .release = ntfs_release, .read = ntfs_read, .write = ntfs_write, .lookup = ntfs_lookup, .readdir = ntfs_readdir, .truncate = ntfs_truncate,
    .read_page = page_cache_read_page,
};

/* ── Mount ───────────────────────────────────────────────────────────── */

/* Decodes a "clusters per record" byte: positive counts clusters, negative n means 2^-n bytes. */
static uint32_t record_size_from_boot(uint8_t encoded, uint32_t cluster_size) {
    int8_t value = (int8_t)encoded;
    uint64_t size = value > 0 ? (uint64_t)value * cluster_size : (value < 0 && -value < 32 ? 1ULL << -value : 0);
    if (!is_power_of_two(size) || size < RECORD_SIZE_MINIMUM || size > RECORD_SIZE_MAXIMUM) return 0;
    return (uint32_t)size;
}

/* Values up to 0x80 count sectors, larger ones n mean 2^(256 - n) sectors; returns 0 for a shift that is out of range. */
static uint64_t sectors_per_cluster_from_boot(uint8_t encoded) {
    if (encoded <= SECTORS_PER_CLUSTER_DIRECT_MAXIMUM) return encoded;
    uint32_t shift = 256u - encoded;
    return shift <= SECTORS_PER_CLUSTER_SHIFT_MAXIMUM ? 1ULL << shift : 0;
}

/* Fills the volume geometry from the boot sector; returns 0 or -1 when any field is out of range. */
static int boot_sector_parse(ntfs_filesystem_t *filesystem, const uint8_t *boot, uint64_t *mft_lcn) {
    block_device_t *device = filesystem->device;
    if (read16(boot, BOOT_SIGNATURE_OFFSET) != BOOT_SIGNATURE || !bytes_equal(boot + BOOT_OEM_OFFSET, BOOT_OEM, BOOT_OEM_LENGTH))
        return -1;
    uint32_t bytes_per_sector = read16(boot, BOOT_BYTES_PER_SECTOR);
    uint64_t sectors_per_cluster = sectors_per_cluster_from_boot(boot[BOOT_SECTORS_PER_CLUSTER]);
    if (!is_power_of_two(bytes_per_sector) || bytes_per_sector < BYTES_PER_SECTOR_MINIMUM || bytes_per_sector > BYTES_PER_SECTOR_MAXIMUM ||
        !is_power_of_two(sectors_per_cluster) || sectors_per_cluster * bytes_per_sector > CLUSTER_SIZE_MAXIMUM)
        return -1;
    filesystem->cluster_size = (uint32_t)(sectors_per_cluster * bytes_per_sector);
    filesystem->cluster_shift = log2_of(filesystem->cluster_size);
    if (filesystem->cluster_size % device->sector_size) return -1;
    uint64_t total_sectors = read64(boot, BOOT_TOTAL_SECTORS);
    uint64_t device_bytes = device->sector_count * device->sector_size;
    if (total_sectors > device_bytes / bytes_per_sector) return -1;
    filesystem->total_clusters = total_sectors * bytes_per_sector / filesystem->cluster_size;
    filesystem->record_size = record_size_from_boot(boot[BOOT_CLUSTERS_PER_MFT_RECORD], filesystem->cluster_size);
    *mft_lcn = read64(boot, BOOT_MFT_LCN);
    if (!filesystem->record_size || !record_size_from_boot(boot[BOOT_CLUSTERS_PER_INDEX_RECORD], filesystem->cluster_size) ||
        *mft_lcn >= filesystem->total_clusters)
        return -1;
    return 0;
}

/* Maps the MFT from record 0: first through its own first extent, then through every extent. */
static int mft_load(ntfs_filesystem_t *filesystem, uint64_t mft_lcn) {
    uint64_t record_clusters = (filesystem->record_size + filesystem->cluster_size - 1) >> filesystem->cluster_shift;
    if (record_clusters > filesystem->total_clusters - mft_lcn) return VFS_ERROR_IO;
    filesystem->mft.found = 1;
    filesystem->mft.data_size = filesystem->mft.initialized_size = filesystem->record_size;
    int result = stream_append_run(&filesystem->mft, mft_lcn, record_clusters, 0);
    uint8_t *record = kmalloc(filesystem->record_size);
    if (result == 0 && !record) result = VFS_ERROR_NO_MEMORY;
    if (result == 0) result = record_read(filesystem, MFT_RECORD_NUMBER, record);
    const uint8_t *first_extent = result == 0 ? record_find_attribute(record, TYPE_DATA, NULL, 0) : NULL;
    ntfs_stream_t mapping = {0};
    if (result == 0) result = first_extent && first_extent[ATTRIBUTE_NON_RESIDENT] ? stream_add_attribute(filesystem, &mapping, first_extent)
                                                                                   : VFS_ERROR_IO;
    kfree(record);
    stream_free(&filesystem->mft);
    if (result < 0) { stream_free(&mapping); return result; }
    filesystem->mft = mapping;
    ntfs_stream_t complete;
    result = stream_load(filesystem, MFT_RECORD_NUMBER, TYPE_DATA, NULL, 0, &complete);
    stream_free(&filesystem->mft);
    if (result < 0) return result;
    filesystem->mft = complete;
    return filesystem->mft.data_size < (uint64_t)MFT_MINIMUM_RECORDS * filesystem->record_size ? VFS_ERROR_IO : 0;
}

/* $UpCase gives Windows' case-insensitive name order; without it names fold ASCII letters only. */
static void upcase_load(ntfs_filesystem_t *filesystem) {
    ntfs_stream_t table;
    if (stream_load(filesystem, UPCASE_RECORD_NUMBER, TYPE_DATA, NULL, 0, &table) < 0) return;
    uint16_t *entries = table.data_size == UPCASE_ENTRIES * sizeof(uint16_t) ? kmalloc(table.data_size) : NULL;
    if (entries && stream_read_bytes(filesystem, &table, 0, table.data_size, entries) == 0) filesystem->upcase = entries;
    else kfree(entries);
    stream_free(&table);
}

static void filesystem_destroy(ntfs_filesystem_t *filesystem) {
    for (int bucket = 0; bucket < VNODE_CACHE_BUCKETS; bucket++)
        for (ntfs_node_t *node = filesystem->cache[bucket], *following; node; node = following) {
            following = node->cache_next;
            kfree(node);
        }
    stream_free(&filesystem->mft);
    kfree(filesystem->upcase);
    kfree(filesystem);
}

vnode_t *ntfs_mount(block_device_t *device) {
    if (device->sector_size < BOOT_SECTOR_MINIMUM) return NULL;
    uint8_t *boot = kmalloc(device->sector_size);
    ntfs_filesystem_t *filesystem = kmalloc(sizeof(ntfs_filesystem_t));
    if (!boot || !filesystem) { kfree(boot); kfree(filesystem); return NULL; }
    *filesystem = (ntfs_filesystem_t){0};
    filesystem->device = device;
    uint64_t mft_lcn = 0;
    int valid = block_read(device, 0, 1, boot) == 0 && boot_sector_parse(filesystem, boot, &mft_lcn) == 0;
    kfree(boot);
    if (!valid) { kfree(filesystem); return NULL; }
    vnode_t *root = NULL;
    if (mft_load(filesystem, mft_lcn) == 0) {
        upcase_load(filesystem);
        root = node_get(filesystem, ROOT_RECORD_NUMBER, NULL, NULL);
    }
    if (!root || root->type != VFS_TYPE_DIR) {
        serial_puts("[NTFS] ");
        serial_puts(device->name);
        serial_puts(": damaged NTFS volume rejected\n");
        filesystem_destroy(filesystem);
        return NULL;
    }
    serial_puts("[NTFS] NTFS volume on ");
    serial_puts(device->name);
    serial_puts(" (read-only)\n");
    return root;
}
