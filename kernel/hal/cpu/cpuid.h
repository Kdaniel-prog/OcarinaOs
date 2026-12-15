/* kernel/hal/cpu/cpuid.h — the CPUID instruction (Intel SDM volume 2A, "CPUID"). */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t eax, ebx, ecx, edx;
} cpuid_registers_t;

static inline cpuid_registers_t cpuid_query(uint32_t leaf, uint32_t subleaf) {
    cpuid_registers_t registers;
    __asm__ volatile("cpuid" : "=a"(registers.eax), "=b"(registers.ebx), "=c"(registers.ecx), "=d"(registers.edx)
                             : "a"(leaf), "c"(subleaf));
    return registers;
}

/* Highest leaf of the range that starts at base (0 or 0x80000000). */
static inline uint32_t cpuid_maximum_leaf(uint32_t base) { return cpuid_query(base, 0).eax; }
