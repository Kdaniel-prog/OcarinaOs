/* kernel/lib/crypto/primitives/blake2s.h — unkeyed BLAKE2s-256 (RFC 7693), the entropy pool hash, as in Linux random.c. */
#pragma once
#include <stdint.h>

#define BLAKE2S_HASH_BYTES  32
#define BLAKE2S_BLOCK_BYTES 64

typedef struct blake2s_state {
    uint32_t hash[8];
    uint32_t counter[2];
    uint8_t  buffer[BLAKE2S_BLOCK_BYTES];
    uint32_t buffered;
} blake2s_state_t;

void blake2s_initialize(blake2s_state_t *state);
void blake2s_update(blake2s_state_t *state, const void *data, uint64_t length);
/* Writes the digest and wipes the state. */
void blake2s_final(blake2s_state_t *state, uint8_t digest[BLAKE2S_HASH_BYTES]);
