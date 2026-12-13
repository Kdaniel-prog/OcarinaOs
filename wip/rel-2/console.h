/* kernel/core/console.h — the system console of user programs (Linux /dev/console, NT and Mach standard output). */
#pragma once
#include <stdint.h>

/* Serial input feeds the console from now on (call after the serial interrupt is routed). */
void    console_initialize(void);
/* Recovery: the framebuffer text console shows the output and the keyboard types into the console. */
void    console_attach_screen_and_keyboard(void);

/* Blocks until at least one byte was typed; returns the bytes copied. Raw: no echo, no line editing. */
int64_t console_read(char *buffer, uint64_t length);
/* Blocks while the serial transmit ring is full. */
void    console_write(const char *buffer, uint64_t length);
/* The framebuffer half alone, for the kernel log's console worker; does nothing outside recovery. */
void    console_framebuffer_write(const char *buffer, uint64_t length);
