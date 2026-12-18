/* kernel/compatibility/linux/system/time/time.c — clock and sleep syscalls on the nanosecond system clock (see docs/kernel/scheduler.md). */
#include "compatibility/linux/process/task.h"
#include "sched/sched.h"
#include "compatibility/linux/process/process_lock.h"
#include "hal/platform/time/system_timer.h"
#include "compatibility/linux/vdso/vdso.h"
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
#define STA_FLL               0x0008
#define STA_UNSYNC            0x0040
#define STA_FREQHOLD          0x0080
#define STA_CLOCKERR          0x1000
#define STA_NANO              0x2000
#define STA_MODE              0x4000
#define STA_READ_ONLY         0xFF00
#define TIME_OK               0
#define TIME_ERROR            5
#define PPM_SCALE             65536LL                 /* timex.freq is parts per million << 16 */
#define MAXIMUM_FREQUENCY     (500 * PPM_SCALE)        /* Linux MAXFREQ: 500 ppm */
#define SLEW_DIVISOR          2000                     /* adjtime slews 0.5 ms per second, as Linux */
#define PHASE_LIMIT           16000000                 /* NTP_PHASE_LIMIT in microseconds */
#define MAXIMUM_TIME_CONSTANT 10
#define MAX_TAI_OFFSET        100000
/* Linux kernel/time/ntp.c discipline constants (see docs/kernel/linux-abi.md, "Time"). */
#define NTP_SCALE_SHIFT       32
#define SHIFT_PLL             2
#define SHIFT_FLL             2
#define MINSEC                256
#define MAXSEC                2048
#define MAXIMUM_PHASE         500000000LL                               /* Linux MAXPHASE in nanoseconds */
#define NANOSECOND_SCALE      (1000LL << 16)                            /* Linux PPM_SCALE: timex.freq to (ns/s) << 32 */
#define MAXIMUM_FREQUENCY_SCALED (500000LL << NTP_SCALE_SHIFT)          /* Linux MAXFREQ_SCALED */
#define ERROR_GROWTH_MICROSECONDS 500                                   /* maxerror grows by MAXFREQ each second */
#define TICK_MICROSECONDS     (1000000 / USER_HZ)
#define RATE_SHIFT            48                                        /* clock rates are nanoseconds per nanosecond << 48 */
#define FREQUENCY_TO_RATE_MULTIPLIER 128                                /* ((ns/s) << 32) * 2^16 / 10^9 = x * 128 / 1953125 */
#define FREQUENCY_TO_RATE_DIVISOR    1953125

/* NTP state of CLOCK_REALTIME (adjtimex, Linux struct ntp_data); corrections since epoch are computed in closed form when read. */
static struct {
    uint64_t epoch;               // monotonic nanoseconds the phase and slew below refer to
    uint64_t error_epoch;         // monotonic nanoseconds of the last whole-second maxerror growth
    int64_t  folded_correction;   // correction since epoch already written into the system timer's realtime offset
    int64_t  phase;               // Linux time_offset: (ns) << 32 still to apply, decaying by phase >> (SHIFT_PLL + constant) each second
    int64_t  frequency;           // Linux time_freq: (ns/s) << 32
    int64_t  adjust;              // adjtime() nanoseconds still to slew
    int64_t  reference_seconds;   // Linux time_reftime
    int32_t  status;
    int64_t  maximum_error, estimated_error, time_constant, tick;
    int32_t  tai;
} clock_state = { .status = STA_UNSYNC, .maximum_error = PHASE_LIMIT, .estimated_error = PHASE_LIMIT,
                  .time_constant = 2, .tick = TICK_MICROSECONDS };
static struct timezone system_timezone;
/* Guards clock_state and system_timezone; the clock calls run without the kernel lock (docs/kernel/scheduler.md). Leaf lock. */
static spinlock_t clock_lock = SPINLOCK_INITIALIZER;
#define KTIME_MAX                   ((uint64_t)INT64_MAX)   /* Linux: times past ~292 years saturate here */

uint64_t linux_monotonic_nanoseconds(void) { return system_timer_nanoseconds(); }

static int64_t magnitude(int64_t value) { return value < 0 ? -value : value; }

static int64_t clamp(int64_t value, int64_t minimum, int64_t maximum) {
    return value < minimum ? minimum : value > maximum ? maximum : value;
}

/* value * multiplier >> shift on the magnitudes, without the overflow of a 64-bit product. */
static int64_t multiply_shift(int64_t value, int64_t multiplier, unsigned shift) {
    unsigned __int128 product = (unsigned __int128)(uint64_t)magnitude(value) * (uint64_t)magnitude(multiplier);
    int64_t result = (int64_t)(product >> shift);
    return (value < 0) != (multiplier < 0) ? -result : result;
}

/* (1 - 2^-shift)^seconds in 32-bit fixed point, by repeated squaring. */
static uint64_t phase_decay(uint64_t seconds, unsigned shift) {
    uint64_t result = 1ULL << NTP_SCALE_SHIFT, factor = (1ULL << NTP_SCALE_SHIFT) - (1ULL << (NTP_SCALE_SHIFT - shift));
    for (; seconds && result; seconds >>= 1) {
        if (seconds & 1) result = (result * factor) >> NTP_SCALE_SHIFT;
        factor = (factor * factor) >> NTP_SCALE_SHIFT;
    }
    return result;
}

typedef struct {
    int64_t correction;   // nanoseconds the clock moved beyond the monotonic clock since epoch
    int64_t phase_left;   // clock_state.phase as of now
    int64_t adjust_left;  // clock_state.adjust as of now
} clock_progress_t;

/* Linux second_overflow applies phase >> (SHIFT_PLL + constant) per second; within a second it is spread evenly. */
static int64_t phase_progress(uint64_t elapsed, int64_t *phase_left) {
    unsigned shift = SHIFT_PLL + (unsigned)clock_state.time_constant;
    uint64_t phase = (uint64_t)magnitude(clock_state.phase);
    uint64_t remaining = (uint64_t)(((unsigned __int128)phase * phase_decay(elapsed / NANOSECONDS_PER_SECOND, shift)) >> NTP_SCALE_SHIFT);
    uint64_t this_second = ((remaining >> shift) >> NTP_SCALE_SHIFT) * (elapsed % NANOSECONDS_PER_SECOND) / NANOSECONDS_PER_SECOND;
    remaining -= this_second << NTP_SCALE_SHIFT;
    int64_t applied = (int64_t)((phase - remaining) >> NTP_SCALE_SHIFT);
    *phase_left = clock_state.phase < 0 ? -(int64_t)remaining : (int64_t)remaining;
    return clock_state.phase < 0 ? -applied : applied;
}

/* time_freq and the tick length as nanoseconds per nanosecond << RATE_SHIFT. */
static int64_t clock_rate(void) {
    return clock_state.frequency * FREQUENCY_TO_RATE_MULTIPLIER / FREQUENCY_TO_RATE_DIVISOR +
           (clock_state.tick - TICK_MICROSECONDS) * (1LL << RATE_SHIFT) / TICK_MICROSECONDS;
}

/* Frequency (time_freq and the tick length), PLL phase and adjtime slew between epoch and now. */
static void clock_progress(uint64_t now, clock_progress_t *progress) {
    uint64_t elapsed = now > clock_state.epoch ? now - clock_state.epoch : 0;
    int64_t rate = clock_rate();
    int64_t slew = (int64_t)(elapsed / SLEW_DIVISOR);
    if (slew > magnitude(clock_state.adjust)) slew = magnitude(clock_state.adjust);
    if (clock_state.adjust < 0) slew = -slew;
    progress->adjust_left = clock_state.adjust - slew;
    progress->correction = multiply_shift((int64_t)(elapsed >> 1), rate, RATE_SHIFT - 1) + slew +
                           phase_progress(elapsed, &progress->phase_left);
}

/* Writes the correction so far into the system timer, which the shim and ALSA read directly. */
static int64_t realtime_offset(uint64_t now) {
    clock_progress_t progress;
    clock_progress(now, &progress);
    int64_t offset = system_timer_realtime_offset() + progress.correction - clock_state.folded_correction;
    clock_state.folded_correction = progress.correction;
    system_timer_set_realtime_offset(offset);
    return offset;
}

/* Linux second_overflow's maxerror growth, whole seconds only. */
static void maximum_error_grow(uint64_t now) {
    uint64_t seconds = (now - clock_state.error_epoch) / NANOSECONDS_PER_SECOND;
    clock_state.error_epoch += seconds * NANOSECONDS_PER_SECOND;
    clock_state.maximum_error += (int64_t)(seconds < PHASE_LIMIT ? seconds : PHASE_LIMIT) * ERROR_GROWTH_MICROSECONDS;
    if (clock_state.maximum_error <= PHASE_LIMIT) return;
    clock_state.maximum_error = PHASE_LIMIT;
    clock_state.status |= STA_UNSYNC;
}

/* Starts a new epoch at now before adjtimex changes the discipline. */
static void clock_rebase(void) {
    uint64_t now = system_timer_nanoseconds();
    clock_progress_t progress;
    realtime_offset(now);
    clock_progress(now, &progress);
    clock_state.phase = progress.phase_left;
    clock_state.adjust = progress.adjust_left;
    clock_state.folded_correction = 0;
    clock_state.epoch = now;
    maximum_error_grow(now);
}

/* Holds clock_lock: the vDSO computes CLOCK_REALTIME itself while no NTP phase or adjtime slew is left (a line). */
static void realtime_publish(void) {
    vdso_realtime_t realtime = {
        .linear = clock_state.phase == 0 && clock_state.adjust == 0,
        .offset = system_timer_realtime_offset() - clock_state.folded_correction,   /* unchanged by realtime_offset() */
        .epoch = clock_state.epoch, .rate = clock_rate(),
        .minutes_west = system_timezone.tz_minuteswest, .daylight_saving = system_timezone.tz_dsttime,
    };
    vdso_realtime_publish(&realtime);
}

/* The caller holds clock_lock. */
static int64_t realtime_now_locked(void) {
    uint64_t now = system_timer_nanoseconds();
    return realtime_offset(now) + (int64_t)now;
}

static int64_t realtime_nanoseconds(void) {
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    int64_t now = realtime_now_locked();
    spinlock_release_restore(&clock_lock, flags);
    return now;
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
    if (clock == CLOCK_REALTIME) {
        uint64_t flags = spinlock_acquire_save(&clock_lock);
        deadline -= realtime_offset(system_timer_nanoseconds());
        spinlock_release_restore(&clock_lock, flags);
    }
    return deadline > 0 ? (uint64_t)deadline : 1;
}

/* tick_count deadline for the tick-based waits (futex, poll, timerfd); an expired time times out at once. */
uint64_t linux_deadline_from_timespec(const struct timespec *time, int clock, int absolute) {
    uint64_t deadline = ticks_rounded_up(linux_deadline_nanoseconds(time, clock, absolute));
    return deadline ? deadline : 1;
}

/* The thread list changes under the process lock. */
static uint64_t process_runtime(const process_t *process) {
    uint64_t runtime = 0;
    process_lock_acquire();
    for (const thread_t *thread = process->threads; thread; thread = thread->process_next) runtime += sched_thread_runtime(thread);
    process_lock_release();
    return runtime;
}

static void fill_timespec(struct timespec *destination, int clock) {
    switch (clock) {
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:   nanoseconds_to_timespec((uint64_t)realtime_nanoseconds(), destination); return;
    case CLOCK_PROCESS_CPUTIME_ID: nanoseconds_to_timespec(process_runtime(sched_current()->process), destination); return;
    case CLOCK_THREAD_CPUTIME_ID:  nanoseconds_to_timespec(sched_thread_runtime(sched_current()), destination); return;
    case CLOCK_BOOTTIME:           nanoseconds_to_timespec(system_timer_nanoseconds() + system_timer_suspended_nanoseconds(), destination); return;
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
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    struct timezone zone = system_timezone;
    spinlock_release_restore(&clock_lock, flags);
    if (timezone_address && copy_to_user(timezone_address, &zone, sizeof(zone)) < 0) return -EFAULT;
    return 0;
}

/* Steps CLOCK_REALTIME to the given Unix time and clears the NTP state, as Linux ntp_clear does on a step. Holds clock_lock. */
static void set_realtime(int64_t unix_nanoseconds) {
    clock_rebase();
    clock_state.adjust = 0;
    clock_state.phase = 0;
    clock_state.status |= STA_UNSYNC;
    clock_state.maximum_error = PHASE_LIMIT;
    clock_state.estimated_error = PHASE_LIMIT;
    system_timer_set_realtime_offset(unix_nanoseconds - (int64_t)clock_state.epoch);
}

static int may_set_time(void) { return capable(CAP_SYS_TIME); }

static int64_t sys_clock_settime(uint64_t clock, uint64_t time_address) {
    struct timespec time;
    if (copy_from_user(&time, time_address, sizeof(time)) < 0) return -EFAULT;
    if (!clock_valid(clock)) return -EINVAL;
    if (clock != CLOCK_REALTIME) return -EINVAL;
    if (!timespec_valid(&time)) return -EINVAL;
    if (!may_set_time()) return -EPERM;
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    set_realtime((int64_t)timespec_to_nanoseconds(&time));
    realtime_publish();
    spinlock_release_restore(&clock_lock, flags);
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
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    if (timezone_address) system_timezone = zone;
    if (time_address) set_realtime(time.tv_sec * (int64_t)NANOSECONDS_PER_SECOND + time.tv_usec * (int64_t)NANOSECONDS_PER_MICROSECOND);
    realtime_publish();
    spinlock_release_restore(&clock_lock, flags);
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
    int64_t remaining = clock_state.adjust / (int64_t)NANOSECONDS_PER_MICROSECOND;
    if (!(request->modes & ADJ_OFFSET_READONLY)) clock_state.adjust = request->offset * (int64_t)NANOSECONDS_PER_MICROSECOND;
    request->offset = remaining;
}

/* Linux process_adj_status: turning the PLL off unsynchronizes the clock, turning it on restarts the reference time. */
static void timex_set_status(int32_t status) {
    if ((clock_state.status & STA_PLL) && !(status & STA_PLL)) clock_state.status = STA_UNSYNC;
    if (!(clock_state.status & STA_PLL) && (status & STA_PLL)) clock_state.reference_seconds = realtime_now_locked() / (int64_t)NANOSECONDS_PER_SECOND;
    clock_state.status = (clock_state.status & STA_READ_ONLY) | (status & ~STA_READ_ONLY);
}

/* Linux ntp_update_offset_fll: long, or explicitly FLL, intervals steer the frequency by offset / interval. */
static int64_t frequency_locked_adjustment(int64_t offset, int64_t seconds) {
    clock_state.status &= ~STA_MODE;
    if (seconds < MINSEC || (!(clock_state.status & STA_FLL) && seconds <= MAXSEC)) return 0;
    clock_state.status |= STA_MODE;
    return offset * (1LL << (NTP_SCALE_SHIFT - SHIFT_FLL)) / seconds;
}

/* Linux ntp_update_offset: the offset becomes the phase to slew, and the PLL (or FLL) corrects the frequency. */
static void timex_set_offset(int64_t offset) {
    if (!(clock_state.status & STA_PLL)) return;
    if (!(clock_state.status & STA_NANO))
        offset = clamp(offset, -1000000, 1000000) * (int64_t)NANOSECONDS_PER_MICROSECOND;
    offset = clamp(offset, -MAXIMUM_PHASE, MAXIMUM_PHASE);
    int64_t now_seconds = realtime_now_locked() / (int64_t)NANOSECONDS_PER_SECOND;
    int64_t seconds = (clock_state.status & STA_FREQHOLD) ? 0 : now_seconds - clock_state.reference_seconds;
    clock_state.reference_seconds = now_seconds;
    int64_t adjustment = frequency_locked_adjustment(offset, seconds);
    int64_t maximum_seconds = 1LL << (SHIFT_PLL + 1 + clock_state.time_constant);
    if (seconds > maximum_seconds) seconds = maximum_seconds;
    adjustment += (offset * seconds) * (1LL << (NTP_SCALE_SHIFT - 2 * (SHIFT_PLL + 2 + clock_state.time_constant)));
    clock_state.frequency = clamp(clock_state.frequency + adjustment, -MAXIMUM_FREQUENCY_SCALED, MAXIMUM_FREQUENCY_SCALED);
    clock_state.phase = offset * (1LL << NTP_SCALE_SHIFT);
}

/* Linux process_adjtimex_modes, in its order. */
static void timex_apply(const struct timex *request) {
    uint32_t modes = request->modes;
    if (modes & ADJ_SETOFFSET)
        set_realtime(realtime_now_locked() + request->time.tv_sec * (int64_t)NANOSECONDS_PER_SECOND + request->time.tv_usec *
                     ((modes & ADJ_NANO) ? 1 : (int64_t)NANOSECONDS_PER_MICROSECOND));
    if (modes & ADJ_STATUS) timex_set_status(request->status);
    if (modes & ADJ_NANO) clock_state.status |= STA_NANO;
    if (modes & ADJ_MICRO) clock_state.status &= ~STA_NANO;
    if (modes & ADJ_FREQUENCY)
        clock_state.frequency = clamp(request->freq * NANOSECOND_SCALE, -MAXIMUM_FREQUENCY_SCALED, MAXIMUM_FREQUENCY_SCALED);
    if (modes & ADJ_MAXERROR) clock_state.maximum_error = clamp(request->maxerror, 0, PHASE_LIMIT);
    if (modes & ADJ_ESTERROR) clock_state.estimated_error = clamp(request->esterror, 0, PHASE_LIMIT);
    if (modes & ADJ_TIMECONST) {
        int64_t constant = clamp(request->constant, 0, MAXIMUM_TIME_CONSTANT) + ((clock_state.status & STA_NANO) ? 0 : 4);
        clock_state.time_constant = clamp(constant, 0, MAXIMUM_TIME_CONSTANT);
    }
    if ((modes & ADJ_TAI) && request->constant >= 0 && request->constant <= MAX_TAI_OFFSET) clock_state.tai = (int32_t)request->constant;
    if (modes & ADJ_OFFSET) timex_set_offset(request->offset);
    if (modes & ADJ_TICK) clock_state.tick = request->tick;
}

static void timex_report(struct timex *request) {
    if (!(request->modes & ADJ_ADJTIME))
        request->offset = (clock_state.phase >> NTP_SCALE_SHIFT) / timex_unit();
    request->freq = clock_state.frequency / NANOSECOND_SCALE;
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
    int64_t now = realtime_now_locked();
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
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    clock_rebase();
    if (request.modes & ADJ_ADJTIME) timex_adjust_once(&request);
    else timex_apply(&request);
    timex_report(&request);
    int32_t status = clock_state.status;
    realtime_publish();
    spinlock_release_restore(&clock_lock, flags);
    if (copy_to_user(timex_address, &request, sizeof(request)) < 0) return -EFAULT;
    return (status & (STA_UNSYNC | STA_CLOCKERR)) ? TIME_ERROR : TIME_OK;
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

void linux_time_resume(void) {
    vdso_clock_publish();
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    realtime_publish();
    spinlock_release_restore(&clock_lock, flags);
}

void linux_register_time_syscalls(syscall_fn_t *table) {
    uint64_t flags = spinlock_acquire_save(&clock_lock);
    realtime_publish();
    spinlock_release_restore(&clock_lock, flags);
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
