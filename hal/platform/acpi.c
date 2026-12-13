/* hal/platform/acpi.c — ACPI table parser (no AML interpreter); see docs/drivers/platform.md. */
#include "acpi.h"
#include "limine_requests.h"
#include "serial.h"
#include "cpu/port_io.h"
#include "cpu/poll.h"
#include "../../kernel/mm/vmm.h"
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

#define FADT_FLAG_RESET_REGISTER_SUPPORTED (1u << 10)
#define FADT_MINIMUM_RESET_LENGTH          129
#define FADT_MINIMUM_EXTENDED_LENGTH       148

#define GAS_SPACE_SYSTEM_MEMORY  0
#define GAS_SPACE_SYSTEM_IO      1

#define PM1_CONTROL_SCI_ENABLE   0x0001
#define PM1_CONTROL_SLEEP_TYPE_SHIFT 10
#define PM1_CONTROL_SLEEP_ENABLE (1u << 13)
#define ACPI_ENABLE_TIMEOUT_MICROSECONDS 1000000

#define AML_NAME_OP     0x08
#define AML_ROOT_CHAR   0x5C
#define AML_PACKAGE_OP  0x12
#define AML_BYTE_PREFIX 0x0A
#define AML_NAME_LENGTH 4
#define AML_PACKAGE_LENGTH_EXTRA_BYTES 0xC0   /* PkgLength lead byte bits 7:6 = count of extra length bytes */
#define AML_PACKAGE_LENGTH_EXTRA_SHIFT 6

#define KEYBOARD_CONTROLLER_COMMAND_PORT 0x64
#define PHYSICAL_ADDRESS_HEX_DIGITS      16
#define KEYBOARD_CONTROLLER_PULSE_RESET  0xFE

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
    uint32_t firmware_control;
    uint32_t dsdt;
    uint8_t  reserved0;
    uint8_t  preferred_power_profile;
    uint16_t sci_interrupt;
    uint32_t smi_command_port;
    uint8_t  acpi_enable_value;
    uint8_t  acpi_disable_value;
    uint8_t  s4_bios_request;
    uint8_t  performance_state_control;
    uint32_t pm1a_event_block;
    uint32_t pm1b_event_block;
    uint32_t pm1a_control_block;
    uint32_t pm1b_control_block;
    uint32_t pm2_control_block;
    uint32_t pm_timer_block;
    uint32_t gpe0_block;
    uint32_t gpe1_block;
    uint8_t  block_lengths[8];
    uint16_t c2_latency;
    uint16_t c3_latency;
    uint16_t flush_size;
    uint16_t flush_stride;
    uint8_t  duty_offset;
    uint8_t  duty_width;
    uint8_t  day_alarm;
    uint8_t  month_alarm;
    uint8_t  century;
    uint16_t boot_architecture_flags;
    uint8_t  reserved1;
    uint32_t flags;
    acpi_generic_address_t reset_register;
    uint8_t  reset_value;
    uint16_t arm_boot_architecture_flags;
    uint8_t  minor_version;
    uint64_t extended_firmware_control;
    uint64_t extended_dsdt;
} acpi_fadt_t;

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

/* Power management state taken from the FADT and the DSDT \_S5 object. */
static uint16_t pm1a_control_port;
static uint16_t pm1b_control_port;
static uint32_t smi_command_port;
static uint8_t  acpi_enable_value;
static uint16_t sleep_type_s5_a;
static uint16_t sleep_type_s5_b;
static int      has_s5_sleep_type;
static int      has_reset_register;
static acpi_generic_address_t reset_register;
static uint8_t  reset_value;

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

/* Find the \_S5 package in the DSDT byte stream; its first two integers are SLP_TYPa and SLP_TYPb. */
static void dsdt_find_s5_sleep_type(const acpi_header_t *dsdt) {
    const uint8_t *bytes = (const uint8_t *)dsdt;
    for (uint32_t index = sizeof(acpi_header_t) + 2; index + 8 < dsdt->length; index++) {
        if (bytes[index] != '_' || bytes[index + 1] != 'S' || bytes[index + 2] != '5' || bytes[index + 3] != '_') continue;
        int named = bytes[index - 1] == AML_NAME_OP || (bytes[index - 2] == AML_NAME_OP && bytes[index - 1] == AML_ROOT_CHAR);
        if (!named || bytes[index + AML_NAME_LENGTH] != AML_PACKAGE_OP) continue;
        const uint8_t *cursor = bytes + index + AML_NAME_LENGTH + 1;
        cursor += ((*cursor & AML_PACKAGE_LENGTH_EXTRA_BYTES) >> AML_PACKAGE_LENGTH_EXTRA_SHIFT) + 2;  /* PkgLength + NumElements */
        if (*cursor == AML_BYTE_PREFIX) cursor++;
        sleep_type_s5_a = *cursor++;
        if (*cursor == AML_BYTE_PREFIX) cursor++;
        sleep_type_s5_b = *cursor;
        has_s5_sleep_type = 1;
        return;
    }
}

static void fadt_parse(void) {
    const acpi_fadt_t *fadt = (const acpi_fadt_t *)acpi_find_table("FACP");
    if (!fadt) return;
    pm1a_control_port = (uint16_t)fadt->pm1a_control_block;
    pm1b_control_port = (uint16_t)fadt->pm1b_control_block;
    smi_command_port = fadt->smi_command_port;
    acpi_enable_value = fadt->acpi_enable_value;
    if (fadt->header.length >= FADT_MINIMUM_RESET_LENGTH && (fadt->flags & FADT_FLAG_RESET_REGISTER_SUPPORTED)) {
        has_reset_register = 1;
        reset_register = fadt->reset_register;
        reset_value = fadt->reset_value;
    }
    uint64_t dsdt_address = fadt->dsdt;
    if (fadt->header.length >= FADT_MINIMUM_EXTENDED_LENGTH && fadt->extended_dsdt) dsdt_address = fadt->extended_dsdt;
    const acpi_header_t *dsdt = dsdt_address ? acpi_table_map(dsdt_address) : NULL;
    if (dsdt && acpi_signature_equals(dsdt->signature, "DSDT")) dsdt_find_s5_sleep_type(dsdt);
    serial_puts("[ACPI] FADT: power-off ");
    serial_puts(pm1a_control_port && has_s5_sleep_type ? "yes" : "no");
    serial_puts(", reset register ");
    serial_puts(has_reset_register ? "yes\n" : "no\n");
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
    fadt_parse();
    mcfg_parse();
    hpet_parse();
    return has_madt;
}

const acpi_platform_t *acpi_platform(void) { return &platform; }

static void acpi_enter_acpi_mode(void) {
    if (port_read16(pm1a_control_port) & PM1_CONTROL_SCI_ENABLE) return;
    if (!smi_command_port || !acpi_enable_value) return;
    port_write8((uint16_t)smi_command_port, acpi_enable_value);
    if (!POLL_UNTIL(port_read16(pm1a_control_port) & PM1_CONTROL_SCI_ENABLE, ACPI_ENABLE_TIMEOUT_MICROSECONDS))
        serial_puts("[ACPI] firmware did not enter ACPI mode\n");
}

void acpi_power_off(void) {
    if (!pm1a_control_port || !has_s5_sleep_type) return;
    acpi_enter_acpi_mode();
    serial_puts("[ACPI] entering S5 (power off)\n");
    port_write16(pm1a_control_port, (uint16_t)((sleep_type_s5_a << PM1_CONTROL_SLEEP_TYPE_SHIFT) | PM1_CONTROL_SLEEP_ENABLE));
    if (pm1b_control_port)
        port_write16(pm1b_control_port, (uint16_t)((sleep_type_s5_b << PM1_CONTROL_SLEEP_TYPE_SHIFT) | PM1_CONTROL_SLEEP_ENABLE));
}

/* Mapped only for the write: if the reset does not happen, the window range is given back. */
static void acpi_reset_register_write(uint64_t physical_address, uint8_t value) {
    volatile uint8_t *reset = vmm_map_mmio(physical_address, 1);
    if (!reset) return;
    *reset = value;
    vmm_unmap_mmio(reset);
}

void acpi_reset(void) {
    if (has_reset_register && reset_register.address_space == GAS_SPACE_SYSTEM_IO)
        port_write8((uint16_t)reset_register.address, reset_value);
    if (has_reset_register && reset_register.address_space == GAS_SPACE_SYSTEM_MEMORY)
        acpi_reset_register_write(reset_register.address, reset_value);
    port_write8(KEYBOARD_CONTROLLER_COMMAND_PORT, KEYBOARD_CONTROLLER_PULSE_RESET);
    for (;;) __asm__ volatile("cli; hlt");
}
