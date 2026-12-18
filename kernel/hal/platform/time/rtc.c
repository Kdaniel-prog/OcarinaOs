/* kernel/hal/platform/time/rtc.c — CMOS real-time clock (MC146818-compatible); see docs/kernel/scheduler.md. */
#include "rtc.h"
#include "hal/cpu/port_io.h"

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
#define CMOS_READ_ATTEMPTS      8      /* an update takes under 2 ms and happens once per second */
#define SECONDS_PER_MINUTE      60
#define SECONDS_PER_HOUR        3600
#define SECONDS_PER_DAY         86400
#define HOURS_PER_HALF_DAY      12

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
    rtc_snapshot_t snapshot = rtc_read_consistent();
    int pm = snapshot.hours & CMOS_PM_BIT;
    uint32_t seconds = snapshot.seconds, minutes = snapshot.minutes, hours = snapshot.hours & (uint8_t)~CMOS_PM_BIT;
    uint32_t day = snapshot.day, month = snapshot.month, year = snapshot.year;
    if (!(snapshot.status_b & CMOS_BINARY_MODE)) {
        seconds = from_bcd((uint8_t)seconds); minutes = from_bcd((uint8_t)minutes); hours = from_bcd((uint8_t)hours);
        day = from_bcd((uint8_t)day); month = from_bcd((uint8_t)month); year = from_bcd((uint8_t)year);
    }
    if (!(snapshot.status_b & CMOS_24_HOUR_MODE)) hours = (hours % HOURS_PER_HALF_DAY) + (pm ? HOURS_PER_HALF_DAY : 0);
    int64_t days = days_from_civil(CMOS_CENTURY_BASE + (int64_t)year, month, day);
    return days * SECONDS_PER_DAY + hours * SECONDS_PER_HOUR + minutes * SECONDS_PER_MINUTE + seconds;
}
