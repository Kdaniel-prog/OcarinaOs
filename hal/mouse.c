#include "mouse.h"
#include "gfx.h"
#include "fb.h"
#include "idt.h"
#include "serial.h"
#include <stdint.h>

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile ("outb %0, %1" :: "a"(v), "Nd"(port));
}

static void ps2_wait_wr(void) { while ( inb(0x64) & 0x02); }
static void ps2_wait_rd(void) { while (!inb(0x64) & 0x01); }

static void mouse_write(uint8_t d) {
    ps2_wait_wr(); outb(0x64, 0xD4);
    ps2_wait_wr(); outb(0x60, d);
}
static uint8_t mouse_read(void) {
    ps2_wait_rd(); return inb(0x60);
}

/* ── 3-byte packet state ─────────────────────────────────────────────────── */

static uint8_t  pkt[3];
static int      pkt_idx  = 0;
static int32_t  abs_x    = 0;
static int32_t  abs_y    = 0;
static uint8_t  buttons  = 0;
static uint8_t  prev_btn = 0;

static void (*btn_handler) (int x, int y, uint8_t pressed) = (void*)0;
static void (*move_handler)(int x, int y, uint8_t buttons) = (void*)0;

void mouse_irq_c(void) {
    uint8_t data = inb(0x60);

    /* Discard until we see a valid first byte (bit 3 always set). */
    if (pkt_idx == 0 && !(data & 0x08)) return;

    pkt[pkt_idx++] = data;
    if (pkt_idx < 3) return;
    pkt_idx = 0;

    uint8_t flags = pkt[0];
    buttons = flags & 0x07;

    /* Signed 9-bit deltas (sign bit is in flags). */
    int32_t dx = (int32_t)pkt[1] - ((flags & 0x10) ? 256 : 0);
    int32_t dy = (int32_t)pkt[2] - ((flags & 0x20) ? 256 : 0);

    int32_t w = (int32_t)fb_get_width();
    int32_t h = (int32_t)fb_get_height();
    if (w == 0 || h == 0) return;

    abs_x += dx;
    abs_y -= dy;   /* PS/2 Y is inverted relative to screen */

    if (abs_x < 0)     abs_x = 0;
    if (abs_y < 0)     abs_y = 0;
    if (abs_x >= w)    abs_x = w - 1;
    if (abs_y >= h)    abs_y = h - 1;

    gfx_cursor_move((int)abs_x, (int)abs_y);

    /* Fire button callback on press edges (new bit set that wasn't before). */
    uint8_t pressed = (uint8_t)(buttons & ~prev_btn);
    if (pressed && btn_handler)
        btn_handler((int)abs_x, (int)abs_y, pressed);
    prev_btn = buttons;

    /* Fire move callback on every packet (drag, hover, etc.). */
    if (move_handler)
        move_handler((int)abs_x, (int)abs_y, buttons);
}

int32_t mouse_get_x(void)       { return abs_x; }
int32_t mouse_get_y(void)       { return abs_y; }
uint8_t mouse_get_buttons(void) { return buttons; }

void mouse_set_button_handler(void (*fn)(int x, int y, uint8_t pressed)) {
    btn_handler = fn;
}

void mouse_set_move_handler(void (*fn)(int x, int y, uint8_t buttons)) {
    move_handler = fn;
}

/* ── Initialisation ──────────────────────────────────────────────────────── */

void mouse_init(void) {
    extern void irq12_handler(void);

    /* 1. Enable auxiliary device */
    ps2_wait_wr(); outb(0x64, 0xA8);

    /* 2. Enable IRQ12 in the PS/2 controller compaq-status byte */
    ps2_wait_wr(); outb(0x64, 0x20);
    ps2_wait_rd();
    uint8_t status = inb(0x60);
    status |=  0x02;   /* enable mouse IRQ12 */
    status &= ~0x20;   /* enable mouse clock */
    ps2_wait_wr(); outb(0x64, 0x60);
    ps2_wait_wr(); outb(0x60, status);

    /* 3. Set defaults */
    mouse_write(0xF6); mouse_read();   /* ACK */

    /* 4. Enable streaming */
    mouse_write(0xF4); mouse_read();   /* ACK */

    /* 5. Register IRQ12 (vector 44 = 0x20 + 12 + 8 slave offset) */
    idt_set_gate(44, irq12_handler, 0x8E);

    /* 6. Unmask IRQ12 on slave PIC (bit 4) */
    uint8_t mask = inb(0xA1);
    outb(0xA1, mask & ~0x10);

    /* 7. Place cursor at screen centre */
    abs_x = (int32_t)fb_get_width()  / 2;
    abs_y = (int32_t)fb_get_height() / 2;
    gfx_cursor_init((int)abs_x, (int)abs_y);

    serial_puts("[Mouse] PS/2 mouse initialized.\n");
}
