/* kernel/lib/memory.h — memset for GCC, and copy, move, zero and compare with string instructions (no SSE). */
#pragma once
#include <stddef.h>
#include <stdint.h>

void *memset(void *destination, int value, size_t count);

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define MEMORY_USES_SANITIZED_LIBRARY 1   /* fuzz builds: AddressSanitizer cannot see inside inline assembly */
#endif
#endif

#ifdef MEMORY_USES_SANITIZED_LIBRARY
static inline void memory_copy(void *destination, const void *source, uint64_t length) { __builtin_memcpy(destination, source, length); }
static inline void memory_move(void *destination, const void *source, uint64_t length) { __builtin_memmove(destination, source, length); }
static inline void memory_zero(void *destination, uint64_t length) { __builtin_memset(destination, 0, length); }
static inline void memory_set(void *destination, uint8_t value, uint64_t length) { __builtin_memset(destination, value, length); }
static inline int memory_equal(const void *left, const void *right, uint64_t length) { return __builtin_memcmp(left, right, length) == 0; }
#else
static inline void memory_copy(void *destination, const void *source, uint64_t length) {
    __asm__ volatile ("rep movsb" : "+D"(destination), "+S"(source), "+c"(length) : : "memory");
}

/* Overlapping ranges with the destination above the source copy backwards. */
static inline void memory_move(void *destination, const void *source, uint64_t length) {
    if ((uintptr_t)destination - (uintptr_t)source >= length) { memory_copy(destination, source, length); return; }
    uint8_t *last_destination = (uint8_t *)destination + length - 1;
    const uint8_t *last_source = (const uint8_t *)source + length - 1;
    __asm__ volatile ("std\n\trep movsb\n\tcld" : "+D"(last_destination), "+S"(last_source), "+c"(length) : : "memory", "cc");
}

static inline void memory_zero(void *destination, uint64_t length) {
    uint64_t words = length / sizeof(uint64_t), tail = length % sizeof(uint64_t);
    __asm__ volatile ("rep stosq" : "+D"(destination), "+c"(words) : "a"(0ULL) : "memory");
    __asm__ volatile ("rep stosb" : "+D"(destination), "+c"(tail) : "a"(0ULL) : "memory");
}

static inline void memory_set(void *destination, uint8_t value, uint64_t length) {
    __asm__ volatile ("rep stosb" : "+D"(destination), "+c"(length) : "a"(value) : "memory");
}

static inline int memory_equal(const void *left, const void *right, uint64_t length) {
    if (!length) return 1;
    uint8_t equal;
    __asm__ volatile ("repe cmpsb" : "=@cce"(equal), "+D"(left), "+S"(right), "+c"(length) : : "memory", "cc");
    return equal;
}
#endif
