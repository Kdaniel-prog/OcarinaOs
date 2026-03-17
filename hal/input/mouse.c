#include "mouse.h"
#include "display/gfx.h"
#include "display/fb.h"
#include "cpu/idt.h"
#include "platform/serial.h"
#include "vfs/devfs.h"
#include <stdint.h>

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile ("outb %0, %1" :: "a"(v), "Nd"(port));
}

/* ── PS/2 controller I/O with timeouts ──────────────────────────────────── */
#define PS2_TIMEOUT 100000

static int ps2_wait_wr(void) {
    for (int i = 0; i < PS2_TIMEOUT; i++)
        if (!(inb(0x64) & 0x02)) return 1;
    serial_puts("[Mouse] ps2_wait_wr timeout\n");
    return 0;
}
static int ps2_wait_rd(void) {
    for (int i = 0; i < PS2_TIMEOUT; i++)
        if (inb(0x64) & 0x01) return 1;
    serial_puts("[Mouse] ps2_wait_rd timeout\n");
    return 0;
}

/* Flush any stale bytes from the output buffer */
static void ps2_flush(void) {
    for (int i = 0; i < 32; i++) {
        if (!(inb(0x64) & 0x01)) break;
        inb(0x60);
    }
}

static void mouse_write(uint8_t d) {
    ps2_wait_wr(); outb(0x64, 0xD4);
    ps2_wait_wr(); outb(0x60, d);
}
static uint8_t mouse_read(void) {
    if (!ps2_wait_rd()) return 0;
    return inb(0x60);
}

/* ── 3-byte packet state ─────────────────────────────────────────────────── */
static uint8_t  pkt[3];
static int      pkt_idx  = 0;
static int32_t  abs_x    = 0;
static int32_t  abs_y    = 0;
static uint8_t  buttons  = 0;
static uint8_t  prev_btn = 0;
static int      irq_count = 0;

/* Original handlers */
static void (*btn_handler) (int x, int y, uint8_t pressed) = (void*)0;
static void (*move_handler)(int x, int y, uint8_t buttons) = (void*)0;

/* Phase 12 aliases */
static void (*click_cb)(int x, int y, uint8_t buttons) = (void*)0;
static void (*move_cb )(int x, int y, uint8_t buttons) = (void*)0;

void mouse_irq_c(void) {
    uint8_t data = inb(0x60);

    irq_count++;
    if (irq_count == 1)
        serial_puts("[Mouse] IRQ12 first byte received\n");

    if (pkt_idx == 0 && !(data & 0x08)) {
        /* Bit 3 always set in valid first byte — resync */
        return;
    }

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

    /* Feed evdev events into /dev/input/event1 */
    if (dx) devfs_mouse_push(2 /*EV_REL*/, 0 /*REL_X*/, dx);
    if (dy) devfs_mouse_push(2 /*EV_REL*/, 1 /*REL_Y*/, -dy);
    if (pressed & 0x01) devfs_mouse_push(1 /*EV_KEY*/, 0x110 /*BTN_LEFT*/, 1);
    if (pressed & 0x02) devfs_mouse_push(1 /*EV_KEY*/, 0x111 /*BTN_RIGHT*/, 1);
    devfs_mouse_push(0 /*EV_SYN*/, 0, 0);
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

    ps2_flush();

    /* Enable auxiliary (mouse) port */
    ps2_wait_wr(); outb(0x64, 0xA8);
    ps2_flush();

    /* Read PS/2 controller config byte, enable IRQ12, enable mouse clock */
    ps2_wait_wr(); outb(0x64, 0x20);
    if (ps2_wait_rd()) {
        uint8_t status = inb(0x60);
        status |=  0x02;   /* enable IRQ12 */
        status &= ~0x20;   /* enable mouse clock */
        ps2_wait_wr(); outb(0x64, 0x60);
        ps2_wait_wr(); outb(0x60, status);
    }

    /* Set mouse defaults then enable data reporting */
    ps2_flush();
    mouse_write(0xF6);
    uint8_t ack = mouse_read();
    if (ack != 0xFA) serial_puts("[Mouse] Set Defaults: bad ACK\n");

    mouse_write(0xF4);
    ack = mouse_read();
    if (ack != 0xFA) serial_puts("[Mouse] Enable: bad ACK\n");

    /* Install IDT gate for vector 44 (IRQ12) */
    idt_set_gate(44, irq12_handler, 0x8E);

    /*
     * Do NOT unmask IRQ12 here.  Leave it masked on both PICs until
     * mouse_irq_enable() is called — after virtio_gpu_cursor_init() and
     * gfx_set_hw_cursor(1) — so the very first IRQ12 packet already uses
     * the HW cursor path in gfx_cursor_move() and never flickers SW cursor.
     */

    abs_x = (int32_t)fb_get_width()  / 2;
    abs_y = (int32_t)fb_get_height() / 2;
    gfx_cursor_init((int)abs_x, (int)abs_y);

    serial_puts("[Mouse] PS/2 mouse initialized.\n");
}

/*
 * mouse_irq_enable — unmask IRQ12 on master + slave PIC.
 *
 * Call this AFTER virtio_gpu_cursor_init() and gfx_set_hw_cursor(1) in
 * main.c so that gfx_cursor_move() is already in HW mode when the first
 * mouse packet arrives.
 */
void mouse_irq_enable(void) {
    outb(0x21, inb(0x21) & ~0x04);   /* unmask IRQ2  on master PIC */
    outb(0xA1, inb(0xA1) & ~0x10);   /* unmask IRQ12 on slave  PIC */
    serial_puts("[Mouse] IRQ12 unmasked.\n");
}