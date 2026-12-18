/* kernel/lib/checksum/crc32.h — reflected CRC-32 (IEEE 802.3, used by GPT) and CRC-32C (Castagnoli, used by ext4 and jbd2). */
#pragma once
#include <stdint.h>

/* Raw table updates without the initial or final inversion, like Linux crc32_le() and crc32c_le(). */
uint32_t crc32_update(uint32_t crc, const void *data, uint64_t length);
uint32_t crc32c_update(uint32_t crc, const void *data, uint64_t length);

/* The standard CRC-32 of a buffer: inverted start and end (zlib, GPT, PNG). */
static inline uint32_t crc32_of(const void *data, uint64_t length) { return ~crc32_update(~0u, data, length); }
