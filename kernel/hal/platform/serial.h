/* kernel/hal/platform/serial.h — COM1 serial port and the kernel message helpers that feed the kernel log (see docs/kernel/logging.md). */
#pragma once
#include <stdint.h>

/* 115200 baud 8N1; transmission starts with serial_interrupts_enable. */
void serial_init(void);
/* Routes IRQ 4: the transmit ring drains on transmit-empty interrupts from now on. */
void serial_interrupts_enable(void);
/* After a system sleep, interrupts off: the UART lost its settings; program it again and restart the transmit ring. */
void serial_resume(void);
/* Received bytes go to handler, in interrupt context (the recovery console). */
void serial_set_receive_handler(void (*handler)(char character));
/* Kernel log console sink: queues the line plus CRLF if it fits whole; 0 when the ring is full. */
int  serial_try_write_line(const char *text, uint64_t length);
/* User console output: sleeps while the transmit ring is full. */
void serial_write(const char *bytes, uint64_t length);
/* Panic only: send what the ring still holds, then write polled, without locks. */
void serial_panic_drain(void);
void serial_panic_write(const char *text);

/* Kernel messages at LOG_INFO: they go into the kernel log, which feeds the consoles. */
void serial_putc(char character);
void serial_puts(const char *text);
void serial_put_decimal(uint64_t value);
void serial_put_hex(uint64_t value, int digit_count);
void serial_put_ip4(uint32_t address_network_order);
