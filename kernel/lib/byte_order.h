/* kernel/lib/byte_order.h — unaligned little- and big-endian loads and stores for on-disk and on-wire formats. */
#pragma once
#include <stdint.h>

static inline uint16_t little_endian_read16(const uint8_t *data, uint32_t offset) {
    uint16_t value;
    __builtin_memcpy(&value, data + offset, sizeof(value));
    return value;
}

static inline uint32_t little_endian_read32(const uint8_t *data, uint32_t offset) {
    uint32_t value;
    __builtin_memcpy(&value, data + offset, sizeof(value));
    return value;
}

static inline uint64_t little_endian_read64(const uint8_t *data, uint32_t offset) {
    uint64_t value;
    __builtin_memcpy(&value, data + offset, sizeof(value));
    return value;
}

static inline void little_endian_write16(uint8_t *data, uint32_t offset, uint16_t value) {
    __builtin_memcpy(data + offset, &value, sizeof(value));
}

static inline void little_endian_write32(uint8_t *data, uint32_t offset, uint32_t value) {
    __builtin_memcpy(data + offset, &value, sizeof(value));
}

static inline void little_endian_write64(uint8_t *data, uint32_t offset, uint64_t value) {
    __builtin_memcpy(data + offset, &value, sizeof(value));
}

static inline uint16_t big_endian_read16(const uint8_t *data, uint32_t offset) {
    return __builtin_bswap16(little_endian_read16(data, offset));
}

static inline uint32_t big_endian_read32(const uint8_t *data, uint32_t offset) {
    return __builtin_bswap32(little_endian_read32(data, offset));
}

static inline void big_endian_write16(uint8_t *data, uint32_t offset, uint16_t value) {
    little_endian_write16(data, offset, __builtin_bswap16(value));
}

static inline void big_endian_write32(uint8_t *data, uint32_t offset, uint32_t value) {
    little_endian_write32(data, offset, __builtin_bswap32(value));
}
