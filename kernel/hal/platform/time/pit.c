/* kernel/hal/platform/time/pit.c — 8254 PIT channel 0: reference interrupt for timer calibration at boot (see docs/kernel/scheduler.md). */
#include "pit.h"
#include "hal/cpu/port_io.h"

#define PIT_CHANNEL_0_PORT      0x40
#define PIT_COMMAND_PORT        0x43
#define PIT_INPUT_FREQUENCY_HZ  1193182ULL
#define PIT_CHANNEL_0_RATE_GENERATOR 0x34   /* channel 0, low byte then high byte, mode 2 */
#define NANOSECONDS_PER_SECOND  1000000000ULL

static uint16_t divisor;

/* Mode 2 (rate generator): square-wave mode 3 raised two interrupts per period through QEMU's IOAPIC. */
void pit_initialize(uint32_t frequency_hz) {
    divisor = (uint16_t)(PIT_INPUT_FREQUENCY_HZ / frequency_hz);
    port_write8(PIT_COMMAND_PORT, PIT_CHANNEL_0_RATE_GENERATOR);
    port_write8(PIT_CHANNEL_0_PORT, (uint8_t)(divisor & 0xFF));
    port_write8(PIT_CHANNEL_0_PORT, (uint8_t)(divisor >> 8));
}

uint64_t pit_period_nanoseconds(void) {
    return (uint64_t)divisor * NANOSECONDS_PER_SECOND / PIT_INPUT_FREQUENCY_HZ;
}
