/* kernel/linux/time.c — clock and sleep syscalls on the nanosecond system clock (see docs/scheduler.md). */
#include "task.h"
#include "../../kernel/sched/sched.h"
#include "platform/system_timer.h"
#include <stddef.h>

#define NANOSECONDS_PER_SECOND      1000000000ULL
#define NANOSECONDS_PER_MICROSECOND 1000ULL
#define HIGH_RESOLUTION_NANOSECONDS 1
#define CLOCK_PROCESS_CPUTIME_ID    2
#define CLOCK_THREAD_CPUTIME_ID     3
#define CLOCK_MONOTONIC_COARSE      6
#define KTIME_MAX                   ((uint64_t)INT64_MAX)   /* Linux: times past ~292 years saturate here */

uint64_t linux_monotonic_nanoseconds(void) { return system_timer_nanoseconds(); }

static int64_t realtime_nanoseconds(void) {
    return system_timer_realtime_offset() + (int64_t)system_timer_nanoseconds();
}

int64_t linux_realtime_seconds(void) { return realtime_nanoseconds() / (int64_t)NANOSECONDS_PER_SECOND; }

int linux_timespec_valid(const struct timespec *time) {
    return time->tv_sec >= 0 && time->tv_nsec >= 0 && (uint64_t)time->tv_nsec < NANOSECONDS_PER_SECOND;
}

/* Linux timespec64_to_ktime: saturates, so "sleep infinity" sleeps instead of wrapping to an expired time. */
static uint64_t timespec_to_nanoseconds(const struct timespec *time) {
    if (time->tv_sec < 0) return 0;
    if ((uint64_t)time->tv_sec >= KTIME_MAX / NANOSECONDS_PER_SECOND) return KTIME_MAX;
    return (uint64_t)time->tv_sec * NANOSECONDS_PER_SECOND + (uint64_t)time->tv_nsec;
}

static uint64_t add_saturated(uint64_t now, uint64_t duration) {
    return duration >= KTIME_MAX - now ? KTIME_MAX : now + duration;
}

static void nanoseconds_to_timespec(uint64_t nanoseconds, struct timespec *destination) {
    destination->tv_sec  = (int64_t)(nanoseconds / NANOSECONDS_PER_SECOND);
    destination->tv_nsec = (int64_t)(nanoseconds % NANOSECONDS_PER_SECOND);
}

static uint64_t ticks_rounded_up(uint64_t nanoseconds) {
    return (nanoseconds + SYSTEM_TIMER_NANOSECONDS_PER_TICK - 1) / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
}

uint64_t linux_timespec_to_ticks(const struct timespec *duration) {
    return ticks_rounded_up(timespec_to_nanoseconds(duration));
}

/* Monotonic deadline in nanoseconds; an absolute CLOCK_REALTIME time is moved onto the monotonic clock. */
static uint64_t deadline_nanoseconds(const struct timespec *time, int clock, int absolute) {
    if (!absolute) return add_saturated(system_timer_nanoseconds(), timespec_to_nanoseconds(time));
    int64_t deadline = (int64_t)timespec_to_nanoseconds(time);
    if (clock == CLOCK_REALTIME) deadline -= system_timer_realtime_offset();
    return deadline > 0 ? (uint64_t)deadline : 1;
}

/* tick_count deadline for the tick-based waits (futex, poll, timerfd); an expired time times out at once. */
uint64_t linux_deadline_from_timespec(const struct timespec *time, int clock, int absolute) {
    uint64_t deadline = ticks_rounded_up(deadline_nanoseconds(time, clock, absolute));
    return deadline ? deadline : 1;
}

static uint64_t process_runtime(const process_t *process) {
    uint64_t runtime = 0;
    for (const thread_t *thread = process->threads; thread; thread = thread->process_next) runtime += sched_thread_runtime(thread);
    return runtime;
}

static void fill_timespec(struct timespec *destination, int clock) {
    switch (clock) {
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:   nanoseconds_to_timespec((uint64_t)realtime_nanoseconds(), destination); return;
    case CLOCK_PROCESS_CPUTIME_ID: nanoseconds_to_timespec(process_runtime(sched_current()->process), destination); return;
    case CLOCK_THREAD_CPUTIME_ID:  nanoseconds_to_timespec(sched_thread_runtime(sched_current()), destination); return;
    default:                       nanoseconds_to_timespec(system_timer_nanoseconds(), destination); return;
    }
}

static int clock_valid(uint64_t clock) { return clock <= CLOCK_BOOTTIME; }

static int64_t sys_clock_gettime(uint64_t clock, uint64_t time_address) {
    if (!clock_valid(clock)) return -EINVAL;
    if (!user_range_valid(time_address, sizeof(struct timespec))) return -EFAULT;
    fill_timespec((struct timespec *)time_address, (int)clock);
    return 0;
}

static int64_t sys_clock_getres(uint64_t clock, uint64_t resolution_address) {
    if (!clock_valid(clock)) return -EINVAL;
    if (!resolution_address) return 0;
    if (!user_range_valid(resolution_address, sizeof(struct timespec))) return -EFAULT;
    int coarse = clock == CLOCK_REALTIME_COARSE || clock == CLOCK_MONOTONIC_COARSE;
    nanoseconds_to_timespec(coarse ? SYSTEM_TIMER_NANOSECONDS_PER_TICK : HIGH_RESOLUTION_NANOSECONDS,
                            (struct timespec *)resolution_address);
    return 0;
}

static int64_t sys_gettimeofday(uint64_t time_address) {
    if (!time_address) return 0;
    if (!user_range_valid(time_address, sizeof(struct timeval))) return -EFAULT;
    uint64_t now = (uint64_t)realtime_nanoseconds();
    struct timeval *destination = (struct timeval *)time_address;
    destination->tv_sec  = (int64_t)(now / NANOSECONDS_PER_SECOND);
    destination->tv_usec = (int64_t)(now % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND);
    return 0;
}

static int64_t sys_time(uint64_t time_address) {
    int64_t now = linux_realtime_seconds();
    if (time_address) {
        if (!user_range_valid(time_address, sizeof(int64_t))) return -EFAULT;
        *(int64_t *)time_address = now;
    }
    return now;
}

static int64_t sleep_until(uint64_t deadline, uint64_t remaining_address) {
    for (;;) {
        int result = linux_sleep_until(deadline);
        if (result == WAIT_TIMED_OUT) return 0;
        if (result != WAIT_INTERRUPTED) continue;
        if (remaining_address && user_range_valid(remaining_address, sizeof(struct timespec))) {
            uint64_t now = system_timer_nanoseconds();
            nanoseconds_to_timespec(deadline > now ? deadline - now : 0, (struct timespec *)remaining_address);
        }
        return -EINTR;
    }
}

static int64_t sys_nanosleep(uint64_t request_address, uint64_t remaining_address) {
    if (!user_range_valid(request_address, sizeof(struct timespec))) return -EFAULT;
    const struct timespec *request = (const struct timespec *)request_address;
    if (!linux_timespec_valid(request)) return -EINVAL;
    return sleep_until(deadline_nanoseconds(request, CLOCK_MONOTONIC, 0), remaining_address);
}

static int64_t sys_clock_nanosleep(uint64_t clock, uint64_t flags, uint64_t request_address, uint64_t remaining_address) {
    if (!clock_valid(clock)) return -EINVAL;
    if (!user_range_valid(request_address, sizeof(struct timespec))) return -EFAULT;
    const struct timespec *request = (const struct timespec *)request_address;
    if (!linux_timespec_valid(request)) return -EINVAL;
    int absolute = (flags & TIMER_ABSTIME) != 0;
    return sleep_until(deadline_nanoseconds(request, (int)clock, absolute), absolute ? 0 : remaining_address);
}

void linux_register_time_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 35,  sys_nanosleep);
    SYSCALL(table, 96,  sys_gettimeofday);
    SYSCALL(table, 201, sys_time);
    SYSCALL(table, 228, sys_clock_gettime);
    SYSCALL(table, 229, sys_clock_getres);
    SYSCALL(table, 230, sys_clock_nanosleep);
}
