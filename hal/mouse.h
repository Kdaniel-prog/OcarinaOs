#pragma once
#include <stdint.h>

/* PS/2 mouse driver (IRQ12, scancode set 1, 3-byte packets). */

void    mouse_init(void);
void    mouse_irq_c(void);     /* called from irq12_handler (irq.asm)  */

int32_t mouse_get_x(void);
int32_t mouse_get_y(void);
uint8_t mouse_get_buttons(void); /* bit0=left  bit1=right  bit2=middle */

/* Register a callback fired on button press (edge, not held).
 * fn(x, y, pressed_bits) – called from IRQ context, keep it short. */
void mouse_set_button_handler(void (*fn)(int x, int y, uint8_t pressed));

/* Register a callback fired on every mouse event (move or button change).
 * fn(x, y, buttons) – buttons = currently held bitmask (bit0=left). */
void mouse_set_move_handler(void (*fn)(int x, int y, uint8_t buttons));
