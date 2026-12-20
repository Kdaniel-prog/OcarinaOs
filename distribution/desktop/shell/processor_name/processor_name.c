/* distribution/desktop/shell/processor_name/processor_name.c — CPUID leaves 0x80000002 to 0x80000004, which user programs may read. */
#include "processor_name/processor_name.h"
#include <cpuid.h>
#include <stdio.h>

#define BRAND_FIRST_LEAF 0x80000002u
#define BRAND_LEAF_COUNT 3u

void processor_name_read(char *name, int capacity) {
    unsigned int registers[BRAND_LEAF_COUNT * 4 + 1] = { 0 };
    name[0] = 0;
    if (__get_cpuid_max(0x80000000u, NULL) < BRAND_FIRST_LEAF + BRAND_LEAF_COUNT - 1) return;
    for (unsigned int leaf = 0; leaf < BRAND_LEAF_COUNT; leaf++)
        __get_cpuid(BRAND_FIRST_LEAF + leaf, &registers[leaf * 4], &registers[leaf * 4 + 1], &registers[leaf * 4 + 2], &registers[leaf * 4 + 3]);
    const char *brand = (const char *)registers;
    while (*brand == ' ') brand++;
    snprintf(name, (size_t)capacity, "%s", brand);
}
