/* distribution/userspace/installer/checksum.h — the two CRC-32 variants the on-disk formats need. */
#pragma once
#include <stdint.h>

/* CRC-32 (IEEE 802.3, as GPT uses it) of the data: initial value and final inversion included. */
uint32_t checksum_crc32(const void *data, uint64_t length);
/* Raw CRC-32C (Castagnoli) step as ext4 metadata_csum uses it: no inversion, the caller passes the seed. */
uint32_t checksum_crc32c(uint32_t seed, const void *data, uint64_t length);
