/* kernel/lib/crc32.c — table-driven reflected CRC-32 and CRC-32C; the tables are built on first use. */
#include "crc32.h"

#define CRC32_POLYNOMIAL_REFLECTED   0xEDB88320u
#define CRC32C_POLYNOMIAL_REFLECTED  0x82F63B78u
#define CRC_TABLE_ENTRIES            256
#define BITS_PER_BYTE                8

typedef struct {
    uint32_t polynomial;
    int      built;
    uint32_t entries[CRC_TABLE_ENTRIES];
} crc_table_t;

static crc_table_t crc32_table  = { CRC32_POLYNOMIAL_REFLECTED, 0, {0} };
static crc_table_t crc32c_table = { CRC32C_POLYNOMIAL_REFLECTED, 0, {0} };

static void crc_table_build(crc_table_t *table) {
    for (uint32_t byte_value = 0; byte_value < CRC_TABLE_ENTRIES; byte_value++) {
        uint32_t remainder = byte_value;
        for (int bit = 0; bit < BITS_PER_BYTE; bit++)
            remainder = (remainder & 1) ? (remainder >> 1) ^ table->polynomial : remainder >> 1;
        table->entries[byte_value] = remainder;
    }
    __atomic_store_n(&table->built, 1, __ATOMIC_RELEASE);
}

static uint32_t crc_table_update(crc_table_t *table, uint32_t crc, const void *data, uint64_t length) {
    if (!__atomic_load_n(&table->built, __ATOMIC_ACQUIRE)) crc_table_build(table);
    const uint8_t *bytes = data;
    for (uint64_t index = 0; index < length; index++)
        crc = table->entries[(crc ^ bytes[index]) & 0xFF] ^ (crc >> BITS_PER_BYTE);
    return crc;
}

uint32_t crc32_update(uint32_t crc, const void *data, uint64_t length) {
    return crc_table_update(&crc32_table, crc, data, length);
}

uint32_t crc32c_update(uint32_t crc, const void *data, uint64_t length) {
    return crc_table_update(&crc32c_table, crc, data, length);
}
