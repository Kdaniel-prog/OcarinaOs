#include "firmware.h"
#include "serial.h"
#include "limine_requests.h"
#include "acpi.h"
#include <stdint.h>

/* ── Minimal EFI type definitions ────────────────────────────────────────── */

typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef uint16_t CHAR16;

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
    void                *SetVariable;            /* +88                       */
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

#define EFI_RESET_SHUTDOWN  2


/* ── Helpers ─────────────────────────────────────────────────────────────── */

static EFI_RUNTIME_SERVICES *get_runtime_services(void) {
    struct limine_efi_system_table_response *resp =
        limine_efi_st_request.response;
    if (!resp || !resp->address) return (EFI_RUNTIME_SERVICES*)0;
    EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)resp->address;
    return st->RuntimeServices;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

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
