/*
 * kbd.c — OcarinaOs PS/2 keyboard driver
 *
 * Changes vs original:
 *  - kbd_layout integration: kbd_translate() used for char mapping
 *  - AltGr (Right Alt / extended 0xE0 0x38) tracking
 *  - Extended key prefix (0xE0) handling
 *  - F2 global callback: kbd_f2_callback — fires from IRQ, works everywhere
 *  - F-keys 1–12 still produce 0xE1–0xEC codes in the buffer
 */

#include "kbd.h"
#include "kbd_layout.h"
#include "cpu/idt.h"
#include "platform/io_apic.h"
#include "platform/serial.h"
#include "platform/firmware.h"
#include "vfs/devfs.h"
#include "../../kernel/sched/sched.h"
#include <stdint.h>
#include <stddef.h>

#define KBD_DATA  0x60
#define KEYBOARD_IRQ 1

/* ── F2 global callback ──────────────────────────────────────────────────── */
void (*kbd_f2_callback)(void) = (void*)0;

/* ── Key state ───────────────────────────────────────────────────────────── */
static volatile int kbd_shift    = 0;
static volatile int kbd_ctrl     = 0;
static volatile int kbd_altgr    = 0;   /* Right Alt / AltGr               */
static volatile int kbd_extended = 0;   /* 0xE0 prefix received            */

/* Scancode held-state table (index = scancode 0–127) */
static volatile uint8_t g_key_state[128] = {0};

/* ── Ring buffer ─────────────────────────────────────────────────────────── */
#define KBD_BUF 64
static volatile uint8_t kbd_buf[KBD_BUF];
static volatile uint8_t kbd_head = 0;
static volatile uint8_t kbd_tail = 0;
static wait_queue_t keyboard_wait_queue = WAIT_QUEUE_INITIALIZER;

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void kbd_push(uint8_t character) {
    uint8_t next = (kbd_tail + 1) % KBD_BUF;
    if (next != kbd_head) {
        kbd_buf[kbd_tail] = character;
        kbd_tail = next;
        wait_queue_wake_all(&keyboard_wait_queue);
    }
}

/* ── IRQ1 handler ─────────────────────────────────────────────────────── */
static void keyboard_interrupt_handler(void *context) {
    (void)context;
    uint8_t scancode = inb(KBD_DATA);

    /* ── Extended key prefix ── */
    if (scancode == 0xE0) {
        kbd_extended = 1;
        return;
    }

    int released = (scancode & 0x80) != 0;
    uint8_t key  = scancode & 0x7F;
    if (key < 128) g_key_state[key] = released ? 0 : 1;

    /* Feed raw EV_KEY event into /dev/input/event0 */
    devfs_kbd_push(1 /*EV_KEY*/, (uint16_t)key, released ? 0 : 1);

    if (kbd_extended) {
        kbd_extended = 0;

        /* Right Alt (AltGr) */
        if (key == 0x38) { kbd_altgr = !released; return; }

        /* Right Ctrl — treat same as Left Ctrl */
        if (key == 0x1D) { kbd_ctrl = !released; return; }

        /* DEL (E0 53) — BIOS setup entry */
        if (key == 0x53 && !released && kbd_f2_callback) {
            kbd_f2_callback();
            return;
        }

        /* Arrow keys + Windows key — forward to ring buffer as raw scan codes */
        if (!released) {
            if (key == 0x48) { kbd_push(0x48); return; } /* Up    */
            if (key == 0x50) { kbd_push(0x50); return; } /* Down  */
            if (key == 0x4B) { kbd_push(0x4B); return; } /* Left  */
            if (key == 0x4D) { kbd_push(0x4D); return; } /* Right */
            if (key == 0x5B || key == 0x5C)              /* Win L/R */
                { kbd_push(0xED); return; }
            /* Home / End / PgUp / PgDn / Insert — ignore */
        }
        return;
    }

    /* ── Key releases ── */
    if (released) {
        if (key == 0x2A || key == 0x36) kbd_shift = 0;
        if (key == 0x1D)                kbd_ctrl  = 0;
        return;
    }

    /* ── Modifier press ── */
    if (key == 0x2A || key == 0x36) { kbd_shift = 1; return; }
    if (key == 0x1D)                { kbd_ctrl  = 1; return; }
    if (key == 0x38)                { /* Left Alt — ignore */ return; }

    /* ── Backspace → always send 0x08 ── */
    if (key == 0x0E) { kbd_push(0x08); return; }

    /* ── F-keys ── */
    if (key >= 0x3B && key <= 0x44) {
        /* F1–F10: 0x3B–0x44 → codes 0xE1–0xEA */
        uint8_t function_key_code = (uint8_t)(0xE0 + (key - 0x3A));

        /* F2 → BIOS callback */
        if (key == 0x3C && kbd_f2_callback) {
            kbd_f2_callback();
            return;
        }

        kbd_push(function_key_code);
        return;
    }
    if (key == 0x57) { kbd_push(0xEB); return; }   /* F11 */
    if (key == 0x58) { kbd_push(0xEC); return; }   /* F12 */

    /* ── Ctrl+letter → control character ── */
    if (kbd_ctrl) {
        /* Use US layout for control chars regardless of active layout */
        char base_character = kbd_layout_us.normal[key];
        if (base_character >= 'a' && base_character <= 'z') { kbd_push((uint8_t)(base_character - 'a' + 1)); return; }
        if (base_character >= 'A' && base_character <= 'Z') { kbd_push((uint8_t)(base_character - 'A' + 1)); return; }
        return;
    }

    /* ── Normal character via active layout ── */
    char character = kbd_translate(key, kbd_shift, kbd_altgr);
    if (character) kbd_push((uint8_t)character);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

int kbd_ctrl_held (void) { return kbd_ctrl;  }
int kbd_shift_held(void) { return kbd_shift; }
int kbd_altgr_held(void) { return kbd_altgr; }
int kbd_key_held(uint8_t sc){ return (sc < 128) ? (int)g_key_state[sc] : 0; }

int kbd_poll(void) {
    if (kbd_head == kbd_tail) return -1;
    int c = (int)(unsigned char)kbd_buf[kbd_head];
    kbd_head = (kbd_head + 1) % KBD_BUF;
    return c;
}

static int keyboard_buffer_has_data(void *context) {
    (void)context;
    return kbd_head != kbd_tail;
}

int kbd_getc(void) {
    int character;
    while ((character = kbd_poll()) == -1)
        wait_queue_wait(&keyboard_wait_queue, keyboard_buffer_has_data, NULL);
    return character;
}

void keyboard_initialize(void) {
    idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + KEYBOARD_IRQ, keyboard_interrupt_handler, NULL);
    io_apic_route_legacy_irq(KEYBOARD_IRQ, IDT_VECTOR_LEGACY_IRQ_BASE + KEYBOARD_IRQ);
    serial_puts("[KBD] PS/2 keyboard initialized (layout: ");
    serial_puts(kbd_active_layout->name);
    serial_puts(").\n");
}