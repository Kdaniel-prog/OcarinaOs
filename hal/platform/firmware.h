/* hal/platform/firmware.h — UEFI runtime services used at shutdown: OsIndications and ResetSystem (BOOT-3 rewrites them). */
#pragma once
#include <stdint.h>

/* Final shutdown stage only (it switches to the firmware page map): sets OsIndications BOOT_TO_FW_UI; 0 without EFI. */
int  firmware_request_setup(void);
/* EFI ResetSystem with shutdown or a cold reset; returns only without EFI runtime services. */
void firmware_reset(int power_off);

/* ── UEFI variable services (efi_pstore, see docs/crash-capture.md) ── */

typedef struct {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} firmware_guid_t;

#define FIRMWARE_VARIABLE_NON_VOLATILE       0x00000001u
#define FIRMWARE_VARIABLE_BOOTSERVICE_ACCESS 0x00000002u
#define FIRMWARE_VARIABLE_RUNTIME_ACCESS     0x00000004u

/* One variable: name is NUL-terminated UCS-2; size is the data length (in/out for reads). */
typedef struct {
    uint16_t              *name;
    const firmware_guid_t *guid;
    uint32_t               attributes;
    uint64_t               size;
    void                  *data;
} firmware_variable_t;

/* Builds the identity map for runtime calls; 1 when the firmware's variable services answer. Call once at boot. */
int firmware_variables_initialize(void);
/* 0 or a negative errno as Linux efi_status_to_err maps it, plus -EOVERFLOW for a short buffer and -EBUSY during another call. */
int firmware_variable_get(firmware_variable_t *variable);
int firmware_variable_set(const firmware_variable_t *variable);
/* Steps name/guid to the next variable (start with an empty name); name_capacity in bytes; -ENOENT after the last. */
int firmware_variable_next_name(uint16_t *name, uint64_t name_capacity, firmware_guid_t *guid);
