/* kernel/drivers/input/mouse.c — PS/2 mouse driver (IRQ12) plus the shared motion path (USB HID feeds it too). */
#include "mouse.h"
#include "drivers/gpu/software_cursor.h"
#include "drivers/gpu/fb.h"
#include "cpu/idt.h"
#include "cpu/port_io.h"
#include "cpu/spinlock.h"
#include "platform/io_apic.h"
#include "platform/serial.h"
#include "vfs/devfs.h"
#include <stdint.h>

#define MOUSE_IRQ                12
#define PS2_DATA_PORT            0x60
#define PS2_STATUS_PORT          0x64
#define PS2_STATUS_OUTPUT_FULL   0x01
#define PS2_STATUS_INPUT_FULL    0x02
#define PS2_TIMEOUT              100000
#define PS2_FLUSH_LIMIT          32

#define EV_SYN     0
#define EV_KEY     1
#define EV_REL     2
#define REL_X      0
#define REL_Y      1
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111

/* ── PS/2 controller I/O with timeouts ──────────────────────────────────── */
static int ps2_wait_until_writable(void) {
    for (int attempt = 0; attempt < PS2_TIMEOUT; attempt++)
        if (!(port_read8(PS2_STATUS_PORT) & PS2_STATUS_INPUT_FULL)) return 1;
    serial_puts("[Mouse] PS/2 write timeout\n");
    return 0;
}
static int ps2_wait_until_readable(void) {
    for (int attempt = 0; attempt < PS2_TIMEOUT; attempt++)
        if (port_read8(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT_FULL) return 1;
    serial_puts("[Mouse] PS/2 read timeout\n");
    return 0;
}

static void ps2_flush(void) {
    for (int attempt = 0; attempt < PS2_FLUSH_LIMIT; attempt++) {
        if (!(port_read8(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT_FULL)) break;
        port_read8(PS2_DATA_PORT);
    }
}

static void ps2_controller_command(uint8_t command) {
    ps2_wait_until_writable(); port_write8(PS2_STATUS_PORT, command);
}

static void mouse_write(uint8_t data) {
    ps2_controller_command(0xD4);
    ps2_wait_until_writable(); port_write8(PS2_DATA_PORT, data);
}
static uint8_t mouse_read(void) {
    if (!ps2_wait_until_readable()) return 0;
    return port_read8(PS2_DATA_PORT);
}

/* ── Packet and cursor state ─────────────────────────────────────────────── */
static uint8_t  packet[3];
static int      packet_index     = 0;
static int32_t  cursor_x         = 0;
static int32_t  cursor_y         = 0;
static uint8_t  buttons          = 0;
static uint8_t  previous_buttons = 0;
static int      irq_count        = 0;
/* The PS/2 interrupt (bootstrap CPU) and USB HID (any CPU) both feed the motion path. */
static spinlock_t motion_lock = SPINLOCK_INITIALIZER;

static void (*button_handler)(int x, int y, uint8_t pressed) = (void*)0;
static void (*move_handler)  (int x, int y, uint8_t buttons) = (void*)0;
static void (*click_callback)(int x, int y, uint8_t buttons) = (void*)0;
static void (*move_callback) (int x, int y, uint8_t buttons) = (void*)0;

static int32_t clamp_to_range(int32_t value, int32_t limit) {
    if (value < 0) return 0;
    return value >= limit ? limit - 1 : value;
}

static void mouse_handle_motion(int32_t delta_x, int32_t delta_y, uint8_t new_buttons) {
    int32_t screen_width  = (int32_t)fb_get_width();
    int32_t screen_height = (int32_t)fb_get_height();
    if (screen_width == 0 || screen_height == 0) return;

    buttons  = new_buttons & 0x07;
    cursor_x = clamp_to_range(cursor_x + delta_x, screen_width);
    cursor_y = clamp_to_range(cursor_y + delta_y, screen_height);
    software_cursor_move((int)cursor_x, (int)cursor_y);

    uint8_t pressed = (uint8_t)(buttons & ~previous_buttons);
    if (pressed) {
        if (button_handler) button_handler((int)cursor_x, (int)cursor_y, pressed);
        if (click_callback) click_callback((int)cursor_x, (int)cursor_y, buttons);
    }
    previous_buttons = buttons;

    if (move_handler)  move_handler ((int)cursor_x, (int)cursor_y, buttons);
    if (move_callback) move_callback((int)cursor_x, (int)cursor_y, buttons);

    if (delta_x) devfs_mouse_push(EV_REL, REL_X, delta_x);
    if (delta_y) devfs_mouse_push(EV_REL, REL_Y, delta_y);
    if (pressed & 0x01) devfs_mouse_push(EV_KEY, BTN_LEFT, 1);
    if (pressed & 0x02) devfs_mouse_push(EV_KEY, BTN_RIGHT, 1);
    devfs_mouse_push(EV_SYN, 0, 0);
}

void mouse_process_motion(int32_t delta_x, int32_t delta_y, uint8_t new_buttons) {
    uint64_t flags = spinlock_acquire_save(&motion_lock);
    mouse_handle_motion(delta_x, delta_y, new_buttons);
    spinlock_release_restore(&motion_lock, flags);
}

static void mouse_interrupt_handler(void *context) {
    (void)context;
    uint8_t data = port_read8(PS2_DATA_PORT);

    irq_count++;
    if (irq_count == 1)
        serial_puts("[Mouse] IRQ12 first byte received\n");

    /* Bit 3 is always set in a valid first byte; anything else means we lost sync. */
    if (packet_index == 0 && !(data & 0x08)) return;

    packet[packet_index++] = data;
    if (packet_index < 3) return;
    packet_index = 0;

    uint8_t flags   = packet[0];
    int32_t delta_x = (int32_t)packet[1] - ((flags & 0x10) ? 256 : 0);
    int32_t delta_y = (int32_t)packet[2] - ((flags & 0x20) ? 256 : 0);
    mouse_process_motion(delta_x, -delta_y, flags);   /* PS/2 Y grows upwards */
}

int32_t mouse_get_x(void)       { return cursor_x; }
int32_t mouse_get_y(void)       { return cursor_y; }
uint8_t mouse_get_buttons(void) { return buttons; }

void mouse_set_button_handler(void (*handler)(int x, int y, uint8_t pressed)) { button_handler = handler; }
void mouse_set_move_handler(void (*handler)(int x, int y, uint8_t buttons))   { move_handler = handler; }
void mouse_set_click_cb(void (*callback)(int x, int y, uint8_t buttons))      { click_callback = callback; }
void mouse_set_move_cb(void (*callback)(int x, int y, uint8_t buttons))       { move_callback = callback; }

/* ── Initialisation ──────────────────────────────────────────────────────── */
void mouse_initialize(void) {
    ps2_flush();
    ps2_controller_command(0xA8);   /* enable the auxiliary (mouse) port */
    ps2_flush();

    /* Controller configuration byte: enable IRQ12 and the mouse clock. */
    ps2_controller_command(0x20);
    if (ps2_wait_until_readable()) {
        uint8_t configuration = port_read8(PS2_DATA_PORT);
        configuration |=  0x02;
        configuration &= (uint8_t)~0x20;
        ps2_controller_command(0x60);
        ps2_wait_until_writable(); port_write8(PS2_DATA_PORT, configuration);
    }

    ps2_flush();
    mouse_write(0xF6);
    if (mouse_read() != 0xFA) serial_puts("[Mouse] Set Defaults: bad ACK\n");
    mouse_write(0xF4);
    if (mouse_read() != 0xFA) serial_puts("[Mouse] Enable: bad ACK\n");

    /* IRQ12 stays unrouted until mouse_irq_enable(), so the first packet already uses the HW cursor. */
    idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + MOUSE_IRQ, mouse_interrupt_handler, NULL);

    cursor_x = (int32_t)fb_get_width()  / 2;
    cursor_y = (int32_t)fb_get_height() / 2;
    software_cursor_initialize((int)cursor_x, (int)cursor_y);

    serial_puts("[Mouse] PS/2 mouse initialized.\n");
}

void mouse_irq_enable(void) {
    io_apic_route_legacy_irq(MOUSE_IRQ, IDT_VECTOR_LEGACY_IRQ_BASE + MOUSE_IRQ);
    serial_puts("[Mouse] IRQ12 unmasked.\n");
}
