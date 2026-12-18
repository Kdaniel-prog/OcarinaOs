/* kernel/lib/checksum/crc32.c — reflected CRC-32 and CRC-32C; CRC-32C uses the SSE4.2 crc32 instruction when the CPU has it. */
#include "crc32.h"

#define CRC32_POLYNOMIAL_REFLECTED   0xEDB88320u
#define CRC32C_POLYNOMIAL_REFLECTED  0x82F63B78u
#define CRC_TABLE_ENTRIES            256
#define BITS_PER_BYTE                8
#define CPUID_FEATURES_ECX_SSE42     (1u << 20)

typedef struct {
    uint32_t polynomial;
    int      built;
    uint32_t entries[CRC_TABLE_ENTRIES];
} crc_table_t;

enum { HARDWARE_UNKNOWN, HARDWARE_ABSENT, HARDWARE_PRESENT };

static crc_table_t crc32_table  = { CRC32_POLYNOMIAL_REFLECTED, 0, {0} };
static crc_table_t crc32c_table = { CRC32C_POLYNOMIAL_REFLECTED, 0, {0} };
static int crc32c_hardware = HARDWARE_UNKNOWN;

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

static int crc32c_hardware_present(void) {
    int state = __atomic_load_n(&crc32c_hardware, __ATOMIC_RELAXED);
    if (state == HARDWARE_UNKNOWN) {
        uint32_t eax, ebx, ecx, edx;
        __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
        state = (ecx & CPUID_FEATURES_ECX_SSE42) ? HARDWARE_PRESENT : HARDWARE_ABSENT;
        __atomic_store_n(&crc32c_hardware, state, __ATOMIC_RELAXED);
    }
    return state == HARDWARE_PRESENT;
}

/* Eight bytes per instruction; the instruction works on general-purpose registers, so no SSE state is touched. */
static uint32_t crc32c_hardware_update(uint32_t crc, const uint8_t *bytes, uint64_t length) {
    uint64_t wide = crc;
    for (; length >= sizeof(uint64_t); bytes += sizeof(uint64_t), length -= sizeof(uint64_t)) {
        uint64_t word;
        __builtin_memcpy(&word, bytes, sizeof(word));
        __asm__ ("crc32q %1, %0" : "+r"(wide) : "rm"(word));
    }
    crc = (uint32_t)wide;
    for (; length; bytes++, length--) __asm__ ("crc32b %1, %0" : "+r"(crc) : "rm"(*bytes));
    return crc;
}

uint32_t crc32_update(uint32_t crc, const void *data, uint64_t length) {
    return crc_table_update(&crc32_table, crc, data, length);
}

uint32_t crc32c_update(uint32_t crc, const void *data, uint64_t length) {
    if (crc32c_hardware_present()) return crc32c_hardware_update(crc, data, length);
    return crc_table_update(&crc32c_table, crc, data, length);
}
