#pragma once
#include <stdint.h>

void serial_init(void);
void serial_putc(char c);
void serial_puts(const char *s);
void serial_panic_write(const char *text);
void serial_put_decimal(uint64_t value);
void serial_put_hex(uint64_t value, int digit_count);
void serial_put_ip4(uint32_t address_network_order);
