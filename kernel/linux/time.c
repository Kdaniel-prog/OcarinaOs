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
#define USER_HZ                     100
#define ADJ_OFFSET            0x0001
#define ADJ_FREQUENCY         0x0002
#define ADJ_MAXERROR          0x0004
#define ADJ_ESTERROR          0x0008
#define ADJ_STATUS            0x0010
#define ADJ_TIMECONST         0x0020
#define ADJ_TAI               0x0080
#define ADJ_SETOFFSET         0x0100
#define ADJ_MICRO             0x1000
#define ADJ_NANO              0x2000
#define ADJ_TICK              0x4000
#define ADJ_ADJTIME           0x8000
#define ADJ_OFFSET_READONLY   0x2000   /* with ADJ_ADJTIME: ADJ_OFFSET_SS_READ */
#define STA_PLL               0x0001
#define STA_UNSYNC            0x0040
#define STA_CLOCKERR          0x1000
#define STA_NANO              0x2000
#define STA_READ_ONLY         0xFF00
#define TIME_OK               0
#define TIME_ERROR            5
#define PPM_SCALE             65536LL                 /* timex.freq is parts per million << 16 */
#define MAXIMUM_FREQUENCY     (500 * PPM_SCALE)        /* Linux MAXFREQ: 500 ppm */
#define SLEW_DIVISOR          2000                     /* adjtime slews 0.5 ms per second, as Linux */
#define PHASE_LIMIT           16000000                 /* NTP_PHASE_LIMIT in microseconds */
#define MAXIMUM_TIME_CONSTANT 10
#define FOLD_MAXIMUM_NANOSECONDS 1000000000000ULL

/* NTP state of CLOCK_REALTIME (adjtimex); the frequency and slew are folded into the realtime offset when read. */
static struct {
    int64_t  slew_remaining;   // nanoseconds still to slew, signed
    int64_t  frequency;        // timex.freq units
    uint64_t folded_at;        // monotonic nanoseconds
    int32_t  status;
    int64_t  maximum_error, estimated_error, time_constant, tick;
    int32_t  tai;
} clock_state = { .status = STA_UNSYNC, .maximum_error = PHASE_LIMIT, .estimated_error = PHASE_LIMIT,
                  .time_constant = 2, .tick = 1000000 / USER_HZ };
static struct timezone system_timezone;
#define KTIME_MAX                   ((uint64_t)INT64_MAX)   /* Linux: times past ~292 years saturate here */

uint64_t linux_monotonic_nanoseconds(void) { return system_timer_nanoseconds(); }

static int64_t magnitude(int64_t value) { return value < 0 ? -value : value; }

/* Applies the frequency correction and the slew accumulated since the last fold. */
static int64_t realtime_offset(void) {
    uint64_t now = system_timer_nanoseconds();
    int64_t offset = system_timer_realtime_offset();
    while (clock_state.folded_at < now) {
        uint64_t elapsed = now - clock_state.folded_at;
        if (elapsed > FOLD_MAXIMUM_NANOSECONDS) elapsed = FOLD_MAXIMUM_NANOSECONDS;
        offset += (int64_t)(elapsed / 1000) * clock_state.frequency / (PPM_SCALE * 1000);
        int64_t slew = (int64_t)(elapsed / SLEW_DIVISOR);
        if (slew > magnitude(clock_state.slew_remaining)) slew = magnitude(clock_state.slew_remaining);
        if (clock_state.slew_remaining < 0) slew = -slew;
        offset += slew;
        clock_state.slew_remaining -= slew;
        clock_state.folded_at += elapsed;
    }
    system_timer_set_realtime_offset(offset);
    return offset;
}

static int64_t realtime_nanoseconds(void) {
    int64_t offset = realtime_offset();
    return offset + (int64_t)system_timer_nanoseconds();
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
uint64_t linux_deadline_nanoseconds(const struct timespec *time, int clock, int absolute) {
    if (!absolute) return add_saturated(system_timer_nanoseconds(), timespec_to_nanoseconds(time));
    int64_t deadline = (int64_t)timespec_to_nanoseconds(time);
    if (clock == CLOCK_REALTIME) deadline -= realtime_offset();
    return deadline > 0 ? (uint64_t)deadline : 1;
}

/* tick_count deadline for the tick-based waits (futex, poll, timerfd); an expired time times out at once. */
uint64_t linux_deadline_from_timespec(const struct timespec *time, int clock, int absolute) {
    uint64_t deadline = ticks_rounded_up(linux_deadline_nanoseconds(time, clock, absolute));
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

static int timespec_valid(const struct timespec *time) {
    return time->tv_sec >= 0 && time->tv_nsec >= 0 && (uint64_t)time->tv_nsec < NANOSECONDS_PER_SECOND;
}

static int64_t sys_clock_gettime(uint64_t clock, uint64_t time_address) {
    if (!clock_valid(clock)) return -EINVAL;
    struct timespec now;
    fill_timespec(&now, (int)clock);
    return copy_to_user(time_address, &now, sizeof(now));
}

static int64_t sys_clock_getres(uint64_t clock, uint64_t resolution_address) {
    if (!clock_valid(clock)) return -EINVAL;
    if (!resolution_address) return 0;
    int coarse = clock == CLOCK_REALTIME_COARSE || clock == CLOCK_MONOTONIC_COARSE;
    struct timespec resolution;
    nanoseconds_to_timespec(coarse ? SYSTEM_TIMER_NANOSECONDS_PER_TICK : HIGH_RESOLUTION_NANOSECONDS, &resolution);
    return copy_to_user(resolution_address, &resolution, sizeof(resolution));
}

static int64_t sys_gettimeofday(uint64_t time_address, uint64_t timezone_address) {
    if (time_address) {
        uint64_t now = (uint64_t)realtime_nanoseconds();
        struct timeval value = {
            .tv_sec  = (int64_t)(now / NANOSECONDS_PER_SECOND),
            .tv_usec = (int64_t)(now % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND),
        };
        if (copy_to_user(time_address, &value, sizeof(value)) < 0) return -EFAULT;
    }
    if (timezone_address && copy_to_user(timezone_address, &system_timezone, sizeof(system_timezone)) < 0) return -EFAULT;
    return 0;
}

/* Steps CLOCK_REALTIME to the given Unix time; any slew in progress is dropped, as Linux does on a step. */
static void set_realtime(int64_t unix_nanoseconds) {
    realtime_offset();
    clock_state.slew_remaining = 0;
    system_timer_set_realtime_offset(unix_nanoseconds - (int64_t)system_timer_nanoseconds());
}

static int may_set_time(void) { return linux_current_process()->uid == 0; }   // CAP_SYS_TIME

static int64_t sys_clock_settime(uint64_t clock, uint64_t time_address) {
    struct timespec time;
    if (copy_from_user(&time, time_address, sizeof(time)) < 0) return -EFAULT;
    if (!clock_valid(clock)) return -EINVAL;
    if (clock != CLOCK_REALTIME) return -EINVAL;
    if (!timespec_valid(&time)) return -EINVAL;
    if (!may_set_time()) return -EPERM;
    set_realtime((int64_t)timespec_to_nanoseconds(&time));
    return 0;
}

static int64_t sys_settimeofday(uint64_t time_address, uint64_t timezone_address) {
    struct timeval time = { 0, 0 };
    struct timezone zone = { 0, 0 };
    if (time_address) {
        if (copy_from_user(&time, time_address, sizeof(time)) < 0) return -EFAULT;
        if (time.tv_usec < 0 || (uint64_t)time.tv_usec >= NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND || time.tv_sec < 0)
            return -EINVAL;
    }
    if (timezone_address) {
        if (copy_from_user(&zone, timezone_address, sizeof(zone)) < 0) return -EFAULT;
        if (zone.tz_minuteswest < -15 * 60 || zone.tz_minuteswest > 15 * 60) return -EINVAL;
    }
    if (!may_set_time()) return -EPERM;
    if (timezone_address) system_timezone = zone;
    if (time_address) set_realtime(time.tv_sec * (int64_t)NANOSECONDS_PER_SECOND + time.tv_usec * (int64_t)NANOSECONDS_PER_MICROSECOND);
    return 0;
}

/* timekeeping_validate_timex() */
static int64_t timex_validate(const struct timex *request) {
    uint32_t modes = request->modes;
    if (modes & ADJ_ADJTIME) {
        if (!(modes & ADJ_OFFSET)) return -EINVAL;
        if (!(modes & ADJ_OFFSET_READONLY) && !may_set_time()) return -EPERM;
    } else {
        if (modes && !may_set_time()) return -EPERM;
        if ((modes & ADJ_TICK) && (request->tick < 900000 / USER_HZ || request->tick > 1100000 / USER_HZ)) return -EINVAL;
    }
    if (modes & ADJ_SETOFFSET) {
        if (!may_set_time()) return -EPERM;
        int64_t limit = (modes & ADJ_NANO) ? (int64_t)NANOSECONDS_PER_SECOND : (int64_t)(NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND);
        if (request->time.tv_usec < 0 || request->time.tv_usec >= limit) return -EINVAL;
    }
    return 0;
}

static int64_t timex_unit(void) { return (clock_state.status & STA_NANO) ? 1 : (int64_t)NANOSECONDS_PER_MICROSECOND; }

/* adjtime(): the old remaining slew comes back in offset, in microseconds. */
static void timex_adjust_once(struct timex *request) {
    int64_t remaining = clock_state.slew_remaining / (int64_t)NANOSECONDS_PER_MICROSECOND;
    if (!(request->modes & ADJ_OFFSET_READONLY)) clock_state.slew_remaining = request->offset * (int64_t)NANOSECONDS_PER_MICROSECOND;
    request->offset = remaining;
}

static void timex_apply(const struct timex *request) {
    uint32_t modes = request->modes;
    if (modes & ADJ_STATUS) clock_state.status = (clock_state.status & STA_READ_ONLY) | (request->status & ~STA_READ_ONLY);
    if (modes & ADJ_NANO) clock_state.status |= STA_NANO;
    if (modes & ADJ_MICRO) clock_state.status &= ~STA_NANO;
    if (modes & ADJ_SETOFFSET)
        set_realtime(realtime_nanoseconds() + request->time.tv_sec * (int64_t)NANOSECONDS_PER_SECOND + request->time.tv_usec * timex_unit());
    if (modes & ADJ_MAXERROR) clock_state.maximum_error = request->maxerror < PHASE_LIMIT ? request->maxerror : PHASE_LIMIT;
    if (modes & ADJ_ESTERROR) clock_state.estimated_error = request->esterror;
    if (modes & ADJ_TIMECONST)
        clock_state.time_constant = request->constant < 0 ? 0 : request->constant > MAXIMUM_TIME_CONSTANT ? MAXIMUM_TIME_CONSTANT : request->constant;
    if ((modes & ADJ_TAI) && request->constant >= 0) clock_state.tai = (int32_t)request->constant;
    if (modes & ADJ_FREQUENCY)
        clock_state.frequency = request->freq > MAXIMUM_FREQUENCY ? MAXIMUM_FREQUENCY : request->freq < -MAXIMUM_FREQUENCY ? -MAXIMUM_FREQUENCY : request->freq;
    if ((modes & ADJ_OFFSET) && (clock_state.status & STA_PLL)) clock_state.slew_remaining = request->offset * timex_unit();
    if (modes & ADJ_TICK) clock_state.tick = request->tick;
}

static void timex_report(struct timex *request) {
    if (!(request->modes & ADJ_ADJTIME)) request->offset = clock_state.slew_remaining / timex_unit();
    request->freq = clock_state.frequency;
    request->maxerror = clock_state.maximum_error;
    request->esterror = clock_state.estimated_error;
    request->status = clock_state.status;
    request->constant = clock_state.time_constant;
    request->precision = HIGH_RESOLUTION_NANOSECONDS;
    request->tolerance = MAXIMUM_FREQUENCY;
    request->tick = clock_state.tick;
    request->ppsfreq = request->jitter = request->stabil = request->jitcnt = request->calcnt = request->errcnt = request->stbcnt = 0;
    request->shift = 0;
    request->tai = clock_state.tai;
    int64_t now = realtime_nanoseconds();
    request->time.tv_sec = now / (int64_t)NANOSECONDS_PER_SECOND;
    request->time.tv_usec = now % (int64_t)NANOSECONDS_PER_SECOND / timex_unit();
}

static int64_t sys_clock_adjtime(uint64_t clock, uint64_t timex_address) {
    if (!clock_valid(clock)) return -EINVAL;
    if (clock != CLOCK_REALTIME) return -EOPNOTSUPP;
    struct timex request;
    if (copy_from_user(&request, timex_address, sizeof(request)) < 0) return -EFAULT;
    int64_t result = timex_validate(&request);
    if (result < 0) return result;
    realtime_offset();
    if (request.modes & ADJ_ADJTIME) timex_adjust_once(&request);
    else timex_apply(&request);
    timex_report(&request);
    if (copy_to_user(timex_address, &request, sizeof(request)) < 0) return -EFAULT;
    return (clock_state.status & (STA_UNSYNC | STA_CLOCKERR)) ? TIME_ERROR : TIME_OK;
}

static int64_t sys_adjtimex(uint64_t timex_address) { return sys_clock_adjtime(CLOCK_REALTIME, timex_address); }

static int64_t sys_time(uint64_t time_address) {
    int64_t now = linux_realtime_seconds();
    if (time_address && put_user(now, time_address) < 0) return -EFAULT;
    return now;
}

static int64_t sleep_until(uint64_t deadline, uint64_t remaining_address) {
    for (;;) {
        int result = linux_sleep_until(deadline);
        if (result == WAIT_TIMED_OUT) return 0;
        if (result != WAIT_INTERRUPTED) continue;
        if (remaining_address) {
            uint64_t now = system_timer_nanoseconds();
            struct timespec remaining;
            nanoseconds_to_timespec(deadline > now ? deadline - now : 0, &remaining);
            /* Linux nanosleep_copyout: a remaining time that cannot be stored turns EINTR into EFAULT. */
            if (copy_to_user(remaining_address, &remaining, sizeof(remaining)) < 0) return -EFAULT;
        }
        return -EINTR;
    }
}

static int64_t sys_nanosleep(uint64_t request_address, uint64_t remaining_address) {
    struct timespec request;
    if (copy_from_user(&request, request_address, sizeof(request)) < 0) return -EFAULT;
    if (!linux_timespec_valid(&request)) return -EINVAL;
    return sleep_until(linux_deadline_nanoseconds(&request, CLOCK_MONOTONIC, 0), remaining_address);
}

static int64_t sys_clock_nanosleep(uint64_t clock, uint64_t flags, uint64_t request_address, uint64_t remaining_address) {
    if (!clock_valid(clock)) return -EINVAL;
    struct timespec request;
    if (copy_from_user(&request, request_address, sizeof(request)) < 0) return -EFAULT;
    if (!linux_timespec_valid(&request)) return -EINVAL;
    int absolute = (flags & TIMER_ABSTIME) != 0;
    return sleep_until(linux_deadline_nanoseconds(&request, (int)clock, absolute), absolute ? 0 : remaining_address);
}

void linux_register_time_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 35,  sys_nanosleep);
    SYSCALL(table, 96,  sys_gettimeofday);
    SYSCALL(table, 159, sys_adjtimex);
    SYSCALL(table, 164, sys_settimeofday);
    SYSCALL(table, 227, sys_clock_settime);
    SYSCALL(table, 305, sys_clock_adjtime);
    SYSCALL(table, 201, sys_time);
    SYSCALL(table, 228, sys_clock_gettime);
    SYSCALL(table, 229, sys_clock_getres);
    SYSCALL(table, 230, sys_clock_nanosleep);
}
