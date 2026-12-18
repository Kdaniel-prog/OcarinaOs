/* kernel/lib/crypto/random.c — CSPRNG modelled on Linux drivers/char/random.c, see docs/kernel/kernel-hardening.md. */
#include "random.h"
#include "lib/crypto/primitives/chacha20.h"
#include "lib/crypto/primitives/blake2s.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"

#define RANDOM_SEED_BITS                   256
#define RANDOM_RESEED_INTERVAL_NANOSECONDS (60ULL * 1000000000ULL)
#define INTERRUPTS_PER_CREDITED_BIT        64
#define TIMER_JITTER_NANOSECONDS           1000000ULL
#define CPU_RANDOM_RETRIES                 10
#define CPU_RANDOM_WORDS                   (RANDOM_SEED_BITS / 64)
#define CPUID_FEATURES_ECX_RDRAND          (1U << 30)
#define CPUID_STRUCTURED_EBX_RDSEED        (1U << 18)

typedef struct fast_pool {
    uint64_t words[4];
    uint32_t count;
} fast_pool_t;

static spinlock_t pool_lock = SPINLOCK_INITIALIZER;
static blake2s_state_t input_pool;
static uint64_t pool_entropy_bits;
static uint8_t crng_key[CHACHA20_KEY_BYTES];
static uint64_t last_reseed_nanoseconds;
static volatile int crng_seeded;
static volatile int pool_ready;   /* interrupts arrive before random_initialize */
static int cpu_has_rdrand, cpu_has_rdseed;
static fast_pool_t fast_pools[SMP_MAXIMUM_CPUS];
static const uint8_t zero_nonce[CHACHA20_NONCE_BYTES];

static uint64_t cycle_counter(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return (uint64_t)high << 32 | low;
}

static void wipe(void *buffer, uint64_t length) {
    volatile uint8_t *bytes = buffer;
    while (length--) *bytes++ = 0;
}

static void bytes_copy(uint8_t *destination, const uint8_t *source, uint64_t length) {
    while (length--) *destination++ = *source++;
}

/* RDSEED first, RDRAND as fallback, each retried like Linux arch_get_random_seed_longs; 0 when both fail. */
static int cpu_random_word(uint64_t *value) {
    uint8_t ok = 0;
    for (int attempt = 0; cpu_has_rdseed && !ok && attempt < CPU_RANDOM_RETRIES; attempt++)
        __asm__ volatile ("rdseed %0; setc %1" : "=r"(*value), "=qm"(ok));
    for (int attempt = 0; cpu_has_rdrand && !ok && attempt < CPU_RANDOM_RETRIES; attempt++)
        __asm__ volatile ("rdrand %0; setc %1" : "=r"(*value), "=qm"(ok));
    return ok;
}

/* New key = BLAKE2s(old key || pool digest); the pool restarts from its digest. Caller holds pool_lock. */
static void crng_reseed_locked(void) {
    uint64_t cpu_words[CPU_RANDOM_WORDS] = { 0 };
    for (int word = 0; word < CPU_RANDOM_WORDS; word++) cpu_random_word(&cpu_words[word]);
    blake2s_update(&input_pool, cpu_words, sizeof(cpu_words));
    uint8_t digest[BLAKE2S_HASH_BYTES];
    blake2s_final(&input_pool, digest);
    blake2s_state_t derive;
    blake2s_initialize(&derive);
    blake2s_update(&derive, crng_key, sizeof(crng_key));
    blake2s_update(&derive, digest, sizeof(digest));
    blake2s_final(&derive, crng_key);
    blake2s_initialize(&input_pool);
    blake2s_update(&input_pool, digest, sizeof(digest));
    wipe(digest, sizeof(digest));
    wipe(cpu_words, sizeof(cpu_words));
    pool_entropy_bits = 0;
    last_reseed_nanoseconds = system_timer_nanoseconds();
}

/* Seeds once enough entropy is credited, then reseeds every minute like Linux; returns 1 on the seeding call. */
static int crng_maybe_reseed_locked(void) {
    if (!crng_seeded) {
        if (pool_entropy_bits < RANDOM_SEED_BITS) return 0;
        crng_reseed_locked();
        crng_seeded = 1;
        return 1;
    }
    if (system_timer_nanoseconds() - last_reseed_nanoseconds >= RANDOM_RESEED_INTERVAL_NANOSECONDS) crng_reseed_locked();
    return 0;
}

static void report_seeded(int newly_seeded) {
    if (newly_seeded) serial_puts("[RANDOM] generator seeded with 256 bits of entropy\n");
}

/* Fast key erasure: the first half of a block replaces the key, the second half keys this request's stream. */
void random_bytes(void *buffer, uint64_t length) {
    uint8_t block[CHACHA20_BLOCK_BYTES], stream_key[CHACHA20_KEY_BYTES];
    uint64_t flags = spinlock_acquire_save(&pool_lock);
    int newly_seeded = crng_maybe_reseed_locked();
    chacha20_block(crng_key, 0, zero_nonce, block);
    bytes_copy(crng_key, block, CHACHA20_KEY_BYTES);
    bytes_copy(stream_key, block + CHACHA20_KEY_BYTES, CHACHA20_KEY_BYTES);
    spinlock_release_restore(&pool_lock, flags);
    report_seeded(newly_seeded);
    uint8_t *output = buffer;
    for (uint32_t counter = 0; length; counter++) {
        chacha20_block(stream_key, counter, zero_nonce, block);
        uint64_t chunk = length < CHACHA20_BLOCK_BYTES ? length : CHACHA20_BLOCK_BYTES;
        bytes_copy(output, block, chunk);
        output += chunk;
        length -= chunk;
    }
    wipe(block, sizeof(block));
    wipe(stream_key, sizeof(stream_key));
}

uint64_t random_u64(void) {
    uint64_t value;
    random_bytes(&value, sizeof(value));
    return value;
}

int random_is_seeded(void) {
    if (crng_seeded) return 1;
    uint64_t flags = spinlock_acquire_save(&pool_lock);
    int newly_seeded = crng_maybe_reseed_locked();
    spinlock_release_restore(&pool_lock, flags);
    report_seeded(newly_seeded);
    return crng_seeded;
}

void random_add_entropy(const void *data, uint64_t length, uint64_t entropy_bits) {
    uint64_t flags = spinlock_acquire_save(&pool_lock);
    blake2s_update(&input_pool, data, length);
    pool_entropy_bits += entropy_bits;
    spinlock_release_restore(&pool_lock, flags);
}

/* One SipHash round, the permutation Linux fast_mix uses. */
static void fast_mix(uint64_t *words) {
    words[0] += words[1]; words[1] = (words[1] << 13 | words[1] >> 51) ^ words[0]; words[0] = words[0] << 32 | words[0] >> 32;
    words[2] += words[3]; words[3] = (words[3] << 16 | words[3] >> 48) ^ words[2];
    words[0] += words[3]; words[3] = (words[3] << 21 | words[3] >> 43) ^ words[0];
    words[2] += words[1]; words[1] = (words[1] << 17 | words[1] >> 47) ^ words[2]; words[2] = words[2] << 32 | words[2] >> 32;
}

void random_add_interrupt_entropy(uint64_t vector) {
    if (!pool_ready) return;
    fast_pool_t *pool = &fast_pools[per_cpu_current()->index];
    pool->words[0] ^= cycle_counter();
    pool->words[1] ^= vector;
    fast_mix(pool->words);
    if (++pool->count < INTERRUPTS_PER_CREDITED_BIT) return;
    pool->count = 0;
    random_add_entropy(pool->words, sizeof(pool->words), 1);
}

int random_collect_timer_entropy(int (*sleep_until)(uint64_t deadline)) {
    uint64_t samples[2] = { cycle_counter(), 0 };
    int result = sleep_until(system_timer_nanoseconds() + TIMER_JITTER_NANOSECONDS);
    samples[1] = cycle_counter();
    random_add_entropy(samples, sizeof(samples), 1);
    return result;
}

static int bytes_equal(const uint8_t *left, const uint8_t *right, uint64_t length) {
    uint8_t difference = 0;
    for (uint64_t byte = 0; byte < length; byte++) difference |= left[byte] ^ right[byte];
    return difference == 0;
}

/* RFC 8439 section 2.3.2 and RFC 7693 appendix B ("abc"). */
static int random_known_answer_test(void) {
    static const uint8_t chacha_nonce[CHACHA20_NONCE_BYTES] = { 0, 0, 0, 9, 0, 0, 0, 0x4a, 0, 0, 0, 0 };
    static const uint8_t chacha_expected[CHACHA20_BLOCK_BYTES] = {
        0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15, 0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4,
        0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03, 0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e,
        0xd2, 0x82, 0x64, 0x46, 0x07, 0x9f, 0xaa, 0x09, 0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
        0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9, 0xcb, 0xd0, 0x83, 0xe8, 0xa2, 0x50, 0x3c, 0x4e,
    };
    static const uint8_t blake_expected[BLAKE2S_HASH_BYTES] = {
        0x50, 0x8C, 0x5E, 0x8C, 0x32, 0x7C, 0x14, 0xE2, 0xE1, 0xA7, 0x2B, 0xA3, 0x4E, 0xEB, 0x45, 0x2F,
        0x37, 0x45, 0x8B, 0x20, 0x9E, 0xD6, 0x3A, 0x29, 0x4D, 0x99, 0x9B, 0x4C, 0x86, 0x67, 0x59, 0x82,
    };
    uint8_t key[CHACHA20_KEY_BYTES], block[CHACHA20_BLOCK_BYTES], digest[BLAKE2S_HASH_BYTES];
    for (int byte = 0; byte < CHACHA20_KEY_BYTES; byte++) key[byte] = (uint8_t)byte;
    chacha20_block(key, 1, chacha_nonce, block);
    blake2s_state_t state;
    blake2s_initialize(&state);
    blake2s_update(&state, "abc", 3);
    blake2s_final(&state, digest);
    return bytes_equal(block, chacha_expected, sizeof(block)) && bytes_equal(digest, blake_expected, sizeof(digest));
}

void random_initialize(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    cpu_has_rdrand = (ecx & CPUID_FEATURES_ECX_RDRAND) != 0;
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax >= 7) {
        __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
        cpu_has_rdseed = (ebx & CPUID_STRUCTURED_EBX_RDSEED) != 0;
    }
    serial_puts(random_known_answer_test() ? "OCARINA-RANDOM-KAT-OK\n" : "[RANDOM] ChaCha20/BLAKE2s self-test FAILED\n");
    blake2s_initialize(&input_pool);
    pool_ready = 1;
    uint64_t boot_state[2] = { cycle_counter(), system_timer_nanoseconds() };
    random_add_entropy(boot_state, sizeof(boot_state), 0);
    uint64_t cpu_words[CPU_RANDOM_WORDS];
    int cpu_words_read = 0;
    while (cpu_words_read < CPU_RANDOM_WORDS && cpu_random_word(&cpu_words[cpu_words_read])) cpu_words_read++;
    random_add_entropy(cpu_words, sizeof(cpu_words), cpu_words_read == CPU_RANDOM_WORDS ? RANDOM_SEED_BITS : 0);
    wipe(cpu_words, sizeof(cpu_words));
    serial_puts(cpu_has_rdseed ? "[RANDOM] CPU entropy source: RDSEED\n" : cpu_has_rdrand ? "[RANDOM] CPU entropy source: RDRAND\n"
                               : "[RANDOM] no CPU entropy source: seeding from interrupts and timer jitter\n");
    random_is_seeded();
}
