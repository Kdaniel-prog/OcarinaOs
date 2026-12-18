/* kernel/core/log/console.c — the system console: serial plus the recovery screen, input from the keyboard and serial (docs/kernel/logging.md). */
#include "console.h"
#include "log.h"
#include "hal/platform/serial.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "drivers/input/ps2/kbd.h"
#include "hal/cpu/spinlock.h"
#include "lib/locks/sleep_lock.h"
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/process/wait.h"

#define CONSOLE_INPUT_SIZE    256   /* bytes typed ahead of the reader */
#define ESCAPE                0x1B
#define CSI_FINAL_FIRST       0x40  /* ECMA-48: a control sequence ends with a byte in 0x40-0x7E */
#define CSI_FINAL_LAST        0x7E

typedef enum { SCREEN_TEXT, SCREEN_ESCAPE, SCREEN_CONTROL_SEQUENCE } screen_state_t;

linux_wait_queue_t console_input_queue;

static char            input_ring[CONSOLE_INPUT_SIZE];
static uint32_t        input_head, input_tail;   /* head: next byte to read; tail: next free slot */
static spinlock_t      input_lock = SPINLOCK_INITIALIZER;
static sleep_lock_t    screen_lock = SLEEP_LOCK_INITIALIZER;
static volatile int    attached;
static screen_state_t  screen_state;

/* Interrupt context (serial receive, keyboard); a full ring drops the byte. */
static void console_input_push(char character) {
    uint64_t flags = spinlock_acquire_save(&input_lock);
    if (input_tail - input_head < CONSOLE_INPUT_SIZE) input_ring[input_tail++ % CONSOLE_INPUT_SIZE] = character;
    spinlock_release_restore(&input_lock, flags);
    linux_wait_queue_wake_deferred(&console_input_queue, POLLIN);
}

void console_attach_screen_and_keyboard(void) {
    fb_console_takeover(FB_COL_FG, FB_COL_BG);
    attached = 1;
    log_screen_enable();
    keyboard_set_character_sink(console_input_push);
    serial_set_receive_handler(console_input_push);
}

int console_input_attached(void) { return attached; }

uint64_t console_input_available(void) { return __atomic_load_n(&input_tail, __ATOMIC_ACQUIRE) - input_head; }

uint64_t console_input_read(char *buffer, uint64_t length) {
    uint64_t flags = spinlock_acquire_save(&input_lock);
    uint64_t copied = 0;
    while (copied < length && input_head != input_tail) buffer[copied++] = input_ring[input_head++ % CONSOLE_INPUT_SIZE];
    spinlock_release_restore(&input_lock, flags);
    return copied;
}

void console_write(const char *buffer, uint64_t length) {
    serial_write(buffer, length);
    console_screen_write(buffer, length);
}

/* The text console has no cursor addressing: control sequences (line editing redraws) are dropped. */
static void screen_put(char character) {
    switch (screen_state) {
    case SCREEN_ESCAPE:
        screen_state = character == '[' ? SCREEN_CONTROL_SEQUENCE : SCREEN_TEXT;
        return;
    case SCREEN_CONTROL_SEQUENCE:
        if (character >= CSI_FINAL_FIRST && character <= CSI_FINAL_LAST) screen_state = SCREEN_TEXT;
        return;
    case SCREEN_TEXT:
        if (character == ESCAPE) screen_state = SCREEN_ESCAPE;
        else fb_putc(character);
        return;
    }
}

void console_screen_write(const char *buffer, uint64_t length) {
    if (!attached) return;
    sleep_lock_acquire(&screen_lock);
    for (uint64_t index = 0; index < length; index++) screen_put(buffer[index]);
    sleep_lock_release(&screen_lock);
}
