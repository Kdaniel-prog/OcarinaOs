/* linux/cpumask.h — CPU sets (fixed-size bitmaps, CONFIG_CPUMASK_OFFSTACK off). */
#pragma once
#include <linux/types.h>
#include <linux/bits.h>
#include <linux/gfp_types.h>

struct cpumask {
    unsigned long bits[BITS_TO_LONGS(CONFIG_NR_CPUS)];
};

typedef struct cpumask cpumask_var_t[1];

static inline bool alloc_cpumask_var(cpumask_var_t *mask, gfp_t flags)
{
    (void)flags;
    for (unsigned int word = 0; word < BITS_TO_LONGS(CONFIG_NR_CPUS); word++)
        (*mask)->bits[word] = 0;
    return true;
}

#define zalloc_cpumask_var(mask, flags) alloc_cpumask_var(mask, flags)
#define free_cpumask_var(mask)          do { (void)(mask); } while (0)

static inline void cpumask_copy(struct cpumask *destination, const struct cpumask *source)
{
    *destination = *source;
}

static inline void cpumask_set_cpu(unsigned int cpu, struct cpumask *mask)
{
    mask->bits[BIT_WORD(cpu)] |= BIT_MASK(cpu);
}

static inline bool cpumask_test_cpu(int cpu, const struct cpumask *mask)
{
    return (mask->bits[BIT_WORD(cpu)] & BIT_MASK(cpu)) != 0;
}
