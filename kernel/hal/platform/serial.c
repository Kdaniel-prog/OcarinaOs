/* kernel/hal/platform/serial.c — COM1 16550 UART: interrupt-driven transmit ring and receive, polled panic output (see docs/kernel/logging.md). */
#include "serial.h"
#include "io_apic.h"
#include "core/log/log.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/spinlock.h"
#include "sched/sched.h"
#include <stddef.h>

#define COM1                       0x3F8
#define COM1_IRQ                   4
#define UART_DATA                  0
#define UART_INTERRUPT_ENABLE      1
#define UART_DIVISOR_LOW           0
#define UART_DIVISOR_HIGH          1
#define UART_INTERRUPT_ID          2
#define UART_FIFO_CONTROL          2
#define UART_LINE_CONTROL          3
#define UART_MODEM_CONTROL         4
#define UART_LINE_STATUS           5
#define UART_MODEM_STATUS          6
#define INTERRUPT_RECEIVE_DATA     0x01
#define INTERRUPT_TRANSMIT_EMPTY   0x02
#define INTERRUPT_ID_NONE_PENDING  0x01
#define INTERRUPT_ID_MASK          0x0E
#define INTERRUPT_ID_TRANSMIT      0x02
#define INTERRUPT_ID_RECEIVE       0x04
#define INTERRUPT_ID_TIMEOUT       0x0C
#define LINE_CONTROL_DIVISOR       0x80
#define LINE_CONTROL_8N1           0x03
#define FIFO_ENABLE_AND_CLEAR      0xC7
#define MODEM_CONTROL_NORMAL       0x0B   /* DTR, RTS and OUT2, which gates the interrupt line */
#define MODEM_CONTROL_LOOPBACK     0x1E
#define LINE_STATUS_DATA_READY     0x01
#define LINE_STATUS_TRANSMIT_EMPTY 0x20
#define BAUD_DIVISOR_115200        1
#define LOOPBACK_TEST_BYTE         0xAE
#define UART_FIFO_SIZE             16
#define TRANSMIT_RING_SIZE         4096   /* about 350 ms of output at 115200 baud */

static char         transmit_ring[TRANSMIT_RING_SIZE];
static uint32_t     transmit_head, transmit_tail;   /* bytes wait in [head, tail) */
static spinlock_t   serial_lock = SPINLOCK_INITIALIZER;
static wait_queue_t transmit_wait = WAIT_QUEUE_INITIALIZER;
static int          uart_present;
static int          interrupt_mode;                 /* 0 until serial_interrupts_enable: bytes wait in the ring */
static int          transmitting;                   /* the transmit-empty interrupt is armed */
static void       (*receive_handler)(char character);

static uint32_t ring_used(void) { return transmit_tail - transmit_head; }

static uint8_t interrupt_enable_bits(void) {
    return (uint8_t)((transmitting ? INTERRUPT_TRANSMIT_EMPTY : 0) | (receive_handler ? INTERRUPT_RECEIVE_DATA : 0));
}

static void fill_fifo(void) {
    for (int count = 0; count < UART_FIFO_SIZE && ring_used(); count++)
        port_write8(COM1 + UART_DATA, (uint8_t)transmit_ring[transmit_head++ % TRANSMIT_RING_SIZE]);
}

/* Until the interrupt is routed nothing is sent: early messages wait in the ring and in the kernel log. */
static void start_transmit_locked(void) {
    if (!uart_present) { transmit_head = transmit_tail; return; }
    if (!interrupt_mode || transmitting) return;
    if (port_read8(COM1 + UART_LINE_STATUS) & LINE_STATUS_TRANSMIT_EMPTY) fill_fifo();
    transmitting = 1;
    port_write8(COM1 + UART_INTERRUPT_ENABLE, interrupt_enable_bits());
}

static void ring_put(const char *bytes, uint32_t length) {
    for (uint32_t index = 0; index < length; index++) transmit_ring[transmit_tail++ % TRANSMIT_RING_SIZE] = bytes[index];
}

/* The loopback test finds a missing port (most laptops), so nothing waits for a transmitter that does not exist. */
static int uart_detect(void) {
    port_write8(COM1 + UART_MODEM_CONTROL, MODEM_CONTROL_LOOPBACK);
    port_write8(COM1 + UART_DATA, LOOPBACK_TEST_BYTE);
    int present = port_read8(COM1 + UART_DATA) == LOOPBACK_TEST_BYTE;
    port_write8(COM1 + UART_MODEM_CONTROL, MODEM_CONTROL_NORMAL);
    return present;
}

static void uart_program(void) {
    port_write8(COM1 + UART_INTERRUPT_ENABLE, 0);
    port_write8(COM1 + UART_LINE_CONTROL, LINE_CONTROL_DIVISOR);
    port_write8(COM1 + UART_DIVISOR_LOW, BAUD_DIVISOR_115200);
    port_write8(COM1 + UART_DIVISOR_HIGH, 0);
    port_write8(COM1 + UART_LINE_CONTROL, LINE_CONTROL_8N1);
    port_write8(COM1 + UART_FIFO_CONTROL, FIFO_ENABLE_AND_CLEAR);
}

void serial_init(void) {
    uart_program();
    uart_present = uart_detect();
}

void serial_resume(void) {
    if (!uart_present) return;
    uint64_t flags = spinlock_acquire_save(&serial_lock);
    uart_program();
    port_write8(COM1 + UART_MODEM_CONTROL, MODEM_CONTROL_NORMAL);
    transmitting = 0;   // the transmit-empty interrupt it waited for went with the reset
    port_write8(COM1 + UART_INTERRUPT_ENABLE, interrupt_enable_bits());
    if (ring_used()) start_transmit_locked();
    spinlock_release_restore(&serial_lock, flags);
}

static void receive_bytes(void) {
    while (port_read8(COM1 + UART_LINE_STATUS) & LINE_STATUS_DATA_READY) {
        char character = (char)port_read8(COM1 + UART_DATA);
        if (receive_handler) receive_handler(character);
    }
}

static void serial_interrupt_handler(void *context) {
    (void)context;
    spinlock_acquire(&serial_lock);
    uint8_t identification;
    while (!((identification = port_read8(COM1 + UART_INTERRUPT_ID)) & INTERRUPT_ID_NONE_PENDING)) {
        uint8_t cause = identification & INTERRUPT_ID_MASK;
        if (cause == INTERRUPT_ID_RECEIVE || cause == INTERRUPT_ID_TIMEOUT) { receive_bytes(); continue; }
        if (cause != INTERRUPT_ID_TRANSMIT) {
            port_read8(COM1 + UART_LINE_STATUS);
            port_read8(COM1 + UART_MODEM_STATUS);
            continue;
        }
        fill_fifo();
        if (ring_used()) continue;
        transmitting = 0;
        port_write8(COM1 + UART_INTERRUPT_ENABLE, interrupt_enable_bits());
    }
    spinlock_release(&serial_lock);
    wait_queue_wake_all(&transmit_wait);
    log_console_flush();
}

void serial_interrupts_enable(void) {
    if (!uart_present) return;
    idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + COM1_IRQ, serial_interrupt_handler, NULL);
    io_apic_route_legacy_irq(COM1_IRQ, IDT_VECTOR_LEGACY_IRQ_BASE + COM1_IRQ);
    uint64_t flags = spinlock_acquire_save(&serial_lock);
    interrupt_mode = 1;
    if (ring_used()) start_transmit_locked();
    spinlock_release_restore(&serial_lock, flags);
}

void serial_set_receive_handler(void (*handler)(char character)) {
    uint64_t flags = spinlock_acquire_save(&serial_lock);
    receive_handler = handler;
    if (uart_present && interrupt_mode) port_write8(COM1 + UART_INTERRUPT_ENABLE, interrupt_enable_bits());
    spinlock_release_restore(&serial_lock, flags);
}

int serial_try_write_line(const char *text, uint64_t length) {
    static const char line_end[] = "\r\n";
    uint64_t flags = spinlock_acquire_save(&serial_lock);
    int room = ring_used() + length + sizeof(line_end) - 1 <= TRANSMIT_RING_SIZE;
    if (room) {
        ring_put(text, (uint32_t)length);
        ring_put(line_end, sizeof(line_end) - 1);
        start_transmit_locked();
    }
    spinlock_release_restore(&serial_lock, flags);
    return room;
}

static int transmit_ring_has_room(void *context) {
    (void)context;
    return ring_used() < TRANSMIT_RING_SIZE;
}

void serial_write(const char *bytes, uint64_t length) {
    while (length) {
        uint64_t flags = spinlock_acquire_save(&serial_lock);
        uint64_t room = TRANSMIT_RING_SIZE - ring_used();
        uint64_t chunk = length < room ? length : room;
        ring_put(bytes, (uint32_t)chunk);
        start_transmit_locked();
        spinlock_release_restore(&serial_lock, flags);
        bytes += chunk;
        length -= chunk;
        if (length) wait_queue_wait(&transmit_wait, transmit_ring_has_room, NULL);
    }
}

/* ── Panic path: polled, no lock (the other CPUs are stopped) ─────────── */

static void uart_send_polled(char character) {
    while (!(port_read8(COM1 + UART_LINE_STATUS) & LINE_STATUS_TRANSMIT_EMPTY)) __asm__ volatile("pause");
    port_write8(COM1 + UART_DATA, (uint8_t)character);
}

void serial_panic_drain(void) {
    if (!uart_present) return;
    port_write8(COM1 + UART_INTERRUPT_ENABLE, 0);
    while (ring_used()) uart_send_polled(transmit_ring[transmit_head++ % TRANSMIT_RING_SIZE]);
}

void serial_panic_write(const char *text) {
    if (!uart_present) return;
    for (; *text; text++) {
        if (*text == '\n') uart_send_polled('\r');
        uart_send_polled(*text);
    }
}

/* ── Kernel messages: the character stream goes into the kernel log ──── */

void serial_putc(char character) {
    const char text[2] = { character, '\0' };
    log_puts(LOG_INFO, text);
}

void serial_puts(const char *text) {
    log_puts(LOG_INFO, text);
}

void serial_put_decimal(uint64_t value) {
    char digits[21];
    int length = sizeof(digits) - 1;
    digits[length] = '\0';
    do { digits[--length] = (char)('0' + value % 10); value /= 10; } while (value);
    serial_puts(&digits[length]);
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
    char text[17];
    if (digit_count > 16) digit_count = 16;
    for (int digit_index = 0; digit_index < digit_count; digit_index++)
        text[digit_count - 1 - digit_index] = hexadecimal_digits[(value >> (digit_index * 4)) & 0xF];
    text[digit_count] = '\0';
    serial_puts(text);
}
