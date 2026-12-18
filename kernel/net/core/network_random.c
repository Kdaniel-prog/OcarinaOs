/* kernel/net/core/network_random.c — stack clock and SipHash-2-4 keyed by a boot secret (see docs/drivers/network.md, "Randomness"). */
#include "net.h"
#include "hal/platform/time/system_timer.h"

static uint64_t secret_key[2];
static int secret_ready;
static uint64_t random_counter;

uint64_t network_milliseconds(void) { return system_timer_nanoseconds() / 1000000ULL; }

static uint64_t read_time_stamp_counter(void) {
    uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

/* RDRAND when the CPU has it (CPUID.1:ECX bit 30), otherwise time stamp counter jitter. */
static uint64_t hardware_random(void) {
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (ecx & (1u << 30)) {
        for (int attempt = 0; attempt < 10; attempt++) {
            uint64_t value;
            uint8_t success;
            __asm__ volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(success));
            if (success) return value;
        }
    }
    uint64_t mixed = 0;
    for (int round = 0; round < 64; round++) mixed = (mixed << 7 | mixed >> 57) ^ read_time_stamp_counter();
    return mixed;
}

static uint64_t rotate_left(uint64_t value, int bits) { return (value << bits) | (value >> (64 - bits)); }

static void sip_round(uint64_t state[4]) {
    state[0] += state[1]; state[1] = rotate_left(state[1], 13); state[1] ^= state[0]; state[0] = rotate_left(state[0], 32);
    state[2] += state[3]; state[3] = rotate_left(state[3], 16); state[3] ^= state[2];
    state[0] += state[3]; state[3] = rotate_left(state[3], 21); state[3] ^= state[0];
    state[2] += state[1]; state[1] = rotate_left(state[1], 17); state[1] ^= state[2]; state[2] = rotate_left(state[2], 32);
}

static void sip_absorb(uint64_t state[4], uint64_t word) {
    state[3] ^= word;
    sip_round(state);
    sip_round(state);
    state[0] ^= word;
}

uint64_t network_keyed_hash(const void *data, uint32_t length) {
    if (!secret_ready) {
        secret_key[0] = hardware_random();
        secret_key[1] = hardware_random() ^ read_time_stamp_counter();
        secret_ready = 1;
    }
    uint64_t state[4] = { secret_key[0] ^ 0x736f6d6570736575ULL, secret_key[1] ^ 0x646f72616e646f6dULL,
                          secret_key[0] ^ 0x6c7967656e657261ULL, secret_key[1] ^ 0x7465646279746573ULL };
    const uint8_t *bytes = data;
    uint32_t full_words = length / 8;
    for (uint32_t word_index = 0; word_index < full_words; word_index++) {
        uint64_t word = 0;
        for (int byte_index = 0; byte_index < 8; byte_index++) word |= (uint64_t)bytes[word_index * 8 + byte_index] << (8 * byte_index);
        sip_absorb(state, word);
    }
    uint64_t last = (uint64_t)length << 56;
    for (uint32_t byte_index = 0; byte_index < length % 8; byte_index++) last |= (uint64_t)bytes[full_words * 8 + byte_index] << (8 * byte_index);
    sip_absorb(state, last);
    state[2] ^= 0xFF;
    for (int round = 0; round < 4; round++) sip_round(state);
    return state[0] ^ state[1] ^ state[2] ^ state[3];
}

uint32_t network_random(void) {
    uint64_t input[2] = { ++random_counter, read_time_stamp_counter() };
    return (uint32_t)network_keyed_hash(input, sizeof(input));
}
