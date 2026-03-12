#include "kbd.h"
#include "idt.h"
#include "serial.h"
#include <stdint.h>

#define KBD_DATA  0x60
#define PIC_MASK  0x21

// Scancode set 1 → ASCII (unshifted, US layout)
static const char sc_map[128] = {
/*00*/  0,    0x1B, '1',  '2',  '3',  '4',  '5',  '6',
/*08*/  '7',  '8',  '9',  '0',  '-',  '=',  '\b', '\t',
/*10*/  'q',  'w',  'e',  'r',  't',  'y',  'u',  'i',
/*18*/  'o',  'p',  '[',  ']',  '\n', 0,    'a',  's',
/*20*/  'd',  'f',  'g',  'h',  'j',  'k',  'l',  ';',
/*28*/  '\'', '`',  0,    '\\', 'z',  'x',  'c',  'v',
/*30*/  'b',  'n',  'm',  ',',  '.',  '/',  0,    '*',
/*38*/  0,    ' ',  0,    0xE1, 0xE2, 0xE3, 0xE4, 0xE5, /* 38=Alt 39=Caps 3B=F1 3C=F2.. */
/*40*/  0xE6, 0xE7, 0xE8, 0xE9, 0,    0,    0,    '7',  /* 40=F7 41=F8 42=F9 43=F10    */
/*48*/  '8',  '9',  '-',  '4',  '5',  '6',  '+',  '1',
/*50*/  '2',  '3',  '0',  '.',  0,    0,    0,    0,
/*58*/  0,    0,    0,    0,    0,    0,    0,    0,
/*60*/  0,    0,    0,    0,    0,    0,    0,    0,
/*68*/  0,    0,    0,    0,    0,    0,    0,    0,
/*70*/  0,    0,    0,    0,    0,    0,    0,    0,
/*78*/  0,    0,    0,    0,    0,    0,    0,    0,
};

#define KBD_BUF 64
static volatile uint8_t kbd_buf[KBD_BUF];
static volatile uint8_t kbd_head = 0;
static volatile uint8_t kbd_tail = 0;

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile ("outb %0, %1" :: "a"(v), "Nd"(port));
}

// Called from irq1_handler in hal/irq.asm
void kbd_irq_c(void) {
    uint8_t sc = inb(KBD_DATA);
    if (sc & 0x80) return;          // key release, ignore
    if (sc >= 128) return;
    char c = sc_map[sc];
    if (!c) return;
    uint8_t next = (kbd_tail + 1) % KBD_BUF;
    if (next != kbd_head) {         // buffer not full
        kbd_buf[kbd_tail] = (uint8_t)c;
        kbd_tail = next;
    }
}

int kbd_poll(void) {
    if (kbd_head == kbd_tail) return -1;
    int c = (int)(unsigned char)kbd_buf[kbd_head];
    kbd_head = (kbd_head + 1) % KBD_BUF;
    return c;
}

int kbd_getc(void) {
    int c;
    while ((c = kbd_poll()) == -1)
        __asm__ volatile ("hlt");
    return c;
}

void kbd_init(void) {
    extern void irq1_handler(void);
    idt_set_gate(33, irq1_handler, 0x8E);
    // Unmask IRQ1 in PIC master (bit 1)
    uint8_t mask = inb(PIC_MASK);
    outb(PIC_MASK, mask & ~0x02);
    serial_puts("[KBD] PS/2 keyboard initialized.\n");
}
