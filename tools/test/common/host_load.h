/* tools/test/common/host_load.h — tells a busy host from a slow guest, so a missed timing limit reports SKIP instead of FAIL (docs/testing.md, "Timing checks"). */
#pragma once
#include <time.h>

#define HOST_PROBE_SLICES          100
#define HOST_PROBE_SLICE_LOOPS     1000000L
#define HOST_BUSY_PERCENT          150     /* a third of the vCPU's time taken by the host */
#define HOST_PROBE_NANOSECONDS_PER_SECOND 1000000000L

static long host_probe_clock_nanoseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * HOST_PROBE_NANOSECONDS_PER_SECOND + now.tv_nsec;
}

/* Time of a fixed CPU loop in percent of its own fastest slice: 100 on a free vCPU, more when the host preempted it. */
static long host_slowdown_percent(void) {
    long total = 0, fastest = 0;
    unsigned long value = 1;
    for (int slice = 0; slice < HOST_PROBE_SLICES; slice++) {
        long start = host_probe_clock_nanoseconds();
        for (long loop = 0; loop < HOST_PROBE_SLICE_LOOPS; loop++) {
            value = value * 6364136223846793005UL + 1442695040888963407UL;
            __asm__ volatile("" : "+r"(value));
        }
        long elapsed = host_probe_clock_nanoseconds() - start;
        total += elapsed;
        if (!fastest || elapsed < fastest) fastest = elapsed;
    }
    return fastest > 0 ? total * 100 / (fastest * HOST_PROBE_SLICES) : 100;
}
