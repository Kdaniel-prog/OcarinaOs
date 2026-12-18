/* kernel/core/log/console.h — the system console of user programs: Linux fds 0-2, NT and Mach standard output (see docs/kernel/logging.md). */
#pragma once
#include <stdint.h>

/* Woken (deferred, from interrupts) when typed bytes arrive. */
extern struct linux_wait_queue console_input_queue;

/* Recovery: the screen shows the output and the kernel log, the keyboard and the serial port type into the console. */
void     console_attach_screen_and_keyboard(void);
/* 0 until then: reads see end of file, as from /dev/null. */
int      console_input_attached(void);
/* Bytes typed and not read yet. */
uint64_t console_input_available(void);
/* Copies up to length typed bytes, never blocks; raw: no echo and no line editing (the shell does both). */
uint64_t console_input_read(char *buffer, uint64_t length);
/* Serial always, the screen once attached; sleeps while the serial transmit ring is full. */
void     console_write(const char *buffer, uint64_t length);
/* The screen half alone, for the kernel log; does nothing before console_attach_screen_and_keyboard. */
void     console_screen_write(const char *buffer, uint64_t length);
