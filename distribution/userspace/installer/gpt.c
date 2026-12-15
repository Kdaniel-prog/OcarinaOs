/* distribution/userspace/installer/gpt.c — protective MBR, GPT headers and partition entries. */
#include "gpt.h"
#include "checksum.h"
#include "system.h"
#include "byte_order.h"

#define MEBIBYTE                  (1024ull * 1024)
#define ESP_BYTES                 (512 * MEBIBYTE)
#define ROOT_BYTES_MINIMUM        (256 * MEBIBYTE)
#define ROOT_BYTES_MAXIMUM        (8ull * 1024 * 1024 * MEBIBYTE)   /* the ext4 descriptor table is sized for 8 TiB */
#define SECTOR_BYTES_MAXIMUM      4096
#define ENTRY_COUNT               128
#define ENTRY_SIZE                128
#define ENTRY_ARRAY_BYTES         (ENTRY_COUNT * ENTRY_SIZE)
#define HEADER_SIZE               92
#define HEADER_REVISION           0x00010000u
#define ENTRY_NAME_OFFSET         56
#define ENTRY_NAME_CHARACTERS     36
#define PROTECTIVE_MBR_ENTRY      446
#define PROTECTIVE_MBR_TYPE       0xEE
#define MBR_SIGNATURE_OFFSET      510
#define MBR_SIGNATURE_LOW         0x55
#define MBR_SIGNATURE_HIGH        0xAA
#define MBR_FIRST_CHS_SECTOR      2   /* cylinder 0, head 0, sector 2: the sector after the MBR */
#define MBR_LAST_CHS_BYTE         0xFF
#define MBR_SECTOR_COUNT_MAXIMUM  0xFFFFFFFFull
#define WIPE_BYTES                MEBIBYTE

static const uint8_t esp_type_guid[GUID_SIZE]  = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t root_type_guid[GUID_SIZE] = { 0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D, 0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09 };

typedef struct {
    uint32_t sector_size;
    uint64_t last_sector;
    uint32_t entry_sectors;
} gpt_geometry_t;

static uint8_t entry_array[ENTRY_ARRAY_BYTES];
static uint8_t sector_buffer[SECTOR_BYTES_MAXIMUM];


static gpt_geometry_t geometry_of(const block_file_t *disk) {
    return (gpt_geometry_t){ .sector_size = disk->sector_size, .last_sector = disk->byte_count / disk->sector_size - 1,
                             .entry_sectors = ENTRY_ARRAY_BYTES / disk->sector_size };
}

static uint64_t align_up(uint64_t value, uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }

int gpt_layout_plan(const block_file_t *disk, gpt_layout_t *layout) {
    if (disk->sector_size < 512 || disk->sector_size > SECTOR_BYTES_MAXIMUM) return -1;
    gpt_geometry_t geometry = geometry_of(disk);
    uint64_t alignment = MEBIBYTE / disk->sector_size;
    uint64_t esp_first = alignment, esp_sectors = ESP_BYTES / disk->sector_size;
    uint64_t root_first = align_up(esp_first + esp_sectors, alignment);
    uint64_t usable_end = (geometry.last_sector - geometry.entry_sectors) / alignment * alignment;   /* exclusive, aligned */
    if (usable_end <= root_first || (usable_end - root_first) * disk->sector_size < ROOT_BYTES_MINIMUM) return -1;
    uint64_t root_sectors = usable_end - root_first;
    if (root_sectors * disk->sector_size > ROOT_BYTES_MAXIMUM) root_sectors = ROOT_BYTES_MAXIMUM / disk->sector_size;
    *layout = (gpt_layout_t){0};
    layout->partitions[GPT_PARTITION_ESP] = (gpt_partition_t){ .name = "EFI System Partition", .first_sector = esp_first, .last_sector = esp_first + esp_sectors - 1 };
    layout->partitions[GPT_PARTITION_ROOT] = (gpt_partition_t){ .name = "OcarinaOs root", .first_sector = root_first, .last_sector = root_first + root_sectors - 1 };
    memcpy(layout->partitions[GPT_PARTITION_ESP].type_guid, esp_type_guid, GUID_SIZE);
    memcpy(layout->partitions[GPT_PARTITION_ROOT].type_guid, root_type_guid, GUID_SIZE);
    if (guid_generate(layout->disk_guid) < 0) return -1;
    for (int index = 0; index < GPT_PARTITION_COUNT; index++)
        if (guid_generate(layout->partitions[index].unique_guid) < 0) return -1;
    return 0;
}

static void entry_name_store(uint8_t *entry, const char *name) {
    for (int character = 0; character < ENTRY_NAME_CHARACTERS && name[character]; character++)
        store_little_endian16(entry + ENTRY_NAME_OFFSET + 2 * character, (uint16_t)(uint8_t)name[character]);
}

static void entries_build(const gpt_layout_t *layout) {
    memset(entry_array, 0, sizeof(entry_array));
    for (int index = 0; index < GPT_PARTITION_COUNT; index++) {
        uint8_t *entry = entry_array + index * ENTRY_SIZE;
        const gpt_partition_t *partition = &layout->partitions[index];
        memcpy(entry, partition->type_guid, GUID_SIZE);
        memcpy(entry + GUID_SIZE, partition->unique_guid, GUID_SIZE);
        store_little_endian64(entry + 32, partition->first_sector);
        store_little_endian64(entry + 40, partition->last_sector);
        entry_name_store(entry, partition->name);
    }
}

/* The header of one copy: where it lives, where the other copy is and where its entries are. */
static void header_build(uint8_t *header, const gpt_layout_t *layout, const gpt_geometry_t *geometry, int primary) {
    uint64_t first_usable = 2 + geometry->entry_sectors;
    memset(header, 0, geometry->sector_size);
    memcpy(header, "EFI PART", 8);
    store_little_endian32(header + 8, HEADER_REVISION);
    store_little_endian32(header + 12, HEADER_SIZE);
    store_little_endian64(header + 24, primary ? 1 : geometry->last_sector);
    store_little_endian64(header + 32, primary ? geometry->last_sector : 1);
    store_little_endian64(header + 40, first_usable);
    store_little_endian64(header + 48, geometry->last_sector - geometry->entry_sectors - 1);
    memcpy(header + 56, layout->disk_guid, GUID_SIZE);
    store_little_endian64(header + 72, primary ? 2 : geometry->last_sector - geometry->entry_sectors);
    store_little_endian32(header + 80, ENTRY_COUNT);
    store_little_endian32(header + 84, ENTRY_SIZE);
    store_little_endian32(header + 88, checksum_crc32(entry_array, ENTRY_ARRAY_BYTES));
    store_little_endian32(header + 16, checksum_crc32(header, HEADER_SIZE));
}

static void protective_mbr_build(uint8_t *sector, const gpt_geometry_t *geometry) {
    memset(sector, 0, geometry->sector_size);
    uint8_t *entry = sector + PROTECTIVE_MBR_ENTRY;
    entry[2] = MBR_FIRST_CHS_SECTOR;
    entry[4] = PROTECTIVE_MBR_TYPE;
    entry[5] = entry[6] = entry[7] = MBR_LAST_CHS_BYTE;
    store_little_endian32(entry + 8, 1);
    uint64_t sectors = geometry->last_sector;
    store_little_endian32(entry + 12, (uint32_t)(sectors > MBR_SECTOR_COUNT_MAXIMUM ? MBR_SECTOR_COUNT_MAXIMUM : sectors));
    sector[MBR_SIGNATURE_OFFSET] = MBR_SIGNATURE_LOW;
    sector[MBR_SIGNATURE_OFFSET + 1] = MBR_SIGNATURE_HIGH;
}

static int wipe_ends(const block_file_t *disk) {
    uint64_t wipe = disk->byte_count < 2 * WIPE_BYTES ? disk->byte_count / 2 : WIPE_BYTES;
    if (block_file_zero(disk, 0, wipe) < 0) return -1;
    return block_file_zero(disk, disk->byte_count - wipe, wipe);
}

int gpt_write(const block_file_t *disk, const gpt_layout_t *layout) {
    gpt_geometry_t geometry = geometry_of(disk);
    uint64_t sector_size = geometry.sector_size;
    if (wipe_ends(disk) < 0) return -1;
    entries_build(layout);
    if (block_file_write(disk, 2 * sector_size, entry_array, ENTRY_ARRAY_BYTES) < 0) return -1;
    if (block_file_write(disk, (geometry.last_sector - geometry.entry_sectors) * sector_size, entry_array, ENTRY_ARRAY_BYTES) < 0) return -1;
    header_build(sector_buffer, layout, &geometry, 0);
    if (block_file_write(disk, geometry.last_sector * sector_size, sector_buffer, sector_size) < 0) return -1;
    header_build(sector_buffer, layout, &geometry, 1);
    if (block_file_write(disk, sector_size, sector_buffer, sector_size) < 0) return -1;
    protective_mbr_build(sector_buffer, &geometry);
    if (block_file_write(disk, 0, sector_buffer, sector_size) < 0) return -1;
    return block_file_flush(disk);
}

int gpt_disk_in_use(const block_file_t *disk) {
    if (block_file_read(disk, 0, sector_buffer, disk->sector_size) < 0) return 1;
    if (sector_buffer[MBR_SIGNATURE_OFFSET] == MBR_SIGNATURE_LOW && sector_buffer[MBR_SIGNATURE_OFFSET + 1] == MBR_SIGNATURE_HIGH) return 1;
    if (block_file_read(disk, disk->sector_size, sector_buffer, disk->sector_size) < 0) return 1;
    return memcmp(sector_buffer, "EFI PART", 8) == 0;
}
