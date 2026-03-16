#include "firmware.h"
#include "serial.h"
#include "display/fb.h"
#include "limine_requests.h"
#include <stdint.h>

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

static EFI_RUNTIME_SERVICES *get_runtime_services(void) {
    struct limine_efi_system_table_response *resp =
        limine_efi_st_request.response;
    if (!resp || !resp->address) return (EFI_RUNTIME_SERVICES*)0;
    EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)resp->address;
    return st->RuntimeServices;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void firmware_enter_setup(void) {
    EFI_RUNTIME_SERVICES *rt = get_runtime_services();

    if (rt && rt->SetVariable && rt->ResetSystem) {
        /* Ask firmware to boot to setup UI on next reset */
        uint64_t flags = EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
        rt->SetVariable(
            os_indications_name,
            &efi_global_var_guid,
            EFI_VARIABLE_NV |
            EFI_VARIABLE_BOOTSERVICE_ACCESS |
            EFI_VARIABLE_RUNTIME_ACCESS,
            sizeof(flags),
            &flags
        );
        serial_puts("[FW] OsIndications set — rebooting to firmware setup...\n");
        rt->ResetSystem(EFI_RESET_WARM, 0, 0, (void*)0);
        /* Should not reach here */
    }

    /* Fallback: simple cold reboot via PS/2 controller reset line */
    serial_puts("[FW] No EFI runtime — issuing cold reboot via KBC.\n");
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts(" Rebooting (no UEFI runtime available)...\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    __asm__ volatile ("mov $0xFE, %%al; out %%al, $0x64" ::: "rax");
    for (;;) __asm__ volatile ("hlt");
}

void firmware_shutdown(void) {
    EFI_RUNTIME_SERVICES *rt = get_runtime_services();

    if (rt && rt->ResetSystem) {
        serial_puts("[FW] EFI shutdown.\n");
        rt->ResetSystem(EFI_RESET_SHUTDOWN, 0, 0, (void*)0);
        /* Should not reach here */
    }

    /* ACPI S5 shutdown — QEMU PIIX4 ACPI PM1a_CNT at 0x604 */
    serial_puts("[FW] ACPI power-off via port 0x604.\n");
    __asm__ volatile (
        "mov $0x2000, %%ax\n\t"
        "mov $0x604,  %%dx\n\t"
        "out %%ax, %%dx"
        ::: "rax", "rdx"
    );

    /* Fallback for QEMU TCG without ACPI: ISA DMA shutdown trick */
    __asm__ volatile (
        "mov $0x34, %%al\n\t"
        "out %%al, $0x70\n\t"   /* CMOS reg 0x34 */
        "mov $0x00, %%al\n\t"
        "out %%al, $0x71"
        ::: "rax"
    );

    for (;;) __asm__ volatile ("hlt");
}
