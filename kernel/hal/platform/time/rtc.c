/* kernel/hal/platform/time/rtc.c — CMOS real-time clock (MC146818-compatible) and its wake alarm; see docs/drivers/sleep.md. */
#include "rtc.h"
#include "hal/platform/acpi/sleep/acpi_sleep.h"
#include "hal/platform/io_apic.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/spinlock.h"
#include "lib/locks/sleep_lock.h"
#include "device/device.h"
#include "lib/text/text.h"
#include "power/sleep/system_sleep.h"
#include <stddef.h>

#define CMOS_ADDRESS_PORT       0x70
#define CMOS_DATA_PORT          0x71
#define CMOS_SECONDS            0x00
#define CMOS_MINUTES            0x02
#define CMOS_HOURS              0x04
#define CMOS_DAY                0x07
#define CMOS_MONTH              0x08
#define CMOS_YEAR               0x09
#define CMOS_STATUS_A           0x0A
#define CMOS_STATUS_B           0x0B
#define CMOS_UPDATE_IN_PROGRESS 0x80
#define CMOS_BINARY_MODE        0x04
#define CMOS_24_HOUR_MODE       0x02
#define CMOS_PM_BIT             0x80
#define CMOS_CENTURY_BASE       2000
#define CMOS_YEARS              100    /* the clock keeps two year digits */
#define CMOS_SET_BIT            0x80   /* status B: updates stop while the time is written */
#define CMOS_READ_ATTEMPTS      8      /* an update takes under 2 ms and happens once per second */
#define SECONDS_PER_MINUTE      60
#define SECONDS_PER_HOUR        3600
#define SECONDS_PER_DAY         86400
#define HOURS_PER_HALF_DAY      12
#define CMOS_ALARM_SECONDS      0x01
#define CMOS_ALARM_MINUTES      0x03
#define CMOS_ALARM_HOURS        0x05
#define CMOS_STATUS_C           0x0C
#define CMOS_ALARM_INTERRUPT    0x20   /* status B AIE and status C AF */
#define RTC_IRQ                 8
#define EINVAL                  22
#define EBUSY                   16

static spinlock_t cmos_lock = SPINLOCK_INITIALIZER;   /* the index port makes every access two steps */
static int64_t    alarm_seconds;                      /* armed alarm in Unix seconds, 0 = none; under cmos_lock */
static sleep_lock_t wakealarm_lock = SLEEP_LOCK_INITIALIZER;   /* one wakealarm write at a time: busy check, alarm and RTC_EN */

typedef struct {
    uint8_t seconds, minutes, hours, day, month, year, status_b;
} rtc_snapshot_t;

static uint8_t cmos_read(uint8_t index) {
    port_write8(CMOS_ADDRESS_PORT, index);
    return port_read8(CMOS_DATA_PORT);
}

static rtc_snapshot_t rtc_snapshot(void) {
    return (rtc_snapshot_t){
        .seconds = cmos_read(CMOS_SECONDS), .minutes = cmos_read(CMOS_MINUTES), .hours = cmos_read(CMOS_HOURS),
        .day = cmos_read(CMOS_DAY), .month = cmos_read(CMOS_MONTH), .year = cmos_read(CMOS_YEAR),
        .status_b = cmos_read(CMOS_STATUS_B),
    };
}

static int rtc_snapshots_equal(const rtc_snapshot_t *first, const rtc_snapshot_t *second) {
    return first->seconds == second->seconds && first->minutes == second->minutes && first->hours == second->hours &&
           first->day == second->day && first->month == second->month && first->year == second->year;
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

/* Year, month and day of a day count since 1970-01-01 (Howard Hinnant's civil_from_days). */
static void civil_from_days(int64_t days, rtc_date_t *date) {
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    uint32_t day_of_era = (uint32_t)(days - era * 146097);
    uint32_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    uint32_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    uint32_t month_index = (5 * day_of_year + 2) / 153;
    date->day = day_of_year - (153 * month_index + 2) / 5 + 1;
    date->month = month_index < 10 ? month_index + 3 : month_index - 9;
    date->year = (int64_t)year_of_era + era * 400 + (date->month <= 2);
}

rtc_date_t rtc_date_from_unix_seconds(int64_t seconds) {
    int64_t days = seconds / SECONDS_PER_DAY, rest = seconds % SECONDS_PER_DAY;
    if (rest < 0) { rest += SECONDS_PER_DAY; days--; }
    rtc_date_t date = { .hours = (uint32_t)(rest / SECONDS_PER_HOUR), .minutes = (uint32_t)(rest % SECONDS_PER_HOUR / SECONDS_PER_MINUTE),
                        .seconds = (uint32_t)(rest % SECONDS_PER_MINUTE) };
    civil_from_days(days, &date);
    return date;
}

int64_t rtc_unix_seconds_from_date(const rtc_date_t *date) {
    return days_from_civil(date->year, date->month, date->day) * SECONDS_PER_DAY +
           date->hours * SECONDS_PER_HOUR + date->minutes * SECONDS_PER_MINUTE + date->seconds;
}

/* Two equal snapshots taken outside an update are consistent (no carry between the reads). */
static rtc_snapshot_t rtc_read_consistent(void) {
    rtc_snapshot_t previous = rtc_snapshot();
    for (int attempt = 0; attempt < CMOS_READ_ATTEMPTS; attempt++) {
        if (cmos_read(CMOS_STATUS_A) & CMOS_UPDATE_IN_PROGRESS) continue;
        rtc_snapshot_t current = rtc_snapshot();
        if (rtc_snapshots_equal(&previous, &current)) return current;
        previous = current;
    }
    return previous;
}

int64_t rtc_read_unix_seconds(void) {
    uint64_t flags = spinlock_acquire_save(&cmos_lock);
    rtc_snapshot_t snapshot = rtc_read_consistent();
    spinlock_release_restore(&cmos_lock, flags);
    int pm = snapshot.hours & CMOS_PM_BIT;
    uint32_t seconds = snapshot.seconds, minutes = snapshot.minutes, hours = snapshot.hours & (uint8_t)~CMOS_PM_BIT;
    uint32_t day = snapshot.day, month = snapshot.month, year = snapshot.year;
    if (!(snapshot.status_b & CMOS_BINARY_MODE)) {
        seconds = from_bcd((uint8_t)seconds); minutes = from_bcd((uint8_t)minutes); hours = from_bcd((uint8_t)hours);
        day = from_bcd((uint8_t)day); month = from_bcd((uint8_t)month); year = from_bcd((uint8_t)year);
    }
    if (!(snapshot.status_b & CMOS_24_HOUR_MODE)) hours = (hours % HOURS_PER_HALF_DAY) + (pm ? HOURS_PER_HALF_DAY : 0);
    rtc_date_t date = { CMOS_CENTURY_BASE + (int64_t)year, month, day, hours, minutes, seconds };
    return rtc_unix_seconds_from_date(&date);
}

/* ── Alarm: seconds, minutes and hours registers, so at most a day ahead (Linux rtc-cmos without a day alarm) ── */

static void cmos_write(uint8_t index, uint8_t value) {
    port_write8(CMOS_ADDRESS_PORT, index);
    port_write8(CMOS_DATA_PORT, value);
}

static uint8_t to_cmos(uint32_t value, uint8_t status_b) {
    return (status_b & CMOS_BINARY_MODE) ? (uint8_t)value : (uint8_t)((value / 10) << 4 | value % 10);
}

static uint8_t hours_to_cmos(uint32_t hours, uint8_t status_b) {
    if (status_b & CMOS_24_HOUR_MODE) return to_cmos(hours, status_b);
    uint32_t half_day_hours = hours % HOURS_PER_HALF_DAY ? hours % HOURS_PER_HALF_DAY : HOURS_PER_HALF_DAY;
    return (uint8_t)(to_cmos(half_day_hours, status_b) | (hours >= HOURS_PER_HALF_DAY ? CMOS_PM_BIT : 0));
}

/* As Linux mc146818_set_time: the SET bit stops updates while the registers are written. */
int rtc_write_unix_seconds(int64_t seconds) {
    rtc_date_t date = rtc_date_from_unix_seconds(seconds);
    if (date.year < CMOS_CENTURY_BASE || date.year >= CMOS_CENTURY_BASE + CMOS_YEARS) return -1;
    uint64_t flags = spinlock_acquire_save(&cmos_lock);
    uint8_t status_b = cmos_read(CMOS_STATUS_B);
    cmos_write(CMOS_STATUS_B, status_b | CMOS_SET_BIT);
    cmos_write(CMOS_YEAR, to_cmos((uint32_t)(date.year - CMOS_CENTURY_BASE), status_b));
    cmos_write(CMOS_MONTH, to_cmos(date.month, status_b));
    cmos_write(CMOS_DAY, to_cmos(date.day, status_b));
    cmos_write(CMOS_HOURS, hours_to_cmos(date.hours, status_b));
    cmos_write(CMOS_MINUTES, to_cmos(date.minutes, status_b));
    cmos_write(CMOS_SECONDS, to_cmos(date.seconds, status_b));
    cmos_write(CMOS_STATUS_B, status_b & (uint8_t)~CMOS_SET_BIT);
    spinlock_release_restore(&cmos_lock, flags);
    return 0;
}

/* Interrupts off, cmos_lock held: 0 disarms. */
static void alarm_program(int64_t seconds) {
    uint8_t status_b = cmos_read(CMOS_STATUS_B) & (uint8_t)~CMOS_ALARM_INTERRUPT;
    cmos_write(CMOS_STATUS_B, status_b);
    cmos_read(CMOS_STATUS_C);
    if (!seconds) return;
    uint32_t second_of_day = (uint32_t)(seconds % SECONDS_PER_DAY);
    cmos_write(CMOS_ALARM_SECONDS, to_cmos(second_of_day % SECONDS_PER_MINUTE, status_b));
    cmos_write(CMOS_ALARM_MINUTES, to_cmos(second_of_day / SECONDS_PER_MINUTE % SECONDS_PER_MINUTE, status_b));
    cmos_write(CMOS_ALARM_HOURS, hours_to_cmos(second_of_day / SECONDS_PER_HOUR, status_b));
    cmos_write(CMOS_STATUS_B, status_b | CMOS_ALARM_INTERRUPT);
}

static void alarm_set(int64_t seconds) {
    uint64_t flags = spinlock_acquire_save(&cmos_lock);
    __atomic_store_n(&alarm_seconds, seconds, __ATOMIC_RELEASE);
    alarm_program(seconds);
    spinlock_release_restore(&cmos_lock, flags);
    acpi_rtc_wake_enable(seconds != 0);
}

/* Status C read-to-clear acknowledges the interrupt; an alarm ends s2idle like a key press. */
static void rtc_interrupt_handler(void *context) {
    (void)context;
    spinlock_acquire(&cmos_lock);
    int fired = (cmos_read(CMOS_STATUS_C) & CMOS_ALARM_INTERRUPT) && alarm_seconds;
    if (fired) {
        __atomic_store_n(&alarm_seconds, 0, __ATOMIC_RELEASE);
        alarm_program(0);
    }
    spinlock_release(&cmos_lock);
    if (fired) system_sleep_wakeup_event();
}

void rtc_resume(void) {
    int64_t now = rtc_read_unix_seconds();
    uint64_t flags = spinlock_acquire_save(&cmos_lock);
    if (alarm_seconds && alarm_seconds <= now) __atomic_store_n(&alarm_seconds, 0, __ATOMIC_RELEASE);   // it woke the machine; the reset cleared status C
    alarm_program(alarm_seconds);
    spinlock_release_restore(&cmos_lock, flags);
}

/* ── /sys/class/rtc/rtc0: name, since_epoch and wakealarm as Linux rtc-sysfs has them ── */

static int name_show(void *object, text_t *text) { (void)object; return text_append_line(text, "rtc_cmos"); }

static int since_epoch_show(void *object, text_t *text) {
    (void)object;
    return text_append_decimal_line(text, (uint64_t)rtc_read_unix_seconds());
}

static int wakealarm_show(void *object, text_t *text) {
    (void)object;
    int64_t seconds = __atomic_load_n(&alarm_seconds, __ATOMIC_ACQUIRE);
    if (seconds) text_append_decimal_line(text, (uint64_t)seconds);
    return 0;
}

/* "+N" is relative to now; an absolute time in the past disarms; a second alarm needs a 0 write first (-EBUSY). */
static int wakealarm_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    int relative = length && buffer[0] == '+';
    uint64_t value;
    if (!text_parse_decimal(buffer + relative, length - relative, &value)) return -EINVAL;
    sleep_lock_acquire(&wakealarm_lock);
    int64_t now = rtc_read_unix_seconds();
    int64_t seconds = relative ? now + (int64_t)value : (int64_t)value;
    int result = 0;
    if (seconds > now && __atomic_load_n(&alarm_seconds, __ATOMIC_ACQUIRE)) result = -EBUSY;
    else if (seconds > now && seconds - now >= SECONDS_PER_DAY) result = -EINVAL;
    else alarm_set(seconds > now ? seconds : 0);
    sleep_lock_release(&wakealarm_lock);
    return result;
}

static const device_attribute_t name_attribute = { "name", SYSFS_READ_ONLY, name_show, NULL };
static const device_attribute_t since_epoch_attribute = { "since_epoch", SYSFS_READ_ONLY, since_epoch_show, NULL };
static const device_attribute_t wakealarm_attribute = { "wakealarm", SYSFS_READ_WRITE, wakealarm_show, wakealarm_store };
static const device_attribute_t *const rtc_attributes[] = { &name_attribute, &since_epoch_attribute, &wakealarm_attribute, NULL };
static const device_class_t rtc_class = { .name = "rtc" };
static device_t rtc_device = { .name = "rtc0", .class = &rtc_class, .attributes = rtc_attributes };

void rtc_device_initialize(void) {
    idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + RTC_IRQ, rtc_interrupt_handler, NULL);
    uint64_t flags = spinlock_acquire_save(&cmos_lock);
    alarm_program(0);
    spinlock_release_restore(&cmos_lock, flags);
    io_apic_route_legacy_irq(RTC_IRQ, IDT_VECTOR_LEGACY_IRQ_BASE + RTC_IRQ);
    device_add(&rtc_device);
}
