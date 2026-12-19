/* distribution/installer/byte_order.h — stores and loads little endian (on-disk) and stores big endian (journal) numbers byte by byte. */
#pragma once
#include <stdint.h>

static inline void store_little_endian16(uint8_t *bytes, uint16_t value) { for (int index = 0; index < 2; index++) bytes[index] = (uint8_t)(value >> (8 * index)); }
static inline void store_little_endian32(uint8_t *bytes, uint32_t value) { for (int index = 0; index < 4; index++) bytes[index] = (uint8_t)(value >> (8 * index)); }
static inline void store_little_endian64(uint8_t *bytes, uint64_t value) { for (int index = 0; index < 8; index++) bytes[index] = (uint8_t)(value >> (8 * index)); }
static inline void store_big_endian32(uint8_t *bytes, uint32_t value) { for (int index = 0; index < 4; index++) bytes[index] = (uint8_t)(value >> (24 - 8 * index)); }
static inline uint32_t load_little_endian32(const uint8_t *bytes) { uint32_t value = 0; for (int index = 3; index >= 0; index--) value = value << 8 | bytes[index]; return value; }
static inline uint64_t load_little_endian64(const uint8_t *bytes) { uint64_t value = 0; for (int index = 7; index >= 0; index--) value = value << 8 | bytes[index]; return value; }
