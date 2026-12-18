/* kernel/lib/crypto/primitives/chacha20.h — the ChaCha20 block function (RFC 8439), used by the kernel random generator. */
#pragma once
#include <stdint.h>

#define CHACHA20_KEY_BYTES   32
#define CHACHA20_NONCE_BYTES 12
#define CHACHA20_BLOCK_BYTES 64

/* One 64-byte keystream block for (key, 32-bit block counter, nonce), serialized little-endian. */
void chacha20_block(const uint8_t key[CHACHA20_KEY_BYTES], uint32_t counter, const uint8_t nonce[CHACHA20_NONCE_BYTES],
                    uint8_t output[CHACHA20_BLOCK_BYTES]);
