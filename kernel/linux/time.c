#include "task.h"
#include "cpu/port_io.h"
#include <stddef.h>

/* Monotonic time comes from the 100 Hz PIT tick, wall-clock time from the CMOS RTC read at boot. */

extern volatile uint64_t tick_count;

#define TICKS_PER_SECOND        100ULL
#define NANOSECONDS_PER_SECOND  1000000000ULL
#define NANOSECONDS_PER_TICK    (NANOSECONDS_PER_SECOND / TICKS_PER_SECOND)
#define MICROSECONDS_PER_SECOND 1000000ULL
#define CMOS_ADDRESS_PORT 0x70
#define CMOS_DATA_PORT    0x71
#define CMOS_SECONDS      0x00
#define CMOS_MINUTES      0x02
#define CMOS_HOURS        0x04
#define CMOS_DAY          0x07
#define CMOS_MONTH        0x08
#define CMOS_YEAR         0x09
#define CMOS_STATUS_A     0x0A
#define CMOS_STATUS_B     0x0B
#define CMOS_UPDATE_IN_PROGRESS 0x80
#define CMOS_BINARY_MODE  0x04
#define CMOS_24_HOUR_MODE 0x02
#define CMOS_PM_BIT       0x80
#define CMOS_UPDATE_WAIT_LIMIT 100000
#define SECONDS_PER_DAY   86400

static int64_t boot_epoch_seconds;

static uint8_t cmos_read(uint8_t index) {
    port_write8(CMOS_ADDRESS_PORT, index);
    return port_read8(CMOS_DATA_PORT);
}

static uint32_t from_bcd(uint8_t value) { return (value & 0x0F) + (value >> 4) * 10; }

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's days_from_civil). */
static int64_t days_from_civil(int64_t year, uint32_t month, uint32_t day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    uint32_t year_of_era = (uint32_t)(year - era * 400);
    uint32_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    uint32_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + (int64_t)day_of_era - 719468;
}

void linux_time_initialize(void) {
    for (int attempt = 0; attempt < CMOS_UPDATE_WAIT_LIMIT && (cmos_read(CMOS_STATUS_A) & CMOS_UPDATE_IN_PROGRESS); attempt++) { }
    uint8_t status = cmos_read(CMOS_STATUS_B);
    uint8_t raw_hours = cmos_read(CMOS_HOURS);
    uint32_t seconds = cmos_read(CMOS_SECONDS), minutes = cmos_read(CMOS_MINUTES);
    uint32_t day = cmos_read(CMOS_DAY), month = cmos_read(CMOS_MONTH), year = cmos_read(CMOS_YEAR);
    int pm = raw_hours & CMOS_PM_BIT;
    uint32_t hours = raw_hours & (uint8_t)~CMOS_PM_BIT;
    if (!(status & CMOS_BINARY_MODE)) {
        seconds = from_bcd((uint8_t)seconds); minutes = from_bcd((uint8_t)minutes); hours = from_bcd((uint8_t)hours);
        day = from_bcd((uint8_t)day); month = from_bcd((uint8_t)month); year = from_bcd((uint8_t)year);
    }
    if (!(status & CMOS_24_HOUR_MODE)) hours = (hours % 12) + (pm ? 12 : 0);
    int64_t days = days_from_civil(2000 + (int64_t)year, month, day);
    boot_epoch_seconds = days * SECONDS_PER_DAY + hours * 3600 + minutes * 60 + seconds
                         - (int64_t)(tick_count / TICKS_PER_SECOND);
}

uint64_t linux_monotonic_nanoseconds(void) { return tick_count * NANOSECONDS_PER_TICK; }
int64_t  linux_realtime_seconds(void)      { return boot_epoch_seconds + (int64_t)(tick_count / TICKS_PER_SECOND); }

uint64_t linux_timespec_to_ticks(const struct timespec *duration) {
    if (duration->tv_sec < 0) return 0;
    uint64_t nanoseconds = (uint64_t)duration->tv_nsec;
    return (uint64_t)duration->tv_sec * TICKS_PER_SECOND + (nanoseconds + NANOSECONDS_PER_TICK - 1) / NANOSECONDS_PER_TICK;
}

/* tick_count deadline; an already expired time gives the current tick so sleeps time out at once. */
uint64_t linux_deadline_from_timespec(const struct timespec *time, int clock, int absolute) {
    uint64_t now = tick_count;
    uint64_t deadline;
    if (!absolute) {
        deadline = now + linux_timespec_to_ticks(time);
    } else {
        struct timespec monotonic = *time;
        if (clock == CLOCK_REALTIME) monotonic.tv_sec -= boot_epoch_seconds;
        deadline = linux_timespec_to_ticks(&monotonic);
        if (deadline < now) deadline = now;
    }
    return deadline ? deadline : 1;
}

static void fill_timespec(struct timespec *destination, int clock) {
    uint64_t nanoseconds = linux_monotonic_nanoseconds();
    destination->tv_sec  = (int64_t)(nanoseconds / NANOSECONDS_PER_SECOND);
    destination->tv_nsec = (int64_t)(nanoseconds % NANOSECONDS_PER_SECOND);
    if (clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_COARSE) destination->tv_sec += boot_epoch_seconds;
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
    struct timespec *resolution = (struct timespec *)resolution_address;
    resolution->tv_sec = 0;
    resolution->tv_nsec = (int64_t)NANOSECONDS_PER_TICK;
    return 0;
}

static int64_t sys_gettimeofday(uint64_t time_address) {
    if (!time_address) return 0;
    if (!user_range_valid(time_address, sizeof(struct timeval))) return -EFAULT;
    struct timespec now;
    fill_timespec(&now, CLOCK_REALTIME);
    struct timeval *destination = (struct timeval *)time_address;
    destination->tv_sec  = now.tv_sec;
    destination->tv_usec = now.tv_nsec / (int64_t)(NANOSECONDS_PER_SECOND / MICROSECONDS_PER_SECOND);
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
        int result = linux_sleep(deadline);
        if (result == WAIT_TIMED_OUT) return 0;
        if (result == WAIT_INTERRUPTED) {
            if (remaining_address && user_range_valid(remaining_address, sizeof(struct timespec))) {
                struct timespec *remaining = (struct timespec *)remaining_address;
                uint64_t left = deadline > tick_count ? (deadline - tick_count) * NANOSECONDS_PER_TICK : 0;
                remaining->tv_sec  = (int64_t)(left / NANOSECONDS_PER_SECOND);
                remaining->tv_nsec = (int64_t)(left % NANOSECONDS_PER_SECOND);
            }
            return -EINTR;
        }
    }
}

static int timespec_valid(const struct timespec *time) {
    return time->tv_sec >= 0 && time->tv_nsec >= 0 && (uint64_t)time->tv_nsec < NANOSECONDS_PER_SECOND;
}

static int64_t sys_nanosleep(uint64_t request_address, uint64_t remaining_address) {
    if (!user_range_valid(request_address, sizeof(struct timespec))) return -EFAULT;
    const struct timespec *request = (const struct timespec *)request_address;
    if (!timespec_valid(request)) return -EINVAL;
    return sleep_until(linux_deadline_from_timespec(request, CLOCK_MONOTONIC, 0), remaining_address);
}

static int64_t sys_clock_nanosleep(uint64_t clock, uint64_t flags, uint64_t request_address, uint64_t remaining_address) {
    if (!clock_valid(clock)) return -EINVAL;
    if (!user_range_valid(request_address, sizeof(struct timespec))) return -EFAULT;
    const struct timespec *request = (const struct timespec *)request_address;
    if (!timespec_valid(request)) return -EINVAL;
    int absolute = (flags & TIMER_ABSTIME) != 0;
    return sleep_until(linux_deadline_from_timespec(request, (int)clock, absolute), absolute ? 0 : remaining_address);
}

void linux_register_time_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 35,  sys_nanosleep);
    SYSCALL(table, 96,  sys_gettimeofday);
    SYSCALL(table, 201, sys_time);
    SYSCALL(table, 228, sys_clock_gettime);
    SYSCALL(table, 229, sys_clock_getres);
    SYSCALL(table, 230, sys_clock_nanosleep);
}
