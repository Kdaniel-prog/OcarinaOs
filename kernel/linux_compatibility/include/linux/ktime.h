/* linux/ktime.h — nanosecond time values derived from the timer tick. */
#pragma once
#include <linux/types.h>
#include <linux/jiffies.h>

#define MSEC_PER_SEC   1000L
#define USEC_PER_MSEC  1000L
#define NSEC_PER_USEC  1000L
#define NSEC_PER_MSEC  1000000L
#define USEC_PER_SEC   1000000L
#define NSEC_PER_SEC   1000000000L
#define KTIME_MAX      ((s64)~((u64)1 << 63))

typedef s64 ktime_t;

static inline ktime_t ktime_get(void)
{
    return (ktime_t)get_jiffies_64() * (NSEC_PER_SEC / HZ);
}

#define ktime_get_ns()            ((u64)ktime_get())
#define ktime_get_raw()           ktime_get()
#define ktime_get_raw_ns()        ktime_get_ns()
#define ktime_get_boottime()      ktime_get()
#define ktime_get_boottime_ns()   ktime_get_ns()
#define ktime_get_mono_fast_ns()  ktime_get_ns()
#define ktime_get_seconds()       ((s64)(ktime_get() / NSEC_PER_SEC))
#define ktime_set(seconds, nanoseconds) ((ktime_t)(seconds) * NSEC_PER_SEC + (s64)(nanoseconds))
#define ktime_add(first, second)  ((first) + (second))
#define ktime_sub(first, second)  ((first) - (second))
#define ktime_add_ns(time, nanoseconds)   ((time) + (s64)(nanoseconds))
#define ktime_add_us(time, microseconds)  ((time) + (s64)(microseconds) * NSEC_PER_USEC)
#define ktime_add_ms(time, milliseconds)  ((time) + (s64)(milliseconds) * NSEC_PER_MSEC)
#define ktime_to_ns(time)         ((s64)(time))
#define ktime_to_us(time)         ((s64)(time) / NSEC_PER_USEC)
#define ktime_to_ms(time)         ((s64)(time) / NSEC_PER_MSEC)
#define ns_to_ktime(nanoseconds)  ((ktime_t)(nanoseconds))
#define us_to_ktime(microseconds) ((ktime_t)(microseconds) * NSEC_PER_USEC)
#define ms_to_ktime(milliseconds) ((ktime_t)(milliseconds) * NSEC_PER_MSEC)
#define ktime_compare(first, second) ((first) < (second) ? -1 : (first) > (second) ? 1 : 0)
#define ktime_after(first, second)   ((first) > (second))
#define ktime_before(first, second)  ((first) < (second))
#define ktime_us_delta(later, earlier) ktime_to_us(ktime_sub(later, earlier))
#define ktime_ms_delta(later, earlier) ktime_to_ms(ktime_sub(later, earlier))
#define ktime_divns(time, divisor)     ((s64)(time) / (s64)(divisor))
