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
static void ps2_wait_rd(void) { while (!(inb(0x64) & 0x01)); }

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

/* Original handlers */
static void (*btn_handler) (int x, int y, uint8_t pressed) = (void*)0;
static void (*move_handler)(int x, int y, uint8_t buttons) = (void*)0;

/* Phase 12 aliases — same signature (int, int, uint8_t) */
static void (*click_cb)(int x, int y, uint8_t buttons) = (void*)0;
static void (*move_cb )(int x, int y, uint8_t buttons) = (void*)0;

void mouse_irq_c(void) {
    uint8_t data = inb(0x60);

    if (pkt_idx == 0 && !(data & 0x08)) return;

    pkt[pkt_idx++] = data;
    if (pkt_idx < 3) return;
    pkt_idx = 0;

    uint8_t flags = pkt[0];
    buttons = flags & 0x07;

    int32_t dx = (int32_t)pkt[1] - ((flags & 0x10) ? 256 : 0);
    int32_t dy = (int32_t)pkt[2] - ((flags & 0x20) ? 256 : 0);

    int32_t w = (int32_t)fb_get_width();
    int32_t h = (int32_t)fb_get_height();
    if (w == 0 || h == 0) return;

    abs_x += dx;
    abs_y -= dy;

    if (abs_x < 0)  abs_x = 0;
    if (abs_y < 0)  abs_y = 0;
    if (abs_x >= w) abs_x = w - 1;
    if (abs_y >= h) abs_y = h - 1;

    gfx_cursor_move((int)abs_x, (int)abs_y);

    /* Button press edge */
    uint8_t pressed = (uint8_t)(buttons & ~prev_btn);
    if (pressed) {
        if (btn_handler) btn_handler((int)abs_x, (int)abs_y, pressed);
        if (click_cb)    click_cb   ((int)abs_x, (int)abs_y, buttons);
    }
    prev_btn = buttons;

    /* Move / drag */
    if (move_handler) move_handler((int)abs_x, (int)abs_y, buttons);
    if (move_cb)      move_cb     ((int)abs_x, (int)abs_y, buttons);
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

/* ── Phase 12 aliases ───────────────────────────────────────────────────── */
void mouse_set_click_cb(void (*fn)(int x, int y, uint8_t buttons)) {
    click_cb = fn;
}
void mouse_set_move_cb(void (*fn)(int x, int y, uint8_t buttons)) {
    move_cb = fn;
}

/* ── Initialisation ──────────────────────────────────────────────────────── */
void mouse_init(void) {
    extern void irq12_handler(void);

    ps2_wait_wr(); outb(0x64, 0xA8);

    ps2_wait_wr(); outb(0x64, 0x20);
    ps2_wait_rd();
    uint8_t status = inb(0x60);
    status |=  0x02;
    status &= ~0x20;
    ps2_wait_wr(); outb(0x64, 0x60);
    ps2_wait_wr(); outb(0x60, status);

    mouse_write(0xF6); mouse_read();
    mouse_write(0xF4); mouse_read();

    idt_set_gate(44, irq12_handler, 0x8E);

    uint8_t mask = inb(0xA1);
    outb(0xA1, mask & ~0x10);

    abs_x = (int32_t)fb_get_width()  / 2;
    abs_y = (int32_t)fb_get_height() / 2;
    gfx_cursor_init((int)abs_x, (int)abs_y);

    serial_puts("[Mouse] PS/2 mouse initialized.\n");
}