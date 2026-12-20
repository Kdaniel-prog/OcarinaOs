/* distribution/userspace/time_sync/system_clock.c — CLOCK_REALTIME, the hardware clock (/dev/rtc0, kept in UTC) and the time zone files (docs/desktop/time-sync.md). */
#include "system_clock.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#define NANOSECONDS_PER_SECOND  1000000000LL
#define NANOSECONDS_PER_MICROSECOND 1000LL
#define SLEW_LIMIT_NANOSECONDS  500000000LL     /* smaller offsets are slewed, as ntpd's 128 ms step threshold allows */
#define RTC_DEVICE              "/dev/rtc0"
#define TIME_ZONE_FILE          "/etc/timezone"
#define LOCAL_TIME_LINK         "/etc/localtime"
#define NEW_SUFFIX              ".new"
#define FILE_MODE               0644
#define PATH_CAPACITY           256
#define TZIF_MAGIC              "TZif"
#define TZIF_MAGIC_LENGTH       4

static int write_all(int descriptor, const char *text, size_t length) {
    while (length > 0) {
        ssize_t written = write(descriptor, text, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        text += written;
        length -= (size_t)written;
    }
    return 0;
}

int text_file_replace(const char *path, const char *text, size_t length) {
    char new_path[PATH_CAPACITY];
    if (snprintf(new_path, sizeof(new_path), "%s%s", path, NEW_SUFFIX) >= (int)sizeof(new_path)) { errno = ENAMETOOLONG; return -1; }
    int descriptor = open(new_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, FILE_MODE);
    if (descriptor < 0) return -1;
    int failed = write_all(descriptor, text, length);
    if (close(descriptor) < 0) failed = -1;
    if (failed || rename(new_path, path) < 0) { unlink(new_path); return -1; }
    return 0;
}

/* The hardware clock keeps UTC, as Linux distributions do (hwclock --systohc --utc). */
static int hardware_clock_write(void) {
    struct timespec now;
    struct tm utc;
    clock_gettime(CLOCK_REALTIME, &now);
    if (!gmtime_r(&now.tv_sec, &utc)) return -1;
    struct rtc_time time = { .tm_sec = utc.tm_sec, .tm_min = utc.tm_min, .tm_hour = utc.tm_hour, .tm_mday = utc.tm_mday,
                             .tm_mon = utc.tm_mon, .tm_year = utc.tm_year, .tm_wday = utc.tm_wday, .tm_yday = utc.tm_yday };
    int descriptor = open(RTC_DEVICE, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return -1;
    int result = ioctl(descriptor, RTC_SET_TIME, &time);
    int saved = errno;
    close(descriptor);
    errno = saved;
    return result;
}

int system_clock_adjust(int64_t offset_nanoseconds) {
    struct timex adjustment = { 0 };
    int64_t magnitude = offset_nanoseconds < 0 ? -offset_nanoseconds : offset_nanoseconds;
    if (magnitude < SLEW_LIMIT_NANOSECONDS) {
        adjustment.modes = ADJ_OFFSET_SINGLESHOT;
        adjustment.offset = (long)(offset_nanoseconds / NANOSECONDS_PER_MICROSECOND);
    } else {
        int64_t seconds = offset_nanoseconds / NANOSECONDS_PER_SECOND, rest = offset_nanoseconds % NANOSECONDS_PER_SECOND;
        if (rest < 0) { rest += NANOSECONDS_PER_SECOND; seconds--; }
        adjustment.modes = ADJ_SETOFFSET | ADJ_NANO;
        adjustment.time.tv_sec = seconds;
        adjustment.time.tv_usec = rest;   /* nanoseconds with ADJ_NANO */
    }
    if (clock_adjtime(CLOCK_REALTIME, &adjustment) < 0) return -1;
    return hardware_clock_write();
}

int system_clock_set(int64_t unix_seconds) {
    struct timespec time = { .tv_sec = unix_seconds, .tv_nsec = 0 };
    if (clock_settime(CLOCK_REALTIME, &time) < 0) return -1;
    return hardware_clock_write();
}

/* Letters, digits and "/_+-" with no empty, "." or ".." component, as IANA names are; then the file must be TZif. */
int time_zone_valid(const char *zone) {
    size_t length = strlen(zone);
    if (length == 0 || length >= TIME_ZONE_NAME_LIMIT || zone[0] == '/' || zone[length - 1] == '/' || strstr(zone, "//") || zone[0] == '.' || strstr(zone, "/."))
        return 0;
    for (const char *character = zone; *character; character++)
        if (!(*character >= 'A' && *character <= 'Z') && !(*character >= 'a' && *character <= 'z') && !(*character >= '0' && *character <= '9') &&
            !strchr("/_+-", *character))
            return 0;
    char path[PATH_CAPACITY], magic[TZIF_MAGIC_LENGTH];
    snprintf(path, sizeof(path), "%s/%s", TIME_ZONE_DIRECTORY, zone);
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return 0;
    int valid = read(descriptor, magic, sizeof(magic)) == (ssize_t)sizeof(magic) && memcmp(magic, TZIF_MAGIC, TZIF_MAGIC_LENGTH) == 0;
    close(descriptor);
    return valid;
}

/* The new link is made beside /etc/localtime and renamed over it, as systemd's timedatectl does. */
static int local_time_link_replace(const char *zone) {
    char target[PATH_CAPACITY];
    snprintf(target, sizeof(target), "%s/%s", TIME_ZONE_DIRECTORY, zone);
    unlink(LOCAL_TIME_LINK NEW_SUFFIX);
    if (symlink(target, LOCAL_TIME_LINK NEW_SUFFIX) < 0) return -1;
    if (rename(LOCAL_TIME_LINK NEW_SUFFIX, LOCAL_TIME_LINK) < 0) { unlink(LOCAL_TIME_LINK NEW_SUFFIX); return -1; }
    return 0;
}

int time_zone_apply(const char *zone) {
    char line[TIME_ZONE_NAME_LIMIT + 1];
    if (!time_zone_valid(zone)) { errno = EINVAL; return -1; }
    int length = snprintf(line, sizeof(line), "%s\n", zone);
    if (text_file_replace(TIME_ZONE_FILE, line, (size_t)length) < 0) return -1;
    return local_time_link_replace(zone);
}
