/* distribution/userspace/installer/byte_order.h — stores little endian (on-disk) and big endian (journal) numbers byte by byte. */
#pragma once
#include <stdint.h>

static inline void store_little_endian16(uint8_t *bytes, uint16_t value) { for (int index = 0; index < 2; index++) bytes[index] = (uint8_t)(value >> (8 * index)); }
static inline void store_little_endian32(uint8_t *bytes, uint32_t value) { for (int index = 0; index < 4; index++) bytes[index] = (uint8_t)(value >> (8 * index)); }
static inline void store_little_endian64(uint8_t *bytes, uint64_t value) { for (int index = 0; index < 8; index++) bytes[index] = (uint8_t)(value >> (8 * index)); }
static inline void store_big_endian32(uint8_t *bytes, uint32_t value) { for (int index = 0; index < 4; index++) bytes[index] = (uint8_t)(value >> (24 - 8 * index)); }
