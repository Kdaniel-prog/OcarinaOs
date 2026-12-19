/* distribution/installer/gpt_table.c — GPT headers and entry arrays: read with checksum checks, edit, write both copies. */
#include "gpt_table.h"
#include "byte_order.h"
#include "checksum.h"

#define SECTOR_BYTES_MAXIMUM   4096
#define ENTRY_ARRAY_BYTES      (GPT_ENTRY_LIMIT * GPT_ENTRY_SIZE)
#define HEADER_SIZE            92
#define HEADER_REVISION        0x00010000u
#define HEADER_SIGNATURE       "EFI PART"
#define SIGNATURE_BYTES        8
#define OFFSET_REVISION        8
#define OFFSET_HEADER_SIZE     12
#define OFFSET_HEADER_CHECKSUM 16
#define OFFSET_CURRENT         24
#define OFFSET_ALTERNATE       32
#define OFFSET_FIRST_USABLE    40
#define OFFSET_LAST_USABLE     48
#define OFFSET_DISK_GUID       56
#define OFFSET_ENTRIES         72
#define OFFSET_ENTRY_COUNT     80
#define OFFSET_ENTRY_SIZE      84
#define OFFSET_ENTRIES_CHECKSUM 88
#define ENTRY_UNIQUE_GUID      16
#define ENTRY_FIRST            32
#define ENTRY_LAST             40
#define ENTRY_NAME             56
#define PRIMARY_HEADER_SECTOR  1
#define PRIMARY_ENTRIES_SECTOR 2

static uint8_t header_buffer[SECTOR_BYTES_MAXIMUM];

static uint32_t entry_sectors(const block_file_t *disk) { return ENTRY_ARRAY_BYTES / disk->sector_size; }

static int header_valid(uint8_t *header, uint32_t sector_size) {
    uint32_t size = load_little_endian32(header + OFFSET_HEADER_SIZE);
    if (memcmp(header, HEADER_SIGNATURE, SIGNATURE_BYTES) != 0 || size < HEADER_SIZE || size > sector_size) return 0;
    uint32_t stored = load_little_endian32(header + OFFSET_HEADER_CHECKSUM);
    store_little_endian32(header + OFFSET_HEADER_CHECKSUM, 0);
    int valid = checksum_crc32(header, size) == stored;
    store_little_endian32(header + OFFSET_HEADER_CHECKSUM, stored);
    return valid;
}

/* Where the backup entries are: from a valid backup header, else just below it as every tool places them. */
static uint64_t backup_entries_find(const gpt_table_t *table) {
    const block_file_t *disk = table->disk;
    uint64_t standard = table->backup_header - entry_sectors(disk);
    if (block_file_read(disk, table->backup_header * disk->sector_size, header_buffer, disk->sector_size) < 0) return standard;
    return header_valid(header_buffer, disk->sector_size) ? load_little_endian64(header_buffer + OFFSET_ENTRIES) : standard;
}

int gpt_table_read(const block_file_t *disk, gpt_table_t *table) {
    if (disk->sector_size < 512 || disk->sector_size > SECTOR_BYTES_MAXIMUM) return -1;
    if (block_file_read(disk, PRIMARY_HEADER_SECTOR * disk->sector_size, header_buffer, disk->sector_size) < 0) return -1;
    if (!header_valid(header_buffer, disk->sector_size)) return -1;
    if (load_little_endian32(header_buffer + OFFSET_ENTRY_COUNT) != GPT_ENTRY_LIMIT ||
        load_little_endian32(header_buffer + OFFSET_ENTRY_SIZE) != GPT_ENTRY_SIZE) return -1;
    uint32_t entries_checksum = load_little_endian32(header_buffer + OFFSET_ENTRIES_CHECKSUM);
    table->disk = disk;
    memcpy(table->disk_guid, header_buffer + OFFSET_DISK_GUID, GUID_SIZE);
    table->first_usable = load_little_endian64(header_buffer + OFFSET_FIRST_USABLE);
    table->last_usable = load_little_endian64(header_buffer + OFFSET_LAST_USABLE);
    table->primary_entries = load_little_endian64(header_buffer + OFFSET_ENTRIES);
    table->backup_header = load_little_endian64(header_buffer + OFFSET_ALTERNATE);
    uint64_t last_sector = disk->byte_count / disk->sector_size - 1;
    if (table->backup_header > last_sector || table->last_usable >= table->backup_header || table->first_usable > table->last_usable) return -1;
    if (block_file_read(disk, table->primary_entries * disk->sector_size, table->entries, ENTRY_ARRAY_BYTES) < 0) return -1;
    if (checksum_crc32(table->entries, ENTRY_ARRAY_BYTES) != entries_checksum) return -1;
    table->backup_entries = backup_entries_find(table);
    return 0;
}

int gpt_table_empty(const block_file_t *disk, gpt_table_t *table) {
    if (disk->sector_size < 512 || disk->sector_size > SECTOR_BYTES_MAXIMUM) return -1;
    uint64_t last_sector = disk->byte_count / disk->sector_size - 1;
    uint32_t sectors = entry_sectors(disk);
    memset(table, 0, sizeof(*table));
    table->disk = disk;
    table->primary_entries = PRIMARY_ENTRIES_SECTOR;
    table->first_usable = PRIMARY_ENTRIES_SECTOR + sectors;
    table->backup_header = last_sector;
    table->backup_entries = last_sector - sectors;
    table->last_usable = table->backup_entries - 1;
    return guid_generate(table->disk_guid);
}

/* The header of one copy: where it lives, where the other copy is and where its entries are. */
static void header_build(uint8_t *header, const gpt_table_t *table, int primary) {
    memset(header, 0, table->disk->sector_size);
    memcpy(header, HEADER_SIGNATURE, SIGNATURE_BYTES);
    store_little_endian32(header + OFFSET_REVISION, HEADER_REVISION);
    store_little_endian32(header + OFFSET_HEADER_SIZE, HEADER_SIZE);
    store_little_endian64(header + OFFSET_CURRENT, primary ? PRIMARY_HEADER_SECTOR : table->backup_header);
    store_little_endian64(header + OFFSET_ALTERNATE, primary ? table->backup_header : PRIMARY_HEADER_SECTOR);
    store_little_endian64(header + OFFSET_FIRST_USABLE, table->first_usable);
    store_little_endian64(header + OFFSET_LAST_USABLE, table->last_usable);
    memcpy(header + OFFSET_DISK_GUID, table->disk_guid, GUID_SIZE);
    store_little_endian64(header + OFFSET_ENTRIES, primary ? table->primary_entries : table->backup_entries);
    store_little_endian32(header + OFFSET_ENTRY_COUNT, GPT_ENTRY_LIMIT);
    store_little_endian32(header + OFFSET_ENTRY_SIZE, GPT_ENTRY_SIZE);
    store_little_endian32(header + OFFSET_ENTRIES_CHECKSUM, checksum_crc32(table->entries, ENTRY_ARRAY_BYTES));
    store_little_endian32(header + OFFSET_HEADER_CHECKSUM, checksum_crc32(header, HEADER_SIZE));
}

int gpt_table_write(const gpt_table_t *table) {
    const block_file_t *disk = table->disk;
    uint64_t sector_size = disk->sector_size;
    if (block_file_write(disk, table->backup_entries * sector_size, table->entries, ENTRY_ARRAY_BYTES) < 0) return -1;
    header_build(header_buffer, table, 0);
    if (block_file_write(disk, table->backup_header * sector_size, header_buffer, sector_size) < 0) return -1;
    if (block_file_write(disk, table->primary_entries * sector_size, table->entries, ENTRY_ARRAY_BYTES) < 0) return -1;
    header_build(header_buffer, table, 1);
    if (block_file_write(disk, PRIMARY_HEADER_SECTOR * sector_size, header_buffer, sector_size) < 0) return -1;
    return block_file_flush(disk);
}

int gpt_entry_used(const gpt_entry_t *entry) {
    for (int index = 0; index < GUID_SIZE; index++) if (entry->bytes[index]) return 1;
    return 0;
}

uint64_t gpt_entry_first(const gpt_entry_t *entry) { return load_little_endian64(entry->bytes + ENTRY_FIRST); }
uint64_t gpt_entry_last(const gpt_entry_t *entry) { return load_little_endian64(entry->bytes + ENTRY_LAST); }
const uint8_t *gpt_entry_type(const gpt_entry_t *entry) { return entry->bytes; }
const uint8_t *gpt_entry_unique_guid(const gpt_entry_t *entry) { return entry->bytes + ENTRY_UNIQUE_GUID; }

void gpt_entry_set_type(gpt_entry_t *entry, const uint8_t *type_guid) { memcpy(entry->bytes, type_guid, GUID_SIZE); }

void gpt_entry_clear(gpt_entry_t *entry) { memset(entry->bytes, 0, GPT_ENTRY_SIZE); }

int gpt_entry_create(gpt_entry_t *entry, const gpt_entry_fields_t *fields) {
    gpt_entry_clear(entry);
    gpt_entry_set_type(entry, fields->type_guid);
    if (guid_generate(entry->bytes + ENTRY_UNIQUE_GUID) < 0) return -1;
    store_little_endian64(entry->bytes + ENTRY_FIRST, fields->first_sector);
    store_little_endian64(entry->bytes + ENTRY_LAST, fields->last_sector);
    for (int character = 0; character < GPT_NAME_CHARACTERS && fields->name[character]; character++)
        store_little_endian16(entry->bytes + ENTRY_NAME + 2 * character, (uint16_t)(uint8_t)fields->name[character]);
    return 0;
}
