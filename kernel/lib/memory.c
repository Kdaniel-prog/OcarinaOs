/* kernel/lib/memory.c — the C library memset that GCC may call from any kernel or Linux-shim object. */
#include "memory.h"

void *memset(void *destination, int value, size_t count) {
    void *cursor = destination;
    __asm__ volatile ("rep stosb" : "+D"(cursor), "+c"(count) : "a"(value) : "memory");
    return destination;
}
