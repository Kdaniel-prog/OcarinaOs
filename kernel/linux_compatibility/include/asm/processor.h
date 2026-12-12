/* asm/processor.h — CPU relax hint for spin loops. */
#pragma once

static inline void cpu_relax(void)
{
    __asm__ __volatile__("pause" : : : "memory");
}
