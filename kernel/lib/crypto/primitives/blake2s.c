/* kernel/lib/crypto/primitives/blake2s.c — BLAKE2s-256 without a key, RFC 7693. */
#include "blake2s.h"

static const uint32_t initial_vector[8] = {
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
};

static const uint8_t message_schedule[10][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }, { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 }, { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 }, { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 }, { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 }, { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

static uint32_t rotate_right(uint32_t value, int bits) { return (value >> bits) | (value << (32 - bits)); }

static void mix(uint32_t *work, int a, int b, int c, int d, uint32_t x, uint32_t y) {
    work[a] = work[a] + work[b] + x; work[d] = rotate_right(work[d] ^ work[a], 16);
    work[c] = work[c] + work[d];     work[b] = rotate_right(work[b] ^ work[c], 12);
    work[a] = work[a] + work[b] + y; work[d] = rotate_right(work[d] ^ work[a], 8);
    work[c] = work[c] + work[d];     work[b] = rotate_right(work[b] ^ work[c], 7);
}

static void compress(blake2s_state_t *state, int last) {
    uint32_t message[16], work[16];
    for (int word = 0; word < 16; word++) {
        const uint8_t *bytes = state->buffer + 4 * word;
        message[word] = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
    }
    for (int word = 0; word < 8; word++) { work[word] = state->hash[word]; work[8 + word] = initial_vector[word]; }
    work[12] ^= state->counter[0];
    work[13] ^= state->counter[1];
    if (last) work[14] = ~work[14];
    for (int round = 0; round < 10; round++) {
        const uint8_t *schedule = message_schedule[round];
        mix(work, 0, 4, 8, 12, message[schedule[0]], message[schedule[1]]);
        mix(work, 1, 5, 9, 13, message[schedule[2]], message[schedule[3]]);
        mix(work, 2, 6, 10, 14, message[schedule[4]], message[schedule[5]]);
        mix(work, 3, 7, 11, 15, message[schedule[6]], message[schedule[7]]);
        mix(work, 0, 5, 10, 15, message[schedule[8]], message[schedule[9]]);
        mix(work, 1, 6, 11, 12, message[schedule[10]], message[schedule[11]]);
        mix(work, 2, 7, 8, 13, message[schedule[12]], message[schedule[13]]);
        mix(work, 3, 4, 9, 14, message[schedule[14]], message[schedule[15]]);
    }
    for (int word = 0; word < 8; word++) state->hash[word] ^= work[word] ^ work[8 + word];
}

static void counter_add(blake2s_state_t *state, uint32_t bytes) {
    state->counter[0] += bytes;
    if (state->counter[0] < bytes) state->counter[1]++;
}

void blake2s_initialize(blake2s_state_t *state) {
    for (int word = 0; word < 8; word++) state->hash[word] = initial_vector[word];
    state->hash[0] ^= 0x01010000 | BLAKE2S_HASH_BYTES;   /* parameter block: digest length, fanout 1, depth 1 */
    state->counter[0] = state->counter[1] = 0;
    state->buffered = 0;
}

/* The last block is compressed in final, so a full buffer waits until more data arrives. */
void blake2s_update(blake2s_state_t *state, const void *data, uint64_t length) {
    const uint8_t *bytes = data;
    while (length) {
        if (state->buffered == BLAKE2S_BLOCK_BYTES) {
            counter_add(state, BLAKE2S_BLOCK_BYTES);
            compress(state, 0);
            state->buffered = 0;
        }
        state->buffer[state->buffered++] = *bytes++;
        length--;
    }
}

void blake2s_final(blake2s_state_t *state, uint8_t digest[BLAKE2S_HASH_BYTES]) {
    counter_add(state, state->buffered);
    for (uint32_t byte = state->buffered; byte < BLAKE2S_BLOCK_BYTES; byte++) state->buffer[byte] = 0;
    compress(state, 1);
    for (int byte = 0; byte < BLAKE2S_HASH_BYTES; byte++) digest[byte] = (uint8_t)(state->hash[byte / 4] >> (8 * (byte % 4)));
    volatile uint8_t *wipe = (volatile uint8_t *)state;
    for (uint64_t byte = 0; byte < sizeof(*state); byte++) wipe[byte] = 0;
}
