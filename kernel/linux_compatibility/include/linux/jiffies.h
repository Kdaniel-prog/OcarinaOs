/* linux/jiffies.h — jiffies are the OcarinaOs timer ticks (HZ = CONFIG_HZ). */
#pragma once
#include <linux/types.h>
#include <linux/limits.h>
#include <linux/math.h>

#define HZ CONFIG_HZ
#define MAX_JIFFY_OFFSET ((LONG_MAX >> 1) - 1)

uint64_t linux_compatibility_ticks(void);
#define jiffies          ((unsigned long)linux_compatibility_ticks())
#define get_jiffies_64() ((u64)linux_compatibility_ticks())

#define time_after(a, b)          ((long)((b) - (a)) < 0)
#define time_before(a, b)         time_after(b, a)
#define time_after_eq(a, b)       ((long)((a) - (b)) >= 0)
#define time_before_eq(a, b)      time_after_eq(b, a)
#define time_in_range(a, b, c)    (time_after_eq(a, b) && time_before_eq(a, c))
#define time_after64(a, b)        time_after(a, b)
#define time_before64(a, b)       time_before(a, b)
#define time_is_after_jiffies(a)  time_before(jiffies, a)
#define time_is_before_jiffies(a) time_after(jiffies, a)
#define time_is_after_eq_jiffies(a)  time_before_eq(jiffies, a)
#define time_is_before_eq_jiffies(a) time_after_eq(jiffies, a)

static inline unsigned long msecs_to_jiffies(const unsigned int milliseconds)
{
    return DIV_ROUND_UP((unsigned long)milliseconds * HZ, 1000UL);
}

static inline unsigned long usecs_to_jiffies(const unsigned int microseconds)
{
    return DIV_ROUND_UP((unsigned long)microseconds * HZ, 1000000UL);
}

static inline unsigned long nsecs_to_jiffies(u64 nanoseconds)
{
    return DIV_ROUND_UP(nanoseconds * HZ, 1000000000ULL);
}

static inline unsigned int jiffies_to_msecs(const unsigned long ticks)
{
    return (unsigned int)(ticks * (1000UL / HZ));
}

static inline unsigned int jiffies_to_usecs(const unsigned long ticks)
{
    return (unsigned int)(ticks * (1000000UL / HZ));
}

#define round_jiffies(ticks)              (ticks)
#define round_jiffies_relative(ticks)     (ticks)
#define round_jiffies_up(ticks)           (ticks)
#define round_jiffies_up_relative(ticks)  (ticks)
