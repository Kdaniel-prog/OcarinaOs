#include "serial.h"
#include "display/fb.h"   /* mirror output to framebuffer */
#include "core/kernel_log.h"

#define COM1 0x3F8

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

void serial_init(void) {
    outb(COM1 + 1, 0x00); // Disable interrupts
    outb(COM1 + 3, 0x80); // Enable DLAB (set baud rate divisor)
    outb(COM1 + 0, 0x03); // 38400 baud (lo byte)
    outb(COM1 + 1, 0x00); //             (hi byte)
    outb(COM1 + 3, 0x03); // 8 bits, no parity, one stop bit
    outb(COM1 + 2, 0xC7); // Enable FIFO, clear, 14-byte threshold
    outb(COM1 + 4, 0x0B); // IRQs enabled, RTS/DSR set
}

void serial_putc(char c) {
    while ((inb(COM1 + 5) & 0x20) == 0);
    outb(COM1, (uint8_t)c);
    fb_putc(c);   /* also render to screen if framebuffer is active */
    kernel_log_append(c);
}

/* Panic path: polled, takes no lock, and does not mirror to the framebuffer (the panic console draws there itself); the text still reaches the kernel log for pstore. */
void serial_panic_write(const char *text) {
    for (; *text; text++) {
        if (*text == '\n') {
            while ((inb(COM1 + 5) & 0x20) == 0);
            outb(COM1, '\r');
        }
        while ((inb(COM1 + 5) & 0x20) == 0);
        outb(COM1, (uint8_t)*text);
        kernel_log_append(*text);
    }
}

void serial_puts(const char *s) {
    while (*s) {
        if (*s == '\n') serial_putc('\r');
        serial_putc(*s++);
    }
}

void serial_put_decimal(uint64_t value) {
    char digits[20];
    int length = 0;
    do { digits[length++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (length) serial_putc(digits[--length]);
}

void serial_put_ip4(uint32_t address_network_order) {
    const uint8_t *octets = (const uint8_t *)&address_network_order;
    for (int octet_index = 0; octet_index < 4; octet_index++) {
        if (octet_index) serial_putc('.');
        serial_put_decimal(octets[octet_index]);
    }
}

void serial_put_hex(uint64_t value, int digit_count) {
    static const char hexadecimal_digits[] = "0123456789abcdef";
    for (int digit_index = digit_count - 1; digit_index >= 0; digit_index--)
        serial_putc(hexadecimal_digits[(value >> (digit_index * 4)) & 0xF]);
}
