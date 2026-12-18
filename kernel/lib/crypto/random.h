/* kernel/lib/crypto/random.h — kernel random generator: ChaCha20 output keyed from a BLAKE2s entropy pool (see docs/kernel/kernel-hardening.md). */
#pragma once
#include <stdint.h>

/* Runs the RFC test vectors (OCARINA-RANDOM-KAT-OK) and seeds from RDSEED/RDRAND when the CPU has them. */
void random_initialize(void);
/* Fills buffer from the generator; never blocks (before seeding the output is only as good as the input so far). */
void random_bytes(void *buffer, uint64_t length);
uint64_t random_u64(void);
/* 1 once 256 bits of entropy have been credited and the generator was rekeyed from them. */
int  random_is_seeded(void);
/* Mixes data into the pool; entropy_bits is how much of it is unpredictable (0 for written or boot data). */
void random_add_entropy(const void *data, uint64_t length, uint64_t entropy_bits);
/* Called for every device interrupt: the cycle counter is mixed into a per-CPU pool, 1 bit credited per 64 interrupts. */
void random_add_interrupt_entropy(uint64_t vector);
/* Sleeps about 1 ms through sleep_until(deadline) and credits the timer jitter; returns what sleep_until returned. */
int  random_collect_timer_entropy(int (*sleep_until)(uint64_t deadline));
