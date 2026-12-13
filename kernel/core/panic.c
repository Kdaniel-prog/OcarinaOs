/* kernel/core/panic.c — Linux panic(): messages, panic= timeout and the kmsg dump into pstore; see docs/crash-capture.md. */
#include "panic.h"
#include "command_line.h"
#include "cpu/smp.h"
#include "cpu/spinlock.h"
#include "platform/acpi.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include "vfs/pstore.h"
#include <stdint.h>

#define MICROSECONDS_PER_SECOND 1000000u

static uint32_t panic_running;

/* Linux drops one trailing newline of the panic message. */
static void reason_print(const char *reason) {
    for (; *reason; reason++)
        if (*reason != '\n' || reason[1]) serial_putc(*reason);
}

static void __attribute__((noreturn)) halt_here(void) {
    for (;;) __asm__ volatile("cli; hlt");
}

/* The machine is dead: waiting out panic=N on the clock is the only way left, as in Linux. */
static void reboot_after(int64_t timeout_seconds) {
    if (timeout_seconds > 0) {
        serial_puts("Rebooting in ");
        serial_put_decimal((uint64_t)timeout_seconds);
        serial_puts(" seconds..\n");
        for (int64_t second = 0; second < timeout_seconds; second++) system_timer_delay_microseconds(MICROSECONDS_PER_SECOND);
    }
    acpi_reset();
}

void kernel_panic(const char *reason) {
    interrupts_save_and_disable();
    if (__atomic_exchange_n(&panic_running, 1, __ATOMIC_ACQ_REL)) halt_here();   /* a second panic, here or elsewhere */
    serial_puts("Kernel panic - not syncing: ");
    reason_print(reason);
    serial_puts("\n");
    smp_stop_other_cpus();
    pstore_dump_panic();
    serial_puts("---[ end Kernel panic - not syncing: ");
    reason_print(reason);
    serial_puts(" ]---\n");
    int64_t timeout_seconds = command_line_integer("panic", 0);
    if (timeout_seconds != 0) reboot_after(timeout_seconds);
    halt_here();
}
