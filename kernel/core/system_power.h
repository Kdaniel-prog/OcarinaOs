/* kernel/core/system_power.h — orderly power-off, restart and halt (see docs/drivers/platform.md, "Shutdown and reboot"). */
#pragma once

typedef enum {
    SYSTEM_POWER_OFF,
    SYSTEM_POWER_RESTART,
    SYSTEM_POWER_HALT,
    SYSTEM_POWER_RESTART_TO_FIRMWARE_SETUP,
} system_power_action_t;

/* Thread context: syncs filesystems, shuts the disks down, stops the other CPUs, then acts on the machine; never returns. */
void system_power_down(system_power_action_t action) __attribute__((noreturn));
/* Linux orderly_poweroff: SIGTERM, then SIGKILL to every process and power-off, in a kernel thread; reason is a static string. */
void system_power_orderly_off(const char *reason);
/* The restart sequence without any shutdown work (panic=N): ACPI reset register, keyboard controller, EFI, triple fault. */
void system_power_reset_machine(void);
