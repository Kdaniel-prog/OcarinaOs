/* kernel/lib/memory.h — memset for the code GCC emits itself (-ftrivial-auto-var-init=zero, struct zeroing). */
#pragma once
#include <stddef.h>

void *memset(void *destination, int value, size_t count);
