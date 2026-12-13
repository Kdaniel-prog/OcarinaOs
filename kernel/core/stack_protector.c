/* kernel/core/stack_protector.c — one canary for every CPU (threads migrate), seeded by SEC-5; see docs/security.md. */
#include "stack_protector.h"
#include "lib/random.h"
#include "mm/kernel_stack.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "platform/limine_requests.h"
#include "platform/serial.h"
#include <stdint.h>

#define SELF_TEST_COMMAND_LINE "ocarina.self_test=stack"
#define SMASH_BUFFER_BYTES     16
#define SMASH_OVERRUN_BYTES    32
#define RECURSION_FRAME_BYTES  512

uintptr_t __stack_chk_guard = 0x595E9FBD94FDA766ULL;   /* replaced at boot; GCC reads it with -mstack-protector-guard=global */
static int self_test_running;

void stack_protector_initialize(void) {
    __stack_chk_guard = random_u64();
}

static void serial_hex64(uint64_t value) {
    static const char digits[] = "0123456789ABCDEF";
    char text[17];
    for (int digit = 15; digit >= 0; digit--, value >>= 4) text[digit] = digits[value & 0xF];
    text[16] = '\0';
    serial_puts(text);
}

/* Recurses with a 512-byte frame until RSP reaches the guard page; the #DF handler reports it. */
static __attribute__((noinline)) uint64_t overflow_stack(volatile uint8_t *previous, uint64_t depth) {
    volatile uint8_t frame[RECURSION_FRAME_BYTES];
    frame[0] = previous[0] + 1;
    if (depth == UINT64_MAX) return frame[0];
    return overflow_stack(frame, depth + 1) + frame[RECURSION_FRAME_BYTES - 1];
}

void __attribute__((noreturn)) __stack_chk_fail(void) {
    serial_puts("\n[EXCEPTION] stack protector: kernel stack corrupted, return address 0x");
    serial_hex64((uint64_t)__builtin_return_address(0));
    serial_puts("\n");
    if (self_test_running) {
        volatile uint8_t start = 0;
        kernel_stack_overflow_expected = 1;
        overflow_stack(&start, 0);
    }
    serial_puts("[EXCEPTION] System halted.\n");
    __asm__ volatile ("cli");
    for (;;) __asm__ volatile ("hlt");
}

/* Writes past a protected array, so its return runs __stack_chk_fail. */
static __attribute__((noinline)) void smash_canary(volatile uint64_t overrun) {
    char buffer[SMASH_BUFFER_BYTES];
    volatile char *bytes = buffer;
    for (uint64_t index = 0; index < SMASH_BUFFER_BYTES + overrun; index++) bytes[index] = 'A';
}

static void self_test_thread_main(void) {
    serial_puts("[STACK] self-test: corrupting a stack canary, then overflowing a kernel stack\n");
    self_test_running = 1;
    smash_canary(SMASH_OVERRUN_BYTES);
    serial_puts("[STACK] self-test FAILED: the corrupted canary was not detected\n");
    thread_exit();
}

static int command_line_equals(const char *text, const char *expected) {
    for (; *text && *text == *expected; text++, expected++) {}
    return *text == *expected;
}

void stack_self_test_start(void) {
    struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    const char *command_line = response && response->kernel_file ? response->kernel_file->cmdline : NULL;
    if (!command_line || !command_line_equals(command_line, SELF_TEST_COMMAND_LINE)) return;
    process_t *process = process_create(PERSONALITY_KERNEL);
    thread_t *thread = process ? thread_create(process, self_test_thread_main) : NULL;
    if (thread) sched_add_thread(thread);
}
