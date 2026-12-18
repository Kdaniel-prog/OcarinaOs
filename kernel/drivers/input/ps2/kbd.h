/* kernel/drivers/input/ps2/kbd.h — PS/2 keyboard driver and the shared scancode path (USB HID feeds it too). */
#pragma once
#include <stdint.h>

void keyboard_initialize(void);   /* install the IRQ1 handler and route IRQ1 through the IOAPIC */

/* Feeds one scancode set 1 byte (0xE0 prefix allowed) from any keyboard source, PS/2 or USB HID. */
void keyboard_process_scancode(uint8_t scancode);

/* Recovery console: typed characters go to sink (interrupt context); evdev gets every key either way. */
void keyboard_set_character_sink(void (*sink)(char character));
