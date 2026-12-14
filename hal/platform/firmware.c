#include "firmware.h"
#include "serial.h"
#include "display/fb.h"
#include "limine_requests.h"
#include "acpi.h"
#include "../../kernel/mm/vmm.h"
#include <stdint.h>

#define FIRMWARE_IDENTITY_MINIMUM 0x100000000ULL   /* the first 4 GiB, like Limine's old identity map */

/* ── Minimal EFI type definitions ────────────────────────────────────────── */

typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef uint16_t CHAR16;

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

/* EFI calling convention = Microsoft x64 ABI (RCX/RDX/R8/R9 + shadow space) */
typedef EFI_STATUS (__attribute__((ms_abi)) *EFI_SET_VARIABLE_FN)(
    CHAR16         *VariableName,
    EFI_GUID       *VendorGuid,
    uint32_t        Attributes,
    uint64_t        DataSize,
    void           *Data
);

typedef void (__attribute__((ms_abi)) *EFI_RESET_SYSTEM_FN)(
    int             ResetType,    /* 0=Cold  1=Warm  2=Shutdown */
    EFI_STATUS      ResetStatus,
    uint64_t        DataSize,
    void           *ResetData
);

/* Minimal EFI_RUNTIME_SERVICES (only the offsets we need) */
typedef struct {
    uint8_t              _hdr[24];               /* EFI_TABLE_HEADER          */
    void                *GetTime;                /* +24                       */
    void                *SetTime;                /* +32                       */
    void                *GetWakeupTime;          /* +40                       */
    void                *SetWakeupTime;          /* +48                       */
    void                *SetVirtualAddressMap;   /* +56                       */
    void                *ConvertPointer;         /* +64                       */
    void                *GetVariable;            /* +72                       */
    void                *GetNextVariableName;    /* +80                       */
    EFI_SET_VARIABLE_FN  SetVariable;            /* +88                       */
    void                *GetNextHighMonoCount;   /* +96                       */
    EFI_RESET_SYSTEM_FN  ResetSystem;            /* +104                      */
} EFI_RUNTIME_SERVICES;

/* Minimal EFI_SYSTEM_TABLE */
typedef struct {
    uint8_t              _hdr[24];               /* EFI_TABLE_HEADER          */
    CHAR16              *FirmwareVendor;          /* +24                       */
    uint32_t             FirmwareRevision;        /* +32                       */
    uint32_t             _pad;                    /* +36 (alignment)           */
    EFI_HANDLE           ConsoleInHandle;         /* +40                       */
    void                *ConIn;                   /* +48                       */
    EFI_HANDLE           ConsoleOutHandle;        /* +56                       */
    void                *ConOut;                  /* +64                       */
    EFI_HANDLE           StdErrHandle;            /* +72                       */
    void                *StdErr;                  /* +80                       */
    EFI_RUNTIME_SERVICES*RuntimeServices;         /* +88  ← what we need      */
} EFI_SYSTEM_TABLE;

/* EFI Global Variable GUID {8BE4DF61-93CA-11D2-AA0D-00E098032B8C} */
static EFI_GUID efi_global_var_guid = {
    0x8BE4DF61u, 0x93CAu, 0x11D2u,
    { 0xAAu, 0x0Du, 0x00u, 0xE0u, 0x98u, 0x03u, 0x2Bu, 0x8Cu }
};

/* L"OsIndications" in UCS-2 */
static CHAR16 os_indications_name[] = {
    'O','s','I','n','d','i','c','a','t','i','o','n','s', 0
};

#define EFI_RESET_COLD      0
#define EFI_RESET_WARM      1
#define EFI_RESET_SHUTDOWN  2

#define EFI_VARIABLE_NV                          0x00000001u
#define EFI_VARIABLE_BOOTSERVICE_ACCESS          0x00000002u
#define EFI_VARIABLE_RUNTIME_ACCESS              0x00000004u

#define EFI_OS_INDICATIONS_BOOT_TO_FW_UI         0x0000000000000004ULL

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/* End of the highest memory map entry (at least 4 GiB), rounded up to a 2 MiB page. */
static uint64_t firmware_identity_map_limit(void) {
    uint64_t limit = FIRMWARE_IDENTITY_MINIMUM;
    struct limine_memmap_response *memmap = limine_memmap_request.response;
    for (uint64_t index = 0; memmap && index < memmap->entry_count; index++) {
        uint64_t end = memmap->entries[index]->base + memmap->entries[index]->length;
        if (end > limit) limit = end;
    }
    return (limit + VMM_LARGE_PAGE_SIZE - 1) & ~(VMM_LARGE_PAGE_SIZE - 1);
}

/* UEFI runtime code uses physical addresses (no SetVirtualAddressMap), so calls run on an identity map (BOOT-3 replaces this). */
static EFI_RUNTIME_SERVICES *get_runtime_services(void) {
    struct limine_efi_system_table_response *resp =
        limine_efi_st_request.response;
    if (!resp || !resp->address) return (EFI_RUNTIME_SERVICES*)0;
    vmm_switch_pagemap(vmm_new_identity_pagemap(firmware_identity_map_limit()));
    EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)resp->address;   /* physical in base revision 3 */
    return st->RuntimeServices;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void firmware_enter_setup(void) {
    EFI_RUNTIME_SERVICES *runtime_services = get_runtime_services();

    if (runtime_services && runtime_services->SetVariable && runtime_services->ResetSystem) {
        /* Ask firmware to boot to setup UI on next reset */
        uint64_t flags = EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
        runtime_services->SetVariable(
            os_indications_name,
            &efi_global_var_guid,
            EFI_VARIABLE_NV |
            EFI_VARIABLE_BOOTSERVICE_ACCESS |
            EFI_VARIABLE_RUNTIME_ACCESS,
            sizeof(flags),
            &flags
        );
        serial_puts("[FW] OsIndications set — rebooting to firmware setup...\n");
        runtime_services->ResetSystem(EFI_RESET_WARM, 0, 0, (void*)0);
    }

    serial_puts("[FW] No EFI runtime, rebooting through ACPI.\n");
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts(" Rebooting (no UEFI runtime available)...\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    acpi_reset();
}

void firmware_shutdown(void) {
    EFI_RUNTIME_SERVICES *runtime_services = get_runtime_services();

    if (runtime_services && runtime_services->ResetSystem) {
        serial_puts("[FW] EFI shutdown.\n");
        runtime_services->ResetSystem(EFI_RESET_SHUTDOWN, 0, 0, (void*)0);
    }

    acpi_power_off();
    serial_puts("[FW] power-off failed, halting.\n");
    for (;;) __asm__ volatile ("cli; hlt");
}
