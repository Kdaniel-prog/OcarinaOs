/* kernel/compatibility/linux/vdso/vdso_functions.c — user-mode code of the vDSO, built as linux-vdso.so.1; see docs/kernel/linux-abi.md ("vDSO"). */
#include "vdso_data.h"

#define SYSTEM_CALL_GETTIMEOFDAY    96
#define SYSTEM_CALL_TIME            201
#define SYSTEM_CALL_CLOCK_GETTIME   228
#define SYSTEM_CALL_GETCPU          309
#define CLOCK_REALTIME              0
#define CLOCK_MONOTONIC             1
#define CLOCK_MONOTONIC_RAW         4
#define CLOCK_REALTIME_COARSE       5
#define CLOCK_MONOTONIC_COARSE      6
#define CLOCK_BOOTTIME              7
#define NANOSECONDS_PER_SECOND      1000000000ULL
#define NANOSECONDS_PER_MICROSECOND 1000ULL
#define FIXED_POINT_SHIFT           32
#define RATE_SHIFT                  48
#define TSC_AUX_PROCESSOR_MASK      0xFFFu   /* Linux vdso_encode_cpunode: node << 12 | CPU */
#define TSC_AUX_NODE_SHIFT          12

struct timespec_abi { int64_t seconds, nanoseconds; };
struct timeval_abi  { int64_t seconds, microseconds; };
struct timezone_abi { int32_t minutes_west, daylight_saving; };

/* The clock page sits one page below the image (vdso.lds). */
extern const vdso_data_t vdso_data __attribute__((visibility("hidden")));

static long system_call(long number, long first, long second, long third) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(first), "S"(second), "d"(third) : "rcx", "r11", "memory");
    return result;
}

static uint32_t read_begin(const volatile vdso_data_t *data) {
    uint32_t sequence;
    while ((sequence = __atomic_load_n(&data->sequence, __ATOMIC_ACQUIRE)) & 1) __asm__ volatile("pause");
    return sequence;
}

static int read_retry(const volatile vdso_data_t *data, uint32_t sequence) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&data->sequence, __ATOMIC_RELAXED) != sequence;
}

/* LFENCE keeps the read after the sequence load (Linux rdtsc_ordered). */
static uint64_t read_tsc(void) {
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
    return ((uint64_t)high << 32) | low;
}

static int64_t magnitude(int64_t value) { return value < 0 ? -value : value; }

/* The kernel's multiply_shift (system/time.c), so both compute the same CLOCK_REALTIME. */
static int64_t multiply_shift(int64_t value, int64_t multiplier, unsigned shift) {
    unsigned __int128 product = (unsigned __int128)(uint64_t)magnitude(value) * (uint64_t)magnitude(multiplier);
    int64_t result = (int64_t)(product >> shift);
    return (value < 0) != (multiplier < 0) ? -result : result;
}

static uint64_t monotonic_now(const volatile vdso_data_t *data) {
    unsigned __int128 elapsed = (unsigned __int128)(read_tsc() - data->tsc_at_base) * data->tsc_to_nanoseconds;
    return data->nanoseconds_at_base + (uint64_t)(elapsed >> FIXED_POINT_SHIFT);
}

static int clock_is_realtime(int clock) { return clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_COARSE; }

static int clock_is_monotonic(int clock) {
    return clock == CLOCK_MONOTONIC || clock == CLOCK_MONOTONIC_RAW || clock == CLOCK_MONOTONIC_COARSE || clock == CLOCK_BOOTTIME;
}

/* 1 with the time in nanoseconds, or 0 when the clock page cannot give it and the caller makes the system call. */
static int read_clock(int clock, uint64_t *nanoseconds) {
    const volatile vdso_data_t *data = &vdso_data;
    int realtime = clock_is_realtime(clock);
    uint32_t sequence;
    uint64_t value;
    do {
        sequence = read_begin(data);
        if (!data->tsc_clock || (realtime && !data->realtime_linear)) return 0;
        value = monotonic_now(data);
        if (clock == CLOCK_BOOTTIME) value += data->boottime_offset;
        if (realtime) {
            uint64_t elapsed = value > data->realtime_epoch ? value - data->realtime_epoch : 0;
            value += (uint64_t)(data->realtime_offset + multiply_shift((int64_t)(elapsed >> 1), data->realtime_rate, RATE_SHIFT - 1));
        }
    } while (read_retry(data, sequence));
    *nanoseconds = value;
    return 1;
}

int __vdso_clock_gettime(int clock, struct timespec_abi *time) {
    uint64_t nanoseconds;
    if (!(clock_is_realtime(clock) || clock_is_monotonic(clock)) || !read_clock(clock, &nanoseconds))
        return (int)system_call(SYSTEM_CALL_CLOCK_GETTIME, clock, (long)time, 0);
    time->seconds = (int64_t)(nanoseconds / NANOSECONDS_PER_SECOND);
    time->nanoseconds = (int64_t)(nanoseconds % NANOSECONDS_PER_SECOND);
    return 0;
}

int __vdso_gettimeofday(struct timeval_abi *time, struct timezone_abi *zone) {
    uint64_t nanoseconds;
    if (time && !read_clock(CLOCK_REALTIME, &nanoseconds)) return (int)system_call(SYSTEM_CALL_GETTIMEOFDAY, (long)time, (long)zone, 0);
    if (time) {
        time->seconds = (int64_t)(nanoseconds / NANOSECONDS_PER_SECOND);
        time->microseconds = (int64_t)(nanoseconds % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND);
    }
    if (!zone) return 0;
    const volatile vdso_data_t *data = &vdso_data;
    uint32_t sequence;
    do {
        sequence = read_begin(data);
        zone->minutes_west = data->timezone_minutes_west;
        zone->daylight_saving = data->timezone_daylight_saving;
    } while (read_retry(data, sequence));
    return 0;
}

long __vdso_time(long *result) {
    uint64_t nanoseconds;
    if (!read_clock(CLOCK_REALTIME, &nanoseconds)) return system_call(SYSTEM_CALL_TIME, (long)result, 0, 0);
    long seconds = (long)(nanoseconds / NANOSECONDS_PER_SECOND);
    if (result) *result = seconds;
    return seconds;
}

/* The kernel writes each CPU's number into IA32_TSC_AUX, which RDTSCP returns in ECX. */
long __vdso_getcpu(unsigned *cpu, unsigned *node, void *cache) {
    if (!__atomic_load_n(&vdso_data.processor_id_in_tsc_aux, __ATOMIC_RELAXED))
        return system_call(SYSTEM_CALL_GETCPU, (long)cpu, (long)node, (long)cache);
    uint32_t auxiliary;
    __asm__ volatile("rdtscp" : "=c"(auxiliary) :: "eax", "edx");
    if (cpu) *cpu = auxiliary & TSC_AUX_PROCESSOR_MASK;
    if (node) *node = auxiliary >> TSC_AUX_NODE_SHIFT;
    return 0;
}

int  clock_gettime(int clock, struct timespec_abi *time) __attribute__((weak, alias("__vdso_clock_gettime")));
int  gettimeofday(struct timeval_abi *time, struct timezone_abi *zone) __attribute__((weak, alias("__vdso_gettimeofday")));
long time(long *result) __attribute__((weak, alias("__vdso_time")));
long getcpu(unsigned *cpu, unsigned *node, void *cache) __attribute__((weak, alias("__vdso_getcpu")));
