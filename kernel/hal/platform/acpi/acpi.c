/* kernel/hal/platform/acpi/acpi.c — ACPI static tables read before the AML interpreter runs: MADT, MCFG, HPET (see docs/drivers/platform.md). */
#include "acpi.h"
#include "hal/platform/limine/limine_requests.h"
#include "hal/platform/serial.h"
#include "mm/virtual/vmm.h"
#include <stddef.h>

#define ACPI_SIGNATURE_LENGTH       4
#define ACPI_RSDP_REVISION_XSDT     2
#define ACPI_RSDP_VERSION1_LENGTH   20

#define MADT_ENTRY_LOCAL_APIC           0
#define MADT_ENTRY_IO_APIC              1
#define MADT_ENTRY_INTERRUPT_OVERRIDE   2
#define MADT_ENTRY_LOCAL_APIC_ADDRESS   5
#define MADT_ENTRY_LOCAL_X2APIC         9
#define MADT_PROCESSOR_ENABLED          0x1
#define MADT_PROCESSOR_ONLINE_CAPABLE   0x2

#define GAS_SPACE_SYSTEM_MEMORY  0
#define PHYSICAL_ADDRESS_HEX_DIGITS      16

typedef struct __attribute__((packed)) {
    char     signature[8];
    uint8_t  checksum;
    char     oem_id[6];
    uint8_t  revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t  extended_checksum;
    uint8_t  reserved[3];
} acpi_rsdp_t;

typedef struct __attribute__((packed)) {
    char     signature[ACPI_SIGNATURE_LENGTH];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} acpi_header_t;

typedef struct __attribute__((packed)) {
    uint8_t  address_space;
    uint8_t  bit_width;
    uint8_t  bit_offset;
    uint8_t  access_size;
    uint64_t address;
} acpi_generic_address_t;

typedef struct __attribute__((packed)) {
    acpi_header_t header;
    uint32_t local_apic_address;
    uint32_t flags;
} acpi_madt_t;

typedef struct __attribute__((packed)) {
    uint8_t type;
    uint8_t length;
} acpi_madt_entry_t;

typedef struct __attribute__((packed)) {
    acpi_header_t header;
    uint64_t reserved;
} acpi_mcfg_t;

typedef struct __attribute__((packed)) {
    uint64_t base_address;
    uint16_t segment;
    uint8_t  start_bus;
    uint8_t  end_bus;
    uint32_t reserved;
} acpi_mcfg_entry_t;

typedef struct __attribute__((packed)) {
    acpi_header_t header;
    uint32_t event_timer_block_id;
    acpi_generic_address_t base_address;
} acpi_hpet_t;

static acpi_platform_t platform;
static const acpi_rsdp_t *rsdp;

static int acpi_checksum_valid(const void *table, uint32_t length) {
    const uint8_t *bytes = table;
    uint8_t sum = 0;
    for (uint32_t index = 0; index < length; index++) sum = (uint8_t)(sum + bytes[index]);
    return sum == 0;
}

static int acpi_signature_equals(const char *signature, const char *expected) {
    for (int index = 0; index < ACPI_SIGNATURE_LENGTH; index++)
        if (signature[index] != expected[index]) return 0;
    return 1;
}

/* ACPI memory is not in the base revision 3 HHDM: map the header, then the whole table. */
static const acpi_header_t *acpi_table_map(uint64_t physical_address) {
    const acpi_header_t *header = vmm_map_firmware_memory(physical_address, sizeof(acpi_header_t));
    return vmm_map_firmware_memory(physical_address, header->length);
}

static const acpi_header_t *acpi_find_table(const char *signature) {
    int use_xsdt = rsdp->revision >= ACPI_RSDP_REVISION_XSDT && rsdp->xsdt_address;
    const acpi_header_t *root = acpi_table_map(use_xsdt ? rsdp->xsdt_address : rsdp->rsdt_address);
    if (!acpi_checksum_valid(root, root->length)) return NULL;
    uint32_t entry_size = use_xsdt ? 8 : 4;
    uint32_t entry_count = (root->length - (uint32_t)sizeof(acpi_header_t)) / entry_size;
    const uint8_t *entries = (const uint8_t *)root + sizeof(acpi_header_t);
    for (uint32_t index = 0; index < entry_count; index++) {
        uint64_t table_address = use_xsdt ? *(const uint64_t *)(entries + index * 8)
                                          : *(const uint32_t *)(entries + index * 4);
        const acpi_header_t *table = acpi_table_map(table_address);
        if (acpi_signature_equals(table->signature, signature) && acpi_checksum_valid(table, table->length))
            return table;
    }
    return NULL;
}

static void madt_count_processor(uint32_t flags) {
    if (flags & (MADT_PROCESSOR_ENABLED | MADT_PROCESSOR_ONLINE_CAPABLE)) platform.processor_count++;
}

static void madt_parse_entry(const acpi_madt_entry_t *entry) {
    const uint8_t *bytes = (const uint8_t *)entry;
    switch (entry->type) {
    case MADT_ENTRY_LOCAL_APIC:
        madt_count_processor(*(const uint32_t *)(bytes + 4));
        break;
    case MADT_ENTRY_LOCAL_X2APIC:
        madt_count_processor(*(const uint32_t *)(bytes + 8));
        break;
    case MADT_ENTRY_IO_APIC:
        if (platform.io_apic_count >= ACPI_MAXIMUM_IO_APICS) break;
        platform.io_apics[platform.io_apic_count].id = bytes[2];
        platform.io_apics[platform.io_apic_count].physical_address = *(const uint32_t *)(bytes + 4);
        platform.io_apics[platform.io_apic_count].global_interrupt_base = *(const uint32_t *)(bytes + 8);
        platform.io_apic_count++;
        break;
    case MADT_ENTRY_INTERRUPT_OVERRIDE:
        if (platform.override_count >= ACPI_MAXIMUM_OVERRIDES) break;
        platform.overrides[platform.override_count].source_irq = bytes[3];
        platform.overrides[platform.override_count].global_interrupt = *(const uint32_t *)(bytes + 4);
        platform.overrides[platform.override_count].flags = *(const uint16_t *)(bytes + 8);
        platform.override_count++;
        break;
    case MADT_ENTRY_LOCAL_APIC_ADDRESS:
        platform.local_apic_physical_address = *(const uint64_t *)(bytes + 4);
        break;
    default:
        break;
    }
}

static int madt_parse(void) {
    const acpi_madt_t *madt = (const acpi_madt_t *)acpi_find_table("APIC");
    if (!madt) return 0;
    platform.local_apic_physical_address = madt->local_apic_address;
    const uint8_t *cursor = (const uint8_t *)madt + sizeof(acpi_madt_t);
    const uint8_t *end = (const uint8_t *)madt + madt->header.length;
    while (cursor + sizeof(acpi_madt_entry_t) <= end) {
        const acpi_madt_entry_t *entry = (const acpi_madt_entry_t *)cursor;
        if (entry->length < sizeof(acpi_madt_entry_t)) break;
        madt_parse_entry(entry);
        cursor += entry->length;
    }
    serial_puts("[ACPI] MADT: ");
    serial_put_decimal((uint64_t)platform.processor_count);
    serial_puts(" CPUs, ");
    serial_put_decimal((uint64_t)platform.io_apic_count);
    serial_puts(" IOAPIC, ");
    serial_put_decimal((uint64_t)platform.override_count);
    serial_puts(" interrupt overrides\n");
    return platform.io_apic_count > 0;
}

static void mcfg_parse(void) {
    const acpi_mcfg_t *mcfg = (const acpi_mcfg_t *)acpi_find_table("MCFG");
    if (!mcfg) return;
    const acpi_mcfg_entry_t *entries = (const acpi_mcfg_entry_t *)((const uint8_t *)mcfg + sizeof(acpi_mcfg_t));
    uint32_t entry_count = (mcfg->header.length - (uint32_t)sizeof(acpi_mcfg_t)) / sizeof(acpi_mcfg_entry_t);
    for (uint32_t index = 0; index < entry_count && platform.ecam_region_count < ACPI_MAXIMUM_ECAM_REGIONS; index++) {
        acpi_ecam_region_t *region = &platform.ecam_regions[platform.ecam_region_count++];
        region->physical_address = entries[index].base_address;
        region->segment = entries[index].segment;
        region->start_bus = entries[index].start_bus;
        region->end_bus = entries[index].end_bus;
    }
    serial_puts("[ACPI] MCFG: ");
    serial_put_decimal((uint64_t)platform.ecam_region_count);
    serial_puts(" ECAM region(s)\n");
}

static void hpet_parse(void) {
    const acpi_hpet_t *hpet = (const acpi_hpet_t *)acpi_find_table("HPET");
    if (!hpet || hpet->base_address.address_space != GAS_SPACE_SYSTEM_MEMORY) return;
    platform.hpet_physical_address = hpet->base_address.address;
    serial_puts("[ACPI] HPET at 0x");
    serial_put_hex(platform.hpet_physical_address, PHYSICAL_ADDRESS_HEX_DIGITS);
    serial_puts("\n");
}

int acpi_initialize(void) {
    struct limine_rsdp_response *response = limine_rsdp_request.response;
    if (!response || !response->address) {
        serial_puts("[ACPI] no RSDP from the bootloader\n");
        return 0;
    }
    rsdp = vmm_map_firmware_memory((uint64_t)response->address, sizeof(acpi_rsdp_t));   /* physical in base revision 3 */
    uint32_t rsdp_length = rsdp->revision >= ACPI_RSDP_REVISION_XSDT ? rsdp->length : ACPI_RSDP_VERSION1_LENGTH;
    if (!acpi_checksum_valid(rsdp, rsdp_length)) {
        serial_puts("[ACPI] RSDP checksum invalid\n");
        return 0;
    }
    serial_puts(rsdp->revision >= ACPI_RSDP_REVISION_XSDT ? "[ACPI] RSDP revision 2+, using XSDT\n"
                                                         : "[ACPI] RSDP revision 0, using RSDT\n");
    int has_madt = madt_parse();
    mcfg_parse();
    hpet_parse();
    return has_madt;
}

const acpi_platform_t *acpi_platform(void) { return &platform; }

const void *acpi_static_table_find(const char *signature) { return rsdp ? acpi_find_table(signature) : NULL; }
