#pragma once

/* Boot to UEFI firmware setup (BIOS) on next reset.
 * Falls back to a cold reboot if no EFI runtime is available. */
void firmware_enter_setup(void);

/* Power off the machine (ACPI S5 / EFI shutdown). */
void firmware_shutdown(void);
