/* kernel/hal/platform/acpi/acpi_power.c — ACPI power-off (_PTS, S5) and the FADT reset register through uACPI (see docs/drivers/platform.md). */
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/serial.h"
#include "core/log/log.h"
#include <uacpi/sleep.h>

static int power_off_prepared;

int acpi_power_off_prepare(void) {
    power_off_prepared = acpi_interpreter_ready() && uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5) == UACPI_STATUS_OK;
    return power_off_prepared;
}

void acpi_power_off(void) {
    if (!power_off_prepared) return;
    serial_puts("[ACPI] entering S5 (power off)\n");
    log_panic_flush();
    uacpi_status status = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
    serial_puts("[ACPI] S5 failed: ");
    serial_puts(uacpi_status_to_string(status));
    serial_puts("\n");
}

void acpi_reset(void) {
    if (acpi_interpreter_ready() && uacpi_reboot() == UACPI_STATUS_OK) serial_puts("[ACPI] reset register written\n");
}
