/* kernel/driver_compatibility/linux/device/acpi_button.c — the lid query of drivers/acpi/button.c; the kernel's ACPI events own the lid device. */
#include <acpi/button.h>
#include "driver_compatibility/linux/kernel_bridge.h"

int acpi_lid_open(void)
{
    return linux_compatibility_lid_state();
}
