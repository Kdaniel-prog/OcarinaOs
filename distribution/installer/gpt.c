/* distribution/installer/gpt.c — a new GPT: wiped ends, protective MBR and an empty table. */
#include "gpt.h"
#include "byte_order.h"

#define MEBIBYTE                  (1024ull * 1024)
#define SECTOR_BYTES_MAXIMUM      4096
#define PROTECTIVE_MBR_ENTRY      446
#define PROTECTIVE_MBR_TYPE       0xEE
#define MBR_SIGNATURE_OFFSET      510
#define MBR_SIGNATURE_LOW         0x55
#define MBR_SIGNATURE_HIGH        0xAA
#define MBR_FIRST_CHS_SECTOR      2   /* cylinder 0, head 0, sector 2: the sector after the MBR */
#define MBR_LAST_CHS_BYTE         0xFF
#define MBR_SECTOR_COUNT_MAXIMUM  0xFFFFFFFFull
#define WIPE_BYTES                MEBIBYTE

static uint8_t sector_buffer[SECTOR_BYTES_MAXIMUM];

static void protective_mbr_build(uint8_t *sector, const block_file_t *disk) {
    memset(sector, 0, disk->sector_size);
    uint8_t *entry = sector + PROTECTIVE_MBR_ENTRY;
    entry[2] = MBR_FIRST_CHS_SECTOR;
    entry[4] = PROTECTIVE_MBR_TYPE;
    entry[5] = entry[6] = entry[7] = MBR_LAST_CHS_BYTE;
    store_little_endian32(entry + 8, 1);
    uint64_t sectors = disk->byte_count / disk->sector_size - 1;
    store_little_endian32(entry + 12, (uint32_t)(sectors > MBR_SECTOR_COUNT_MAXIMUM ? MBR_SECTOR_COUNT_MAXIMUM : sectors));
    sector[MBR_SIGNATURE_OFFSET] = MBR_SIGNATURE_LOW;
    sector[MBR_SIGNATURE_OFFSET + 1] = MBR_SIGNATURE_HIGH;
}

static int wipe_ends(const block_file_t *disk) {
    uint64_t wipe = disk->byte_count < 2 * WIPE_BYTES ? disk->byte_count / 2 : WIPE_BYTES;
    if (block_file_zero(disk, 0, wipe) < 0) return -1;
    return block_file_zero(disk, disk->byte_count - wipe, wipe);
}

int gpt_create(const block_file_t *disk, gpt_table_t *table) {
    if (gpt_table_empty(disk, table) < 0 || wipe_ends(disk) < 0 || gpt_table_write(table) < 0) return -1;
    protective_mbr_build(sector_buffer, disk);
    if (block_file_write(disk, 0, sector_buffer, disk->sector_size) < 0) return -1;
    return block_file_flush(disk);
}

int gpt_disk_in_use(const block_file_t *disk) {
    if (block_file_read(disk, 0, sector_buffer, disk->sector_size) < 0) return 1;
    if (sector_buffer[MBR_SIGNATURE_OFFSET] == MBR_SIGNATURE_LOW && sector_buffer[MBR_SIGNATURE_OFFSET + 1] == MBR_SIGNATURE_HIGH) return 1;
    if (block_file_read(disk, disk->sector_size, sector_buffer, disk->sector_size) < 0) return 1;
    return memcmp(sector_buffer, "EFI PART", 8) == 0;
}
