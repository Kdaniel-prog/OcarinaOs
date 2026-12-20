/* kernel/hal/bus/pci.c — PCI enumeration, configuration access (PCIe ECAM, port 0xCF8/0xCFC fallback), MSI/MSI-X, INTx; see docs/drivers/platform.md. */
#include "pci.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/platform/acpi/acpi.h"
#include "hal/platform/serial.h"
#include "hal/platform/io_apic.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/time/system_timer.h"
#include "mm/virtual/vmm.h"
#include "sched/sched.h"
#include <stddef.h>

#define PCI_CONFIGURATION_ADDRESS_PORT 0xCF8
#define PCI_CONFIGURATION_DATA_PORT    0xCFC
#define PCI_ENABLE_BIT                 0x80000000u
#define PCI_MAXIMUM_DEVICES            256
#define PCI_BUS_COUNT                  256
#define PCI_SLOTS_PER_BUS              32
#define PCI_FUNCTIONS_PER_SLOT         8
#define PCI_VENDOR_NONE                0xFFFF
#define PCI_HEADER_MULTIFUNCTION       0x80
#define PCI_STATUS_CAPABILITY_LIST     0x0010
#define PCI_CAPABILITY_WALK_LIMIT      48
#define PCI_LEGACY_CONFIGURATION_SIZE  0x100
#define PCI_ALL_ONES                   0xFFFFFFFFu
#define PHYSICAL_ADDRESS_HEX_DIGITS    16

#define ECAM_BUS_SHIFT       20
#define ECAM_DEVICE_SHIFT    15
#define ECAM_FUNCTION_SHIFT  12
#define ECAM_BUS_WINDOW_SIZE (1u << ECAM_BUS_SHIFT)

#define PCI_CLASS_BRIDGE            0x06
#define PCI_SUBCLASS_PCI_BRIDGE     0x04
#define PCI_OFFSET_SECONDARY_BUS    0x19

#define PCI_COMMAND_INTERRUPT_DISABLE 0x0400
#define PCI_COMMAND_DECODE_BITS       (PCI_COMMAND_IO_SPACE | PCI_COMMAND_MEMORY_SPACE)
#define PCI_BAR_PREFETCHABLE          0x8

#define PCI_EXTENDED_CAPABILITY_START       0x100
#define PCI_EXTENDED_CAPABILITY_WALK_LIMIT  ((4096 - 0x100) / 8)   /* Linux PCI_FIND_CAP_TTL for extended space */
#define PCI_EXTENDED_CAPABILITY_NEXT_SHIFT  20

#define PCI_EXPRESS_DEVICE_CAPABILITIES   0x04
#define PCI_EXPRESS_DEVICE_CONTROL        0x08
#define PCI_EXPRESS_DEVICE_STATUS         0x0A
#define PCI_EXPRESS_FLR_CAPABLE           (1u << 28)
#define PCI_EXPRESS_INITIATE_FLR          0x8000
#define PCI_EXPRESS_TRANSACTIONS_PENDING  0x0020
#define PCI_FLR_DELAY_MILLISECONDS        100   /* PCIe 6.0 section 6.6.2: no access for 100 ms after an FLR */
#define PCI_FLR_ATTEMPTS                  10
#define PCI_HEADER_DWORDS                 16

#define MSI_ADDRESS_BASE              0xFEE00000u
#define MSI_ADDRESS_DESTINATION_SHIFT 12
#define MSI_CONTROL_ENABLE            0x0001
#define MSI_CONTROL_MULTIPLE_ENABLE   0x0070
#define MSI_CONTROL_64_BIT            0x0080
#define MSI_CONTROL_PER_VECTOR_MASK   0x0100
#define MSIX_CONTROL_TABLE_SIZE_MASK  0x07FF
#define MSIX_CONTROL_FUNCTION_MASK    0x4000
#define MSIX_CONTROL_ENABLE           0x8000
#define MSIX_TABLE_BAR_MASK           0x7
#define MSIX_TABLE_ENTRY_SIZE         16
#define MSIX_ENTRY_VECTOR_MASKED      0x1

#define PCI_OFFSET_VENDOR_DEVICE   0x00
#define PCI_OFFSET_COMMAND         0x04
#define PCI_OFFSET_STATUS          0x06
#define PCI_OFFSET_CLASS_REVISION  0x08
#define PCI_OFFSET_HEADER_TYPE     0x0E
#define PCI_OFFSET_BAR0            0x10
#define PCI_OFFSET_CAPABILITIES    0x34
#define PCI_OFFSET_INTERRUPT       0x3C

struct pci_intx_line;

/* What pci_attach_interrupt installed for one device, so pci_detach_interrupt can undo it. */
typedef struct {
    int16_t               message_vector;   /* MSI/MSI-X vector + 1, 0 = none */
    uint8_t               intx_from_acpi;
    struct pci_intx_line *intx_line;
} pci_attachment_t;

static pci_device_t pci_devices[PCI_MAXIMUM_DEVICES];
static volatile uint32_t *msix_tables[PCI_MAXIMUM_DEVICES];
static pci_attachment_t attachments[PCI_MAXIMUM_DEVICES];
static int pci_devices_found = 0;

/* Segment-0 ECAM window from the MCFG; each bus's 1 MiB is mapped on first access. */
static uint64_t ecam_physical_address;
static uint8_t  ecam_start_bus;
static uint8_t  ecam_end_bus;
static volatile uint8_t *ecam_bus_windows[PCI_BUS_COUNT];

static uint32_t pci_address(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    return PCI_ENABLE_BIT | ((uint32_t)bus << 16) | ((uint32_t)device << 11) | ((uint32_t)function << 8) | (offset & 0xFC);
}

static volatile uint32_t *pci_ecam_register(uint8_t bus, uint8_t device, uint8_t function, uint16_t offset) {
    if (!ecam_physical_address || bus < ecam_start_bus || bus > ecam_end_bus) return NULL;
    if (!ecam_bus_windows[bus]) {
        uint64_t bus_physical_address = ecam_physical_address + ((uint64_t)(bus - ecam_start_bus) << ECAM_BUS_SHIFT);
        ecam_bus_windows[bus] = (volatile uint8_t *)vmm_map_mmio(bus_physical_address, ECAM_BUS_WINDOW_SIZE);
        if (!ecam_bus_windows[bus]) return NULL;   /* the caller falls back to port I/O */
    }
    uint32_t function_offset = ((uint32_t)device << ECAM_DEVICE_SHIFT) | ((uint32_t)function << ECAM_FUNCTION_SHIFT);
    return (volatile uint32_t *)(ecam_bus_windows[bus] + function_offset + (offset & 0xFFC));
}

static uint32_t pci_raw_read32(uint8_t bus, uint8_t device, uint8_t function, uint16_t offset) {
    volatile uint32_t *ecam_register = pci_ecam_register(bus, device, function, offset);
    if (ecam_register) return *ecam_register;
    if (offset >= PCI_LEGACY_CONFIGURATION_SIZE) return PCI_ALL_ONES;
    port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(bus, device, function, (uint8_t)offset));
    return port_read32(PCI_CONFIGURATION_DATA_PORT);
}

uint32_t pci_configuration_read32(const pci_device_t *device, uint16_t offset) {
    return pci_raw_read32(device->bus, device->device, device->function, offset);
}

uint16_t pci_configuration_read16(const pci_device_t *device, uint16_t offset) {
    return (uint16_t)(pci_configuration_read32(device, offset) >> ((offset & 2) * 8));
}

uint8_t pci_configuration_read8(const pci_device_t *device, uint16_t offset) {
    return (uint8_t)(pci_configuration_read32(device, offset) >> ((offset & 3) * 8));
}

void pci_configuration_write32(const pci_device_t *device, uint16_t offset, uint32_t value) {
    volatile uint32_t *ecam_register = pci_ecam_register(device->bus, device->device, device->function, offset);
    if (ecam_register) { *ecam_register = value; return; }
    if (offset >= PCI_LEGACY_CONFIGURATION_SIZE) return;
    port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(device->bus, device->device, device->function, (uint8_t)offset));
    port_write32(PCI_CONFIGURATION_DATA_PORT, value);
}

void pci_configuration_write16(const pci_device_t *device, uint16_t offset, uint16_t value) {
    uint32_t shift = (offset & 2) * 8;
    uint32_t dword = pci_configuration_read32(device, offset);
    dword = (dword & ~(0xFFFFu << shift)) | ((uint32_t)value << shift);
    pci_configuration_write32(device, offset, dword);
}

/* A real byte write, so the neighbouring bytes (write-1-to-clear status bits) are left alone. */
void pci_configuration_write8(const pci_device_t *device, uint16_t offset, uint8_t value) {
    volatile uint32_t *ecam_register = pci_ecam_register(device->bus, device->device, device->function, offset);
    if (ecam_register) { ((volatile uint8_t *)ecam_register)[offset & 3] = value; return; }
    if (offset >= PCI_LEGACY_CONFIGURATION_SIZE) return;
    port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(device->bus, device->device, device->function, (uint8_t)offset));
    port_write8((uint16_t)(PCI_CONFIGURATION_DATA_PORT + (offset & 3)), value);
}

static void pci_scan_bus(uint8_t bus, const pci_device_t *parent_bridge);

static void pci_record_function(uint8_t bus, uint8_t slot, uint8_t function, const pci_device_t *parent_bridge) {
    if (pci_devices_found >= PCI_MAXIMUM_DEVICES) {
        serial_puts("[PCI] device table full, function ignored\n");
        return;
    }
    pci_device_t *device = &pci_devices[pci_devices_found++];
    device->parent_bridge = parent_bridge;
    uint32_t identifiers = pci_raw_read32(bus, slot, function, PCI_OFFSET_VENDOR_DEVICE);
    uint32_t class_revision = pci_raw_read32(bus, slot, function, PCI_OFFSET_CLASS_REVISION);
    uint32_t interrupt = pci_raw_read32(bus, slot, function, PCI_OFFSET_INTERRUPT);
    device->bus = bus;
    device->device = slot;
    device->function = function;
    device->vendor_id = (uint16_t)identifiers;
    device->device_id = (uint16_t)(identifiers >> 16);
    device->revision = (uint8_t)class_revision;
    device->programming_interface = (uint8_t)(class_revision >> 8);
    device->subclass = (uint8_t)(class_revision >> 16);
    device->class_code = (uint8_t)(class_revision >> 24);
    device->interrupt_line = (uint8_t)interrupt;
    device->interrupt_pin = (uint8_t)(interrupt >> 8);
    if (device->class_code == PCI_CLASS_BRIDGE && device->subclass == PCI_SUBCLASS_PCI_BRIDGE) {
        uint8_t secondary_bus = pci_configuration_read8(device, PCI_OFFSET_SECONDARY_BUS);
        if (secondary_bus > bus) pci_scan_bus(secondary_bus, device);
    }
}

static int pci_function_present(uint8_t bus, uint8_t slot, uint8_t function) {
    return (uint16_t)pci_raw_read32(bus, slot, function, PCI_OFFSET_VENDOR_DEVICE) != PCI_VENDOR_NONE;
}

static uint8_t pci_function_count(uint8_t bus, uint8_t slot) {
    uint8_t header_type = (uint8_t)(pci_raw_read32(bus, slot, 0, PCI_OFFSET_HEADER_TYPE & 0xFC) >> 16);
    return (header_type & PCI_HEADER_MULTIFUNCTION) ? PCI_FUNCTIONS_PER_SLOT : 1;
}

/* Depth-first through PCI-to-PCI bridges, so only buses that exist are touched (and ECAM-mapped). */
static void pci_scan_bus(uint8_t bus, const pci_device_t *parent_bridge) {
    for (uint8_t slot = 0; slot < PCI_SLOTS_PER_BUS; slot++) {
        if (!pci_function_present(bus, slot, 0)) continue;
        uint8_t function_count = pci_function_count(bus, slot);
        for (uint8_t function = 0; function < function_count; function++)
            if (pci_function_present(bus, slot, function)) pci_record_function(bus, slot, function, parent_bridge);
    }
}

static void pci_select_configuration_access(void) {
    const acpi_platform_t *platform = acpi_platform();
    for (int index = 0; index < platform->ecam_region_count; index++) {
        if (platform->ecam_regions[index].segment != 0) continue;
        ecam_physical_address = platform->ecam_regions[index].physical_address;
        ecam_start_bus = platform->ecam_regions[index].start_bus;
        ecam_end_bus = platform->ecam_regions[index].end_bus;
        serial_puts("[PCI] ECAM configuration access at 0x");
        serial_put_hex(ecam_physical_address, PHYSICAL_ADDRESS_HEX_DIGITS);
        serial_puts("\n");
        return;
    }
    serial_puts("[PCI] port I/O configuration access (no MCFG)\n");
}

/* A multi-function host bridge at 00:00 means one root bus per function. */
void pci_initialize(void) {
    pci_devices_found = 0;
    pci_select_configuration_access();
    if (pci_function_count(0, 0) == 1) {
        pci_scan_bus(0, NULL);
    } else {
        for (uint8_t function = 0; function < PCI_FUNCTIONS_PER_SLOT; function++)
            if (pci_function_present(0, 0, function)) pci_scan_bus(function, NULL);
    }
    serial_puts("[PCI] Enumerated ");
    serial_put_decimal((uint64_t)pci_devices_found);
    serial_puts(" functions.\n");
    pci_bus_add_devices();
}

int pci_device_count(void) { return pci_devices_found; }

const pci_device_t *pci_device_at(int index) {
    return (index >= 0 && index < pci_devices_found) ? &pci_devices[index] : NULL;
}

/* ── Chipset registers the firmware must restore after S3 (see docs/drivers/sleep.md) ── */

#define CHIPSET_REGISTERS_MAXIMUM 3
#define PCI_VENDOR_INTEL          0x8086

/* Q35 MCH: PCIEXBAR, high dword first so the enable bit comes last; ICH9 LPC: PMBASE, ACPI_CNTL, RCBA. */
typedef struct {
    uint16_t device_id;
    uint8_t  offsets[CHIPSET_REGISTERS_MAXIMUM];
} chipset_registers_t;

static const chipset_registers_t chipset_registers[] = {
    { 0x29C0, { 0x64, 0x60, 0 } },
    { 0x2918, { 0x40, 0x44, 0xF0 } },
};

#define CHIPSET_DEVICES (sizeof(chipset_registers) / sizeof(chipset_registers[0]))

static uint32_t chipset_saved[CHIPSET_DEVICES][CHIPSET_REGISTERS_MAXIMUM];
static const pci_device_t *chipset_devices[CHIPSET_DEVICES];

/* Port I/O: it reaches the registers while ECAM is still switched off. */
static uint32_t legacy_read32(const pci_device_t *device, uint8_t offset) {
    port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(device->bus, device->device, device->function, offset));
    return port_read32(PCI_CONFIGURATION_DATA_PORT);
}

static const pci_device_t *chipset_device_find(uint16_t device_id) {
    for (int index = 0; index < pci_devices_found; index++)
        if (pci_devices[index].vendor_id == PCI_VENDOR_INTEL && pci_devices[index].device_id == device_id) return &pci_devices[index];
    return NULL;
}

void pci_chipset_suspend(void) {
    for (uint32_t chipset = 0; chipset < CHIPSET_DEVICES; chipset++) {
        const pci_device_t *device = chipset_devices[chipset] = chipset_device_find(chipset_registers[chipset].device_id);
        for (int slot = 0; device && slot < CHIPSET_REGISTERS_MAXIMUM && chipset_registers[chipset].offsets[slot]; slot++)
            chipset_saved[chipset][slot] = legacy_read32(device, chipset_registers[chipset].offsets[slot]);
    }
}

/* SeaBIOS 1.17 writes them through the ECAM window it has not switched on yet, so they stay at their reset values. */
void pci_chipset_resume(void) {
    uint32_t restored = 0;
    for (uint32_t chipset = 0; chipset < CHIPSET_DEVICES; chipset++) {
        const pci_device_t *device = chipset_devices[chipset];
        for (int slot = 0; device && slot < CHIPSET_REGISTERS_MAXIMUM && chipset_registers[chipset].offsets[slot]; slot++) {
            uint8_t offset = chipset_registers[chipset].offsets[slot];
            if (legacy_read32(device, offset) == chipset_saved[chipset][slot]) continue;
            port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(device->bus, device->device, device->function, offset));
            port_write32(PCI_CONFIGURATION_DATA_PORT, chipset_saved[chipset][slot]);
            restored++;
        }
    }
    if (!restored) return;
    serial_puts("[PCI] firmware left ");
    serial_put_decimal(restored);
    serial_puts(" chipset registers at reset values after S3, restored\n");
}

static int pci_index_after(const pci_device_t *previous) {
    return previous ? (int)(previous - pci_devices) + 1 : 0;
}

const pci_device_t *pci_find_next_by_class(uint8_t class_code, uint8_t subclass, const pci_device_t *previous) {
    for (int index = pci_index_after(previous); index < pci_devices_found; index++)
        if (pci_devices[index].class_code == class_code && pci_devices[index].subclass == subclass) return &pci_devices[index];
    return NULL;
}


void pci_enable(const pci_device_t *device, uint16_t command_bits) {
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND);
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, (uint16_t)(command | command_bits));
}

void pci_disable_bus_mastering(const pci_device_t *device) {
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND);
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, (uint16_t)(command & ~PCI_COMMAND_BUS_MASTER));
}

void pci_disable_bus_mastering_all(void) {
    for (int index = 0; index < pci_device_count(); index++) pci_disable_bus_mastering(pci_device_at(index));
}

/* Writes all ones and reads back the size mask, then restores the register. */
static uint32_t pci_bar_size_mask(const pci_device_t *device, uint8_t offset, uint32_t original) {
    pci_configuration_write32(device, offset, PCI_ALL_ONES);
    uint32_t size_mask = pci_configuration_read32(device, offset);
    pci_configuration_write32(device, offset, original);
    return size_mask;
}

/* Size probe writes all ones to the BAR with decoding off (Linux __pci_read_base), so the probe never claims a stray range. */
int pci_read_bar(const pci_device_t *device, int bar_index, pci_bar_t *bar) {
    if (bar_index < 0 || bar_index > 5) return 0;
    uint8_t offset = (uint8_t)(PCI_OFFSET_BAR0 + bar_index * 4);
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND);
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, (uint16_t)(command & ~PCI_COMMAND_DECODE_BITS));
    uint32_t low = pci_configuration_read32(device, offset);
    uint32_t size_mask_low = pci_bar_size_mask(device, offset, low);
    bar->is_io_space = (int)(low & 1);
    bar->is_64_bit = 0;
    bar->is_prefetchable = !bar->is_io_space && (low & PCI_BAR_PREFETCHABLE);
    uint32_t high = 0, size_mask_high = PCI_ALL_ONES;
    if (!bar->is_io_space && ((low >> 1) & 3) == 2 && bar_index < 5) {
        high = pci_configuration_read32(device, (uint8_t)(offset + 4));
        size_mask_high = pci_bar_size_mask(device, (uint8_t)(offset + 4), high);
        bar->is_64_bit = 1;
    }
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, command);
    if (bar->is_io_space) {
        bar->address = low & ~0x3u;
        bar->size = (uint16_t)(~(size_mask_low & ~0x3u) + 1);
        return bar->address != 0;
    }
    bar->address = (uint64_t)high << 32 | (low & ~0xFu);
    bar->size = ~((uint64_t)size_mask_high << 32 | (size_mask_low & ~0xFu)) + 1;
    return bar->address != 0;
}

uint16_t pci_find_extended_capability(const pci_device_t *device, uint16_t capability_id) {
    uint16_t offset = PCI_EXTENDED_CAPABILITY_START;
    for (uint32_t step = 0; step < PCI_EXTENDED_CAPABILITY_WALK_LIMIT && offset >= PCI_EXTENDED_CAPABILITY_START; step++) {
        uint32_t header = pci_configuration_read32(device, offset);
        if (header == 0 || header == PCI_ALL_ONES) return 0;
        if ((header & 0xFFFF) == capability_id) return offset;
        offset = (uint16_t)((header >> PCI_EXTENDED_CAPABILITY_NEXT_SHIFT) & 0xFFC);
    }
    return 0;
}

/* ── Function level reset (PCIe 6.0 section 6.6.2) ─────────────────────────── */

static int pci_device_responds(const pci_device_t *device) {
    return pci_configuration_read16(device, PCI_OFFSET_VENDOR_DEVICE) != PCI_VENDOR_NONE;
}

static void pci_sleep_milliseconds(uint64_t milliseconds) {
    sched_sleep_until(tick_count + milliseconds * 1000000 / SYSTEM_TIMER_NANOSECONDS_PER_TICK + 1);
}

/* Linux pci_wait_for_pending_transaction: requests the function still owes must finish before the reset drops them. */
static void pci_wait_for_pending_transactions(const pci_device_t *device, uint8_t express) {
    for (int attempt = 0; attempt < PCI_FLR_ATTEMPTS; attempt++) {
        if (!(pci_configuration_read16(device, (uint16_t)(express + PCI_EXPRESS_DEVICE_STATUS)) & PCI_EXPRESS_TRANSACTIONS_PENDING))
            return;
        pci_sleep_milliseconds(PCI_FLR_DELAY_MILLISECONDS);
    }
}

static int pci_wait_after_reset(const pci_device_t *device) {
    for (int attempt = 0; attempt < PCI_FLR_ATTEMPTS; attempt++) {
        pci_sleep_milliseconds(PCI_FLR_DELAY_MILLISECONDS);
        if (pci_device_responds(device)) return 1;
    }
    return 0;
}

int pci_function_reset(const pci_device_t *device) {
    if (!pci_device_responds(device)) return 0;
    uint8_t express = pci_find_capability(device, PCI_CAPABILITY_EXPRESS, 0);
    if (!express || !(pci_configuration_read32(device, (uint16_t)(express + PCI_EXPRESS_DEVICE_CAPABILITIES)) & PCI_EXPRESS_FLR_CAPABLE))
        return 0;
    uint32_t saved[PCI_HEADER_DWORDS];
    for (int dword = 1; dword < PCI_HEADER_DWORDS; dword++) saved[dword] = pci_configuration_read32(device, (uint16_t)(dword * 4));
    pci_wait_for_pending_transactions(device, express);
    uint16_t control_offset = (uint16_t)(express + PCI_EXPRESS_DEVICE_CONTROL);
    pci_configuration_write16(device, control_offset, (uint16_t)(pci_configuration_read16(device, control_offset) | PCI_EXPRESS_INITIATE_FLR));
    if (!pci_wait_after_reset(device)) return 0;
    // The command register (dword 1) goes last, so decoding starts only once the BARs hold their addresses again.
    for (int dword = PCI_HEADER_DWORDS - 1; dword > 0; dword--) pci_configuration_write32(device, (uint16_t)(dword * 4), saved[dword]);
    return 1;
}

uint8_t pci_find_capability(const pci_device_t *device, uint8_t capability_id, uint8_t start_offset) {
    if (!(pci_configuration_read16(device, PCI_OFFSET_STATUS) & PCI_STATUS_CAPABILITY_LIST)) return 0;
    uint8_t offset = start_offset ? (uint8_t)(pci_configuration_read8(device, (uint8_t)(start_offset + 1)) & 0xFC)
                                  : (uint8_t)(pci_configuration_read8(device, PCI_OFFSET_CAPABILITIES) & 0xFC);
    // A looping list from a broken device must not hang the boot: Linux stops after PCI_FIND_CAP_TTL entries.
    for (uint32_t step = 0; step < PCI_CAPABILITY_WALK_LIMIT && offset >= 0x40; step++) {
        if (pci_configuration_read8(device, offset) == capability_id) return offset;
        offset = (uint8_t)(pci_configuration_read8(device, (uint8_t)(offset + 1)) & 0xFC);
    }
    return 0;
}

/* ── MSI / MSI-X (see docs/drivers/platform.md) ─────────────────────────────── */

static uint32_t msi_message_address(uint32_t destination_apic_id) {
    return MSI_ADDRESS_BASE | (destination_apic_id << MSI_ADDRESS_DESTINATION_SHIFT);
}

static void pci_disable_legacy_interrupt(const pci_device_t *device) {
    pci_enable(device, PCI_COMMAND_INTERRUPT_DISABLE);
}

int pci_enable_msi(const pci_device_t *device, uint8_t vector) {
    uint8_t capability = pci_find_capability(device, PCI_CAPABILITY_MSI, 0);
    if (!capability) return -1;
    uint16_t control = pci_configuration_read16(device, (uint16_t)(capability + 2));
    uint16_t data_offset = (control & MSI_CONTROL_64_BIT) ? 12 : 8;
    pci_configuration_write32(device, (uint16_t)(capability + 4), msi_message_address(local_apic_bootstrap_id()));
    if (control & MSI_CONTROL_64_BIT) pci_configuration_write32(device, (uint16_t)(capability + 8), 0);
    pci_configuration_write16(device, (uint16_t)(capability + data_offset), vector);
    if (control & MSI_CONTROL_PER_VECTOR_MASK) pci_configuration_write32(device, (uint16_t)(capability + data_offset + 4), 0);
    control = (uint16_t)((control & ~MSI_CONTROL_MULTIPLE_ENABLE) | MSI_CONTROL_ENABLE);
    pci_configuration_write16(device, (uint16_t)(capability + 2), control);
    pci_disable_legacy_interrupt(device);
    return 0;
}

uint16_t pci_msix_table_size(const pci_device_t *device) {
    uint8_t capability = pci_find_capability(device, PCI_CAPABILITY_MSIX, 0);
    if (!capability) return 0;
    return (uint16_t)((pci_configuration_read16(device, (uint16_t)(capability + 2)) & MSIX_CONTROL_TABLE_SIZE_MASK) + 1);
}

uint64_t pci_bar_address(const pci_device_t *device, int bar_index) {
    uint16_t offset = (uint16_t)(PCI_OFFSET_BAR0 + bar_index * 4);
    uint32_t low = pci_configuration_read32(device, offset);
    uint64_t address = low & ~0xFull;
    if (((low >> 1) & 3) == 2 && bar_index < 5)
        address |= (uint64_t)pci_configuration_read32(device, (uint16_t)(offset + 4)) << 32;
    return address;
}

static volatile uint32_t *pci_msix_table(const pci_device_t *device, uint8_t capability, uint16_t table_size) {
    int device_index = (int)(device - pci_devices);
    if (device_index < 0 || device_index >= pci_devices_found) return NULL;
    if (!msix_tables[device_index]) {
        uint32_t table_location = pci_configuration_read32(device, (uint16_t)(capability + 4));
        uint64_t bar_address = pci_bar_address(device, (int)(table_location & MSIX_TABLE_BAR_MASK));
        if (!bar_address) return NULL;
        uint64_t table_address = bar_address + (table_location & ~(uint32_t)MSIX_TABLE_BAR_MASK);
        msix_tables[device_index] = (volatile uint32_t *)vmm_map_mmio(table_address, (uint64_t)table_size * MSIX_TABLE_ENTRY_SIZE);
    }
    return msix_tables[device_index];
}

volatile uint32_t *pci_msix_table_mapped(const pci_device_t *device) {
    return msix_tables[device - pci_devices];
}

int pci_enable_msix(const pci_device_t *device, uint16_t entry_index, uint8_t vector) {
    return pci_enable_msix_on_cpu(device, entry_index, vector, local_apic_bootstrap_id());
}

int pci_enable_msix_on_cpu(const pci_device_t *device, uint16_t entry_index, uint8_t vector, uint32_t destination_apic_id) {
    uint8_t capability = pci_find_capability(device, PCI_CAPABILITY_MSIX, 0);
    uint16_t table_size = pci_msix_table_size(device);
    if (!capability || entry_index >= table_size) return -1;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE);
    volatile uint32_t *table = pci_msix_table(device, capability, table_size);
    if (!table) return -1;
    uint16_t control = pci_configuration_read16(device, (uint16_t)(capability + 2));
    pci_configuration_write16(device, (uint16_t)(capability + 2), (uint16_t)(control | MSIX_CONTROL_ENABLE | MSIX_CONTROL_FUNCTION_MASK));
    volatile uint32_t *entry = table + entry_index * (MSIX_TABLE_ENTRY_SIZE / sizeof(uint32_t));
    entry[3] = MSIX_ENTRY_VECTOR_MASKED;
    entry[0] = msi_message_address(destination_apic_id);
    entry[1] = 0;
    entry[2] = vector;
    entry[3] = 0;
    pci_configuration_write16(device, (uint16_t)(capability + 2), (uint16_t)((control | MSIX_CONTROL_ENABLE) & ~MSIX_CONTROL_FUNCTION_MASK));
    pci_disable_legacy_interrupt(device);
    return 0;
}

/* ── Legacy INTx: the IOAPIC input from the ACPI _PRT, else the firmware's interrupt line (see docs/drivers/platform.md) ── */

#define PCI_LEGACY_IRQ_COUNT        16
#define PCI_LEGACY_IRQ_CASCADE      2
#define PCI_INTX_LINES_MAXIMUM      16
#define PCI_INTX_SHARERS_MAXIMUM    4

typedef struct {
    interrupt_handler_t handler;
    void               *context;
} pci_intx_sharer_t;

/* One IOAPIC input shared by every INTx device routed to it; vector 0 marks a free slot. */
typedef struct pci_intx_line {
    io_apic_line_t    line;
    uint8_t           vector;
    pci_intx_sharer_t sharers[PCI_INTX_SHARERS_MAXIMUM];
} pci_intx_line_t;

static pci_intx_line_t intx_lines[PCI_INTX_LINES_MAXIMUM];

/* INTx lines are shared and level-triggered: every driver on the line checks and acknowledges its own device. */
static void pci_intx_dispatch(void *context) {
    pci_intx_line_t *line = context;
    for (int index = 0; index < PCI_INTX_SHARERS_MAXIMUM; index++)
        if (line->sharers[index].handler) line->sharers[index].handler(line->sharers[index].context);
}

/* Without ACPI routing the firmware's ISA line is the only hint (PIC-era interrupt_line register). */
static int pci_firmware_line(const pci_device_t *device, io_apic_line_t *line) {
    uint8_t irq = device->interrupt_line;
    if (!device->interrupt_pin || irq == 0 || irq == PCI_LEGACY_IRQ_CASCADE || irq >= PCI_LEGACY_IRQ_COUNT) return 0;
    *line = io_apic_legacy_line(irq);
    return 1;
}

/* The slot already serving this GSI, else a free one; the table has a small fixed bound. */
static pci_intx_line_t *pci_intx_line_slot(const io_apic_line_t *wanted) {
    pci_intx_line_t *free_slot = NULL;
    for (int index = 0; index < PCI_INTX_LINES_MAXIMUM; index++) {
        pci_intx_line_t *slot = &intx_lines[index];
        if (slot->vector && slot->line.global_interrupt == wanted->global_interrupt) return slot;
        if (!slot->vector && !free_slot) free_slot = slot;
    }
    return free_slot;
}

static pci_intx_sharer_t *pci_intx_free_sharer(pci_intx_line_t *line) {
    for (int index = 0; index < PCI_INTX_SHARERS_MAXIMUM; index++)
        if (!line->sharers[index].handler) return &line->sharers[index];
    return NULL;
}

/* The handler is installed before the IOAPIC input is unmasked, so a line that is already asserted finds it. */
static int pci_attach_legacy_interrupt(const pci_device_t *device, interrupt_handler_t handler, void *context) {
    io_apic_line_t wanted;
    int from_acpi = acpi_pci_interrupt_line(device, &wanted);
    if (!from_acpi && !pci_firmware_line(device, &wanted)) return -1;
    pci_intx_line_t *line = pci_intx_line_slot(&wanted);
    pci_intx_sharer_t *sharer = line ? pci_intx_free_sharer(line) : NULL;
    if (!sharer) return -1;
    int newly_routed = !line->vector;
    if (newly_routed) {
        int vector = idt_allocate_vector(pci_intx_dispatch, line);
        if (vector < 0) return -1;
        line->line = wanted;
        line->vector = (uint8_t)vector;
    }
    sharer->context = context;
    sharer->handler = handler;
    if (newly_routed) io_apic_route_line(&line->line, line->vector);
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND);
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, (uint16_t)(command & ~PCI_COMMAND_INTERRUPT_DISABLE));
    pci_attachment_t *attachment = &attachments[device - pci_devices];
    attachment->intx_line = line;
    attachment->intx_from_acpi = (uint8_t)from_acpi;
    return line->vector;
}

/* The last driver to leave a line masks its IOAPIC input and gives the vector back. */
static void pci_detach_legacy_interrupt(pci_intx_line_t *line, interrupt_handler_t handler, void *context) {
    int sharers_left = 0;
    for (int index = 0; index < PCI_INTX_SHARERS_MAXIMUM; index++) {
        pci_intx_sharer_t *sharer = &line->sharers[index];
        if (sharer->handler == handler && sharer->context == context) sharer->handler = NULL;
        if (sharer->handler) sharers_left = 1;
    }
    if (sharers_left) return;
    io_apic_mask_line(&line->line);
    idt_register_handler(line->vector, NULL, NULL);
    line->vector = 0;
}

static const char *pci_interrupt_mode_name(pci_interrupt_mode_t mode) {
    switch (mode) {
    case PCI_INTERRUPT_MSIX:   return "MSI-X";
    case PCI_INTERRUPT_MSI:    return "MSI";
    case PCI_INTERRUPT_LEGACY: return "INTx";
    default:                   return "none";
    }
}

static void pci_log_interrupt(const pci_device_t *device, pci_interrupt_mode_t mode, int vector) {
    serial_puts("[PCI] ");
    serial_put_hex(device->bus, 2);
    serial_putc(':');
    serial_put_hex(device->device, 2);
    serial_putc('.');
    serial_put_decimal(device->function);
    serial_puts(" (");
    serial_put_hex(device->vendor_id, 4);
    serial_putc(':');
    serial_put_hex(device->device_id, 4);
    serial_puts(") interrupt: ");
    serial_puts(pci_interrupt_mode_name(mode));
    if (mode != PCI_INTERRUPT_NONE) {
        serial_puts(" vector ");
        serial_put_decimal((uint64_t)vector);
    }
    const pci_attachment_t *attachment = &attachments[device - pci_devices];
    if (mode == PCI_INTERRUPT_LEGACY) {
        serial_puts(" GSI ");
        serial_put_decimal(attachment->intx_line->line.global_interrupt);
        serial_puts(attachment->intx_from_acpi ? " (ACPI _PRT" : " (firmware line");
        serial_puts(attachment->intx_line->line.level_triggered ? ", level" : ", edge");
        serial_puts(attachment->intx_line->line.active_low ? ", active low)" : ", active high)");
    }
    serial_puts("\n");
}

static pci_interrupt_mode_t pci_attach_interrupt_modes(const pci_device_t *device, interrupt_handler_t handler, void *context,
                                                       int allow_msix) {
    pci_interrupt_mode_t mode = PCI_INTERRUPT_NONE;
    int vector = idt_allocate_vector(handler, context);
    if (vector >= 0 && allow_msix && pci_enable_msix(device, 0, (uint8_t)vector) == 0) mode = PCI_INTERRUPT_MSIX;
    else if (vector >= 0 && pci_enable_msi(device, (uint8_t)vector) == 0) mode = PCI_INTERRUPT_MSI;
    else {
        if (vector >= 0) idt_register_handler((uint8_t)vector, NULL, NULL);
        vector = pci_attach_legacy_interrupt(device, handler, context);
        if (vector >= 0) mode = PCI_INTERRUPT_LEGACY;
    }
    if (mode == PCI_INTERRUPT_MSIX || mode == PCI_INTERRUPT_MSI) attachments[device - pci_devices].message_vector = (int16_t)(vector + 1);
    pci_log_interrupt(device, mode, vector);
    return mode;
}

pci_interrupt_mode_t pci_attach_interrupt(const pci_device_t *device, interrupt_handler_t handler, void *context) {
    return pci_attach_interrupt_modes(device, handler, context, 1);
}

pci_interrupt_mode_t pci_attach_interrupt_without_msix(const pci_device_t *device, interrupt_handler_t handler, void *context) {
    return pci_attach_interrupt_modes(device, handler, context, 0);
}

void pci_disable_message_interrupts(const pci_device_t *device) {
    uint8_t msix_capability = pci_find_capability(device, PCI_CAPABILITY_MSIX, 0);
    if (msix_capability) {
        uint16_t control = pci_configuration_read16(device, (uint16_t)(msix_capability + 2));
        pci_configuration_write16(device, (uint16_t)(msix_capability + 2), (uint16_t)(control & ~MSIX_CONTROL_ENABLE));
    }
    uint8_t msi_capability = pci_find_capability(device, PCI_CAPABILITY_MSI, 0);
    if (msi_capability) {
        uint16_t control = pci_configuration_read16(device, (uint16_t)(msi_capability + 2));
        pci_configuration_write16(device, (uint16_t)(msi_capability + 2), (uint16_t)(control & ~MSI_CONTROL_ENABLE));
    }
}

void pci_detach_interrupt(const pci_device_t *device, interrupt_handler_t handler, void *context) {
    pci_enable(device, PCI_COMMAND_INTERRUPT_DISABLE);
    pci_disable_message_interrupts(device);
    pci_attachment_t *attachment = &attachments[device - pci_devices];
    if (attachment->message_vector) idt_register_handler((uint8_t)(attachment->message_vector - 1), NULL, NULL);
    if (attachment->intx_line) pci_detach_legacy_interrupt(attachment->intx_line, handler, context);
    *attachment = (pci_attachment_t){ 0 };
}
