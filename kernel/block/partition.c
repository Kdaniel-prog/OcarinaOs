/* kernel/block/partition.c — MBR (with extended partitions) and GPT (CRC-checked, backup header fallback) scanning. */
#include "partition.h"
#include "lib/crc32.h"
#include "mm/heap.h"
#include "platform/serial.h"
#include <stddef.h>

#define MBR_SIGNATURE_OFFSET        510
#define MBR_SIGNATURE_LOW           0x55
#define MBR_SIGNATURE_HIGH          0xAA
#define MBR_TABLE_OFFSET            446
#define MBR_ENTRY_SIZE              16
#define MBR_PRIMARY_ENTRIES         4
#define MBR_ENTRY_STATUS            0
#define MBR_ENTRY_TYPE              4
#define MBR_ENTRY_FIRST_SECTOR      8
#define MBR_ENTRY_SECTOR_COUNT      12
#define MBR_STATUS_ACTIVE           0x80
#define MBR_TYPE_EMPTY              0x00
#define MBR_TYPE_EXTENDED_CHS       0x05
#define MBR_TYPE_EXTENDED_LBA       0x0F
#define MBR_TYPE_EXTENDED_LINUX     0x85
#define MBR_TYPE_GPT_PROTECTIVE     0xEE
#define MBR_FIRST_LOGICAL_NUMBER    5
#define MBR_LOGICAL_MAXIMUM         60
#define MINIMUM_SECTOR_SIZE         512

/* Filesystem boot sectors also end in 55 AA; these markers tell them apart from a partition table. */
#define BOOT_SECTOR_OEM_OFFSET      3
#define FAT16_TYPE_OFFSET           54
#define FAT32_TYPE_OFFSET           82

#define GPT_HEADER_SECTOR           1
#define GPT_SIGNATURE               "EFI PART"
#define GPT_SIGNATURE_LENGTH        8
#define GPT_HEADER_SIZE             12
#define GPT_HEADER_CRC              16
#define GPT_HEADER_MY_SECTOR        24
#define GPT_HEADER_FIRST_USABLE     40
#define GPT_HEADER_LAST_USABLE      48
#define GPT_HEADER_ENTRIES_SECTOR   72
#define GPT_HEADER_ENTRY_COUNT      80
#define GPT_HEADER_ENTRY_SIZE       84
#define GPT_HEADER_ENTRIES_CRC      88
#define GPT_HEADER_MINIMUM_SIZE     92
#define GPT_ENTRY_MINIMUM_SIZE      128
#define GPT_ENTRY_TYPE_GUID_LENGTH  16
#define GPT_ENTRY_FIRST_SECTOR      32
#define GPT_ENTRY_LAST_SECTOR       40
#define GPT_ENTRIES_MAXIMUM_BYTES   (1024u * 1024u)

static uint32_t read32(const uint8_t *data, uint32_t offset) {
    return (uint32_t)data[offset] | (uint32_t)data[offset + 1] << 8 | (uint32_t)data[offset + 2] << 16 |
           (uint32_t)data[offset + 3] << 24;
}
static uint64_t read64(const uint8_t *data, uint32_t offset) {
    return read32(data, offset) | (uint64_t)read32(data, offset + 4) << 32;
}

static int bytes_equal(const uint8_t *data, const char *text, int length) {
    for (int index = 0; index < length; index++) if (data[index] != (uint8_t)text[index]) return 0;
    return 1;
}

static void log_disk(const block_device_t *disk, const char *message) {
    serial_puts("[part] ");
    serial_puts(disk->name);
    serial_puts(message);
}

/* ── GPT (UEFI 2.10 section 5.3) ─────────────────────────────────────── */

/* Validates the header at sector header_sector and returns its entry array (caller frees), or NULL. */
static uint8_t *gpt_read_entries(block_device_t *disk, uint64_t header_sector, uint8_t *header,
                                 uint32_t *entry_count, uint32_t *entry_size) {
    if (block_read(disk, header_sector, 1, header) < 0 || !bytes_equal(header, GPT_SIGNATURE, GPT_SIGNATURE_LENGTH))
        return NULL;
    uint32_t header_size = read32(header, GPT_HEADER_SIZE);
    if (header_size < GPT_HEADER_MINIMUM_SIZE || header_size > disk->sector_size) return NULL;
    uint32_t stored_crc = read32(header, GPT_HEADER_CRC);
    for (int byte = 0; byte < 4; byte++) header[GPT_HEADER_CRC + byte] = 0;
    if (crc32_of(header, header_size) != stored_crc || read64(header, GPT_HEADER_MY_SECTOR) != header_sector) return NULL;

    *entry_count = read32(header, GPT_HEADER_ENTRY_COUNT);
    *entry_size = read32(header, GPT_HEADER_ENTRY_SIZE);
    uint64_t entries_sector = read64(header, GPT_HEADER_ENTRIES_SECTOR);
    if (*entry_size < GPT_ENTRY_MINIMUM_SIZE || *entry_size % 8 || *entry_count == 0) return NULL;
    uint64_t entries_bytes = (uint64_t)*entry_count * *entry_size;
    if (entries_bytes > GPT_ENTRIES_MAXIMUM_BYTES) return NULL;
    uint32_t entries_sectors = (uint32_t)((entries_bytes + disk->sector_size - 1) / disk->sector_size);
    if (entries_sector >= disk->sector_count || entries_sectors > disk->sector_count - entries_sector) return NULL;
    uint8_t *entries = kmalloc((uint64_t)entries_sectors * disk->sector_size);
    if (!entries) return NULL;
    if (block_read(disk, entries_sector, entries_sectors, entries) < 0 ||
        crc32_of(entries, entries_bytes) != read32(header, GPT_HEADER_ENTRIES_CRC)) {
        kfree(entries);
        return NULL;
    }
    return entries;
}

static int gpt_entry_used(const uint8_t *entry) {
    for (int byte = 0; byte < GPT_ENTRY_TYPE_GUID_LENGTH; byte++) if (entry[byte]) return 1;
    return 0;
}

static int gpt_scan(block_device_t *disk) {
    uint8_t *header = kmalloc(disk->sector_size);
    if (!header) return 0;
    uint32_t entry_count = 0, entry_size = 0;
    uint8_t *entries = gpt_read_entries(disk, GPT_HEADER_SECTOR, header, &entry_count, &entry_size);
    if (!entries) {
        entries = gpt_read_entries(disk, disk->sector_count - 1, header, &entry_count, &entry_size);
        log_disk(disk, entries ? ": primary GPT damaged, using the backup header\n" : ": GPT damaged, no partitions\n");
    }
    int registered = 0;
    if (entries) {
        uint64_t first_usable = read64(header, GPT_HEADER_FIRST_USABLE), last_usable = read64(header, GPT_HEADER_LAST_USABLE);
        for (uint32_t index = 0; index < entry_count; index++) {
            const uint8_t *entry = entries + (uint64_t)index * entry_size;
            if (!gpt_entry_used(entry)) continue;
            uint64_t first = read64(entry, GPT_ENTRY_FIRST_SECTOR), last = read64(entry, GPT_ENTRY_LAST_SECTOR);
            if (first > last || first < first_usable || last > last_usable || last >= disk->sector_count) continue;
            if (block_partition_register(disk, index + 1, first, last - first + 1)) registered++;
        }
        kfree(entries);
    }
    kfree(header);
    return registered;
}

/* ── MBR (with the EBR chain of an extended partition) ───────────────── */

static int mbr_is_extended(uint8_t type) {
    return type == MBR_TYPE_EXTENDED_CHS || type == MBR_TYPE_EXTENDED_LBA || type == MBR_TYPE_EXTENDED_LINUX;
}

static int mbr_signature_present(const uint8_t *sector) {
    return sector[MBR_SIGNATURE_OFFSET] == MBR_SIGNATURE_LOW && sector[MBR_SIGNATURE_OFFSET + 1] == MBR_SIGNATURE_HIGH;
}

/* A whole-disk FAT, exFAT or NTFS volume is not a partition table even though it carries the signature. */
static int looks_like_filesystem(const uint8_t *sector) {
    return bytes_equal(sector + BOOT_SECTOR_OEM_OFFSET, "NTFS    ", 8) || bytes_equal(sector + BOOT_SECTOR_OEM_OFFSET, "EXFAT   ", 8) ||
           bytes_equal(sector + FAT16_TYPE_OFFSET, "FAT1", 4) || bytes_equal(sector + FAT32_TYPE_OFFSET, "FAT32   ", 8);
}

static int mbr_scan_logical(block_device_t *disk, uint64_t extended_first, uint64_t extended_count, uint8_t *sector) {
    int registered = 0;
    uint64_t table_sector = extended_first;
    for (uint32_t number = MBR_FIRST_LOGICAL_NUMBER; number < MBR_FIRST_LOGICAL_NUMBER + MBR_LOGICAL_MAXIMUM; number++) {
        if (block_read(disk, table_sector, 1, sector) < 0 || !mbr_signature_present(sector)) break;
        const uint8_t *logical = sector + MBR_TABLE_OFFSET;
        const uint8_t *next = logical + MBR_ENTRY_SIZE;
        uint64_t first = table_sector + read32(logical, MBR_ENTRY_FIRST_SECTOR);
        uint64_t count = read32(logical, MBR_ENTRY_SECTOR_COUNT);
        if (logical[MBR_ENTRY_TYPE] != MBR_TYPE_EMPTY && count && first + count <= extended_first + extended_count &&
            block_partition_register(disk, number, first, count))
            registered++;
        uint64_t next_offset = read32(next, MBR_ENTRY_FIRST_SECTOR);
        if (!mbr_is_extended(next[MBR_ENTRY_TYPE]) || !next_offset || next_offset >= extended_count) break;
        if (extended_first + next_offset <= table_sector) break;   /* chains only move forward, so a loop is impossible */
        table_sector = extended_first + next_offset;
    }
    return registered;
}

int block_partitions_scan(block_device_t *disk) {
    if (disk->parent || disk->sector_size < MINIMUM_SECTOR_SIZE || disk->sector_count < 2) return 0;
    uint8_t *sector = kmalloc(disk->sector_size);
    if (!sector) return 0;
    int registered = 0;
    if (block_read(disk, 0, 1, sector) < 0 || !mbr_signature_present(sector) || looks_like_filesystem(sector)) {
        kfree(sector);
        return 0;
    }
    uint64_t first_sectors[MBR_PRIMARY_ENTRIES], sector_counts[MBR_PRIMARY_ENTRIES];
    uint8_t types[MBR_PRIMARY_ENTRIES];
    for (int index = 0; index < MBR_PRIMARY_ENTRIES; index++) {
        const uint8_t *entry = sector + MBR_TABLE_OFFSET + index * MBR_ENTRY_SIZE;
        if (entry[MBR_ENTRY_STATUS] != 0 && entry[MBR_ENTRY_STATUS] != MBR_STATUS_ACTIVE) { kfree(sector); return 0; }
        types[index] = entry[MBR_ENTRY_TYPE];
        first_sectors[index] = read32(entry, MBR_ENTRY_FIRST_SECTOR);
        sector_counts[index] = read32(entry, MBR_ENTRY_SECTOR_COUNT);
    }
    for (int index = 0; index < MBR_PRIMARY_ENTRIES; index++)
        if (types[index] == MBR_TYPE_GPT_PROTECTIVE) {
            kfree(sector);
            return gpt_scan(disk);
        }
    for (int index = 0; index < MBR_PRIMARY_ENTRIES; index++) {
        if (types[index] == MBR_TYPE_EMPTY || !sector_counts[index]) continue;
        if (first_sectors[index] >= disk->sector_count || sector_counts[index] > disk->sector_count - first_sectors[index]) continue;
        if (mbr_is_extended(types[index]))
            registered += mbr_scan_logical(disk, first_sectors[index], sector_counts[index], sector);
        else if (block_partition_register(disk, (uint32_t)index + 1, first_sectors[index], sector_counts[index]))
            registered++;
    }
    kfree(sector);
    return registered;
}
