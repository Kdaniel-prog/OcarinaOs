/* kernel/core/console.c — the system console of user programs: serial plus the framebuffer, input from serial and the keyboard (docs/logging.md). */
#include "console.h"
#include "platform/serial.h"
#include "display/fb.h"
#include "input/kbd.h"
#include "cpu/spinlock.h"
#include "lib/sleep_lock.h"

#define CONSOLE_INPUT_SIZE 256   /* bytes typed ahead of the reader */

static char input_ring[CONSOLE_INPUT_SIZE];
static volatile uint32_t input_head, input_tail;   /* head: next byte to read; tail: next free slot */
static spinlock_t input_lock = SPINLOCK_INITIALIZER;
static wait_queue_t input_wait_queue = WAIT_QUEUE_INITIALIZER;
static sleep_lock_t framebuffer_lock = SLEEP_LOCK_INITIALIZER;
static volatile int framebuffer_enabled;

/* Interrupt context (serial receive, keyboard); a full ring drops the byte. */
static void console_input_push(char character) {
    uint64_t flags = spinlock_acquire_save(&input_lock);
    if (input_tail - input_head < CONSOLE_INPUT_SIZE) {
        input_ring[input_tail % CONSOLE_INPUT_SIZE] = character;
        input_tail++;
    }
    spinlock_release_restore(&input_lock, flags);
    wait_queue_wake_all(&input_wait_queue);
}

static int input_available(void *context) {
    (void)context;
    return input_tail != input_head;
}

void console_initialize(void) {
    serial_set_receive_handler(console_input_push);
}

void console_attach_screen_and_keyboard(void) {
    fb_console_takeover(FB_COL_FG, FB_COL_BG);
    framebuffer_enabled = 1;
    keyboard_set_character_sink(console_input_push);
}

int64_t console_read(char *buffer, uint64_t length) {
    if (length == 0) return 0;
    wait_queue_wait(&input_wait_queue, input_available, 0);
    uint64_t flags = spinlock_acquire_save(&input_lock);
    uint64_t copied = 0;
    while (copied < length && input_head != input_tail) {
        buffer[copied++] = input_ring[input_head % CONSOLE_INPUT_SIZE];
        input_head++;
    }
    spinlock_release_restore(&input_lock, flags);
    return (int64_t)copied;
}

void console_write(const char *buffer, uint64_t length) {
    serial_write(buffer, length);
    console_framebuffer_write(buffer, length);
}

void console_framebuffer_write(const char *buffer, uint64_t length) {
    if (!framebuffer_enabled) return;
    sleep_lock_acquire(&framebuffer_lock);
    for (uint64_t index = 0; index < length; index++) fb_putc(buffer[index]);
    sleep_lock_release(&framebuffer_lock);
}
