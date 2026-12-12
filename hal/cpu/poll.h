/* hal/cpu/poll.h — bounded polling for drivers that run before interrupts exist (see docs/drivers/storage.md). */
#pragma once
#include <stdint.h>
#include "cpu/port_io.h"

#define POLL_DIAGNOSTIC_PORT 0x80

/* A write to the POST diagnostic port stalls the bus for about one microsecond. */
static inline void poll_delay_microsecond(void) { port_write8(POLL_DIAGNOSTIC_PORT, 0); }

static inline void poll_delay_microseconds(uint32_t microseconds) {
    while (microseconds--) poll_delay_microsecond();
}

/* Evaluates to nonzero once condition holds, or to zero after timeout_microseconds. */
#define POLL_UNTIL(condition, timeout_microseconds) ({                               \
    uint32_t poll_elapsed_microseconds = 0;                                          \
    while (!(condition) && poll_elapsed_microseconds++ < (uint32_t)(timeout_microseconds)) \
        poll_delay_microsecond();                                                    \
    (condition); })
