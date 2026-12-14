/* hal/input/kbd.c — PS/2 keyboard driver (IRQ1) plus the shared scancode path (USB HID feeds it too). */

#include "kbd.h"
#include "kbd_layout.h"
#include "cpu/idt.h"
#include "cpu/port_io.h"
#include "cpu/spinlock.h"
#include "platform/io_apic.h"
#include "platform/serial.h"
#include "platform/firmware.h"
#include "vfs/devfs.h"
#include "../../kernel/sched/sched.h"
#include <stdint.h>
#include <stddef.h>

#define PS2_DATA_PORT          0x60
#define KEYBOARD_IRQ           1
#define SCANCODE_EXTENDED      0xE0
#define SCANCODE_RELEASE_BIT   0x80
#define EV_KEY                 1

/* ── Key state ───────────────────────────────────────────────────────────── */
static volatile int shift_held              = 0;
static volatile int control_held            = 0;
static volatile int altgr_held              = 0;
static volatile int extended_prefix_pending = 0;

static volatile uint8_t key_held_state[128] = {0};

/* ── Character ring buffer ───────────────────────────────────────────────── */
#define CHARACTER_BUFFER_SIZE 64
static volatile uint8_t character_buffer[CHARACTER_BUFFER_SIZE];
static volatile uint8_t character_head = 0;
static volatile uint8_t character_tail = 0;
static wait_queue_t keyboard_wait_queue = WAIT_QUEUE_INITIALIZER;
/* The PS/2 interrupt (bootstrap CPU) and USB HID (any CPU) both feed the scancode path. */
static spinlock_t keyboard_lock = SPINLOCK_INITIALIZER;

static void (*character_sink)(char character);   /* recovery console: characters bypass the buffer */

void keyboard_set_character_sink(void (*sink)(char character)) {
    character_sink = sink;
}

static void character_buffer_push(uint8_t character) {
    if (character_sink) { character_sink((char)character); return; }
    uint8_t next = (character_tail + 1) % CHARACTER_BUFFER_SIZE;
    if (next != character_head) {
        character_buffer[character_tail] = character;
        character_tail = next;
        wait_queue_wake_all(&keyboard_wait_queue);
    }
}

/* Arrows: the scancode for the in-kernel Wayland server, the VT100 sequence (ESC [ A-D) for the console. */
static void push_arrow(uint8_t key) {
    if (!character_sink) { character_buffer_push(key); return; }
    character_sink(0x1B);
    character_sink('[');
    character_sink(key == 0x48 ? 'A' : key == 0x50 ? 'B' : key == 0x4D ? 'C' : 'D');
}

/* Keys behind the 0xE0 prefix: right modifiers, arrows, Windows key, DEL. */
static void keyboard_process_extended_key(uint8_t key, int released) {
    if (key == 0x38) { altgr_held = !released; return; }
    if (key == 0x1D) { control_held = !released; return; }
    if (released) return;
    if (key == 0x48 || key == 0x50 || key == 0x4B || key == 0x4D) { push_arrow(key); return; }
    if (key == 0x5B || key == 0x5C) character_buffer_push(KBD_KEY_WIN);
}

static void keyboard_handle_scancode(uint8_t scancode) {
    if (scancode == SCANCODE_EXTENDED) {
        extended_prefix_pending = 1;
        return;
    }

    int released = (scancode & SCANCODE_RELEASE_BIT) != 0;
    uint8_t key  = scancode & (uint8_t)~SCANCODE_RELEASE_BIT;
    key_held_state[key] = released ? 0 : 1;
    devfs_kbd_push(EV_KEY, key, released ? 0 : 1);

    if (extended_prefix_pending) {
        extended_prefix_pending = 0;
        keyboard_process_extended_key(key, released);
        return;
    }

    if (released) {
        if (key == 0x2A || key == 0x36) shift_held = 0;
        if (key == 0x1D)                control_held = 0;
        return;
    }

    if (key == 0x2A || key == 0x36) { shift_held = 1; return; }
    if (key == 0x1D)                { control_held = 1; return; }
    if (key == 0x38)                return;   /* Left Alt has no character */

    if (key == 0x0E) { character_buffer_push(0x08); return; }

    /* F1–F10 (0x3B–0x44) become codes 0xE1–0xEA. */
    if (key >= 0x3B && key <= 0x44) {
        character_buffer_push((uint8_t)(KBD_KEY_F1 + (key - 0x3B)));
        return;
    }
    if (key == 0x57) { character_buffer_push(KBD_KEY_F11); return; }
    if (key == 0x58) { character_buffer_push(KBD_KEY_F12); return; }

    /* Control characters always use the US layout, whatever layout is active. */
    if (control_held) {
        char base = kbd_layout_us.normal[key];
        if (base >= 'a' && base <= 'z') { character_buffer_push((uint8_t)(base - 'a' + 1)); return; }
        if (base >= 'A' && base <= 'Z') { character_buffer_push((uint8_t)(base - 'A' + 1)); return; }
        return;
    }

    char character = kbd_translate(key, shift_held, altgr_held);
    if (character) character_buffer_push((uint8_t)character);
}

void keyboard_process_scancode(uint8_t scancode) {
    uint64_t flags = spinlock_acquire_save(&keyboard_lock);
    keyboard_handle_scancode(scancode);
    spinlock_release_restore(&keyboard_lock, flags);
}

static void keyboard_interrupt_handler(void *context) {
    (void)context;
    keyboard_process_scancode(port_read8(PS2_DATA_PORT));
}

/* ── Public API ──────────────────────────────────────────────────────────── */

int kbd_ctrl_held (void) { return control_held; }
int kbd_shift_held(void) { return shift_held; }
int kbd_altgr_held(void) { return altgr_held; }
int kbd_key_held(uint8_t scancode) { return (scancode < 128) ? (int)key_held_state[scancode] : 0; }

int kbd_poll(void) {
    if (character_head == character_tail) return -1;
    int character = (int)(unsigned char)character_buffer[character_head];
    character_head = (character_head + 1) % CHARACTER_BUFFER_SIZE;
    return character;
}

static int keyboard_buffer_has_data(void *context) {
    (void)context;
    return character_head != character_tail;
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
