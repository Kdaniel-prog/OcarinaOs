/* kernel/hal/platform/time/rtc_device.c — /dev/rtc0: RTC_RD_TIME and RTC_SET_TIME on the CMOS clock, as Linux drivers/rtc/dev.c (docs/kernel/linux-abi.md#real-time-clock). */
#include "rtc.h"
#include "hal/platform/serial.h"
#include "lib/text/format.h"
#include "compatibility/linux/process/credentials/credentials.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/virtual/user_memory.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"

#define RTC_DEVICE_MAJOR   252                /* dynamic on Linux; 252 is what most x86 systems get */
#define RTC_DEVICE_MODE    0600               /* root only, as udev leaves it */
#define RTC_RD_TIME        0x80247009u        /* _IOR('p', 0x09, struct rtc_time) */
#define RTC_SET_TIME       0x4024700Au        /* _IOW('p', 0x0a, struct rtc_time) */
#define TM_YEAR_BASE       1900
#define FIRST_VALID_YEAR   70                 /* Linux rtc_valid_tm: years since 1900, from 1970 */
#define MONTHS_PER_YEAR    12
#define HOURS_PER_DAY      24
#define MINUTES_PER_HOUR   60
#define SECONDS_PER_MINUTE 60
#define DAYS_PER_WEEK      7
#define THURSDAY           4                  /* 1970-01-01 */
#define SECONDS_PER_DAY    86400
#define DATE_TEXT_CAPACITY 32

/* Linux struct rtc_time (include/uapi/linux/rtc.h): the fields of struct tm. */
struct rtc_time {
    int32_t tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
_Static_assert(sizeof(struct rtc_time) == 36, "Linux struct rtc_time");

static int leap_year(int64_t year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static uint32_t days_in_month(int64_t year, uint32_t month) {
    static const uint8_t days[MONTHS_PER_YEAR] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return days[month - 1] + (month == 2 && leap_year(year));
}

static struct rtc_time rtc_time_from_unix_seconds(int64_t seconds) {
    rtc_date_t date = rtc_date_from_unix_seconds(seconds);
    rtc_date_t new_year = { date.year, 1, 1, 0, 0, 0 };
    int64_t days = seconds / SECONDS_PER_DAY;
    return (struct rtc_time){
        .tm_sec = (int32_t)date.seconds, .tm_min = (int32_t)date.minutes, .tm_hour = (int32_t)date.hours,
        .tm_mday = (int32_t)date.day, .tm_mon = (int32_t)date.month - 1, .tm_year = (int32_t)(date.year - TM_YEAR_BASE),
        .tm_wday = (int32_t)((days + THURSDAY) % DAYS_PER_WEEK),
        .tm_yday = (int32_t)((seconds - rtc_unix_seconds_from_date(&new_year)) / SECONDS_PER_DAY),
    };
}

/* Linux rtc_valid_tm(): every field in range, the day within its month. */
static int rtc_time_to_date(const struct rtc_time *time, rtc_date_t *date) {
    if (time->tm_year < FIRST_VALID_YEAR || time->tm_mon < 0 || time->tm_mon >= MONTHS_PER_YEAR || time->tm_mday < 1 ||
        time->tm_hour < 0 || time->tm_hour >= HOURS_PER_DAY || time->tm_min < 0 || time->tm_min >= MINUTES_PER_HOUR ||
        time->tm_sec < 0 || time->tm_sec >= SECONDS_PER_MINUTE)
        return -EINVAL;
    *date = (rtc_date_t){ (int64_t)time->tm_year + TM_YEAR_BASE, (uint32_t)time->tm_mon + 1, (uint32_t)time->tm_mday,
                          (uint32_t)time->tm_hour, (uint32_t)time->tm_min, (uint32_t)time->tm_sec };
    return date->day <= days_in_month(date->year, date->month) ? 0 : -EINVAL;
}

static void rtc_log(const char *what, int64_t seconds) {
    rtc_date_t date = rtc_date_from_unix_seconds(seconds);
    char text[DATE_TEXT_CAPACITY];
    format_text(text, sizeof(text), "%04d-%02u-%02u %02u:%02u:%02u", (int)date.year, date.month, date.day, date.hours, date.minutes, date.seconds);
    serial_puts("[RTC] "); serial_puts(what); serial_puts(text); serial_puts(" UTC\n");
}

static int64_t rtc_set_time(uint64_t argument) {
    struct rtc_time time;
    rtc_date_t date;
    if (!capable(CAP_SYS_TIME)) return -EACCES;
    if (copy_from_user(&time, argument, sizeof(time)) < 0) return -EFAULT;
    int result = rtc_time_to_date(&time, &date);
    if (result < 0) return result;
    int64_t seconds = rtc_unix_seconds_from_date(&date);
    if (rtc_write_unix_seconds(seconds) < 0) return -ERANGE;
    rtc_log("set to ", seconds);
    return 0;
}

static int64_t rtc_ioctl(vnode_t *node, uint64_t request, uint64_t argument) {
    (void)node;
    if (request == RTC_SET_TIME) return rtc_set_time(argument);
    if (request != RTC_RD_TIME) return -ENOTTY;
    struct rtc_time time = rtc_time_from_unix_seconds(rtc_read_unix_seconds());
    return copy_to_user(argument, &time, sizeof(time)) < 0 ? -EFAULT : 0;
}

static vnode_ops_t rtc_operations = { .ioctl = rtc_ioctl };

void rtc_device_node_create(vnode_t *device_directory) {
    vnode_t *node = ramfs_set_access(ramfs_create_node(device_directory, "rtc0", VFS_TYPE_CHR, &rtc_operations, NULL), RTC_DEVICE_MODE, 0);
    if (!node) return;
    node->represented_device = vfs_device_encode(RTC_DEVICE_MAJOR, 0);
    ramfs_create_symlink(device_directory, "rtc", "rtc0");
    rtc_log("/dev/rtc0: the CMOS clock reads ", rtc_read_unix_seconds());
}
