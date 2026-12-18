#pragma once
#include <stdint.h>

/* PS/2 mouse driver (IRQ12, scancode set 1, 3-byte packets). */

void    mouse_initialize(void);      /* configure the PS/2 aux port and install the IRQ12 handler, still masked */
void    mouse_irq_enable(void);      /* route IRQ12 through the IOAPIC once the evdev nodes exist */
/* After S3, interrupts off: the 8042 command byte back and the mouse streaming again. */
void    ps2_controller_resume(void);

/* Shared motion path for PS/2 and USB HID mice: screen-space deltas (Y grows downwards), bit0=left bit1=right bit2=middle. */
void    mouse_process_motion(int32_t delta_x, int32_t delta_y, uint8_t buttons);

