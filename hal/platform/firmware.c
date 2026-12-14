#include "firmware.h"
#include "serial.h"
#include "display/fb.h"
#include "limine_requests.h"
#include "acpi.h"
#include "cpu/spinlock.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/linux/linux_uapi.h"
#include <stdint.h>

#define FIRMWARE_IDENTITY_MINIMUM 0x100000000ULL   /* the first 4 GiB, like Limine's old identity map */
#define FPU_STATE_BYTES           512              /* fxsave area */

/* ── Minimal EFI type definitions ────────────────────────────────────────── */

typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef uint16_t CHAR16;

#define EFI_SUCCESS               0ULL
#define EFI_ERROR_BIT             (1ULL << 63)
#define EFI_BUFFER_TOO_SMALL      (EFI_ERROR_BIT | 5)
#define EFI_DEVICE_ERROR          (EFI_ERROR_BIT | 7)
#define EFI_WRITE_PROTECTED       (EFI_ERROR_BIT | 8)
#define EFI_OUT_OF_RESOURCES      (EFI_ERROR_BIT | 9)
#define EFI_NOT_FOUND             (EFI_ERROR_BIT | 14)
#define EFI_ABORTED               (EFI_ERROR_BIT | 21)
#define EFI_SECURITY_VIOLATION    (EFI_ERROR_BIT | 26)

/* EFI calling convention = Microsoft x64 ABI (RCX/RDX/R8/R9 + shadow space) */
typedef EFI_STATUS (__attribute__((ms_abi)) *EFI_GET_VARIABLE_FN)(
    CHAR16 *VariableName, firmware_guid_t *VendorGuid, uint32_t *Attributes, uint64_t *DataSize, void *Data);
typedef EFI_STATUS (__attribute__((ms_abi)) *EFI_GET_NEXT_VARIABLE_NAME_FN)(
    uint64_t *VariableNameSize, CHAR16 *VariableName, firmware_guid_t *VendorGuid);
typedef EFI_STATUS (__attribute__((ms_abi)) *EFI_SET_VARIABLE_FN)(
    CHAR16 *VariableName, firmware_guid_t *VendorGuid, uint32_t Attributes, uint64_t DataSize, void *Data);

typedef void (__attribute__((ms_abi)) *EFI_RESET_SYSTEM_FN)(
    int             ResetType,    /* 0=Cold  1=Warm  2=Shutdown */
    EFI_STATUS      ResetStatus,
    uint64_t        DataSize,
    void           *ResetData
);

/* Minimal EFI_RUNTIME_SERVICES (only the offsets we need) */
typedef struct {
    uint8_t                        _hdr[24];               /* EFI_TABLE_HEADER          */
    void                          *GetTime;                /* +24                       */
    void                          *SetTime;                /* +32                       */
    void                          *GetWakeupTime;          /* +40                       */
    void                          *SetWakeupTime;          /* +48                       */
    void                          *SetVirtualAddressMap;   /* +56                       */
    void                          *ConvertPointer;         /* +64                       */
    EFI_GET_VARIABLE_FN            GetVariable;            /* +72                       */
    EFI_GET_NEXT_VARIABLE_NAME_FN  GetNextVariableName;    /* +80                       */
    EFI_SET_VARIABLE_FN            SetVariable;            /* +88                       */
    void                          *GetNextHighMonoCount;   /* +96                       */
    EFI_RESET_SYSTEM_FN            ResetSystem;            /* +104                      */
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
static firmware_guid_t efi_global_var_guid = {
    0x8BE4DF61u, 0x93CAu, 0x11D2u,
    { 0xAAu, 0x0Du, 0x00u, 0xE0u, 0x98u, 0x03u, 0x2Bu, 0x8Cu }
};

/* L"OsIndications" in UCS-2 */
static CHAR16 os_indications_name[] = {
    'O','s','I','n','d','i','c','a','t','i','o','n','s', 0
};

#define EFI_RESET_WARM      1
#define EFI_RESET_SHUTDOWN  2

#define EFI_OS_INDICATIONS_BOOT_TO_FW_UI         0x0000000000000004ULL

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static pagemap_t            *identity_pagemap;
static EFI_RUNTIME_SERVICES *runtime_services_table;
static uint32_t              runtime_call_busy;   /* EFI runtime services are not reentrant */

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
    if (!identity_pagemap) identity_pagemap = vmm_new_identity_pagemap(firmware_identity_map_limit());
    vmm_switch_pagemap(identity_pagemap);
    EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)resp->address;   /* physical in base revision 3 */
    return st->RuntimeServices;
}

static int status_to_error(EFI_STATUS status) {
    switch (status) {
    case EFI_SUCCESS:            return 0;
    case EFI_BUFFER_TOO_SMALL:   return -EOVERFLOW;   /* not in Linux's table: lets callers grow their buffer */
    case EFI_OUT_OF_RESOURCES:   return -ENOSPC;
    case EFI_DEVICE_ERROR:       return -EIO;
    case EFI_WRITE_PROTECTED:    return -EROFS;
    case EFI_SECURITY_VIOLATION: return -EACCES;
    case EFI_NOT_FOUND:          return -ENOENT;
    case EFI_ABORTED:            return -EINTR;
    default:                     return -EINVAL;
    }
}

typedef struct {
    uint64_t interrupt_flags;
    uint64_t page_map;      /* CR3 to restore */
    uint8_t  fpu_state[FPU_STATE_BYTES] __attribute__((aligned(16)));
} runtime_call_t;

/* Firmware code may use SSE registers: the caller's (a user thread's) FPU state is saved around the call. */
static int runtime_call_enter(runtime_call_t *call) {
    if (!runtime_services_table || __atomic_exchange_n(&runtime_call_busy, 1, __ATOMIC_ACQUIRE)) return -EBUSY;
    call->interrupt_flags = interrupts_save_and_disable();
    __asm__ volatile("fxsave (%0)" :: "r"(call->fpu_state) : "memory");
    __asm__ volatile("mov %%cr3, %0" : "=r"(call->page_map));
    vmm_switch_pagemap(identity_pagemap);
    return 0;
}

static void runtime_call_leave(runtime_call_t *call) {
    vmm_switch_pagemap((pagemap_t *)call->page_map);
    __asm__ volatile("fxrstor (%0)" :: "r"(call->fpu_state) : "memory");
    interrupts_restore(call->interrupt_flags);
    __atomic_store_n(&runtime_call_busy, 0, __ATOMIC_RELEASE);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

int firmware_variables_initialize(void) {
    if (!limine_efi_st_request.response || !limine_efi_st_request.response->address) return 0;
    uint64_t page_map;
    __asm__ volatile("mov %%cr3, %0" : "=r"(page_map));
    uint64_t flags = interrupts_save_and_disable();
    EFI_RUNTIME_SERVICES *services = get_runtime_services();
    int usable = services && services->GetVariable && services->GetNextVariableName && services->SetVariable;
    vmm_switch_pagemap((pagemap_t *)page_map);
    interrupts_restore(flags);
    if (!usable) return 0;
    runtime_services_table = services;
    CHAR16 name[1] = { 0 };
    firmware_guid_t guid = { 0 };
    int result = firmware_variable_next_name(name, sizeof(name), &guid);
    if (result == 0 || result == -ENOENT || result == -EOVERFLOW) return 1;
    runtime_services_table = (EFI_RUNTIME_SERVICES *)0;
    return 0;
}

int firmware_variable_get(firmware_variable_t *variable) {
    runtime_call_t call;
    int result = runtime_call_enter(&call);
    if (result < 0) return result;
    uint32_t attributes = 0;
    EFI_STATUS status = runtime_services_table->GetVariable(variable->name, (firmware_guid_t *)variable->guid,
                                                            &attributes, &variable->size, variable->data);
    runtime_call_leave(&call);
    variable->attributes = attributes;
    return status_to_error(status);
}

int firmware_variable_set(const firmware_variable_t *variable) {
    runtime_call_t call;
    int result = runtime_call_enter(&call);
    if (result < 0) return result;
    EFI_STATUS status = runtime_services_table->SetVariable(variable->name, (firmware_guid_t *)variable->guid,
                                                            variable->attributes, variable->size, variable->data);
    runtime_call_leave(&call);
    return status_to_error(status);
}

int firmware_variable_next_name(uint16_t *name, uint64_t name_capacity, firmware_guid_t *guid) {
    runtime_call_t call;
    int result = runtime_call_enter(&call);
    if (result < 0) return result;
    uint64_t size = name_capacity;
    EFI_STATUS status = runtime_services_table->GetNextVariableName(&size, name, guid);
    runtime_call_leave(&call);
    return status_to_error(status);
}

void firmware_enter_setup(void) {
    EFI_RUNTIME_SERVICES *runtime_services = get_runtime_services();

    if (runtime_services && runtime_services->SetVariable && runtime_services->ResetSystem) {
        /* Ask firmware to boot to setup UI on next reset */
        uint64_t flags = EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
        runtime_services->SetVariable(
            os_indications_name,
            &efi_global_var_guid,
            FIRMWARE_VARIABLE_NON_VOLATILE |
            FIRMWARE_VARIABLE_BOOTSERVICE_ACCESS |
            FIRMWARE_VARIABLE_RUNTIME_ACCESS,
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
