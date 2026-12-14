/* hal/platform/firmware.h — UEFI runtime services used at shutdown: OsIndications and ResetSystem (BOOT-3 rewrites them). */
#pragma once

/* Final shutdown stage only (it switches to the firmware page map): sets OsIndications BOOT_TO_FW_UI; 0 without EFI. */
int  firmware_request_setup(void);
/* EFI ResetSystem with shutdown or a cold reset; returns only without EFI runtime services. */
void firmware_reset(int power_off);
