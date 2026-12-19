/* distribution/userspace/time_sync/system_clock.h — setting the clock, the hardware clock and the time zone; shared by ocarina-time-sync and ocarina-setup (docs/desktop/time-sync.md). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define TIME_ZONE_DIRECTORY   "/usr/share/zoneinfo"
#define TIME_ZONE_NAME_LIMIT  64

/* Moves CLOCK_REALTIME by the offset (slewed when small, stepped otherwise) and copies it to /dev/rtc0; 0 or -1 (errno set). */
int system_clock_adjust(int64_t offset_nanoseconds);
/* Sets CLOCK_REALTIME to the Unix time and copies it to /dev/rtc0; 0 or -1 (errno set). */
int system_clock_set(int64_t unix_seconds);

/* 1 when the name is an IANA zone shipped in /usr/share/zoneinfo. */
int time_zone_valid(const char *zone);
/* Writes /etc/timezone and points the /etc/localtime link at the zone, each replaced in one rename; 0 or -1. */
int time_zone_apply(const char *zone);

/* Replaces the file by writing path.new and renaming it over, so a reader never sees half a file; 0 or -1. */
int text_file_replace(const char *path, const char *text, size_t length);
