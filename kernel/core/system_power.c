/* kernel/core/system_power.c — orderly power-off, restart and halt, the kernel half of reboot(2) (see docs/drivers/platform.md, "Shutdown and reboot"). */
#include "system_power.h"
#include "kernel_services.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/block/block.h"
#include "../../kernel/device/device.h"
#include "../../kernel/linux/task.h"
#include "../../kernel/net/core/net.h"
#include "platform/acpi_interpreter.h"
#include "platform/firmware.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include "cpu/port_io.h"
#include "cpu/smp.h"

#define REBOOT_CPU_MASK                  1ull     /* Linux reboot_cpu: the bootstrap CPU */
#define KEYBOARD_CONTROLLER_STATUS_PORT  0x64
#define KEYBOARD_CONTROLLER_INPUT_FULL   0x02
#define KEYBOARD_CONTROLLER_PULSE_RESET  0xFE
#define KEYBOARD_CONTROLLER_WAIT_READS   0x10000  /* Linux kb_wait */
#define KEYBOARD_RESET_DELAY_MICROSECONDS 50
#define TERMINATE_GRACE_TICKS            100      /* 1 s between SIGTERM and SIGKILL, like busybox init */
#define KILL_GRACE_TICKS                 10       /* killed threads leave the kernel before the sync */

static const char *const linux_messages[] = {
    [SYSTEM_POWER_OFF]                       = "reboot: Power down\n",
    [SYSTEM_POWER_RESTART]                   = "reboot: Restarting system\n",
    [SYSTEM_POWER_HALT]                      = "reboot: System halted\n",
    [SYSTEM_POWER_RESTART_TO_FIRMWARE_SETUP] = "reboot: Restarting system\n",
};

static const char *const action_messages[] = {
    [SYSTEM_POWER_OFF]                       = "[POWER] powering off\n",
    [SYSTEM_POWER_RESTART]                   = "[POWER] restarting\n",
    [SYSTEM_POWER_HALT]                      = "[POWER] halting\n",
    [SYSTEM_POWER_RESTART_TO_FIRMWARE_SETUP] = "[POWER] restarting to firmware setup\n",
};

static uint32_t shutdown_started;
static uint32_t orderly_power_off_started;
static const char *orderly_power_off_reason;

__attribute__((noreturn)) static void halt_forever(void) {
    for (;;) __asm__ volatile("cli; hlt");
}

/* Linux BOOT_KBD: pulse the reset line through the 8042 output port. */
static void keyboard_controller_reset(void) {
    for (uint32_t read = 0; read < KEYBOARD_CONTROLLER_WAIT_READS; read++)
        if (!(port_read8(KEYBOARD_CONTROLLER_STATUS_PORT) & KEYBOARD_CONTROLLER_INPUT_FULL)) break;
    port_write8(KEYBOARD_CONTROLLER_STATUS_PORT, KEYBOARD_CONTROLLER_PULSE_RESET);
    system_timer_delay_microseconds(KEYBOARD_RESET_DELAY_MICROSECONDS);
}

/* Linux BOOT_TRIPLE: an empty IDT turns the breakpoint into a triple fault, which resets the CPU. */
static void triple_fault(void) {
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } empty_table = { 0, 0 };
    __asm__ volatile("lidt %0; int3" :: "m"(empty_table));
}

/* Linux order on x86: ACPI reset register, keyboard controller, EFI ResetSystem, triple fault. */
void system_power_reset_machine(void) {
    acpi_reset();
    keyboard_controller_reset();
    firmware_reset(0);
    triple_fault();
}

static void machine_restart(int firmware_setup) {
    if (firmware_setup && !firmware_request_setup()) serial_puts("[POWER] no EFI runtime: plain restart\n");
    system_power_reset_machine();
}

/* ACPI S5 first as Linux does on x86, EFI ResetSystem only when ACPI cannot power off. */
static void machine_power_off(void) {
    acpi_power_off();
    firmware_reset(1);
    serial_puts("[POWER] power-off failed, halting\n");
}

static void move_to_reboot_cpu(void) {
    thread_t *self = sched_current();
    if (sched_set_affinity(self, REBOOT_CPU_MASK) == 0) sched_yield();
}

void system_power_down(system_power_action_t action) {
    if (__atomic_exchange_n(&shutdown_started, 1, __ATOMIC_ACQ_REL))
        for (;;) sched_block_current(0);   // another thread already runs the shutdown
    move_to_reboot_cpu();
    serial_puts(linux_messages[action]);
    serial_puts(action_messages[action]);
    network_shutdown();
    if (vfs_sync_all() < 0) serial_puts("[POWER] a filesystem failed to sync\n");
    block_shutdown_all();
    device_shutdown_all();
    if (action == SYSTEM_POWER_OFF && !acpi_power_off_prepare()) serial_puts("[POWER] no ACPI S5\n");
    smp_stop_other_cpus();
    __asm__ volatile("cli");
    if (action == SYSTEM_POWER_OFF) machine_power_off();
    if (action == SYSTEM_POWER_RESTART || action == SYSTEM_POWER_RESTART_TO_FIRMWARE_SETUP)
        machine_restart(action == SYSTEM_POWER_RESTART_TO_FIRMWARE_SETUP);
    serial_puts("[POWER] system halted\n");
    halt_forever();
}

static void orderly_power_off_thread(void) {
    serial_puts("[POWER] ");
    serial_puts(orderly_power_off_reason);
    serial_puts(": shutting down\n");
    signal_send_all_processes(SIGTERM);
    sched_sleep_until(tick_count + TERMINATE_GRACE_TICKS);
    signal_send_all_processes(SIGKILL);
    sched_sleep_until(tick_count + KILL_GRACE_TICKS);
    system_power_down(SYSTEM_POWER_OFF);
}

void system_power_orderly_off(const char *reason) {
    if (__atomic_exchange_n(&orderly_power_off_started, 1, __ATOMIC_ACQ_REL)) return;
    orderly_power_off_reason = reason;
    kernel_thread_start(orderly_power_off_thread);
}
