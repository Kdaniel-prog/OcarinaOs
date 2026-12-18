/* kernel/lib/compression/lz4.h — LZ4 block format compression for zram (see docs/kernel/memory.md, "Swap"). */
#pragma once
#include <stdint.h>

#define LZ4_HASH_ENTRIES   4096
#define LZ4_INPUT_MAXIMUM  65535U

typedef struct {
    const uint8_t *source;
    uint32_t       source_length;          /* at most LZ4_INPUT_MAXIMUM */
    uint8_t       *destination;
    uint32_t       destination_capacity;
} lz4_stream_t;

/* Compressed length, or 0 when the result does not fit; table is scratch space of LZ4_HASH_ENTRIES entries. */
uint32_t lz4_compress(const lz4_stream_t *stream, uint16_t *table);
/* Decompressed length, or -1 for corrupt input or a result larger than the capacity. */
int32_t  lz4_decompress(const lz4_stream_t *stream);
