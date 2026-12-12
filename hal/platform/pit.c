#include "pit.h"
#include "serial.h"

#define PIT_CHANNEL0  0x40
#define PIT_CMD       0x43
#define PIT_BASE_HZ   1193182

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" :: "a"(val), "Nd"(port));
}

void pit_init(uint32_t frequency_hz) {
    uint16_t divisor = (uint16_t)(PIT_BASE_HZ / frequency_hz);
    outb(PIT_CMD,      0x34);             // channel 0, lobyte/hibyte, mode 2
    outb(PIT_CHANNEL0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0, (uint8_t)(divisor >> 8));
    serial_puts("[PIT] Timer initialized at ~100 Hz.\n");
}
