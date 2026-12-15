/* distribution/userspace/installer/checksum.c — table-driven CRC-32 and CRC-32C, tables built on first use. */
#include "checksum.h"

#define CRC32_POLYNOMIAL    0xEDB88320u
#define CRC32C_POLYNOMIAL   0x82F63B78u
#define TABLE_ENTRIES       256
#define BITS_PER_BYTE       8

typedef struct {
    uint32_t polynomial;
    uint32_t entries[TABLE_ENTRIES];
    int      ready;
} crc_table_t;

static crc_table_t crc32_table  = { .polynomial = CRC32_POLYNOMIAL };
static crc_table_t crc32c_table = { .polynomial = CRC32C_POLYNOMIAL };

static void table_build(crc_table_t *table) {
    for (uint32_t index = 0; index < TABLE_ENTRIES; index++) {
        uint32_t value = index;
        for (int bit = 0; bit < BITS_PER_BYTE; bit++) value = value & 1 ? (value >> 1) ^ table->polynomial : value >> 1;
        table->entries[index] = value;
    }
    table->ready = 1;
}

static uint32_t table_update(crc_table_t *table, uint32_t value, const void *data, uint64_t length) {
    if (!table->ready) table_build(table);
    const uint8_t *bytes = data;
    for (uint64_t index = 0; index < length; index++) value = table->entries[(value ^ bytes[index]) & 0xFF] ^ (value >> BITS_PER_BYTE);
    return value;
}

uint32_t checksum_crc32(const void *data, uint64_t length) { return ~table_update(&crc32_table, ~0u, data, length); }

uint32_t checksum_crc32c(uint32_t seed, const void *data, uint64_t length) { return table_update(&crc32c_table, seed, data, length); }
