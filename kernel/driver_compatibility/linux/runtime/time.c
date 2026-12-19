/* kernel/driver_compatibility/linux/runtime/time.c — ktime clocks, hrtimers on the event thread, jiffies rounding. */
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/timerqueue.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include <linux/math64.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

static struct timerqueue_head pending_hrtimers = { .rb_root = RB_ROOT_CACHED };
static struct hrtimer *running_hrtimer;

ktime_t ktime_get(void)
{
    return (ktime_t)linux_compatibility_monotonic_nanoseconds();
}

time64_t ktime_get_seconds(void)
{
    return ktime_get() / NSEC_PER_SEC;
}

/* There is no suspend and no TAI correction, so boot time equals monotonic time and TAI equals real time. */
ktime_t ktime_get_with_offset(enum tk_offsets offset)
{
    if (offset == TK_OFFS_BOOT)
        return ktime_get();
    return ktime_get() + linux_compatibility_realtime_offset_nanoseconds();
}

ktime_t ktime_mono_to_any(ktime_t monotonic, enum tk_offsets offset)
{
    return offset == TK_OFFS_BOOT ? monotonic : monotonic + linux_compatibility_realtime_offset_nanoseconds();
}

/* Coarse clocks tick with jiffies. */
ktime_t ktime_get_coarse_with_offset(enum tk_offsets offset)
{
    return ktime_get_with_offset(offset) / TICK_NSEC * TICK_NSEC;
}

struct timespec64 ns_to_timespec64(const s64 nanoseconds)
{
    s32 remainder;
    struct timespec64 result = { .tv_sec = div_s64_rem(nanoseconds, NSEC_PER_SEC, &remainder) };
    if (remainder < 0) {
        remainder += NSEC_PER_SEC;
        result.tv_sec--;
    }
    result.tv_nsec = remainder;
    return result;
}

ktime_t ktime_add_safe(const ktime_t first, const ktime_t second)
{
    ktime_t sum;
    return check_add_overflow(first, second, &sum) ? KTIME_MAX : sum;
}

void hrtimer_setup(struct hrtimer *timer, enum hrtimer_restart (*function)(struct hrtimer *), clockid_t clock_id,
                   enum hrtimer_mode mode)
{
    (void)clock_id;
    (void)mode;
    memset(timer, 0, sizeof(*timer));
    timerqueue_init(&timer->node);
    timer->function = function;
}

static void hrtimer_dequeue(struct hrtimer *timer)
{
    if (timer->state & HRTIMER_STATE_ENQUEUED) {
        timerqueue_del(&pending_hrtimers, &timer->node);
        timer->state = HRTIMER_STATE_INACTIVE;
    }
}

void hrtimer_start_range_ns(struct hrtimer *timer, ktime_t expires, u64 slack, const enum hrtimer_mode mode)
{
    hrtimer_dequeue(timer);
    if (mode & HRTIMER_MODE_REL)
        expires = ktime_add_safe(expires, ktime_get());
    hrtimer_set_expires_range_ns(timer, expires, slack);
    timerqueue_add(&pending_hrtimers, &timer->node);
    timer->state = HRTIMER_STATE_ENQUEUED;
    linux_compatibility_event_thread_wake();
}

/* Callbacks run on the event thread under the shim lock, so none is mid-flight while the caller runs. */
int hrtimer_try_to_cancel(struct hrtimer *timer)
{
    bool was_queued = timer->state & HRTIMER_STATE_ENQUEUED;
    hrtimer_dequeue(timer);
    return was_queued;
}

int hrtimer_cancel(struct hrtimer *timer)
{
    return hrtimer_try_to_cancel(timer);
}

bool hrtimer_active(const struct hrtimer *timer)
{
    return timer->state != HRTIMER_STATE_INACTIVE || running_hrtimer == timer;
}

ktime_t hrtimer_cb_get_time(const struct hrtimer *timer)
{
    (void)timer;
    return ktime_get();
}

u64 hrtimer_forward(struct hrtimer *timer, ktime_t now, ktime_t interval)
{
    ktime_t delta = ktime_sub(now, hrtimer_get_expires(timer));
    if (delta < 0)
        return 0;
    u64 overruns = 1;
    if (delta >= interval) {
        overruns = ktime_divns(delta, interval);
        hrtimer_add_expires_ns(timer, overruns * interval);
        if (hrtimer_get_expires_tv64(timer) > now)
            return overruns;
        overruns++;
    }
    hrtimer_add_expires(timer, interval);
    return overruns;
}

void linux_compatibility_hrtimers_run(void)
{
    struct timerqueue_node *node;
    while ((node = timerqueue_getnext(&pending_hrtimers)) && node->expires <= ktime_get()) {
        struct hrtimer *timer = container_of(node, struct hrtimer, node);
        hrtimer_dequeue(timer);
        running_hrtimer = timer;
        enum hrtimer_restart restart = timer->function(timer);
        running_hrtimer = NULL;
        if (restart == HRTIMER_RESTART && !(timer->state & HRTIMER_STATE_ENQUEUED)) {
            timerqueue_add(&pending_hrtimers, &timer->node);
            timer->state = HRTIMER_STATE_ENQUEUED;
        }
    }
}

/* The first tick at or after the earliest hrtimer, 0 when none is queued. */
unsigned long linux_compatibility_hrtimers_next_tick(void)
{
    struct timerqueue_node *node = timerqueue_getnext(&pending_hrtimers);
    if (!node)
        return 0;
    ktime_t remaining = node->expires - ktime_get();
    return jiffies + (remaining > 0 ? DIV_ROUND_UP_ULL((u64)remaining, TICK_NSEC) : 0);
}

unsigned int jiffies_to_usecs(const unsigned long ticks)
{
    return ticks * (USEC_PER_SEC / HZ);
}

unsigned int jiffies_to_msecs(const unsigned long ticks)
{
    return ticks * (MSEC_PER_SEC / HZ);
}

/* Timers are batched to whole seconds so idle periodic work wakes the CPU less often. */
unsigned long round_jiffies(unsigned long ticks)
{
    unsigned long rounded = rounddown(ticks, HZ);
    if (ticks - rounded >= HZ / 4)
        rounded += HZ;
    return time_after(rounded, jiffies) ? rounded : ticks;
}

unsigned long round_jiffies_up(unsigned long ticks)
{
    return roundup(ticks, HZ);
}

unsigned long round_jiffies_relative(unsigned long ticks)
{
    return round_jiffies(ticks + jiffies) - jiffies;
}

struct __kernel_old_timeval ns_to_kernel_old_timeval(s64 nanoseconds)
{
    struct timespec64 time = ns_to_timespec64(nanoseconds);
    return (struct __kernel_old_timeval){ .tv_sec = time.tv_sec, .tv_usec = time.tv_nsec / NSEC_PER_USEC };
}
