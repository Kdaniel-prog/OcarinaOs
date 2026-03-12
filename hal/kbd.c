#include "kbd.h"
#include "idt.h"
#include "serial.h"
#include <stdint.h>

#define KBD_DATA  0x60
#define PIC_MASK  0x21

/* Scancode set 1 → ASCII (unshifted, US layout) */
static const char sc_map[128] = {
/*00*/  0,    0x1B, '1',  '2',  '3',  '4',  '5',  '6',
/*08*/  '7',  '8',  '9',  '0',  '-',  '=',  '\b', '\t',
/*10*/  'q',  'w',  'e',  'r',  't',  'y',  'u',  'i',
/*18*/  'o',  'p',  '[',  ']',  '\n', 0,    'a',  's',
/*20*/  'd',  'f',  'g',  'h',  'j',  'k',  'l',  ';',
/*28*/  '\'', '`',  0,    '\\', 'z',  'x',  'c',  'v',
/*30*/  'b',  'n',  'm',  ',',  '.',  '/',  0,    '*',
/*38*/  0,    ' ',  0,    0xE1, 0xE2, 0xE3, 0xE4, 0xE5,
/*40*/  0xE6, 0xE7, 0xE8, 0xE9, 0,    0,    0,    '7',
/*48*/  '8',  '9',  '-',  '4',  '5',  '6',  '+',  '1',
/*50*/  '2',  '3',  '0',  '.',  0,    0,    0,    0,
/*58*/  0,    0,    0,    0,    0,    0,    0,    0,
/*60*/  0,    0,    0,    0,    0,    0,    0,    0,
/*68*/  0,    0,    0,    0,    0,    0,    0,    0,
/*70*/  0,    0,    0,    0,    0,    0,    0,    0,
/*78*/  0,    0,    0,    0,    0,    0,    0,    0,
};

/* Shifted symbols for number row and punctuation */
static const char sc_shift[128] = {
/*00*/  0,    0,    '!',  '@',  '#',  '$',  '%',  '^',
/*08*/  '&',  '*',  '(',  ')',  '_',  '+',  0,    0,
/*10*/  'Q',  'W',  'E',  'R',  'T',  'Y',  'U',  'I',
/*18*/  'O',  'P',  '{',  '}',  '\n', 0,    'A',  'S',
/*20*/  'D',  'F',  'G',  'H',  'J',  'K',  'L',  ':',
/*28*/  '"',  '~',  0,    '|',  'Z',  'X',  'C',  'V',
/*30*/  'B',  'N',  'M',  '<',  '>',  '?',  0,    0,
/*38*/  0,    ' ',  0,    0,    0,    0,    0,    0,
};

#define KBD_BUF 64
static volatile uint8_t kbd_buf[KBD_BUF];
static volatile uint8_t kbd_head = 0;
static volatile uint8_t kbd_tail = 0;

static volatile int ctrl_held  = 0;
static volatile int shift_held = 0;

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile ("outb %0, %1" :: "a"(v), "Nd"(port));
}

static void kbd_push(uint8_t c) {
    uint8_t next = (kbd_tail + 1) % KBD_BUF;
    if (next != kbd_head) {
        kbd_buf[kbd_tail] = c;
        kbd_tail = next;
    }
}

/* Called from irq1_handler in hal/irq.asm */
void kbd_irq_c(void) {
    uint8_t sc = inb(KBD_DATA);

    /* Key releases */
    if (sc & 0x80) {
        uint8_t rel = sc & 0x7F;
        if (rel == 0x1D)                       ctrl_held  = 0;
        if (rel == 0x2A || rel == 0x36)        shift_held = 0;
        return;
    }

    /* Modifier presses (don't push to buffer) */
    if (sc == 0x1D) { ctrl_held  = 1; return; }
    if (sc == 0x2A || sc == 0x36) { shift_held = 1; return; }

    if (sc >= 128) return;

    /* Ctrl+letter → control character */
    if (ctrl_held) {
        char base = sc_map[sc];
        if (base >= 'a' && base <= 'z') { kbd_push((uint8_t)(base - 'a' + 1)); return; }
        if (base >= 'A' && base <= 'Z') { kbd_push((uint8_t)(base - 'A' + 1)); return; }
        /* Ctrl+[ = ESC, Ctrl+\ = FS, etc. – ignore for now */
        return;
    }

    /* Shifted character */
    char c = shift_held ? sc_shift[sc] : sc_map[sc];
    if (!c) return;
    kbd_push((uint8_t)c);
}

int kbd_ctrl_held (void) { return ctrl_held;  }
int kbd_shift_held(void) { return shift_held; }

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
    uint8_t mask = inb(PIC_MASK);
    outb(PIC_MASK, mask & ~0x02);
    serial_puts("[KBD] PS/2 keyboard initialized (with Ctrl/Shift).\n");
}
