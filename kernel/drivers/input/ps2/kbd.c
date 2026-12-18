/* kernel/drivers/input/ps2/kbd.c — PS/2 keyboard driver (IRQ1) plus the shared scancode path (USB HID feeds it too). */

#include "kbd.h"
#include "kbd_layout.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/io_apic.h"
#include "hal/platform/serial.h"
#include "vfs/pseudo_filesystems/devfs/devfs.h"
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

/* The PS/2 interrupt (bootstrap CPU) and USB HID (any CPU) both feed the scancode path. */
static spinlock_t keyboard_lock = SPINLOCK_INITIALIZER;

static void (*character_sink)(char character);   /* recovery console: the only reader of characters */

/* Linux key codes (input-event-codes.h) of the 0xE0-prefixed set 1 scancodes, as in Linux atkbd; 0: ignored. */
static const uint8_t extended_key_codes[SCANCODE_RELEASE_BIT] = {
    [0x1C] = 96,  [0x1D] = 97,  [0x35] = 98,  [0x37] = 99,  [0x38] = 100, [0x47] = 102, [0x48] = 103, [0x49] = 104,
    [0x4B] = 105, [0x4D] = 106, [0x4F] = 107, [0x50] = 108, [0x51] = 109, [0x52] = 110, [0x53] = 111, [0x5B] = 125,
    [0x5C] = 126, [0x5D] = 127,
};

void keyboard_set_character_sink(void (*sink)(char character)) {
    character_sink = sink;
}

/* Arrows reach the console as VT100 sequences (ESC [ A-D). */
static void console_arrow(uint8_t key) {
    character_sink(0x1B);
    character_sink('[');
    character_sink(key == 0x48 ? 'A' : key == 0x50 ? 'B' : key == 0x4D ? 'C' : 'D');
}

/* Keys behind the 0xE0 prefix: right modifiers and arrows matter to the console. */
static void keyboard_process_extended_key(uint8_t key, int released) {
    if (extended_key_codes[key]) devfs_kbd_push(EV_KEY, extended_key_codes[key], released ? 0 : 1);
    if (key == 0x38) { altgr_held = !released; return; }
    if (key == 0x1D) { control_held = !released; return; }
    if (!released && character_sink && (key == 0x48 || key == 0x50 || key == 0x4B || key == 0x4D)) console_arrow(key);
}

static void console_character(uint8_t key) {
    if (!character_sink) return;
    if (key == 0x0E) { character_sink(0x08); return; }
    /* Control characters always use the US layout, whatever layout is active. */
    if (control_held) {
        char base = kbd_layout_us.normal[key];
        if (base >= 'a' && base <= 'z') character_sink((char)(base - 'a' + 1));
        else if (base >= 'A' && base <= 'Z') character_sink((char)(base - 'A' + 1));
        return;
    }
    char character = kbd_translate(key, shift_held, altgr_held);
    if (character) character_sink(character);
}

static void keyboard_handle_scancode(uint8_t scancode) {
    if (scancode == SCANCODE_EXTENDED) {
        extended_prefix_pending = 1;
        return;
    }
    int released = (scancode & SCANCODE_RELEASE_BIT) != 0;
    uint8_t key  = scancode & (uint8_t)~SCANCODE_RELEASE_BIT;
    if (extended_prefix_pending) {
        extended_prefix_pending = 0;
        keyboard_process_extended_key(key, released);
        return;
    }
    devfs_kbd_push(EV_KEY, key, released ? 0 : 1);   /* set 1 scancodes below 0x59 are the Linux key codes */
    if (key == 0x2A || key == 0x36) { shift_held = !released; return; }
    if (key == 0x1D)                { control_held = !released; return; }
    if (!released && key != 0x38) console_character(key);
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

void keyboard_initialize(void) {
    idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + KEYBOARD_IRQ, keyboard_interrupt_handler, NULL);
    io_apic_route_legacy_irq(KEYBOARD_IRQ, IDT_VECTOR_LEGACY_IRQ_BASE + KEYBOARD_IRQ);
    serial_puts("[KBD] PS/2 keyboard initialized (layout: ");
    serial_puts(kbd_active_layout->name);
    serial_puts(").\n");
}
