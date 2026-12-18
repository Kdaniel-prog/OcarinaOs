/* kernel/lib/crypto/primitives/chacha20.c — ChaCha20 block function, RFC 8439 section 2.3. */
#include "chacha20.h"

#define CHACHA20_STATE_WORDS 16
#define CHACHA20_DOUBLE_ROUNDS 10

static uint32_t rotate_left(uint32_t value, int bits) { return (value << bits) | (value >> (32 - bits)); }

static uint32_t load_little_endian(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static void quarter_round(uint32_t *state, int a, int b, int c, int d) {
    state[a] += state[b]; state[d] = rotate_left(state[d] ^ state[a], 16);
    state[c] += state[d]; state[b] = rotate_left(state[b] ^ state[c], 12);
    state[a] += state[b]; state[d] = rotate_left(state[d] ^ state[a], 8);
    state[c] += state[d]; state[b] = rotate_left(state[b] ^ state[c], 7);
}

void chacha20_block(const uint8_t key[CHACHA20_KEY_BYTES], uint32_t counter, const uint8_t nonce[CHACHA20_NONCE_BYTES],
                    uint8_t output[CHACHA20_BLOCK_BYTES]) {
    uint32_t initial[CHACHA20_STATE_WORDS] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };   /* "expand 32-byte k" */
    for (int word = 0; word < 8; word++) initial[4 + word] = load_little_endian(key + 4 * word);
    initial[12] = counter;
    for (int word = 0; word < 3; word++) initial[13 + word] = load_little_endian(nonce + 4 * word);
    uint32_t state[CHACHA20_STATE_WORDS];
    for (int word = 0; word < CHACHA20_STATE_WORDS; word++) state[word] = initial[word];
    for (int round = 0; round < CHACHA20_DOUBLE_ROUNDS; round++) {
        quarter_round(state, 0, 4, 8, 12); quarter_round(state, 1, 5, 9, 13);
        quarter_round(state, 2, 6, 10, 14); quarter_round(state, 3, 7, 11, 15);
        quarter_round(state, 0, 5, 10, 15); quarter_round(state, 1, 6, 11, 12);
        quarter_round(state, 2, 7, 8, 13); quarter_round(state, 3, 4, 9, 14);
    }
    for (int word = 0; word < CHACHA20_STATE_WORDS; word++) {
        uint32_t value = state[word] + initial[word];
        for (int byte = 0; byte < 4; byte++) output[4 * word + byte] = (uint8_t)(value >> (8 * byte));
        state[word] = initial[word] = 0;
    }
}
