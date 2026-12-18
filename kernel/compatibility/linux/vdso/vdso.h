/* kernel/compatibility/linux/vdso/vdso.h — the vDSO and its clock page in every Linux process; see docs/kernel/linux-abi.md ("vDSO"). */
#pragma once
#include <stdint.h>
#include "compatibility/linux/memory/address_space.h"

/* CLOCK_REALTIME as system/time.c computes it while it is a line; see vdso_data.h. */
typedef struct vdso_realtime {
    int      linear;
    int64_t  offset;
    uint64_t epoch;
    int64_t  rate;
    int32_t  minutes_west, daylight_saving;
} vdso_realtime_t;

/* Copies the image into pages of its own next to the clock page; before the time system calls register. */
void    vdso_initialize(void);
/* Maps the clock page and the image into a new address space; returns the image address (AT_SYSINFO_EHDR) or a negative errno. */
int64_t vdso_map(address_space_t *space);
void    vdso_realtime_publish(const vdso_realtime_t *realtime);
/* The TSC base and the time spent suspended, at boot and after a resume from S3 re-based the clock. */
void    vdso_clock_publish(void);
